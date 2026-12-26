/* Native replacements for game functions (tools/recomp.py HOOKS).
 *
 * pt_hook_test_mouse: Prime Target's "mouse controls view" turned mouse movement into
 * key presses (full-speed turn or nothing, 30 times a second). Marathon 2's engine
 * underneath still understands its own smooth mouse look: absolute yaw (action flag
 * bit 0, the turn in bits 1..7) and absolute pitch (bit 8, bits 9..13; its decoding is
 * fixed by a patch in recomp.py). This sends the mouse's actual motion through those.
 * "Mouse controls movement" keeps the original code. Options (primetarget.ini or PT_*
 * environment variables): original_mouse = 1 keeps the original for both modes;
 * mouse_speed scales turning and looking (default 1); mouse_invert = 1 makes pushing the
 * mouse forward look down; mouse_lock_y = 1 leaves looking up and down to the keys.
 */
#include <cmath>
#include <deque>
#include <cstdlib>
#include <cstring>

#include "pt/host.h"
#include "pt/ppc.h"
#include "pt/runtime.h"

namespace {

constexpr uint32_t kLastTick = 0x01100D64;   /* test_mouse's globals (TOC-0x729C/-0x7298/-0x7294) */
constexpr uint32_t kMode = 0x01100D68;       /* 1: mouse controls view */
constexpr uint32_t kFire = 0x00100000;       /* left trigger, as the original sets on Button() */
constexpr uint32_t kYawBits = 0x000000FE, kPitchBits = 0x00003E00;

float env_float(const char *name, float def) {
    const char *v = pt::option(name);
    return v && *v ? (float)atof(v) : def;
}

/* whole units to send this tick; the remainder carries over so slow movement still turns */
int take(float &acc, int lo, int hi) {
    int n = (int)acc;
    if (n < lo) n = lo;
    if (n > hi) n = hi;
    acc -= (float)n;
    if (acc > 4 * hi) acc = 4.0f * hi;   /* don't let a huge flick run on for long */
    if (acc < 4 * lo) acc = 4.0f * lo;
    return n;
}

}  // namespace

static bool option_on(const char *name) {
    const char *v = pt::option(name);
    return v && *v == '1';
}

namespace {
float g_speed = 1.0f, g_yaw_acc = 0, g_pitch_acc = 0, g_pitch_scale = 0.5f;
bool g_view_mode = false;
/* Mouse turns sent with each tick's action flags that the world has not run yet (interp.cpp):
 * facing change, and pitch change (the physics applies an absolute pitch p as p >> 1). */
struct Sent { int yaw, pitch; };
std::deque<Sent> g_unsimulated;
bool g_last_moved = false;
}  // namespace

namespace pt {
/* the world ran n ticks: their queued mouse turns are now part of the player's facing */
void mouse_ticks_simulated(int n) {
    while (n-- > 0 && !g_unsimulated.empty()) {
        g_last_moved = g_unsimulated.front().yaw || g_unsimulated.front().pitch;
        g_unsimulated.pop_front();
    }
}
/* For frames between ticks: the mouse turn and look (angle units) on their way but not yet in
 * the player's facing and pitch. False when the mouse isn't looking, so the frame blends. */
bool mouse_pending(float &yaw, float &pitch) {
    if (!g_view_mode) return false;
    /* unrounded: the frames show every mouse count, not whole guest pixels (each a whole angle
     * of turn, 1/512 of a circle: a slow pan stood still, then jumped ~10 pixels at 480 lines) */
    double dx, dy;
    host::peek_mouse_delta_exact(dx, dy);
    yaw = g_yaw_acc + (float)dx * g_speed;
    pitch = g_pitch_acc - (float)dy * g_pitch_scale * 0.5f;
    for (auto &s : g_unsimulated) {
        yaw += (float)s.yaw;
        pitch += (float)s.pitch;
    }
    return yaw != 0 || pitch != 0 || g_last_moved;
}
}  // namespace pt

