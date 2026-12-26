/* Widescreen: a wider 3D view, the rest of the game as it was.
 *
 * The Mac screen stays 640x480 (menus, dialogs and the HUD are laid out for it); the host
 * presents host::side_width() extra columns either side. In the game, with Window Size "Full
 * Screen" or "100%" at high resolution, calculate_destination_frame widens the 3D view's
 * rectangle by those columns each side. Everything sized from it follows: the world GWorld,
 * the view's screen_width, the renderer. update_screen's CopyBits to the 640-wide window clips
 * to the middle; the columns it can't show are copied from the GWorld into the host's sides.
 *
 * The field of view: initialize_view_data maps the view's width onto a cone with
 * asin(width * sin(half_cone) / standard_width), which suits 4:3 but bends a wider view. Here
 * the middle 640 columns keep the original's scale exactly and the cone is widened to the
 * extra columns (horizontal-plus), as Aleph One does with tan/atan.
 */
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "image_info.h"
#include "ppc_funcs.h"
#include "pt/host.h"
#include "pt/ppc.h"
#include "pt/qd.h"
#include "pt/runtime.h"
#include "pt/ui.h"

namespace {

using namespace pt;

/* Prime Target v1.2 */
constexpr uint32_t kScreenMode = 0x011458F4;   /* screen_mode: +0 size (0 full screen, 1 100%), +2 acceleration,
                                                   +4 high resolution */
constexpr uint32_t kWorldPixels = 0x01145914;  /* GWorldPtr world_pixels */
constexpr uint32_t kGameStateOff = 0x3FB4 - 8; /* get_game_state: lha 8(r2 - 0x3FB4) */
constexpr int kGameInProgress = 7;

/* view_data (initialize_view_data) */
constexpr uint32_t kVwEdges = 0x00, kVwHalfCone = 0x30, kVwHalfVCone = 0x32, kVwFov = 0x3C, kVwStdWidth = 0x40,
                   kVwWidth = 0x44, kVwHorizScale = 0x4C, kVwVertScale = 0x50, kVwHalfWidth = 0x54,
                   kVwHalfHeight = 0x58, kVwW2sX = 0x5C, kVwW2sY = 0x60, kVwRealW2sX = 0x74, kVwRealW2sY = 0x78;

bool g_captured = false;
bool g_hi_captured = false;   /* the host's high-resolution frame is this frame's 3D view */

int ext() { return host::side_width(); }

bool widened(int size) {
    return ext() > 0 && (size == 0 || size == 1) && ld8(kScreenMode + 4) != 0 && ld16(kScreenMode + 2) == 0;
}

/* High resolution (option hires = the 3D view's height in pixels, e.g. 1080; 0 or absent: off).
 * Window Size "Full Screen" only, with high resolution on and no acceleration. The world bitmap
 * and view are made hires_h() tall and as wide as the presented frame's shape (widescreen or
 * 4:3); the Mac screen keeps a scaled-down copy (for dialogs over the game), and the host
 * presents the full-size picture while it is current. */
int g_hires_h = -1;   /* the option, read once; set_hires_lines changes it */
int hires_h() {
    if (g_hires_h < 0) {
        const char *v = option("PT_HIRES");
        g_hires_h = v ? atoi(v) : 0;
        if (g_hires_h <= 480) g_hires_h = 0;
        if (g_hires_h > 4096) g_hires_h = 4096;
    }
    return g_hires_h;
}
/* The view's own lines and columns. A Mac pixel map's rows hold at most 0x3FFF bytes, 4095 pixels
 * at 32 bits, so a view wider than that (2160 lines on a 21:9 monitor) gets fewer lines instead */
constexpr int kMaxHiresW = 4088;
int hires_view_h() {
    int most = kMaxHiresW * 480 / (640 + 2 * ext());
    return hires_h() < most ? hires_h() : most;
}
int hires_w() { return (int)((double)hires_view_h() * (640 + 2 * ext()) / 480 + 0.5); }
bool hires(int size) {
    return hires_h() > 0 && size == 0 && ld8(kScreenMode + 4) != 0 && ld16(kScreenMode + 2) == 0;
}

/* calculate_destination_frame's callers that place the world on the Mac screen (the rest size
 * the world bitmap and the view, or draw into the bitmap) */
bool frame_on_mac_screen(uint32_t lr) {
    switch (lr) {
    case 0x01041A64:   /* update_screen: CopyBits destination */
    case 0x0103EFC4:   /* darken_world_window */
    case 0x01040CCC:   /* validate_world_window */
    case 0x01040DBC:   /* blackout_world_window */
    case 0x010411E8:   /* DrawItemValkyrie */
    case 0x010413FC:   /* DrawMovieValkyrie */
        return true;
    }
    return false;
}

int game_state() { return (int16_t)ld16(PT_IMAGE_TOC - kGameStateOff); }

bool sides_live() {
    return g_captured && game_state() == kGameInProgress && widened((int16_t)ld16(kScreenMode));
}

bool hires_live() {
    return g_hi_captured && game_state() == kGameInProgress && hires((int16_t)ld16(kScreenMode));
}

/* calculate_destination_frame's rectangle for a size, as the game computes it */
void dest_frame(int size, int16_t &top, int16_t &left, int16_t &bottom, int16_t &right) {
    static const int16_t dims[4][2] = {{640, 480}, {640, 320}, {480, 240}, {320, 160}};
    int s = size < 0 || size > 3 ? 1 : size;
    int w = dims[s][0], h = dims[s][1];
    left = 0; top = 0; right = (int16_t)w; bottom = (int16_t)h;
    if (s) { left += (int16_t)((640 - w) / 2); right += (int16_t)((640 - w) / 2); top += (int16_t)((320 - h) / 2); bottom += (int16_t)((320 - h) / 2); }
    if (widened(size)) { left -= (int16_t)ext(); right += (int16_t)ext(); }
}

/* copy the GWorld's columns outside the 640-wide window into the host's sides */
void capture_sides(bool mac_copy = true) {   /* mac_copy: this frame also refreshes the Mac screen copy */
    g_captured = false;
    g_hi_captured = false;
    int size = (int16_t)ld16(kScreenMode);
    if (!widened(size)) return;
    uint32_t gw = ld32(kWorldPixels);
    if (!gw) return;
    qd::Surface s = qd::surface_of_port(gw);
    int16_t top, left, bottom, right;
    dest_frame(size, top, left, bottom, right);
    int sw = s.bounds.right - s.bounds.left, sh = s.bounds.bottom - s.bounds.top;
    bool hi = hires(size) && sw == hires_w() && sh == hires_view_h();
    if (!hi && (sw != right - left || sh != bottom - top)) return;
    uint32_t lut[256];
    if (s.depth == 8) {
        /* the world's pixels are the screen's colour indexes (update_screen copies them as they
         * are), whatever the GWorld's own table says */
        std::vector<qd::RGB> pal = qd::screen_palette();
        for (int i = 0; i < 256; i++) {
            qd::RGB c = i < (int)pal.size() ? pal[i] : qd::RGB{0, 0, 0};
            lut[i] = 0xFF000000u | (uint32_t)(c.r >> 8) << 16 | (uint32_t)(c.g >> 8) << 8 | (c.b >> 8);
        }
    } else if (s.depth != 16 && s.depth != 32) {
        return;
    }
    int e = ext();
    uint8_t mr[256], mg[256], mb[256];   /* direct pixels go through the display's ramp (fades) */
    if (s.depth != 8) qd::direct_maps(s.depth, mr, mg, mb);
    auto pixel = [&](int gx, int gy) -> uint32_t {
        const uint8_t *p = g_mem + s.base + (uint32_t)gy * s.row_bytes;
        if (s.depth == 8) return lut[p[gx]];
        if (s.depth == 16) {
            uint32_t v = (uint32_t)p[2 * gx] << 8 | p[2 * gx + 1];
            return 0xFF000000u | (uint32_t)mr[(v >> 10) & 31] << 16 | (uint32_t)mg[(v >> 5) & 31] << 8 | mb[v & 31];
        }
        return 0xFF000000u | (uint32_t)mr[p[4 * gx + 1]] << 16 | (uint32_t)mg[p[4 * gx + 2]] << 8 | mb[p[4 * gx + 3]];
    };
    if (hi) {
        /* the host presents the world bitmap itself (read and converted at each present); the
         * sides, shown only under dialogs, sample it as the copy on the Mac screen does, on the
         * frames that make that copy */
        host::set_hires_source(s.base, sw, sh, s.row_bytes, s.depth);
        g_hi_captured = true;
        int fw = right - left, fh = bottom - top;
        if (e && mac_copy) {
            for (int y = 0; y < 480; y++) {
                uint32_t *row = host::side_row(y);
                int gy = (int)((int64_t)(y - top) * sh / fh);
                for (int i = 0; i < e; i++) {
                    row[i] = pixel((int)((int64_t)(-e + i - left) * sw / fw), gy);
                    row[e + i] = pixel((int)((int64_t)(640 + i - left) * sw / fw), gy);
                }
            }
        }
        g_captured = true;
        return;
    }
    for (int y = 0; y < 480; y++) {
        uint32_t *row = host::side_row(y);
        if (y < top || y >= bottom) {
            for (int i = 0; i < 2 * e; i++) row[i] = 0;   /* background: the host fills it with black as displayed */
            continue;
        }
        int gy = y - top;
        for (int i = 0; i < e; i++) {
            row[i] = pixel(-e + i - left, gy);          /* screen x = -e + i */
            row[e + i] = pixel(640 + i - left, gy);     /* screen x = 640 + i */
        }
    }
    g_captured = true;
}

/* darken_world_window (under a dialog) paints a 50% black stipple; blackout paints black */
void shade_sides(bool black) {
    g_hi_captured = false;   /* the host shows the Mac screen's copy, shaded by the game */
    int e = ext();
    if (!e || !g_captured) return;
    for (int y = 0; y < 480; y++) {
        uint32_t *row = host::side_row(y);
        for (int i = 0; i < 2 * e; i++) {
            int x = i < e ? i - e : 640 + i - e;
            if (black || ((x + y) & 1)) row[i] = 0;
        }
    }
}

}  // namespace

