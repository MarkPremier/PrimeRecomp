"""Static recompiler: Prime Target PowerPC code -> C.

Reads build/image (from analyze.py) and writes C sources that operate on a
PPCContext (runtime/include/pt/ppc.h).

Model:
  * one C function per guest function; guest branches inside it become goto
  * bl -> direct C call (LR is set to the return address first, for fidelity)
  * b to another function's start -> tail call
  * bctr -> switch over the function's jump-table targets, else indirect tail call
  * blr -> return
Anything the lifter does not understand stops generation with a clear error.

Usage: python tools/recomp.py <image_dir> <out_dir>
"""
import bisect
import json
import os
import re
import struct
import sys
from collections import defaultdict

FUNCS_PER_FILE = 150


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def mask32(mb, me):
    if mb <= me:
        m = ((0xFFFFFFFF >> mb) & (0xFFFFFFFF << (31 - me))) & 0xFFFFFFFF
    else:
        m = ((0xFFFFFFFF >> mb) | (0xFFFFFFFF << (31 - me))) & 0xFFFFFFFF
    return m


class LiftError(Exception):
    pass


# --------------------------------------------------------------------------
# fixes to the original code, applied before lifting
# --------------------------------------------------------------------------
# Keyed by the application's SHA-1; each entry is (address, original word, new word, why).
# Only bugs in the original that make the port unplayable belong here.
PATCHES = {
    # Prime Target v1.2 (the CD)
    'b820f52ef26e845553776e7d4e4b93d1a10175ea': [
        # test_mouse, "mouse controls view": after a look up/down the original parks the
        # pointer just past the OPPOSITE edge of the 238..242 dead zone (243 / 237), so it
        # flips between looking up and down every tick and the view drifts down whichever
        # way the mouse moved. Recentre to 240 instead, as the horizontal axis does (320).
        (0x0101E2E4, 0x380000F3, 0x380000F0, 'test_mouse: after look up, recentre v to 240 (was 243)'),
        (0x0101E304, 0x380000ED, 0x380000F0, 'test_mouse: after look down, recentre v to 240 (was 237)'),
        # physics_update, absolute pitch mode (Marathon 2's mouse pitch, bit 8 + a 5-bit value in
        # bits 9..13): the value is centred by subtracting 32 instead of 16, so every pitch came
        # out negative. Nothing in the original sets bit 8; the native mouse hook does.
        (0x01025CF4, 0x3803FFE0, 0x3803FFF0, 'physics_update: absolute pitch centred on 16 (was 32)'),
        # Room for a 3D view bigger than 640x480 (the hires option, widescreen.cpp). The texture
        # mapper's scratch tables hold one entry per screen column (walls) or row (floors) and
        # the precalculation table 34 bytes per line, for 1024 lines; the world bitmap's
        # header holds 480 row pointers. Each now has room for 4096; nothing else changes.
        (0x0103A258, 0x38600800, 0x38602000, 'allocate_texture_tables: scratch_table0 4096 entries (was 1024)'),
        (0x0103A268, 0x38600800, 0x38602000, 'allocate_texture_tables: scratch_table1 4096 entries (was 1024)'),
        (0x0103A278, 0x3C600001, 0x3C600002, 'allocate_texture_tables: precalculation table 34 x 4096 (high half)'),
        (0x0103A27C, 0x38638800, 0x38632000, 'allocate_texture_tables: precalculation table 34 x 4096 (low half)'),
        # A sprite's edges are kept within +-32767 but its width and height, the differences, were cut
        # to 16 bits: something in the player's face at 1440 lines came out over 32767 tall, so
        # negative, and was drawn into rows far off the screen (garbage, then a crash). The
        # registers have room for them: extsh becomes mr.
        (0x0103AF70, 0x7F290734, 0x7F29CB78, 'texture_rectangle: width, in 32 bits'),
        (0x0103AF88, 0x7F0A0734, 0x7F0AC378, 'texture_rectangle: height, in 32 bits'),
        (0x0103AFD8, 0x7F540735, 0x7F54D379, 'texture_rectangle: columns cut off at the left, in 32 bits'),
        (0x0103AFE0, 0x7F540734, 0x7F54D378, 'texture_rectangle: the same, in 32 bits'),
        (0x0103B000, 0x7F540735, 0x7F54D379, 'texture_rectangle: columns cut off at the right, in 32 bits'),
        (0x0103B018, 0x7F540735, 0x7F54D379, 'texture_rectangle: rows cut off at the top, in 32 bits'),
        (0x0103B020, 0x7F540734, 0x7F54D378, 'texture_rectangle: the same, in 32 bits'),
        (0x0103B03C, 0x7F540735, 0x7F54D379, 'texture_rectangle: rows cut off at the bottom, in 32 bits'),
        (0x0103B224, 0x7F470734, 0x7F47D378, 'texture_rectangle: rows above the first drawn one, in 32 bits'),
        (0x0103B240, 0x7F5A0734, 0x7F5AD378, 'texture_rectangle: the same, in 32 bits'),
        (0x0103B270, 0x7F5A0734, 0x7F5AD378, 'texture_rectangle: rows below the last drawn one, in 32 bits'),
        # The keyboard dialog's Layout menu: five layouts, a separator, Custom. The port's "Modern
        # (WASD)" takes the separator's place (dialogs.cpp, hooks.cpp), so six can be chosen.
        (0x01010F9C, 0x2C030005, 0x2C030006, 'configure_key_setup: six keyboard layouts (was 5)'),
        (0x0103F3F8, 0x3860079E, 0x3860401E, 'initialize_screen: world bitmap header, 4096 row pointers (was 480)'),
    ],
}