extern "C" int pt_hook_test_mouse(PPCContext *c) {
    using namespace pt;
    static const bool original = option_on("PT_ORIGINAL_MOUSE");
    static const bool lock_y = option_on("PT_MOUSE_LOCK_Y");
    static const float speed = g_speed = env_float("PT_MOUSE_SPEED", 1.0f);
    static const float invert = option_on("PT_MOUSE_INVERT") ? -1.0f : 1.0f;
    g_view_mode = !original && (int16_t)ld16(kMode) == 1;
    if (!g_view_mode) {
        g_unsimulated.clear();
        return 0;
    }
    /* Mouse movement made while the game wasn't reading the mouse (menus, Preferences, loading,
     * the prologue) doesn't count: sent at once it turned the player half round at the start of
     * a level. The original recentred the pointer on entering a level to the same effect. */
    static uint32_t last_call = 0;
    uint32_t t_now = ticks();
    if (!last_call || t_now - last_call > 15) {   /* over a quarter of a second (ticks are 1/60 s) */
        int dx, dy;
        host::take_mouse_delta(dx, dy);
        g_yaw_acc = g_pitch_acc = 0;
        g_unsimulated.clear();
    }
    last_call = t_now;

    static int yaw = 0, pitch = 0;
    static bool fire = false;
    uint32_t now = ticks();
    if ((int32_t)ld32(kLastTick) < (int32_t)now) {   /* once per tick, as the original */
        st32(kLastTick, now);
        int dx, dy;
        host::take_mouse_delta(dx, dy);
        g_pitch_scale = lock_y ? 0.0f : speed * 0.5f * invert;
        g_yaw_acc += dx * speed;                        /* angle units (512 per turn) per pixel */
        /* Pitch in the player's own units: the physics applies the sent value p as p >> 1, so
         * send twice a whole number. Sending odd values lost the half (+1 became 0, -1 became
         * -1): slow looks up stalled while the frames between ticks showed the half and took it
         * back, a vertical judder, and up and down ran at different speeds. */
        g_pitch_acc += -dy * g_pitch_scale * 0.5f;      /* mouse forward (dy < 0) looks up */
        yaw = take(g_yaw_acc, -64, 63);
        int look = take(g_pitch_acc, -8, 7);
        pitch = 2 * look;
        fire = host::mouse_down();
        g_unsimulated.push_back({yaw, look});
        if (g_unsimulated.size() > 4) g_unsimulated.pop_front();   /* never let it drift far */
    }
    /* Merge into the keyboard's flags. A mouse turn replaces the turn keys' bits, and sends an
     * absolute pitch too (Marathon 2's mouse did): a turn alone puts the physics on its keyboard
     * path, which levels the view. When the mouse isn't looking and look keys are held, the keys
     * keep the pitch. */
    uint32_t af = c->r[3], cur = ld32(af), f = fire ? kFire : 0;
    bool keys_look = (cur & 0x0E00) != 0;   /* look up / down / ahead */
    if (yaw || pitch) {
        cur &= ~kYawBits;
        f |= 1u | (uint32_t)(yaw + 64) << 1;
        if (pitch || !keys_look) {
            cur &= ~kPitchBits;
            f |= 0x100u | (uint32_t)(pitch + 16) << 9;
        }
    }
    st32(af, cur | f);
    return 1;
}

/* ---------- per-level revisit records ----------
 * Prime Target remembers the objects of each level you leave (SaveLevel) and puts them back when
 * you return (goto_level -> PlaceRevisitedLevelObjects). The records are a static array of 28,
 * one per campaign level (0x24B4 bytes each, from TOC-0x3F3C), but the Map has 40 levels: the
 * last 12 are network maps the vidmaster's level select can still start. For those the game read
 * other variables as a record (level 29 placed a monster of type 0x9BDA and crashed) and would
 * save over them on leaving. Levels past the array place their objects fresh and aren't saved. */
#include "image_info.h"
#include "ppc_funcs.h"

namespace {
constexpr uint32_t kRevisitBase = PT_IMAGE_TOC - 0x3F3C, kRevisitSize = 0x24B4;
constexpr int kRevisitRecords = 28;
}

/* PlaceRevisitedLevelObjects(record *) */
extern "C" int pt_hook_place_revisited(PPCContext *c) {
    uint32_t rec = c->r[3];
    if (rec >= kRevisitBase && (rec - kRevisitBase) / kRevisitSize < (uint32_t)kRevisitRecords) return 0;
    pt::logf(pt::LOG_GFX, "level beyond the revisit records: placing its objects afresh\n");
    fn_010269A0(c);   /* place_initial_objects */
    return 1;
}

/* SaveLevel(short level_index) */
extern "C" int pt_hook_save_level(PPCContext *c) {
    int16_t level = (int16_t)c->r[3];
    return level < 0 || level >= kRevisitRecords;   /* skip: no record to keep it in */
}

