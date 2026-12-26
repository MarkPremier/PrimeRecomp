/* Smooth frames between the engine's 30 Hz world ticks (stage 1: the camera).
 *
 * The world, and the view in it, advances 30 times a second; the game draws once
 * per tick (idle_game_state: update_world, then render_screen if it advanced).
 * Like Aleph One, this keeps the tick rate and draws extra frames in between:
 * the camera (position, polygon, facing, pitch) of the last few ticks is kept, and
 * each frame shows it blended at a moment 1.5 ticks behind a steady 33 ms grid of
 * when the ticks were due (not when each happened to be processed, which jitters).
 * Extra frames are drawn with the tail of render_screen (render_view +
 * update_screen) and the blended camera only in world_view; the real frame runs
 * render_screen itself with the blended camera briefly in the player record.
 * Monsters and other objects still move at 30 Hz.
 *
 * Options: interpolate = 0 turns it off (the original 30 fps); max_fps caps the
 * frame rate (default: the display's refresh rate).
 */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

#include "image_info.h"
#include "ppc_funcs.h"
#include "pt/host.h"
#include "pt/ppc.h"
#include "pt/runtime.h"

namespace pt {   /* hooks.cpp: mouse turns on their way to the world */
void mouse_ticks_simulated(int n);
bool mouse_pending(float &yaw, float &pitch);
void widescreen_update(PPCContext *c);   /* widescreen.cpp */
}