/* calculate_destination_frame(short size, Boolean high_resolution, Rect *frame) */
extern "C" int pt_hook_calc_dest_frame(PPCContext *c) {
    int size = (int16_t)c->r[3];
    uint32_t rect = c->r[5];
    uint32_t lr = c->lr;
    if (lr == 0x0103F62C) host::screen_ready(size == 0);   /* initialize_screen: the saved Window Size is in */
    fn_0103E9B0_orig(c);
    if (hires(size) && !frame_on_mac_screen(lr)) {
        st16(rect + 0, 0);
        st16(rect + 2, 0);
        st16(rect + 4, (uint16_t)hires_view_h());
        st16(rect + 6, (uint16_t)hires_w());
    } else if (widened(size)) {
        st16(rect + 2, (uint16_t)((int16_t)ld16(rect + 2) - ext()));
        st16(rect + 6, (uint16_t)((int16_t)ld16(rect + 6) + ext()));
    }
    return 1;
}

/* initialize_view_data(struct view_data *view): wider than 640, keep the scale, widen the cone */
extern "C" int pt_hook_init_view_data(PPCContext *c) {
    uint32_t v = c->r[3];
    fn_01031528_orig(c);
    int width = (int32_t)ld32(v + kVwWidth), std_width = (int32_t)ld32(v + kVwStdWidth);
    if (width <= 640 || std_width <= 0) return 1;
    const double two_pi = 8.0 * atan(1.0);
    double half_cone = (int32_t)ld32(v + kVwFov) * (two_pi / 360.0) / 2;
    /* At high resolution the view is k times the original's 480 lines; the game makes the
     * standard width twice the height (k x 960), so the 640 columns it stands for are 640k. */
    int height = (int32_t)ld32(v + 0x48);
    double k = height > 480 ? height / 480.0 : 1.0;
    double s = 640.0 * k * sin(half_cone) / std_width;
    if (s >= 1.0) return 1;
    double adjusted0 = asin(s);                          /* the original's cone for 640 columns */
    double world_to_screen = 320.0 * k / tan(adjusted0); /* ... and its scale, kept */
    double adjusted = atan((width / 2) / world_to_screen);
    int hs = (int32_t)ld32(v + kVwHorizScale), vs = (int32_t)ld32(v + kVwVertScale);
    if (hs <= 0 || vs <= 0) return 1;
    int16_t w2s_x = (int16_t)(world_to_screen / hs + 0.5), w2s_y = (int16_t)(world_to_screen / vs + 0.5);
    st16(v + kVwHalfCone, (uint16_t)(int16_t)(adjusted * 512 / two_pi + 1.0));
    st32(v + kVwW2sX, (uint32_t)(int32_t)w2s_x);
    st32(v + kVwRealW2sX, (uint32_t)(int32_t)w2s_x);
    st32(v + kVwW2sY, (uint32_t)(int32_t)w2s_y);
    st32(v + kVwRealW2sY, (uint32_t)(int32_t)w2s_y);
    int half_h = (int32_t)ld32(v + kVwHalfHeight);
    st16(v + kVwHalfVCone, (uint16_t)(int16_t)(512 * atan((double)half_h * vs / world_to_screen) / two_pi + 1.0));
    int half_w = (int32_t)ld32(v + kVwHalfWidth);
    st16(v + kVwEdges + 0, (uint16_t)w2s_x);
    st16(v + kVwEdges + 2, (uint16_t)(-half_w));
    st16(v + kVwEdges + 4, (uint16_t)(-w2s_x));
    st16(v + kVwEdges + 6, (uint16_t)(-half_w));
    static int logged_width = 0;
    if (width != logged_width) {
        logged_width = width;
        logf(LOG_GFX, "widescreen: view %dx%d, half cone %d (scale %d as at 640)\n", width,
             (int32_t)ld32(v + 0x48), (int16_t)ld16(v + kVwHalfCone), w2s_x);
    }
    return 1;
}