# Native hooks: the generated function first calls `int name(PPCContext *)` (runtime/src/hooks.cpp)
# and runs its own body only when that returns 0.
HOOKS = {
    'b820f52ef26e845553776e7d4e4b93d1a10175ea': {
        0x0100A6D0: 'pt_hook_draw_interface',    # hud.cpp: the control panel over the full-screen view
        0x0100A980: 'pt_hook_update_interface',
        0x0101E28C: 'pt_hook_test_mouse',        # smooth mouse look ("mouse controls view")
        0x010403D8: 'pt_hook_render_screen',     # interp.cpp: camera after each tick
        0x0100D2D0: 'pt_hook_idle_game_state',   # interp.cpp: blended frames between ticks
        0x0103E9B0: 'pt_hook_calc_dest_frame',   # widescreen.cpp: widen the 3D view's frame
        0x01031528: 'pt_hook_init_view_data',    # widescreen.cpp: keep the scale, widen the cone
        0x01041A24: 'pt_hook_update_screen',     # widescreen.cpp: the columns beside the window
        0x0103EF64: 'pt_hook_darken_world_window',
        0x01040D64: 'pt_hook_blackout_world_window',
        0x01026AB0: 'pt_hook_place_revisited',   # hooks.cpp: levels past the 28 revisit records
        0x01009E08: 'pt_hook_save_level',
        0x01031AD4: 'pt_hook_update_view_data',  # interp.cpp: pitch between whole angles
        0x0103E2D4: 'pt_hook_prelandscape',      # interp.cpp: the sky turns between whole angles
        0x0103AE2C: 'pt_hook_texture_rectangle', # hooks.cpp: PT_SPRITE_SCALE, a test of huge sprites
        0x01046F94: 'pt_hook_set_default_keys',  # hooks.cpp: the Modern (WASD) keyboard layout
        0x01046F0C: 'pt_hook_find_key_setup',
        0x0102C6A4: 'pt_hook_default_input',     # hooks.cpp: ... and mouse look, on a first run
        0x01049D2C: 'pt_hook_weapon_display',    # interp.cpp: weapon animations once a tick; Smooth Weapon
    },
}


# --------------------------------------------------------------------------
# image
# --------------------------------------------------------------------------
class Image:
    def __init__(self, d):
        self.meta = json.load(open(os.path.join(d, 'image.json')))
        self.code = open(os.path.join(d, 'code.bin'), 'rb').read()
        self.data = open(os.path.join(d, 'data.bin'), 'rb').read()
        self.cbase = self.meta['code_base']
        self.dbase = self.meta['data_base']
        self.toc = self.meta['toc']
        code = bytearray(self.code)
        for addr, old, new, why in PATCHES.get(self.meta.get('sha1'), []):
            o = addr - self.cbase
            if struct.unpack_from('>I', code, o)[0] != old:
                raise SystemExit(f'patch at {addr:#x} does not match the original code')
            struct.pack_into('>I', code, o, new)
            print(f'patch {addr:#010x}: {why}')
        self.code = bytes(code)

    def word(self, addr):
        o = addr - self.cbase
        return struct.unpack('>I', self.code[o:o + 4])[0]

    def dword(self, addr):
        o = addr - self.dbase
        return struct.unpack('>I', self.data[o:o + 4])[0]


def branch_target(w, pc):
    op = w >> 26
    if op == 18:
        li = w & 0x03FFFFFC
        if li & 0x02000000:
            li -= 0x04000000
        return (li if w & 2 else pc + li) & 0xFFFFFFFF
    if op == 16:
        bd = w & 0xFFFC
        if bd & 0x8000:
            bd -= 0x10000
        return (bd if w & 2 else pc + bd) & 0xFFFFFFFF
    return None


# --------------------------------------------------------------------------
# instruction lifting
# --------------------------------------------------------------------------
R = lambda n: f'c->r[{n}]'
F = lambda n: f'c->f[{n}]'


def ra0(a):
    return '0' if a == 0 else R(a)