namespace {

using clock_type = std::chrono::steady_clock;

/* Prime Target v1.2 addresses (render_screen's own reads) */
constexpr uint32_t kWorldViewPtr = 0x01145918;   /* struct view_data *world_view */
constexpr uint32_t kBitmapPtr = 0x01145910;      /* bitmap the 3D view is drawn into */
constexpr uint32_t kPlayerPtr = 0x01145730;      /* current_player */
constexpr uint32_t kDynamicWorldPtr = 0x011444B4;
constexpr uint32_t kScreenMode = 0x011458F4;     /* screen_mode struct (not a pointer); +2: 0 normal, 1 Valkyrie */
constexpr uint32_t kRenderView = 0x0103177C, kUpdateScreen = 0x01041A24, kFindPolygon = 0x01014484;

/* player_data / view_data fields */
constexpr uint32_t kPlCamXY = 0x30, kPlCamZ = 0x34, kPlCamPoly = 0x36, kPlYaw = 0x3C, kPlPitch = 0x3E;
/* variables.step_phase (fixed, 0..1): the walking bob; calculate_weapon_position_for_idle sways
 * the weapon in hand by it, so it is blended too or the gun bobs at 30 Hz in a smooth view */
constexpr uint32_t kPlStepPhase = 0x144;
constexpr uint32_t kVwOriginXY = 0x18, kVwOriginZ = 0x1C, kVwYaw = 0x2A, kVwPitch = 0x2C, kVwHalfCone = 0x30,
                   kVwTicks = 0x34, kVwPoly = 0x38;
/* update_view_data: dtanpitch and the vertical clipping edges made from it; the trig tables */
constexpr uint32_t kVwTopEdge = 0x12, kVwBottomEdge = 0x16, kVwHalfHeight = 0x58, kVwW2sY = 0x60, kVwDtanPitch = 0x64;
constexpr uint32_t kSineTablePtr = 0x0114DB78, kCosineTablePtr = 0x0114DB7C;

/* the heartbeat: install_timer_task(30) primes its Time Manager task every 1000/30 = 33 ms */
constexpr double kTick = 0.033;
constexpr int kPitchLimit = 64;   /* the physics keeps pitch within +-64 (448..64 as angles) */

struct Camera {
    int16_t x = 0, y = 0, z = 0, poly = -1, yaw = 0, pitch = 0;
    double pitchf = 0;   /* blended frames: the pitch between whole angles (signed); pitch = its floor */
    double yawf = 0;     /* ... and the facing (0..512); yaw = its floor */
    int32_t step = 0;
    uint32_t tick = 0;
};

Camera g_prev, g_cur;
bool g_pitchf_active = false;   /* a smooth-motion frame is drawing: pt_hook_update_view_data uses g_pitchf */
double g_pitchf = 0;
double g_yaw_frac = 0;          /* ... and the facing's part past the whole angle being drawn (0..1) */

/* The facing between whole angles. The renderer turns the world by the view's facing through
 * cosine_table[yaw] / sine_table[yaw] (transform_point2d and the floors' texture steps), so while
 * a smooth-motion frame draws, those two entries hold the facing's own cosine and sine (between
 * the table's neighbours) and the view turns by the fraction too. The world-space view cone
 * (update_view_data, from yaw +- half_cone) is widened a step on the turned side, and the sky is
 * offset by the fraction (pt_hook_prelandscape). Whole angles draw as before. */
struct YawPatch {
    uint32_t cos_at = 0, sin_at = 0, cos_was = 0, sin_was = 0;
    void apply(int yaw, double f) {
        using namespace pt;
        restore();
        if (f < 1e-4 || yaw < 0 || yaw >= 512) return;
        uint32_t cosine = ld32(kCosineTablePtr), sine = ld32(kSineTablePtr);
        if (!cosine || !sine) return;
        int n = (yaw + 1) & 511;
        auto mix = [&](uint32_t tab) {
            int32_t a = (int32_t)ld32(tab + 4 * yaw), b = (int32_t)ld32(tab + 4 * n);
            return (uint32_t)(int32_t)lround(a + (b - a) * f);
        };
        cos_at = cosine + 4 * yaw;
        sin_at = sine + 4 * yaw;
        cos_was = ld32(cos_at);
        sin_was = ld32(sin_at);
        uint32_t c = mix(cosine), s = mix(sine);
        st32(cos_at, c);
        st32(sin_at, s);
    }
    void restore() {
        using namespace pt;
        if (cos_at) { st32(cos_at, cos_was); st32(sin_at, sin_was); }
        cos_at = sin_at = 0;
    }
};
YawPatch g_yaw_patch;
int32_t g_weapon_v = 0, g_weapon_h = 0;   /* for PT_FRAMELOG: the weapon's first item as drawn */
int32_t g_last_dtan = 0;        /* for PT_FRAMELOG: the vertical shift the last frame drew with */
bool g_have = false;
clock_type::time_point g_tick_time, g_last_frame;

/* When was world tick k due? base + k * kTick, base tracking the earliest each tick has been
 * processed (ticks are noticed between frames, so a little late and unevenly). Blending on
 * this grid rather than on when each tick happened to be processed keeps motion even. */
double g_base = 0;
bool g_have_base = false;

double seconds(clock_type::time_point t) { return std::chrono::duration<double>(t.time_since_epoch()).count(); }

void track_tick(uint32_t tick, clock_type::time_point at, bool snap) {
    double obs = seconds(at) - tick * kTick;
    if (!g_have_base || snap || obs < g_base || obs - g_base > 2 * kTick) g_base = obs;   /* (re)lock */
    else g_base += 0.02 * (obs - g_base);                                                 /* drift */
    g_have_base = true;
}

/* how far (0..1) from the previous tick's camera to the last one to show at time `at`: one
 * and a half ticks behind the grid: ticks are processed up to ~10 ms after they are due, and
 * the half tick keeps the shown moment short of the newest tick until it arrives (without it,
 * frames held still and then jumped). Mouse turning doesn't wait for this; see blend(). */
constexpr double kDelayTicks = 1.5;

/* The world as the renderer sees it, per tick (stage 2, as Aleph One's interpolated_world):
 * platform floor/ceiling heights (polygons), the lines' adjacent heights the renderer clips
 * with, wall texture offsets that ride platforms (sides' primary y0), and object positions. */
constexpr uint32_t kPolygonsPtr = 0x011444A4, kLinesPtr = 0x0114449C, kSidesPtr = 0x011444A0, kObjectsPtr = 0x011444B0;
constexpr uint32_t kDwLineCount = 0x22, kDwSideCount = 0x24, kDwPolygonCount = 0x26;
constexpr int kMaxObjects = 384;   /* MAXIMUM_OBJECTS_PER_MAP (recalculate_map_counts); the count field is only set for saving */
constexpr uint32_t kPolyStride = 0x84, kPolyFloor = 0x30, kPolyCeiling = 0x32;
constexpr uint32_t kLineStride = 0x20, kLineFloor = 0x08, kLineCeiling = 0x0A;
constexpr uint32_t kSideStride = 0x46, kSideY0 = 0x06;
constexpr uint32_t kObjStride = 0x32, kObjFlags = 0x0E;   /* location x,y,z at +0; flags: 0x8000 used, & 7 owner */
constexpr int kOwnerProjectile = 3;
constexpr int kSpeedLimit = 512, kProjectileSpeedLimit = 1024;   /* world units per tick, as Aleph One */

struct WorldSnap {
    std::vector<int16_t> poly, line, side, obj;   /* poly/line: 2 per entry; obj: x, y, z, flags */
};

void snapshot(WorldSnap &w) {
    using namespace pt;
    uint32_t dw = ld32(kDynamicWorldPtr);
    auto grab = [](std::vector<int16_t> &out, uint32_t base_ptr, int count, uint32_t stride,
                   std::initializer_list<uint32_t> fields) {
        out.clear();
        uint32_t base = ld32(base_ptr);
        if (!base || count <= 0 || count > 32768) return;
        out.reserve(count * fields.size());
        for (int i = 0; i < count; i++)
            for (uint32_t f : fields) out.push_back((int16_t)ld16(base + i * stride + f));
    };
    grab(w.poly, kPolygonsPtr, (int16_t)ld16(dw + kDwPolygonCount), kPolyStride, {kPolyFloor, kPolyCeiling});
    grab(w.line, kLinesPtr, (int16_t)ld16(dw + kDwLineCount), kLineStride, {kLineFloor, kLineCeiling});
    grab(w.side, kSidesPtr, (int16_t)ld16(dw + kDwSideCount), kSideStride, {kSideY0});
    grab(w.obj, kObjectsPtr, kMaxObjects, kObjStride, {0, 2, 4, kObjFlags});
}

/* the cameras (and worlds) of the last few ticks, oldest first */
Camera g_hist[4];
WorldSnap g_whist[4];
int g_nhist = 0;

void remember(const Camera &cam, bool snap) {
    if (snap) g_nhist = 0;
    if (g_nhist == 4) {
        for (int i = 0; i < 3; i++) g_hist[i] = g_hist[i + 1];
        std::rotate(g_whist, g_whist + 1, g_whist + 4);
        g_nhist = 3;
    }
    snapshot(g_whist[g_nhist]);
    if (snap) {
        const WorldSnap &w = g_whist[g_nhist];
        int used = 0;
        for (size_t i = 0; i + 3 < w.obj.size(); i += 4) used += ((uint16_t)w.obj[i + 3] & 0x8000) != 0;
        pt::logf(pt::LOG_GFX, "interp: world %zu polygons, %zu lines, %zu sides, %d of %zu objects in use\n",
                 w.poly.size() / 2, w.line.size() / 2, w.side.size(), used, w.obj.size() / 4);
    }
    g_hist[g_nhist++] = cam;
}

/* the two remembered ticks either side of the moment to show at `at`, and how far between */
void bracket(clock_type::time_point at, int &ia, int &ib, double &f) {
    double shown = (seconds(at) - g_base) / kTick - kDelayTicks;   /* in ticks */
    ia = ib = 0;
    f = 1.0;
    for (int i = g_nhist - 2; i >= 0; i--)
        if (shown >= g_hist[i].tick || i == 0) {
            ia = i;
            ib = i + 1;
            f = (shown - g_hist[i].tick) / (double)(g_hist[i + 1].tick - g_hist[i].tick);
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            return;
        }
}
void bracket(clock_type::time_point at, Camera &a, Camera &b, double &f) {
    int ia, ib;
    bracket(at, ia, ib, f);
    a = g_hist[ia];
    b = g_hist[ib];
}

/* Put the world blended at `at` into guest memory for one frame; restore_world() undoes it.
 * Only values that differ from the live (newest) state are written. */
struct Undo { uint32_t addr; uint16_t value; };
std::vector<Undo> g_undo;

void put16(uint32_t addr, int v) {
    g_undo.push_back({addr, ld16(addr)});
    st16(addr, (uint16_t)(int16_t)v);
}

void blend_world(clock_type::time_point at) {
    using namespace pt;
    g_undo.clear();
    if (g_nhist < 2) return;
    int ia, ib;
    double t;
    bracket(at, ia, ib, t);
    const WorldSnap &A = g_whist[ia], &B = g_whist[ib], &L = g_whist[g_nhist - 1];
    auto lerp16 = [](int a, int b, double f) { return a + (int)lround((b - a) * f); };
    auto heights = [&](const std::vector<int16_t> &a, const std::vector<int16_t> &b, const std::vector<int16_t> &l,
                       uint32_t base_ptr, uint32_t stride, std::initializer_list<uint32_t> fields) {
        size_t nf = fields.size();
        if (a.size() != l.size() || b.size() != l.size() || !nf) return;
        uint32_t base = ld32(base_ptr);
        if (!base) return;
        for (size_t i = 0; i < l.size(); i++) {
            if (a[i] == l[i] && b[i] == l[i]) continue;
            int v = lerp16(a[i], b[i], t);
            if (v != l[i]) put16(base + (uint32_t)(i / nf) * stride + *(fields.begin() + i % nf), v);
        }
    };
    heights(A.poly, B.poly, L.poly, kPolygonsPtr, kPolyStride, {kPolyFloor, kPolyCeiling});
    heights(A.line, B.line, L.line, kLinesPtr, kLineStride, {kLineFloor, kLineCeiling});
    heights(A.side, B.side, L.side, kSidesPtr, kSideStride, {kSideY0});
    /* objects: those in all three ticks, moving no faster than a limit (else they teleported,
     * or the slot was reused); their polygon stays the live one, as in Aleph One */
    if (A.obj.size() == L.obj.size() && B.obj.size() == L.obj.size()) {
        uint32_t base = ld32(kObjectsPtr);
        for (size_t i = 0; base && i + 3 < L.obj.size(); i += 4) {
            uint16_t fa = (uint16_t)A.obj[i + 3], fb = (uint16_t)B.obj[i + 3], fl = (uint16_t)L.obj[i + 3];
            if (!(fa & fb & fl & 0x8000) || (fa & 7) != (fl & 7) || (fb & 7) != (fl & 7)) continue;
            if (A.obj[i] == L.obj[i] && A.obj[i + 1] == L.obj[i + 1] && A.obj[i + 2] == L.obj[i + 2] &&
                B.obj[i] == L.obj[i] && B.obj[i + 1] == L.obj[i + 1] && B.obj[i + 2] == L.obj[i + 2])
                continue;   /* not moving */
            int limit = (fl & 7) == kOwnerProjectile ? kProjectileSpeedLimit : kSpeedLimit;
            auto far = [&](const std::vector<int16_t> &p, const std::vector<int16_t> &q, int lim) {
                return std::abs(p[i] - q[i]) + std::abs(p[i + 1] - q[i + 1]) > lim || std::abs(p[i + 2] - q[i + 2]) > lim;
            };
            if (far(A.obj, B.obj, limit) || far(B.obj, L.obj, limit * 3)) continue;
            uint32_t o = base + (uint32_t)(i / 4) * kObjStride;
            for (int k = 0; k < 3; k++) {
                int v = lerp16(A.obj[i + k], B.obj[i + k], t);
                if (v != L.obj[i + k]) put16(o + 2 * k, v);
            }
        }
    }
}

size_t g_blended_values = 0;   /* for the log: world values blended in the last frame */

void restore_world() {
    g_blended_values += g_undo.size();
    for (auto it = g_undo.rbegin(); it != g_undo.rend(); ++it) st16(it->addr, it->value);
    g_undo.clear();
}
uint32_t g_tv_render_view, g_tv_update_screen, g_tv_find_polygon, g_points;

int g_enabled = -1;   /* from the interpolate option; Preferences > Graphics > Smooth Motion */

bool enabled() {
    if (g_enabled < 0) {
        const char *v = pt::option("PT_INTERPOLATE");
        g_enabled = !(v && *v == '0');
    }
    return g_enabled != 0;
}

double frame_interval() {
    static const double iv = [] {
        const char *v = pt::option("PT_MAX_FPS");
        int fps = v ? atoi(v) : 0;
        if (fps <= 0) fps = pt::host::refresh_rate();
        if (fps < 31) fps = 60;
        return 1.0 / fps;
    }();
    return iv;
}

/* ---------- frame pacing (vsync) ----------
 * A frame that takes longer than a refresh to draw used to land after 1, 2 or 3 refreshes
 * depending on when it started, and showed the moment it started: uneven steps on screen. Now
 * frames are kept k refreshes apart (k from how long they take to draw), each frame between
 * ticks starts its drawing time ahead of its refresh (so the mouse is read the same time
 * before it shows), and every frame is blended for the refresh it will be shown at. */
using seconds_d = std::chrono::duration<double>;
inline clock_type::duration dur(double s) { return std::chrono::duration_cast<clock_type::duration>(seconds_d(s)); }

struct Pacer {
    double cost = 0.004;    /* drawing time, start to present (smoothed, seconds) */
    int k = 1;              /* refreshes per frame */
    clock_type::time_point start, pending, last_target;
    bool drawing = false, have_last = false;
    double per = 1.0 / 60;
    double period() const { return per; }
    double estimate() const { return cost * 1.15 + 0.0008; }
    /* the refresh clock: the compositor's last vblank (else the last present) and the period */
    clock_type::time_point clock() {
        clock_type::time_point vb;
        double p;
        if (pt::host::vblank(vb, p)) { per = p; return vb; }
        per = 1.0 / std::max(30, pt::host::refresh_rate());
        clock_type::time_point b, e;
        pt::host::last_present(b, e);
        return e;
    }
    static clock_type::time_point at_or_after(clock_type::time_point t, clock_type::time_point vb, double per) {
        double n = std::ceil(seconds_d(t - vb).count() / per - 0.02);
        return vb + dur(n * per);
    }
    /* the refresh a frame starting `now` will show at: `steps` refreshes after the last frame's
     * if it can make that one (early: not time to start yet), else the first it can make */
    clock_type::time_point plan(clock_type::time_point now, int steps, bool &early) {
        clock_type::time_point vb = clock();
        double est = estimate();
        clock_type::time_point earliest = at_or_after(now + dur(est), vb, per);
        early = false;
        if (have_last && seconds_d(now - last_target).count() < 8 * per) {
            clock_type::time_point cad = at_or_after(last_target + dur(steps * per - per / 2), vb, per);
            if (cad >= earliest) {
                early = now < cad - dur(est);
                return cad;
            }
        }
        return earliest;
    }
    int min_k() const {
        static const int m = [] {
            const char *v = pt::option("PT_MAX_FPS");
            int fps = v ? atoi(v) : 0;
            double per = 1.0 / std::max(30, pt::host::refresh_rate());
            return fps > 0 ? std::max(1, (int)std::ceil(1.0 / fps / per - 0.05)) : 1;
        }();
        return m;
    }
    void begin(clock_type::time_point now, clock_type::time_point target) {
        start = now;
        pending = target;
        drawing = true;
    }
    void end() {
        if (!drawing) return;
        drawing = false;
        clock_type::time_point b, e;
        pt::host::last_present(b, e);
        if (b < start) return;   /* nothing was presented */
        last_target = pending;
        have_last = true;
        double d = std::chrono::duration<double>(b - start).count();
        if (d <= 0 || d > 0.2) return;
        cost += 0.1 * (d - cost);
        double est = estimate();
        int want = std::max(min_k(), (int)std::ceil(est / per - 0.02));
        if (want > k) k = std::min(want, 4);                                 /* slower: at once */
        else if (want < k && est < (k - 1) * per * 0.85) k = std::max(want, min_k());   /* faster: with room */
    }
};
Pacer g_pacer;

uint32_t tvector(uint32_t code) {
    uint32_t tv = pt::sys_alloc(8);
    st32(tv, code);
    st32(tv + 4, PT_IMAGE_TOC);
    return tv;
}

Camera read_camera() {
    using namespace pt;
    uint32_t p = ld32(kPlayerPtr);
    Camera c;
    c.x = (int16_t)ld16(p + kPlCamXY);
    c.y = (int16_t)ld16(p + kPlCamXY + 2);
    c.z = (int16_t)ld16(p + kPlCamZ);
    c.poly = (int16_t)ld16(p + kPlCamPoly);
    c.yaw = (int16_t)ld16(p + kPlYaw);
    c.pitch = (int16_t)ld16(p + kPlPitch);
    c.step = (int32_t)ld32(p + kPlStepPhase);
    c.tick = ld32(ld32(kDynamicWorldPtr));
    return c;
}

/* PT_FRAMELOG=file: one line per drawn frame for checking pacing: kind (R tick, B between), the
 * moment blended for, the time after presenting, camera x y yaw pitch, tick, step phase, the
 * pitch's vertical shift, the facing drawn (with its fraction), refreshes per frame, and the
 * drawing time estimate in ms */
void frame_log(char kind, clock_type::time_point at, const Camera &cam) {
    static FILE *f = [] { const char *p = getenv("PT_FRAMELOG"); return p ? fopen(p, "w") : nullptr; }();
    if (!f) return;
    fprintf(f, "%c %.5f %.5f %d %d %d %d %u %d %d %.3f %d %.2f %d %d\n", kind, seconds(at), seconds(clock_type::now()), cam.x,
            cam.y, cam.yaw, cam.pitch, g_cur.tick, cam.step, g_last_dtan, cam.yawf, g_pacer.k, g_pacer.cost * 1000,
            g_weapon_v, g_weapon_h);
}

int lerp(int a, int b, double t) { return a + (int)((b - a) * t + (b >= a ? 0.5 : -0.5)); }

/* the step phase goes round 0..0x10000; blend across the wrap, and don't blend a jump */
int32_t lerp_phase(int32_t a, int32_t b, double t) {
    if (a < 0 || a > 0x10000 || b < 0 || b > 0x10000) return b;
    int32_t d = b - a;
    if (d < -0x8000) d += 0x10000;
    if (d > 0x8000) d -= 0x10000;
    if (d > 0x4000 || d < -0x4000) return b;
    return (int32_t)(a + (int32_t)lround(d * t)) & 0xFFFF;
}

/* angles (facing, and pitch: 504 is 8 below level) are 0..511; blend the short way round */
int lerp_angle(int a, int b, double t) {
    if (a < 0 || a >= 512 || b < 0 || b >= 512) return b;
    int d = b - a;
    if (d > 256) d -= 512;
    if (d < -256) d += 512;
    return (a + (int)(d * t + (d >= 0 ? 0.5 : -0.5))) & 511;
}

}  // namespace