/* update_screen(): the world is about to be copied to the window, which presents it; take the
 * columns beside it first so they show in the same frame (after, they lagged a frame and the
 * view broke at the join while moving) */
namespace {
/* At high resolution the host shows the world bitmap itself; the Mac screen's shrunk copy of
 * it (update_screen's CopyBits) is seen only under a dialog or once the game stops presenting,
 * so it is made every 4th frame, and fresh before the game shades or blacks out the view. */
constexpr int kMacCopyEvery = 4;
bool g_mac_stale = false;

bool hires_now() { return game_state() == kGameInProgress && hires((int16_t)ld16(kScreenMode)); }

void refresh_mac_copy(PPCContext *c) {
    if (!g_mac_stale) return;
    uint32_t saved[8];
    for (int i = 0; i < 8; i++) saved[i] = c->r[3 + i];
    uint32_t lr = c->lr;
    capture_sides(true);
    fn_01041A24_orig(c);
    for (int i = 0; i < 8; i++) c->r[3 + i] = saved[i];
    c->lr = lr;
    g_mac_stale = false;
}
}  // namespace

extern "C" int pt_hook_update_screen(PPCContext *c) {
    using clk = std::chrono::steady_clock;
    static unsigned frame = 0;
    bool mac_copy = !hires_now() || ++frame % kMacCopyEvery == 0;
    auto t0 = clk::now();
    capture_sides(mac_copy);
    auto t1 = clk::now();
    if (g_hi_captured && !mac_copy) {
        host::present(true);   /* what the CopyBits to the screen would have triggered */
        g_mac_stale = true;
    } else {
        fn_01041A24_orig(c);
        g_mac_stale = false;
    }
    auto t2 = clk::now();
    if (g_hi_captured) {   /* PT_LOG=gfx: what high resolution costs besides drawing */
        static double cap = 0, copy = 0;
        static int n = 0;
        cap += std::chrono::duration<double, std::milli>(t1 - t0).count();
        copy += std::chrono::duration<double, std::milli>(t2 - t1).count();
        if (++n == 600) {
            double mac = 0, conv = 0, upload = 0, pres = 0;
            host::hires_stats(mac, conv, upload, pres);
            logf(LOG_GFX,
                 "hires: capture %.2f ms, update_screen %.2f ms = shrunk copy (1 frame in %d) %.2f + Mac screen %.2f + "
                 "convert %.2f + upload %.2f + present call %.2f (mean of %d)\n",
                 cap / n, copy / n, kMacCopyEvery, copy / n - (mac + conv + upload + pres), mac, conv, upload, pres, n);
            cap = copy = 0;
            n = 0;
        }
    }
    return 1;
}