class FuncLifter:
    def __init__(self, img, start, end, name, func_starts, jt_targets):
        self.img, self.start, self.end, self.name = img, start, end, name
        self.func_starts = func_starts
        self.jt = sorted(t for t in jt_targets if start < t < end)
        self.labels = set(self.jt)
        self.lines = []
        self.errors = []
        self.calls = set()

    # -- condition helpers --
    def crbit(self, bit):
        f, b = bit >> 2, bit & 3
        return f'c->cr[{f}].{("lt", "gt", "eq", "so")[b]}'

    def bc_cond(self, bo, bi, decrement=True):
        parts = []
        pre = ''
        if not bo & 0x04:
            if not decrement:
                raise LiftError('bcctr with CTR decrement')
            pre = '--c->ctr; '
            parts.append('c->ctr == 0' if bo & 0x02 else 'c->ctr != 0')
        if not bo & 0x10:
            parts.append(self.crbit(bi) if bo & 0x08 else f'!{self.crbit(bi)}')
        return pre, ' && '.join(parts) if parts else None

    def emit(self, s):
        self.lines.append('    ' + s)

    def branch_to(self, t, pc, call):
        if call:
            if t == pc + 4:  # bcl 20,31,$+4 idiom: just materialise LR
                return f'c->lr = 0x{pc + 4:08X}u;'
            if t not in self.func_starts:
                raise LiftError(f'call to non-function 0x{t:08X}')
            self.calls.add(t)
            return f'c->lr = 0x{pc + 4:08X}u; fn_{t:08X}(c);'
        if self.start <= t < self.end:
            self.labels.add(t)
            if t <= pc:   # loop back-edge: interrupt safe point
                return f'{{ PT_SAFEPOINT(); goto L_{t:08X}; }}'
            return f'goto L_{t:08X};'
        if t in self.func_starts:
            self.calls.add(t)
            return f'{{ fn_{t:08X}(c); return; }}'
        raise LiftError(f'branch to middle of another function 0x{t:08X}')

    def lift(self):
        # pass 1: collect labels so pass 2 can emit them
        for pc in range(self.start, self.end, 4):
            w = self.img.word(pc)
            op = w >> 26
            if op in (16, 18) and not (w & 1):
                t = branch_target(w, pc)
                if self.start <= t < self.end:
                    self.labels.add(t)
        body = []
        for pc in range(self.start, self.end, 4):
            w = self.img.word(pc)
            self.lines = []
            try:
                self.lift_one(w, pc)
            except LiftError as e:
                self.errors.append(f'0x{pc:08X} {w:08X}: {e}')
                self.lines = [f'    ppc_fatal("unlifted instruction %08X at %08X", 0x{w:08X}u, 0x{pc:08X}u);']
            if pc in self.labels:
                body.append(f'L_{pc:08X}:')
            body.extend(f'    pt_limit16(c, {r});' for r in LIMITS.get(self.img.meta.get('sha1'), {}).get(pc, ()))
            body.extend(self.lines)
        return body

    def lift_one(self, w, pc):
        op = w >> 26
        d, a, b = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        simm, uimm = s16(w & 0xFFFF), w & 0xFFFF
        rc = w & 1
        E = self.emit

        if w == 0x60000000:
            return  # nop
        if op == 7:
            E(f'{R(d)} = (uint32_t)((int32_t){R(a)} * {simm});')
        elif op == 8:
            E(f'{{ uint32_t t = {R(a)}; {R(d)} = (uint32_t){simm} - t; c->xer_ca = t <= (uint32_t){simm}; }}')
        elif op == 10:
            E(f'cr_set_unsigned(c, {d >> 2}, {R(a)}, 0x{uimm:X}u);')
        elif op == 11:
            E(f'cr_set_signed(c, {d >> 2}, (int32_t){R(a)}, {simm});')
        elif op in (12, 13):
            E(f'{{ uint32_t t = {R(a)}; {R(d)} = t + (uint32_t){simm}; c->xer_ca = {R(d)} < t; }}')
            if op == 13:
                E(f'cr0_rec(c, {R(d)});')
        elif op == 14:
            E(f'{R(d)} = {ra0(a)} + (uint32_t){simm};')
        elif op == 15:
            E(f'{R(d)} = {ra0(a)} + 0x{(uimm << 16) & 0xFFFFFFFF:08X}u;')
        elif op == 16:
            bo, bi, lk = d, a, w & 1
            t = branch_target(w, pc)
            pre, cond = self.bc_cond(bo, bi)
            act = self.branch_to(t, pc, lk)
            if pre:
                E(pre.strip())
            E(f'if ({cond}) {act}' if cond else act)
        elif op == 18:
            E(self.branch_to(branch_target(w, pc), pc, w & 1))
        elif op == 19:
            self.lift_19(w, pc, d, a, b)
        elif op in (20, 21, 23):
            sh, mb, me = b, (w >> 6) & 31, (w >> 1) & 31
            m = mask32(mb, me)
            if op == 21:
                E(f'{R(a)} = rotl32({R(d)}, {sh}) & 0x{m:08X}u;')
            elif op == 23:
                E(f'{R(a)} = rotl32({R(d)}, {R(b)} & 31) & 0x{m:08X}u;')
            else:
                E(f'{R(a)} = (rotl32({R(d)}, {sh}) & 0x{m:08X}u) | ({R(a)} & 0x{(~m) & 0xFFFFFFFF:08X}u);')
            if rc:
                E(f'cr0_rec(c, {R(a)});')
        elif op == 24:
            E(f'{R(a)} = {R(d)} | 0x{uimm:X}u;')
        elif op == 25:
            E(f'{R(a)} = {R(d)} | 0x{uimm << 16:08X}u;')
        elif op == 26:
            E(f'{R(a)} = {R(d)} ^ 0x{uimm:X}u;')
        elif op == 27:
            E(f'{R(a)} = {R(d)} ^ 0x{uimm << 16:08X}u;')
        elif op == 28:
            E(f'{R(a)} = {R(d)} & 0x{uimm:X}u; cr0_rec(c, {R(a)});')
        elif op == 29:
            E(f'{R(a)} = {R(d)} & 0x{uimm << 16:08X}u; cr0_rec(c, {R(a)});')
        elif op == 31:
            self.lift_31(w, pc, d, a, b, rc)
        elif 32 <= op <= 55:
            self.lift_mem(op, d, a, simm)
        elif op == 59:
            self.lift_fp_single(w, d, a, b, rc)
        elif op == 63:
            self.lift_fp(w, d, a, b, rc)
        elif op == 3:  # twi
            if d == 31:
                E(f'ppc_trap(c, 0x{pc:08X}u);')
            else:
                raise LiftError('conditional twi')
        else:
            raise LiftError(f'primary opcode {op}')

    def lift_19(self, w, pc, d, a, b):
        xo = (w >> 1) & 0x3FF
        E = self.emit
        lk = w & 1
        if xo == 16:  # bclr
            pre, cond = self.bc_cond(d, a)
            if lk:
                act = f'{{ uint32_t t = c->lr; c->lr = 0x{pc + 4:08X}u; ppc_call_indirect(c, t); }}'
            else:
                act = 'return;'
            if pre:
                E(pre.strip())
            E(f'if ({cond}) {act}' if cond else act)
        elif xo == 528:  # bcctr
            pre, cond = self.bc_cond(d, a, decrement=False)
            if lk:
                act = f'{{ c->lr = 0x{pc + 4:08X}u; ppc_call_indirect(c, c->ctr); }}'
            elif self.jt:
                cases = ' '.join(f'case 0x{t:08X}u: goto L_{t:08X};' for t in self.jt)
                act = f'{{ switch (c->ctr) {{ {cases} default: ppc_call_indirect(c, c->ctr); return; }} }}'
            else:
                act = '{ ppc_call_indirect(c, c->ctr); return; }'
            E(f'if ({cond}) {act}' if cond else act)
        elif xo == 0:  # mcrf
            E(f'c->cr[{d >> 2}] = c->cr[{a >> 2}];')
        elif xo in (33, 129, 193, 225, 257, 289, 417, 449):
            A, B = self.crbit(a), self.crbit(b)
            expr = {33: f'!({A} | {B})', 129: f'{A} & !{B}', 193: f'{A} ^ {B}', 225: f'!({A} & {B})',
                    257: f'{A} & {B}', 289: f'!({A} ^ {B})', 417: f'{A} | !{B}', 449: f'{A} | {B}'}[xo]
            E(f'{self.crbit(d)} = (uint8_t)({expr});')
        elif xo == 150:
            pass  # isync
        else:
            raise LiftError(f'op19 xo {xo}')

    def lift_31(self, w, pc, d, a, b, rc):
        xo = (w >> 1) & 0x3FF
        xo9 = xo & 0x1FF
        oe = (w >> 10) & 1
        E = self.emit
        RD, RA, RB = R(d), R(a), R(b)
        arith = {266: f'{RA} + {RB}', 40: f'{RB} - {RA}', 104: f'(uint32_t)(-(int32_t){RA})',
                 235: f'(uint32_t)((int32_t){RA} * (int32_t){RB})',
                 75: f'(uint32_t)(((int64_t)(int32_t){RA} * (int32_t){RB}) >> 32)',
                 11: f'(uint32_t)(((uint64_t){RA} * {RB}) >> 32)',
                 491: f'divw({RA}, {RB})', 459: f'divwu({RA}, {RB})'}
        carry = {10: (RA, RB, '0', False), 8: (f'~{RA}', RB, '1', False), 138: (RA, RB, 'c->xer_ca', False),
                 136: (f'~{RA}', RB, 'c->xer_ca', False), 202: (RA, '0', 'c->xer_ca', False),
                 200: (f'~{RA}', '0', 'c->xer_ca', False), 234: (RA, '0xFFFFFFFFu', 'c->xer_ca', False),
                 232: (f'~{RA}', '0xFFFFFFFFu', 'c->xer_ca', False)}
        if xo9 in arith or xo9 in carry:
            if oe:
                raise LiftError('OE (overflow-enable) arithmetic')
            if xo9 in arith:
                E(f'{RD} = {arith[xo9]};')
            else:
                x, y, ci, _ = carry[xo9]
                E(f'{{ uint64_t t = (uint64_t)(uint32_t)({x}) + (uint32_t)({y}) + {ci}; {RD} = (uint32_t)t; c->xer_ca = (uint32_t)(t >> 32); }}')
            if rc:
                E(f'cr0_rec(c, {RD});')
            return
        # logical / shift: rS = d, result in rA
        RS = R(d)
        logical = {28: f'{RS} & {RB}', 60: f'{RS} & ~{RB}', 444: f'{RS} | {RB}', 412: f'{RS} | ~{RB}',
                   316: f'{RS} ^ {RB}', 124: f'~({RS} | {RB})', 476: f'~({RS} & {RB})', 284: f'~({RS} ^ {RB})',
                   24: f'(({RB} & 63) >= 32 ? 0u : {RS} << ({RB} & 63))',
                   536: f'(({RB} & 63) >= 32 ? 0u : {RS} >> ({RB} & 63))',
                   954: f'(uint32_t)(int32_t)(int8_t){RS}', 922: f'(uint32_t)(int32_t)(int16_t){RS}',
                   26: f'cntlzw({RS})', 792: f'sraw(c, {RS}, {RB})', 824: f'sraw(c, {RS}, {b})'}
        if xo in logical:
            E(f'{RA} = {logical[xo]};')
            if rc:
                E(f'cr0_rec(c, {RA});')
            return
        if rc and xo not in (150,):
            raise LiftError(f'record form of op31 xo {xo}')
        if xo == 0:
            E(f'cr_set_signed(c, {d >> 2}, (int32_t){RA}, (int32_t){RB});')
        elif xo == 32:
            E(f'cr_set_unsigned(c, {d >> 2}, {RA}, {RB});')
        elif xo in (23, 55, 87, 119, 279, 311, 343, 375, 151, 183, 215, 247, 407, 439, 534, 662, 790, 918,
                    535, 567, 599, 631, 663, 695, 727, 759):
            upd = xo in (55, 119, 311, 375, 183, 247, 439, 567, 631, 695, 759)
            ea = f'{RA} + {RB}' if upd else f'{ra0(a)} + {RB}'
            acc = {23: f'{RD} = ld32(ea);', 55: f'{RD} = ld32(ea);', 87: f'{RD} = ld8(ea);', 119: f'{RD} = ld8(ea);',
                   279: f'{RD} = ld16(ea);', 311: f'{RD} = ld16(ea);',
                   343: f'{RD} = (uint32_t)(int32_t)(int16_t)ld16(ea);', 375: f'{RD} = (uint32_t)(int32_t)(int16_t)ld16(ea);',
                   151: f'st32(ea, {RD});', 183: f'st32(ea, {RD});', 215: f'st8(ea, {RD});', 247: f'st8(ea, {RD});',
                   407: f'st16(ea, {RD});', 439: f'st16(ea, {RD});',
                   534: f'{RD} = ld32br(ea);', 662: f'st32br(ea, {RD});', 790: f'{RD} = ld16br(ea);', 918: f'st16br(ea, {RD});',
                   535: f'{F(d)} = ldf32(ea);', 567: f'{F(d)} = ldf32(ea);', 599: f'{F(d)} = ldf64(ea);', 631: f'{F(d)} = ldf64(ea);',
                   663: f'stf32(ea, {F(d)});', 695: f'stf32(ea, {F(d)});', 727: f'stf64(ea, {F(d)});', 759: f'stf64(ea, {F(d)});'}[xo]
            E(f'{{ uint32_t ea = {ea}; {acc}{f" {RA} = ea;" if upd else ""} }}')
        elif xo == 19:
            E(f'{RD} = mfcr(c);')
        elif xo == 144:
            E(f'mtcrf(c, 0x{(w >> 12) & 0xFF:02X}u, {RD});')
        elif xo in (339, 467, 371):
            spr = ((w >> 16) & 0x1F) | (((w >> 11) & 0x1F) << 5)
            if xo == 371 or spr in (268, 269):
                E(f'{RD} = {"ppc_timebase_lo()" if spr == 268 else "ppc_timebase_hi()"};')
                return
            field = {1: None, 8: 'c->lr', 9: 'c->ctr'}.get(spr, 'bad')
            if field == 'bad':
                raise LiftError(f'spr {spr}')
            if xo == 339:
                E(f'{RD} = {field};' if field else
                  f'{RD} = (c->xer_so << 31) | (c->xer_ov << 30) | (c->xer_ca << 29);')
            else:
                E(f'{field} = {RD};' if field else
                  f'c->xer_so = ({RD} >> 31) & 1; c->xer_ov = ({RD} >> 30) & 1; c->xer_ca = ({RD} >> 29) & 1;')
        elif xo == 1014:
            E(f'memset(g_mem + (({ra0(a)} + {RB}) & ~31u), 0, 32);')
        elif xo in (54, 86, 246, 278, 470, 982, 598, 854):
            pass  # cache / sync hints
        elif xo == 4:
            if d == 31:
                E(f'ppc_trap(c, 0x{pc:08X}u);')
            else:
                raise LiftError('conditional tw')
        else:
            raise LiftError(f'op31 xo {xo}')

    def lift_mem(self, op, d, a, simm):
        E = self.emit
        upd = op in (33, 35, 37, 39, 41, 43, 45, 49, 51, 53, 55)
        ea = f'{R(a)} + (uint32_t){simm}' if upd else f'{ra0(a)} + (uint32_t){simm}'
        RD = R(d)
        if op == 46:
            E(f'{{ uint32_t ea = {ea}; for (int i = {d}; i < 32; i++, ea += 4) c->r[i] = ld32(ea); }}')
            return
        if op == 47:
            E(f'{{ uint32_t ea = {ea}; for (int i = {d}; i < 32; i++, ea += 4) st32(ea, c->r[i]); }}')
            return
        acc = {32: f'{RD} = ld32(ea);', 34: f'{RD} = ld8(ea);', 40: f'{RD} = ld16(ea);',
               42: f'{RD} = (uint32_t)(int32_t)(int16_t)ld16(ea);', 36: f'st32(ea, {RD});', 38: f'st8(ea, {RD});',
               44: f'st16(ea, {RD});', 48: f'{F(d)} = ldf32(ea);', 50: f'{F(d)} = ldf64(ea);',
               52: f'stf32(ea, {F(d)});', 54: f'stf64(ea, {F(d)});'}[op & ~1 if upd else op]
        if upd and a == 0:
            raise LiftError('update form with rA=0')
        E(f'{{ uint32_t ea = {ea}; {acc}{f" {R(a)} = ea;" if upd else ""} }}')

    def lift_fp_single(self, w, d, a, b, rc):
        xo = (w >> 1) & 31
        cr = (w >> 6) & 31
        A, B, C, D = F(a), F(b), F(cr), F(d)
        ops = {18: f'{A} / {B}', 20: f'{A} - {B}', 21: f'{A} + {B}', 22: f'sqrt({B})', 24: f'1.0 / {B}',
               25: f'{A} * {C}', 28: f'fma({A}, {C}, -{B})', 29: f'fma({A}, {C}, {B})',
               30: f'-fma({A}, {C}, -{B})', 31: f'-fma({A}, {C}, {B})'}
        if xo not in ops:
            raise LiftError(f'op59 xo {xo}')
        if rc:
            raise LiftError('FP record form')
        self.emit(f'{D} = (double)(float)({ops[xo]});')

    def lift_fp(self, w, d, a, b, rc):
        xo5 = (w >> 1) & 31
        xo = (w >> 1) & 0x3FF
        cr = (w >> 6) & 31
        A, B, C, D = F(a), F(b), F(cr), F(d)
        E = self.emit
        if rc:
            raise LiftError('FP record form')
        aform = {18: f'{A} / {B}', 20: f'{A} - {B}', 21: f'{A} + {B}', 22: f'sqrt({B})',
                 23: f'({A} >= 0.0 ? {C} : {B})', 25: f'{A} * {C}', 26: f'1.0 / sqrt({B})',
                 28: f'fma({A}, {C}, -{B})', 29: f'fma({A}, {C}, {B})',
                 30: f'-fma({A}, {C}, -{B})', 31: f'-fma({A}, {C}, {B})'}
        if xo5 in aform and xo5 >= 18:
            E(f'{D} = {aform[xo5]};')
            return
        if xo in (0, 32):
            E(f'cr_set_fp(c, {d >> 2}, {A}, {B});')
        elif xo == 12:
            E(f'{D} = (double)(float){B};')
        elif xo in (14, 15):
            E(f'{D} = fctiw_bits({B}, {1 if xo == 15 else 0});')
        elif xo == 40:
            E(f'{D} = -{B};')
        elif xo == 72:
            E(f'{D} = {B};')
        elif xo == 136:
            E(f'{D} = -fabs({B});')
        elif xo == 264:
            E(f'{D} = fabs({B});')
        elif xo == 583:
            E(f'{D} = bits2f(0xFFF8000000000000ull | c->fpscr);')
        elif xo == 711:
            fm = (w >> 17) & 0xFF
            m = 0
            for i in range(8):
                if fm & (0x80 >> i):
                    m |= 0xF << (28 - 4 * i)
            E(f'c->fpscr = (c->fpscr & ~0x{m:08X}u) | ((uint32_t)f2bits({B}) & 0x{m:08X}u);')
        elif xo in (38, 70):
            bit = d
            E(f'c->fpscr {"|=" if xo == 38 else "&= ~"}(0x80000000u >> {bit});' if xo == 38 else
              f'c->fpscr &= ~(0x80000000u >> {bit});')
        elif xo == 134:
            crf, imm = d >> 2, (w >> 12) & 0xF
            E(f'c->fpscr = (c->fpscr & ~(0xF0000000u >> {4 * crf})) | (0x{imm:X}u << {28 - 4 * crf});')
        else:
            raise LiftError(f'op63 xo {xo}')