namespace {

void ensure_tvectors() {
    if (g_tv_render_view) return;
    g_tv_render_view = tvector(kRenderView);
    g_tv_update_screen = tvector(kUpdateScreen);
    g_tv_find_polygon = tvector(kFindPolygon);
    g_points = pt::sys_alloc(8);
}

/* ---------- the weapon in hand ----------
 * get_weapon_display_information(short *count, struct weapon_display_information *data) gives
 * one item a call (the weapon's parts, then shell casings): +0 collection, +2 shape, +4 / +8
 * vertical / horizontal position (fixed, a fraction of the view), +12 / +14 their positioning
 * modes. Drawing it also moves animations on: update_automatic_sequence steps an automatic
 * weapon's firing sequence, get_shell_casing_display_data spins the casings, a frame a call. On
 * the Mac that was once a tick; smooth-motion frames between ticks would run them several times
 * as fast, so those (and the readings below) put the player's weapon data (312 bytes) back
 * after. Smooth Weapon (option smooth_weapon) also blends the positions (raising, lowering,
 * recoil, the bob) between the items as each tick left them, as Aleph One does. */
constexpr int32_t kWeaponTablePtrOff = 28932, kCurrentPlayerIndexPtrOff = 30944;   /* TOC - */
constexpr uint32_t kWeaponTableSize = 312, kGetWeaponDisplay = 0x01049D2C;

struct WeaponItem {
    int16_t coll, vmode, hmode;
    int32_t v, h;
};
struct WeaponSnap {
    uint32_t tick = 0xFFFFFFFFu;
    std::vector<WeaponItem> items;
};
WeaponSnap g_wsnap[8];
bool g_wsnapping = false;     /* reading the items for a tick */
bool g_between = false;       /* drawing a frame between ticks */
uint32_t g_wb_ta = 0, g_wb_tb = 0;   /* this frame's ticks either side, and how far between */
double g_wb_f = 1;
bool g_wb_valid = false;
uint32_t g_tv_weapon = 0, g_wscratch = 0;
int g_smooth_weapon = -1;

bool smooth_weapon() {
    if (g_smooth_weapon < 0) {
        const char *v = pt::option("PT_SMOOTH_WEAPON");
        g_smooth_weapon = !(v && *v == '0');
    }
    return g_smooth_weapon != 0;
}

uint32_t weapon_table() {
    using namespace pt;
    /* as GetPlayerWeaponTable: the TOC entry is the table itself; current_player_index's holds
     * the variable's address */
    uint32_t idx_at = ld32(PT_IMAGE_TOC - kCurrentPlayerIndexPtrOff), tab = ld32(PT_IMAGE_TOC - kWeaponTablePtrOff);
    if (!idx_at || !tab) return 0;
    int player = (int16_t)ld16(idx_at);
    if (player < 0 || player > 7) return 0;
    return tab + (uint32_t)player * kWeaponTableSize;
}

WeaponItem read_item(uint32_t d) {
    using namespace pt;
    return {(int16_t)ld16(d), (int16_t)ld16(d + 12), (int16_t)ld16(d + 14), (int32_t)ld32(d + 4), (int32_t)ld32(d + 8)};
}

/* the weapon items as this tick left them (with the tick's own step phase), before drawing */
void snapshot_weapons(PPCContext *c, uint32_t tick) {
    using namespace pt;
    if (!smooth_weapon()) return;
    if (!g_tv_weapon) {
        g_tv_weapon = tvector(kGetWeaponDisplay);
        g_wscratch = sys_alloc(64);
    }
    WeaponSnap &s = g_wsnap[tick & 7];
    s.tick = tick;
    s.items.clear();
    st16(g_wscratch, 0);
    g_wsnapping = true;
    for (int i = 0; i < 16; i++) {
        uint32_t args[2] = {g_wscratch, g_wscratch + 8};
        if (!(guest_call(c, g_tv_weapon, args, 2) & 0xFF)) break;
        s.items.push_back(read_item(g_wscratch + 8));
    }
    g_wsnapping = false;
}

const WeaponSnap *weapon_snap(uint32_t tick) {
    const WeaponSnap &s = g_wsnap[tick & 7];
    return s.tick == tick ? &s : nullptr;
}

/* The camera to show at time `at`. Every frame, the real one drawn as a tick arrives and those
 * between, comes from here, so the view moves steadily instead of jumping ahead and back. */
Camera blend(PPCContext *c, clock_type::time_point at) {
    using namespace pt;
    Camera a, b;
    double t;
    bracket(at, a, b, t);
    g_wb_ta = a.tick;
    g_wb_tb = b.tick;
    g_wb_f = t;
    g_wb_valid = true;
    Camera cam = b;
    cam.x = (int16_t)lerp(a.x, b.x, t);
    cam.y = (int16_t)lerp(a.y, b.y, t);
    cam.z = (int16_t)lerp(a.z, b.z, t);
    cam.step = lerp_phase(a.step, b.step, t);
    /* Mouse look isn't blended (that would show it late): show the facing and pitch the world
     * will reach once it runs the mouse movement already on its way. Keys blend. */
    float pend_yaw, pend_pitch;
    if (mouse_pending(pend_yaw, pend_pitch) && g_cur.yaw >= 0 && g_cur.yaw < 512) {
        cam.yawf = g_cur.yaw + (double)pend_yaw;
        double p = (g_cur.pitch >= 256 ? g_cur.pitch - 512 : g_cur.pitch) + (double)pend_pitch;   /* 504: 8 below level */
        cam.pitchf = p < -kPitchLimit ? -kPitchLimit : p > kPitchLimit ? kPitchLimit : p;
    } else {
        if (a.yaw >= 0 && a.yaw < 512 && b.yaw >= 0 && b.yaw < 512) {
            int d = b.yaw - a.yaw;
            if (d > 256) d -= 512;
            if (d < -256) d += 512;
            cam.yawf = a.yaw + d * t;
        } else {
            cam.yawf = b.yaw;
        }
        auto signed_pitch = [](int v) { return v >= 256 ? v - 512 : v; };   /* an angle: just below level is 511 */
        int pa = signed_pitch(a.pitch), pb = signed_pitch(b.pitch);
        cam.pitchf = pa + (pb - pa) * t;
    }
    cam.pitch = (int16_t)((int)std::floor(cam.pitchf) & 511);   /* the rest is drawn by pt_hook_update_view_data */
    cam.yawf = std::fmod(std::fmod(cam.yawf, 512.0) + 512.0, 512.0);
    cam.yaw = (int16_t)((int)std::floor(cam.yawf) & 511);        /* the rest by YawPatch */
    /* the renderer starts from the polygon holding the eye */
    if (cam.x == a.x && cam.y == a.y) {
        cam.poly = a.poly;
    } else if (cam.x != b.x || cam.y != b.y) {
        ensure_tvectors();
        st16(g_points, (uint16_t)b.x);
        st16(g_points + 2, (uint16_t)b.y);
        st16(g_points + 4, (uint16_t)cam.x);
        st16(g_points + 6, (uint16_t)cam.y);
        uint32_t args[3] = {g_points, g_points + 4, (uint32_t)(int32_t)b.poly};
        int16_t poly = (int16_t)guest_call(c, g_tv_find_polygon, args, 3);
        if (poly < 0) { cam.x = b.x; cam.y = b.y; cam.z = b.z; cam.poly = b.poly; }
        else cam.poly = poly;
    }
    return cam;
}

}  // namespace