/* ---------- the Modern (WASD) keyboard layout ----------
 * The game's five layouts date from before mouse look (Standard is Marathon's keypad one). This
 * is a sixth, in the place of the separator in the keyboard dialog's Layout menu (patch_menu in
 * dialogs.cpp), and with the mouse turned on it is what a new player starts with. Saved settings
 * are left alone, and controls = original keeps the Mac's defaults. */
namespace {
constexpr int kModernLayout = 5, kKeyCount = 24;
/* Mac key codes, in the order of the input preferences */
constexpr uint8_t kModernKeys[kKeyCount] = {
    0x0D, 0x01,              /* forward, backward: W S */
    0x7B, 0x7C,              /* turn left, right: arrows (the mouse turns too) */
    0x00, 0x02,              /* slide left, right: A D */
    0x31, 0x3B,              /* jump, crouch: Space, Control */
    0x7E, 0x7D, 0x4C,        /* look up, down: arrows; ahead: keypad Enter */
    0x59, 0x5C, 0x53, 0x55,  /* look up-left, up-right, down-left, down-right: keypad 7 9 1 3 */
    0x06, 0x07,              /* glance left, right: Z X */
    0x37, 0x38, 0x3A,        /* sidestep, run, look (held): Left Alt, Shift, Right Alt */
    0x0E, 0x30, 0x32,        /* action: E; map: Tab; microphone: ` */
    0x03,                    /* fire: F (and the mouse button) */
};
}  // namespace

/* set_default_keys(short *keys, short layout) */
extern "C" int pt_hook_set_default_keys(PPCContext *c) {
    if ((int16_t)c->r[4] != kModernLayout) return 0;
    for (int i = 0; i < kKeyCount; i++) st16(c->r[3] + 2 * i, kModernKeys[i]);
    return 1;
}

/* short find_key_setup(short *keys): which layout these keys are, -1 for none */
extern "C" int pt_hook_find_key_setup(PPCContext *c) {
    for (int i = 0; i < kKeyCount; i++)
        if (ld16(c->r[3] + 2 * i) != kModernKeys[i]) return 0;
    c->r[3] = kModernLayout;
    return 1;
}

/* default_input_preferences(prefs): no saved controls. prefs: short device (0 keyboard, 1 mouse
 * looks), then the keys */
extern "C" int pt_hook_default_input(PPCContext *c) {
    uint32_t prefs = c->r[3];
    const char *v = pt::option("PT_CONTROLS");
    if (v && strcmp(v, "original") == 0) return 0;
    st16(prefs, 1);
    for (int i = 0; i < kKeyCount; i++) st16(prefs + 2 + 2 * i, kModernKeys[i]);
    pt::logf(pt::LOG_GFX, "controls: starting with the modern layout and mouse look\n");
    return 1;
}

/* texture_rectangle(rectangle, screen, view): a sprite. PT_SPRITE_SCALE=N draws every one N times
 * as big about its middle, with the limits build_render_object keeps to, as if it were in the
 * player's face: at 1440 lines such sprites are taller than 32767 (recomp.py's PATCHES). */
extern "C" int pt_hook_texture_rectangle(PPCContext *c) {
    static const int scale = [] { const char *v = getenv("PT_SPRITE_SCALE"); return v ? atoi(v) : 0; }();
    if (scale < 2) return 0;
    uint32_t r = c->r[3];
    for (int axis = 0; axis < 2; axis++) {   /* x0 +6, y0 +8, x1 +10, y1 +12 */
        int a = (int16_t)ld16(r + 6 + 2 * axis), b = (int16_t)ld16(r + 10 + 2 * axis), mid = (a + b) / 2;
        auto pin = [](int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; };
        st16(r + 6 + 2 * axis, (uint32_t)pin(mid + (a - mid) * scale));
        st16(r + 10 + 2 * axis, (uint32_t)pin(mid + (b - mid) * scale));
    }
    return 0;
}

/* recomp.py's LIMITS: keep a register within 16 bits before the game stores it in them */
extern "C" void pt_limit16(PPCContext *c, int reg) {
    int32_t v = (int32_t)c->r[reg];
    if (v >= -32768 && v <= 32767) return;
    static const bool off = getenv("PT_NO_LIMIT16") != nullptr;   /* testing: as the game had it */
    static int told = 0;
    if (told < 200) {
        told++;
        uint32_t view = ld32(0x01145918);
        pt::logf(pt::LOG_GFX, "object edge %d beyond 16 bits, yaw %d\n", v, (int16_t)ld16(view + 0x2A));
    }
    if (!off) c->r[reg] = (uint32_t)(v < 0 ? -32768 : 32767);
}