# --------------------------------------------------------------------------
# hot leaves: registers in locals
# --------------------------------------------------------------------------
# The texture mapper's line functions and table builders: loops that call nothing and only read
# tables and textures and write pixels, tables and their own stack. Lifted plainly every register
# is a field of PPCContext, which each pixel written might alias, so the compiler reloads and
# stores them all the way through. Here they are locals: loaded on entry, the changed ones stored
# on return (the condition register's and carry's values are dead by the calling convention).
# Their loops end by themselves, so they take no interrupts, and the globals they read through the
# TOC don't change under them, so those are read once.
LOCAL_RANGES = {
    'b820f52ef26e845553776e7d4e4b93d1a10175ea': [
        (0x0103B490, 0x0103E4F8),   # the ..._lines8/16/32, _pretexture_... and _prelandscape_...
        (0x0103E4F8, 0x0103E794),   # the polygon edge tables
    ],
}


# Of those, the line functions whose lines can be drawn apart (runtime/src/lines.cpp): bit 0
# columns (else rows), bit 1 solid textures at 32 bits, bit 2 the same at 16 (Smooth Textures can
# draw those). The tint and static ones lay their tables out differently and are rare.
LINE_FUNCS = {
    'b820f52ef26e845553776e7d4e4b93d1a10175ea': {
        0x0103B490: 0, 0x0103B534: 0, 0x0103B5E4: 0, 0x0103B6B8: 1, 0x0103BADC: 1,   # 8 bits
        0x0103C128: 4, 0x0103C1D8: 0, 0x0103C290: 0, 0x0103C374: 5, 0x0103C7E4: 1,   # 16
        0x0103CE68: 2, 0x0103CF18: 0, 0x0103CFD0: 0, 0x0103D0B4: 3, 0x0103D524: 1,   # 32
    },
}