namespace pt {
bool interpolation_enabled() { return enabled(); }
void set_interpolation(bool on) {
    g_enabled = on;
    set_option("PT_INTERPOLATE", on ? "1" : "0");
    logf(LOG_GFX, "interp: smooth motion %s\n", on ? "on" : "off");
}
}  // namespace pt

/* every render_screen. After a world tick: remember where the camera was and is, and draw
 * this real frame with the blended camera put in the player record for the call. */
extern "C" int pt_hook_render_screen(PPCContext *c) {
    using namespace pt;
    uint32_t p = ld32(kPlayerPtr);
    if ((int16_t)c->r[3] <= 0 || !p) return 0;
    world_drawn();
    /* PT_CAMERA="x y z polygon yaw pitch" (testing): look from there, wherever the player is */
    static const char *fixed = getenv("PT_CAMERA");
    if (int v[6]; fixed && sscanf(fixed, "%d %d %d %d %d %d", v, v + 1, v + 2, v + 3, v + 4, v + 5) == 6) {
        st16(p + kPlCamXY, (uint16_t)v[0]); st16(p + kPlCamXY + 2, (uint16_t)v[1]); st16(p + kPlCamZ, (uint16_t)v[2]);
        st16(p + kPlCamPoly, (uint16_t)v[3]); st16(p + kPlYaw, (uint16_t)v[4]); st16(p + kPlPitch, (uint16_t)v[5]);
        if (getenv("PT_CAMERA_SPIN")) st16(p + kPlYaw, (uint16_t)((v[4] + ld32(ld32(kDynamicWorldPtr))) & 511));
    }
    Camera now = read_camera();
    /* a jump (teleport, new level) starts the history again rather than blending across it:
     * faster than Aleph One's half a world unit a tick */
    int dt = (int)(now.tick - g_cur.tick);
    bool snap = !g_have || now.tick < g_cur.tick || dt > 4 ||
                std::abs(now.x - g_cur.x) + std::abs(now.y - g_cur.y) > kSpeedLimit * dt ||
                std::abs(now.z - g_cur.z) > kSpeedLimit * dt;
    mouse_ticks_simulated((int16_t)c->r[3]);
    g_prev = snap ? now : g_cur;
    g_cur = now;
    g_have = true;
    g_tick_time = g_last_frame = clock_type::now();
    track_tick(now.tick, g_tick_time, snap);
    remember(now, snap);
    if (!enabled()) return 0;
    snapshot_weapons(c, now.tick);   /* the weapon as this tick left it, before the camera is blended */

    host::pump();   /* the newest mouse motion, as for the frames between */
    /* shown at the next refresh it can make (with vsync), so blend for that moment */
    clock_type::time_point shown = g_tick_time, started = g_tick_time;
    if (host::vsync_on()) {
        /* a tick's frame keeps the cadence too: if its refresh is a while off, wait for it (at
         * most k refreshes; the world has already run this tick) */
        bool early;
        shown = g_pacer.plan(g_tick_time, g_pacer.k, early);
        if (early) {
            auto go = shown - dur(g_pacer.estimate());
            while (clock_type::now() + std::chrono::microseconds(1500) < go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            while (clock_type::now() < go) std::this_thread::yield();
            started = clock_type::now();
            host::pump();   /* the mouse as of now */
        }
    }
    g_pacer.begin(started, shown);
    Camera cam = blend(c, shown);
    uint8_t saved[0x10];
    memcpy(saved, g_mem + p + kPlCamXY, sizeof saved);   /* +0x30 .. +0x3F */
    st16(p + kPlCamXY, (uint16_t)cam.x);
    st16(p + kPlCamXY + 2, (uint16_t)cam.y);
    st16(p + kPlCamZ, (uint16_t)cam.z);
    st16(p + kPlCamPoly, (uint16_t)cam.poly);
    st16(p + kPlYaw, (uint16_t)cam.yaw);
    st16(p + kPlPitch, (uint16_t)cam.pitch);
    uint32_t step = ld32(p + kPlStepPhase);
    st32(p + kPlStepPhase, (uint32_t)cam.step);
    blend_world(shown);
    g_pitchf_active = true;
    g_pitchf = cam.pitchf;
    g_yaw_frac = cam.yawf - std::floor(cam.yawf);
    g_yaw_patch.apply(cam.yaw, g_yaw_frac);
    fn_010403D8_orig(c);
    g_yaw_patch.restore();
    g_pitchf_active = false;
    g_pacer.end();
    restore_world();
    frame_log('R', shown, cam);
    memcpy(g_mem + p + kPlCamXY, saved, sizeof saved);
    st32(p + kPlStepPhase, step);
    return 1;
}

/* update_view_data(view), at the start of render_view: the renderer's one use of the pitch is
 * here, as dtanpitch = world_to_screen_y * sine[pitch] / cosine[pitch] (+0x64) and the vertical
 * clipping edges made from it (+0x12, +0x16). The pitch is a whole angle (0.7 degrees: about 5
 * lines on a 480-line view), so slow looking up or down moved in steps. For smooth-motion frames
 * the shift is taken between the two whole pitches either side, from the game's own tables, so
 * whole pitches draw exactly as before. */
extern "C" int pt_hook_update_view_data(PPCContext *c) {
    using namespace pt;
    uint32_t v = c->r[3];
    fn_01031AD4_orig(c);
    g_last_dtan = (int32_t)ld32(v + kVwDtanPitch);
    if (!g_pitchf_active || v != ld32(kWorldViewPtr)) return 1;
    if (g_yaw_frac >= 1e-4) {
        /* the world-space cone (+8 left, +12 right: cosine, sine) from yaw -+ half_cone: the view
         * is turned by the fraction toward yaw + 1, so the right side reaches a step further */
        uint32_t cosine = ld32(kCosineTablePtr), sine = ld32(kSineTablePtr);
        int r = ((int16_t)ld16(v + kVwYaw) + (int16_t)ld16(v + kVwHalfCone) + 1) & 511;
        st16(v + 12, (uint16_t)ld32(cosine + 4 * r));
        st16(v + 14, (uint16_t)ld32(sine + 4 * r));
    }
    int n = (int)std::floor(g_pitchf);
    double f = g_pitchf - n;
    if (f < 1e-4 || (int16_t)ld16(v + kVwPitch) != (int16_t)(n & 511)) return 1;
    uint32_t sine = ld32(kSineTablePtr), cosine = ld32(kCosineTablePtr);
    int32_t w2s = (int32_t)ld32(v + kVwW2sY);
    auto shift = [&](int angle) {   /* as update_view_data computes it (divw truncates) */
        angle &= 511;
        int32_t s = (int32_t)ld32(sine + 4 * angle), co = (int32_t)ld32(cosine + 4 * angle);
        return co ? (w2s * s) / co : 0;
    };
    int32_t d0 = shift(n), d1 = shift(n + 1);
    if ((int32_t)ld32(v + kVwDtanPitch) != d0) return 1;   /* not the pitch we set: leave it */
    int32_t d = (int32_t)lround(d0 + (d1 - d0) * f);
    int32_t half_h = (int32_t)ld32(v + kVwHalfHeight);
    st32(v + kVwDtanPitch, (uint32_t)d);
    g_last_dtan = d;
    st16(v + kVwTopEdge, (uint16_t)(int16_t)(-(half_h + d)));
    st16(v + kVwBottomEdge, (uint16_t)(int16_t)(-half_h + d));
    return 1;
}

/* get_weapon_display_information(short *count, data): see "the weapon in hand" above */
extern "C" int pt_hook_weapon_display(PPCContext *c) {
    using namespace pt;
    bool keep = g_between || g_wsnapping;   /* this drawing mustn't move the weapon's animations on */
    bool mix = !g_wsnapping && g_pitchf_active && g_wb_valid && smooth_weapon();
    if (!keep && !mix) return 0;
    uint32_t countp = c->r[3], data = c->r[4];
    int idx = (int16_t)ld16(countp);
    uint32_t tab = keep ? weapon_table() : 0;
    static uint8_t saved[kWeaponTableSize];
    if (tab) memcpy(saved, g_mem + tab, kWeaponTableSize);
    fn_01049D2C_orig(c);
    if (tab) memcpy(g_mem + tab, saved, kWeaponTableSize);
    if (!mix || !(c->r[3] & 0xFF) || idx < 0) return 1;
    const WeaponSnap *sa = weapon_snap(g_wb_ta), *sb = weapon_snap(g_wb_tb);
    if (!sa || !sb || idx >= (int)sa->items.size() || idx >= (int)sb->items.size()) return 1;
    const WeaponItem &a = sa->items[idx], &b = sb->items[idx];
    WeaponItem now = read_item(data);
    /* the same part in the same place both ticks, and not a jump (a weapon change) */
    if (a.coll != b.coll || a.coll != now.coll || a.vmode != b.vmode || a.hmode != b.hmode) return 1;
    if (std::abs(b.v - a.v) > 0x4000 || std::abs(b.h - a.h) > 0x4000) return 1;
    st32(data + 4, (uint32_t)(a.v + (int32_t)lround((b.v - a.v) * g_wb_f)));
    st32(data + 8, (uint32_t)(a.h + (int32_t)lround((b.h - a.h) * g_wb_f)));
    if (idx == 0) { g_weapon_v = (int32_t)ld32(data + 4); g_weapon_h = (int32_t)ld32(data + 8); }
    return 1;
}

namespace pt {
bool smooth_weapon_enabled() { return smooth_weapon(); }
void set_smooth_weapon(bool on) {
    g_smooth_weapon = on;
    set_option("PT_SMOOTH_WEAPON", on ? "1" : "0");
    logf(LOG_GFX, "interp: smooth weapon %s\n", on ? "on" : "off");
}
}  // namespace pt

/* _prelandscape_horizontal_polygon_lines(polygon, view, data, y0, x0_table, line_count): each
 * line's first texture column (data + 20i) is (yaw << 16 or 17) + step * x0, shifted left 7 or
 * 6: 1 << 23 per angle either way. Add the facing's fraction so the sky turns with the view. */
extern "C" int pt_hook_prelandscape(PPCContext *c) {
    using namespace pt;
    uint32_t view = c->r[4], data = c->r[5];
    int lines = (int32_t)c->r[8];
    fn_0103E2D4_orig(c);
    if (!g_pitchf_active || g_yaw_frac < 1e-4 || view != ld32(kWorldViewPtr)) return 1;
    uint32_t add = (uint32_t)lround(g_yaw_frac * 8388608.0);
    for (int i = 0; i < lines && i < 4096; i++) st32(data + 20 * i, ld32(data + 20 * i) + add);
    return 1;
}

#ifdef PT_PLAIN_LEAVES
extern "C" { int g_plain_leaves = 0; }   /* the hot leaves as lifted plainly (tools/recomp.py, localise) */
#endif

/* PT_BENCH=tick: once the world reaches that tick, draw the view turned to 32 directions, 6 times
 * over, and report the median drawing time and a checksum of all the pictures, on one thread and
 * on several; then exit. The checksums must agree: faster drawing may not change a pixel. A build
 * with PT_PLAIN_LEAVES defined also draws with the hot functions as lifted plainly. (Separate runs
 * don't compare: a mouse over the window turns the view.) */
static void bench(PPCContext *c, uint32_t wv, uint32_t bitmap) {
    using namespace pt;
    uint8_t saved[0x70];
    memcpy(saved, g_mem + wv, sizeof saved);
    int width = (int16_t)ld16(bitmap), height = (int16_t)ld16(bitmap + 2), rb = (int16_t)ld16(bitmap + 4);
    fprintf(stderr, "bench: %dx%d, %d bytes a row, tick %u\n", width, height, rb, g_cur.tick);
    int yaw = g_cur.yaw;
    static const char *const names[5] = {"plain", "one thread", "threads", "smooth, one thread", "smooth, threads"};
    uint64_t want[32] = {0};
    int bad = 0;
    std::vector<uint8_t> first[2];   /* the first two directions' pictures, to show what differs */
#ifdef PT_PLAIN_LEAVES
    for (int mode = 0; mode < 5; mode++) {
        g_plain_leaves = mode == 0;
#else
    for (int mode = 1; mode < 5; mode++) {
#endif
        lines_threads(mode == 2 || mode == 4 ? 0 : 1);
        lines_smooth(mode >= 3);
        if (mode == 3) memset(want, 0, sizeof want);   /* smoothed pictures are compared with each other */
        std::vector<double> took;
        for (int rep = 0; rep < 7; rep++)
            for (int dir = 0; dir < 32; dir++) {
                /* looking up and down as well, by the pitch of each direction in turn */
                st16(wv + kVwYaw, (uint16_t)((yaw + dir * 16) & 511));
                st16(wv + kVwPitch, (uint16_t)(((dir % 5) - 2) * 14 & 511));
                st32(wv + kVwTicks, 0);
                st16(PT_IMAGE_TOC - 29082, 0x1234);   /* the static effect's random seed (_randomize_...) */
                uint32_t args[2] = {wv, bitmap};
                auto t0 = clock_type::now();
                g_between = true;
                guest_call(c, g_tv_render_view, args, 2);
                g_between = false;
                double ms = std::chrono::duration<double, std::milli>(clock_type::now() - t0).count();
                if (rep) { took.push_back(ms); continue; }   /* the first round warms up, and is checked */
                uint64_t hash = 1469598103934665603ull;
                for (int y = 0; y < height; y++) {
                    const uint8_t *row = g_mem + ld32(bitmap + 26 + 4 * y);
                    for (int x = 0; x + 8 <= rb; x += 8) {
                        uint64_t v;
                        memcpy(&v, row + x, 8);
                        hash = (hash ^ v) * 1099511628211ull;
                        hash ^= hash >> 29;
                    }
                }
                if (dir < 2) {
                    std::vector<uint8_t> now((size_t)rb * height);
                    for (int y = 0; y < height; y++) memcpy(&now[(size_t)y * rb], g_mem + ld32(bitmap + 26 + 4 * y), rb);
                    if (want[dir] && want[dir] != hash) {
                        int n = 0, x0 = rb, x1 = 0, y0 = height, y1 = 0;
                        for (int y = 0; y < height; y++)
                            for (int x = 0; x < rb; x++)
                                if (now[(size_t)y * rb + x] != first[dir][(size_t)y * rb + x]) {
                                    n++;
                                    x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
                                }
                        fprintf(stderr, "bench: %d bytes differ, columns %d to %d, rows %d to %d\n", n, x0 / (rb / width),
                                x1 / (rb / width), y0, y1);
                        if (const char *dump = getenv("PT_BENCH_DUMP")) {   /* both pictures, as raw rows */
                            for (int w = 0; w < 2; w++) {
                                char path[600];
                                snprintf(path, sizeof path, "%s/dir%d_%s.raw", dump, dir, w ? names[mode] : "first");
                                if (FILE *f = fopen(path, "wb")) { fwrite((w ? now : first[dir]).data(), 1, now.size(), f); fclose(f); }
                            }
                        }
                    }
                    if (!want[dir]) first[dir] = now;
                }
                if (!want[dir]) want[dir] = hash;
                else if (want[dir] != hash) { bad++; fprintf(stderr, "bench: %s: direction %d DIFFERS\n", names[mode], dir); }
            }
        std::sort(took.begin(), took.end());
        fprintf(stderr, "bench: %s: median %.2f ms, 90%% within %.2f ms\n", names[mode], took[took.size() / 2],
                took[took.size() * 9 / 10]);
    }
    fprintf(stderr, "bench: %s\n", bad ? "PICTURES DIFFER" : "all pictures the same");
    memcpy(g_mem + wv, saved, sizeof saved);
    fflush(stderr);
    std::_Exit(bad ? 3 : 0);
}

/* top of the main loop's idle routine: draw a blended frame if one is due */
extern "C" int pt_hook_idle_game_state(PPCContext *c) {
    using namespace pt;
    {   /* Window Size "Full Screen" (screen_mode.size 0): on the Mac the view then filled the
         * monitor, so the window fills it too. Other sizes leave the window alone (shrinking the
         * view with the F-keys shouldn't leave full screen); Alt+Enter switches. */
        static int last = -99;
        int size = (int16_t)ld16(kScreenMode);
        if (size != last) {
            if (size == 0) host::set_fullscreen(true);
            last = size;
        }
    }
    widescreen_update(c);
    if (!enabled() || !g_have) return 0;
    auto now = clock_type::now();
    double since_tick = std::chrono::duration<double>(now - g_tick_time).count();
    double since_frame = std::chrono::duration<double>(now - g_last_frame).count();
    if (since_tick > 2 * kTick) return 0;            /* paused, in a menu, or between levels */
    if (world_shaded) return 0;                      /* just paused: leave the darkened picture up */
    clock_type::time_point shown = now;
    if (host::vsync_on()) {
        /* k refreshes after the last frame; start drawing only when it would just make it */
        bool early;
        shown = g_pacer.plan(now, g_pacer.k, early);
        if (early) {
            /* while waiting, take mouse reports as they come so each is timed (the frames read
             * the mouse between reports; reports seen once a frame came in bunches) */
            static clock_type::time_point last_pump;
            if (now - last_pump > std::chrono::microseconds(500)) {
                last_pump = now;
                host::pump();
            }
            return 0;
        }
    } else if (since_frame < frame_interval()) {
        return 0;
    }
    uint32_t wv = ld32(kWorldViewPtr), bitmap = ld32(kBitmapPtr);
    if (!wv || !bitmap || ld16(kScreenMode + 2) != 0) return 0;   /* normal display only */
    ensure_tvectors();
    static const uint32_t bench_tick = getenv("PT_BENCH") ? (uint32_t)atoi(getenv("PT_BENCH")) : 0;
    if (bench_tick && g_cur.tick >= bench_tick) bench(c, wv, bitmap);
    host::pump();   /* take in the newest mouse motion: frames wait on vsync, not on the event pump */
    g_pacer.begin(now, shown);
    Camera cam = blend(c, shown);

    /* draw with the blended camera, then put world_view back as render_screen left it */
    uint8_t saved[0x3C];
    memcpy(saved, g_mem + wv, sizeof saved);
    st16(wv + kVwOriginXY, (uint16_t)cam.x);
    st16(wv + kVwOriginXY + 2, (uint16_t)cam.y);
    st16(wv + kVwOriginZ, (uint16_t)cam.z);
    st32(wv + kVwPoly, (uint32_t)(int32_t)cam.poly);
    st16(wv + kVwYaw, (uint16_t)cam.yaw);
    st16(wv + kVwPitch, (uint16_t)cam.pitch);
    st32(wv + kVwTicks, 0);
    uint32_t p = ld32(kPlayerPtr), step = ld32(p + kPlStepPhase);
    st32(p + kPlStepPhase, (uint32_t)cam.step);   /* the weapon's bob */
    blend_world(shown);   /* platforms and objects */
    g_pitchf_active = true;
    g_pitchf = cam.pitchf;
    g_yaw_frac = cam.yawf - std::floor(cam.yawf);
    g_yaw_patch.apply(cam.yaw, g_yaw_frac);
    uint32_t args[2] = {wv, bitmap};
    g_between = true;   /* the weapon's animations wait for the next tick */
    guest_call(c, g_tv_render_view, args, 2);
    g_between = false;
    g_yaw_patch.restore();
    g_pitchf_active = false;
    guest_call(c, g_tv_update_screen, nullptr, 0);
    g_pacer.end();
    restore_world();
    frame_log('B', shown, cam);
    memcpy(g_mem + wv, saved, sizeof saved);
    st32(p + kPlStepPhase, step);
    g_last_frame = now;
    static unsigned frames = 0;
    static uint32_t first_tick = g_cur.tick;
    if (++frames % 300 == 0)
        logf(LOG_GFX, "interp: %u blended frames over %u ticks; camera %d,%d,%d poly %d yaw %d pitch %d; %zu world values; "
             "%d refreshes a frame, drawing %.2f ms\n",
             frames, g_cur.tick - first_tick, g_cur.x, g_cur.y, g_cur.z, g_cur.poly, g_cur.yaw, g_cur.pitch,
             g_blended_values, g_pacer.k, g_pacer.cost * 1000);
        if (frames % 300 == 0) g_blended_values = 0;
    return 0;
}