namespace {
bool g_paused = false;
std::chrono::steady_clock::time_point g_last_world;   /* when a picture of the world last went up */

/* what pausing looks like: the game only darkened the view (and hid that the mouse is free) */
void draw_paused() {
    static const char *const lines[] = {"Paused", "Esc: carry on     Q: end the game"};
    uint32_t port = wm::front_window();
    if (!port) return;
    uint32_t saved = qd::current_port();
    qd::set_current_port(port);
    st16(port + qd::port::txFont, 0); st16(port + qd::port::txSize, 12); st8(port + qd::port::txFace, 0); st16(port + qd::port::txMode, 1);
    int mid = (int16_t)ld16(kScreenMode) == 0 ? 240 : 160;
    qd::Rect box{(int16_t)(mid - 28), 190, (int16_t)(mid + 28), 450};
    qd::fill_rect_solid(port, box, {0xFFFF, 0xFFFF, 0xFFFF});
    qd::fill_rect_solid(port, {(int16_t)(box.top + 1), (int16_t)(box.left + 1), (int16_t)(box.bottom - 1), (int16_t)(box.right - 1)}, {0, 0, 0});
    for (int i = 0; i < 6; i += 2) st16(port + qd::port::rgbFgColor + i, 0xFFFF);
    for (int i = 0; i < 2; i++) {
        int len = (int)strlen(lines[i]), w = qd::text_width(port, (const uint8_t *)lines[i], len);
        st16(port + qd::port::pnLoc, (uint16_t)(mid - 7 + 22 * i));
        st16(port + qd::port::pnLoc + 2, (uint16_t)(320 - w / 2));
        qd::draw_text(port, (const uint8_t *)lines[i], len);
    }
    for (int i = 0; i < 6; i += 2) st16(port + qd::port::rgbFgColor + i, 0);
    qd::set_current_port(saved);
}
}  // namespace