# Before these instructions, registers limited to 16-bit values (pt_limit16, runtime/src/hooks.cpp).
# build_render_object stores an object's edges on the screen in 16 bits without a check: something
# beside the player and almost level with them lies up to 40 times the view's scale away, which at
# 1440 lines is past 32767, so it wrapped round and a flag out of view was drawn right across it
# for a frame. Limited, both edges are the same and the function leaves the sprite out.
LIMITS = {
    'b820f52ef26e845553776e7d4e4b93d1a10175ea': {
        0x01034140: (6, 7), 0x0103415C: (8, 5),                                  # sprites: left, right; top, bottom
        0x01033A78: (0,), 0x01033AA0: (0,), 0x01033ACC: (0,), 0x01033AF4: (0,),   # solid objects
        0x01033EDC: (0,), 0x01033F04: (4,), 0x01033F34: (4,), 0x01033F5C: (4,),   # doors
    },
}


def localise(body, addr):
    """The body of a leaf function with its registers in local variables."""
    out, toc = [], {}
    changed, used, crs = set(), set(), set()
    for line in body:
        # stmw / lmw loops
        m = re.match(r'\s*\{ uint32_t ea = (.*?); for \(int i = (\d+); i < 32; i\+\+, ea \+= 4\) (.*) \}$', line)
        if m:
            out.append(f'    {{ uint32_t ea = {m[1]};')
            for i in range(int(m[2]), 32):
                out.append(f'      {m[3].replace("c->r[i]", f"c->r[{i}]")} ea += 4;')
            out.append('    }')
            continue
        m = re.match(r'(\s*)\{ uint32_t ea = c->r\[2\] \+ \(uint32_t\)(-?\d+); (c->r\[\d+\]) = ld32\(ea\); \}$', line)
        if m:
            name = f'toc_{m[2].replace("-", "m")}'
            toc[name] = m[2]
            line = f'{m[1]}{m[3]} = {name};'
        out.append(line)
    text = '\n'.join(out).replace('PT_SAFEPOINT(); ', '')
    text = re.sub(r'cr_set_(signed|unsigned)\(c, (\d), ', r'PTL_CR_\1(\2, ', text)
    text = re.sub(r'cr0_rec\(c, ', 'PTL_CR_signed(0, (int32_t)', text)
    text = re.sub(r'(PTL_CR_signed\(0, \(int32_t\)c->r\[\d+\])\)', r'\1, 0)', text)
    text = re.sub(r'\bsraw\(c, ', 'ptl_sraw(&xer_ca, ', text)
    for f in re.findall(r'PTL_CR_\w+\((\d)', text) + re.findall(r'c->cr\[(\d)\]', text):
        crs.add(int(f))
    text = re.sub(r'c->cr\[(\d)\]\.(lt|gt|eq)', r'cr\1_\2', text)
    text = text.replace('c->xer_ca', 'xer_ca')
    changed = {int(r) for r in re.findall(r'c->r\[(\d+)\] = ', text)}
    used = {int(r) for r in re.findall(r'c->r\[(\d+)\]', text)}
    text = re.sub(r'c->r\[(\d+)\]', r'r\1', text)
    text = re.sub(r'\b(ld8|ld16|ld32|st8|st16|st32)\(', r'\1m(mem, ', text)
    done = ' '.join(f'c->r[{r}] = r{r};' for r in sorted(changed))
    text = re.sub(r'\breturn;', f'{{ {done} return; }}', text)
    if re.search(r'\bc->(?!r\[\d+\] = r\d+;)|\(c[,)]', text):
        raise SystemExit(f'{addr:#x}: not a plain leaf, cannot keep its registers in locals')
    head = ['    uint8_t *const mem = g_mem;', '    uint32_t xer_ca = 0; (void)xer_ca;']
    head += [f'    uint32_t r{r} = c->r[{r}];' for r in sorted(used)]
    head += [f'    int cr{f}_lt = 0, cr{f}_gt = 0, cr{f}_eq = 0; (void)cr{f}_lt; (void)cr{f}_gt; (void)cr{f}_eq;' for f in sorted(crs)]
    head += [f'    const uint32_t {n} = ld32(c->r[2] + (uint32_t){k});' for n, k in toc.items()]
    return head + text.split('\n')