namespace pt {
/* The game darkened its picture (a pause or a dialog): Smooth Motion must not draw over it. */
bool world_shaded = false;
void world_drawn() {   /* a tick's own picture is going up: play goes on */
    world_shaded = g_paused = false;
    g_last_world = std::chrono::steady_clock::now();
}
}  // namespace pt

extern "C" int pt_hook_darken_world_window(PPCContext *c) {
    uint32_t lr = c->lr;
    refresh_mac_copy(c);
    fn_0103EF64_orig(c);
    shade_sides(false);
    world_shaded = true;
    if (lr == 0x0100D5A0) {   /* pause_game */
        g_paused = true;
        draw_paused();
    }
    return 1;
}

extern "C" int pt_hook_blackout_world_window(PPCContext *c) {
    refresh_mac_copy(c);
    fn_01040D64_orig(c);
    shade_sides(true);
    return 1;
}

namespace {
bool g_view_dirty = false;   /* the width changed: the game's view needs rebuilding */
}

namespace pt {
void init_widescreen() {
    host::set_sides_live(sides_live);
    host::set_hires_live(hires_live);
    host::set_play_state([] {
        if (game_state() != kGameInProgress) return host::Play::Elsewhere;
        if (g_paused) return host::Play::Paused;
        /* a dialog over the game stops its pictures, and Escape there is the dialog's */
        auto quiet = std::chrono::steady_clock::now() - g_last_world;
        return !world_shaded && quiet < std::chrono::milliseconds(250) ? host::Play::Playing : host::Play::Elsewhere;
    });
    if (hires_h()) logf(LOG_GFX, "hires: 3D view %d lines tall in Full Screen\n", hires_h());
}

/* Preferences > Graphics > Widescreen */
bool widescreen_enabled() {
    const char *v = option("PT_WIDESCREEN");
    return !(v && (strcmp(v, "0") == 0 || strcmp(v, "off") == 0));
}
void set_widescreen(bool on) {
    const char *cur = option("PT_WIDESCREEN");
    std::string keep = cur && widescreen_enabled() ? cur : "auto";   /* keep a chosen shape such as 16:9 */
    set_option("PT_WIDESCREEN", on ? keep.c_str() : "0");
    host::reconfigure_width();
    g_view_dirty = true;
    logf(LOG_GFX, "widescreen %s\n", on ? "on" : "off");
}

/* Preferences > Graphics > Window Size "Full Screen 1080p" / "1440p" / "4K" (dialogs.cpp) */
int hires_lines() { return hires_h(); }
void set_hires_lines(int lines) {
    if (lines <= 480) lines = 0;
    if (lines == hires_h()) return;
    set_option("PT_HIRES", std::to_string(lines).c_str());
    g_hires_h = lines;
    g_hi_captured = false;
    g_view_dirty = true;
    logf(LOG_GFX, "hires %d\n", lines);
}

/* from the main loop (interp.cpp's idle hook): once in a game, let the game's own
 * change_screen_mode rebuild the world GWorld and view at the new width */
void widescreen_update(PPCContext *c) {
    if (!g_view_dirty || game_state() != kGameInProgress) return;
    g_view_dirty = false;
    static uint32_t tv = 0;
    if (!tv) {
        tv = sys_alloc(8);
        st32(tv, 0x0103ECCC);   /* change_screen_mode(struct screen_mode_data *, Boolean redraw) */
        st32(tv + 4, PT_IMAGE_TOC);
    }
    uint32_t args[2] = {kScreenMode, 0};
    guest_call(c, tv, args, 2);
}
}  // namespace pt