def main():
    img_dir, out = sys.argv[1], sys.argv[2]
    img = Image(img_dir)
    funcs = [(f['start'], f['end'], f['name']) for f in img.meta['functions']]
    starts = {s for s, _, _ in funcs}

    # jump-table targets: code pointers that land inside a function body
    fstarts = [s for s, _, _ in funcs]
    jt = defaultdict(set)
    for _, val in img.meta['code_pointers']:
        i = bisect.bisect_right(fstarts, val) - 1
        if i >= 0 and funcs[i][0] < val < funcs[i][1]:
            jt[funcs[i][0]].add(val)

    os.makedirs(out, exist_ok=True)
    errors = []
    bodies = []
    plain = {}   # the localised leaves as lifted plainly, for checking them (PT_PLAIN_LEAVES builds)
    for s, e, name in funcs:
        fl = FuncLifter(img, s, e, name, starts, jt.get(s, ()))
        body = fl.lift()
        if any(lo <= s < hi for lo, hi in LOCAL_RANGES.get(img.meta.get('sha1'), ())):
            plain[s] = body
            body = ['#ifdef PT_PLAIN_LEAVES', f'    if (g_plain_leaves) {{ fn_{s:08X}_plain(c); return; }}', '#endif'] + localise(body, s)
        errors += [f'{name or "?"} {x}' for x in fl.errors]
        bodies.append((s, e, name, body))
    hooks = HOOKS.get(img.meta.get('sha1'), {})
    lines = LINE_FUNCS.get(img.meta.get('sha1'), {})
    for a, h in hooks.items():
        if a not in starts:
            raise SystemExit(f'hook {h} at {a:#x} is not a function start')
        print(f'hook {a:#010x}: {h}')

    with open(os.path.join(out, 'ppc_funcs.h'), 'w') as fh:
        fh.write('/* generated by tools/recomp.py - do not edit */\n#pragma once\n#include "pt/ppc.h"\n')
        fh.write('#ifdef __cplusplus\nextern "C" {\n#endif\n')
        fh.write('uint32_t ppc_timebase_lo(void);\nuint32_t ppc_timebase_hi(void);\n')
        for s, e, name, _ in bodies:
            fh.write(f'void fn_{s:08X}(PPCContext *c);{f" /* {name} */" if name else ""}\n')
        fh.write('void pt_limit16(PPCContext *c, int reg);   /* runtime/src/hooks.cpp */\n')
        fh.write('void pt_lines(PPCContext *c, PPCFunc body, int kind);   /* runtime/src/lines.cpp */\n')
        for a, hook in sorted(hooks.items()):
            fh.write(f'int {hook}(PPCContext *c);   /* native hook (runtime/src) */\n')
            fh.write(f'void fn_{a:08X}_orig(PPCContext *c);   /* the hooked function\'s own body */\n')
        fh.write('typedef struct { uint32_t addr; PPCFunc fn; const char *name; } PPCFuncEntry;\n')
        fh.write('extern const PPCFuncEntry ppc_func_table[];\nextern const unsigned ppc_func_count;\n')
        fh.write('#ifdef __cplusplus\n}\n#endif\n')

    files = []
    for i in range(0, len(bodies), FUNCS_PER_FILE):
        fn = f'ppc_code_{i // FUNCS_PER_FILE:02d}.c'
        files.append(fn)
        with open(os.path.join(out, fn), 'w') as fh:
            fh.write('/* generated by tools/recomp.py - do not edit */\n#include "ppc_funcs.h"\n')
            fh.write('#ifndef PT_FN_ENTER\n#define PT_FN_ENTER(addr)\n#endif\n')
            fh.write('#pragma warning(disable: 4102 4146)\n\n')
            for s, e, name, body in bodies[i:i + FUNCS_PER_FILE]:
                if s in plain:
                    fh.write(f'#ifdef PT_PLAIN_LEAVES\nextern int g_plain_leaves;\nstatic void fn_{s:08X}_plain(PPCContext *c) {{\n'
                             + '\n'.join(plain[s]) + '\n}\n#endif\n')
                if s in hooks:
                    # the hook may run the original itself: fn_X_orig is the untouched body
                    fh.write(f'/* {name} [{s:08X}-{e:08X}): hooked by {hooks[s]} */\n'
                             f'void fn_{s:08X}(PPCContext *c) {{\n    PT_FN_ENTER(0x{s:08X}u);\n'
                             f'    if ({hooks[s]}(c)) return;\n    fn_{s:08X}_orig(c);\n}}\n\n')
                    fh.write(f'void fn_{s:08X}_orig(PPCContext *c) {{\n')
                elif s in lines:
                    fh.write(f'static void fn_{s:08X}_lines(PPCContext *c);\n/* {name} [{s:08X}-{e:08X}) */\n'
                             f'void fn_{s:08X}(PPCContext *c) {{\n    PT_FN_ENTER(0x{s:08X}u);\n'
                             f'    pt_lines(c, fn_{s:08X}_lines, {lines[s]});\n}}\n\n'
                             f'static void fn_{s:08X}_lines(PPCContext *c) {{\n')
                else:
                    fh.write(f'/* {name or "(runtime)"} [{s:08X}-{e:08X}) */\nvoid fn_{s:08X}(PPCContext *c) {{\n')
                    fh.write(f'    PT_FN_ENTER(0x{s:08X}u);\n')
                fh.write('\n'.join(body))
                fh.write('\n}\n\n')
    with open(os.path.join(out, 'ppc_table.c'), 'w') as fh:
        fh.write('/* generated by tools/recomp.py - do not edit */\n#include "ppc_funcs.h"\n')
        fh.write('const PPCFuncEntry ppc_func_table[] = {\n')
        for s, e, name, _ in bodies:
            fh.write(f'    {{0x{s:08X}u, fn_{s:08X}, "{name or f"sub_{s:08X}"}"}},\n')
        fh.write('};\n')
        fh.write(f'const unsigned ppc_func_count = {len(bodies)};\n')
    with open(os.path.join(out, 'ppc_imports.c'), 'w') as fh:
        fh.write('/* generated by tools/recomp.py - do not edit */\n')
        fh.write('/* imported symbols in PEF order; index i lives at TVector IMPORT_TVEC_BASE + 8*i */\n')
        fh.write('const char *const ppc_import_names[] = {\n')
        for imp in img.meta['imports']:
            fh.write(f'    "{imp["name"]}", /* {imp["library"]} */\n')
        fh.write('};\n')
        fh.write(f'const unsigned ppc_import_count = {len(img.meta["imports"])};\n')
    with open(os.path.join(out, 'sources.cmake'), 'w') as fh:
        fh.write('set(PT_GENERATED_SOURCES\n' + ''.join(f'    ${{CMAKE_CURRENT_LIST_DIR}}/{f}\n'
                                                        for f in files + ['ppc_table.c', 'ppc_imports.c']) + ')\n')
    with open(os.path.join(out, 'image_info.h'), 'w') as fh:
        m = img.meta
        fh.write('/* generated by tools/recomp.py - do not edit */\n#pragma once\n')
        for k in ('code_base', 'code_size', 'data_base', 'data_size', 'main_code', 'toc', 'main_tvector'):
            fh.write(f'#define PT_IMAGE_{k.upper()} 0x{m[k]:08X}u\n')
        fh.write('#define PT_IMAGE_APP_NAME "%s"  /* Mac name of the application file */\n'
                 % m['app_name'].replace('\\', '\\\\').replace('"', '\\"'))
        fh.write(f'#define PT_IMAGE_SHA1 "{m["sha1"]}"  /* of its data fork: the code was translated from it */\n')
        fh.write(f'#define PT_IMAGE_IMPORT_COUNT {len(m["imports"])}\n')

    print(f'functions: {len(bodies)} ({sum(1 for b in bodies if b[2])} named), '
          f'jump-table functions: {len(jt)}, files: {len(files)}')
    print(f'lift errors: {len(errors)}')
    for e in errors[:60]:
        print('  ', e)
    with open(os.path.join(out, 'lift_errors.txt'), 'w') as fh:
        fh.write('\n'.join(errors))


if __name__ == '__main__':
    main()
