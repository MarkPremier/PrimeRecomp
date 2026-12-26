/* The control panel over the full-screen view.
 *
 * Window Size "Full Screen" is the game's view without its control panel (health, armour,
 * weapon, ammunition, items, access cards); "100%" has the panel, but black corners beside it
 * on a wide monitor. With Preferences > Graphics > Full Screen HUD (option hud) the panel is
 * laid over the bottom corners of the full-screen view instead, clear of the weapon in hand.
 *
 * The game draws the panel itself, with its own functions, where it always does: at the bottom
 * of the Mac screen. Here that happens with the presents held off and the picture that was
 * there put back afterwards, and the panel's pixels are kept for the host, which shows them in
 * two halves (host.cpp). Black areas let the view show through. In Full Screen the game still
 * marks what changed on the panel but doesn't draw it, so only changes are drawn here too. */
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "image_info.h"
#include "ppc_funcs.h"
#include "pt/host.h"
#include "pt/ppc.h"
#include "pt/qd.h"
#include "pt/runtime.h"

namespace {

using namespace pt;

constexpr uint32_t kScreenMode = 0x011458F4;                       /* +0 size: 0 full screen */
constexpr uint32_t kGameState = PT_IMAGE_TOC - 0x3FB4 + 8;
constexpr int kGameInProgress = 7;
constexpr uint32_t kPanelDirty = PT_IMAGE_TOC - 16406;             /* six flags, then each weapon's */
constexpr uint32_t kPanelRect = PT_IMAGE_TOC - 26324;              /* where draw_panels puts PICT 128 */
constexpr int kTop = 480 - host::kHudH;

std::vector<uint8_t> g_panel;     /* the panel, as the Mac screen's rows */
uint32_t g_panel_rb = 0;
int g_panel_depth = 0;
bool g_valid = false;
int g_on = -1;

bool full_screen() { return (int16_t)ld16(kScreenMode) == 0; }

/* how solid each pixel is: the panel's black is see-through, everything drawn on it isn't.
 * From the pixels' own colours, not the display's, which fades tint. */
void panel_alpha(const qd::Surface &s) {
    static uint8_t alpha[host::kHudW * host::kHudH];
    auto solid = [](int r, int g, int b) { return (uint8_t)std::min(255, 175 + 3 * std::max({r, g, b})); };
    uint8_t lut[256];
    if (g_panel_depth == 8)
        for (int i = 0; i < 256; i++) {
            qd::RGB c = qd::pixel_to_rgb(s, (uint32_t)i);
            lut[i] = solid(c.r >> 8, c.g >> 8, c.b >> 8);
        }
    for (int y = 0; y < host::kHudH; y++) {
        const uint8_t *p = g_panel.data() + (size_t)y * g_panel_rb;
        uint8_t *a = alpha + y * host::kHudW;
        for (int x = 0; x < host::kHudW; x++) {
            if (g_panel_depth == 8) a[x] = lut[p[x]];
            else if (g_panel_depth == 16) {
                int v = p[2 * x] << 8 | p[2 * x + 1];
                a[x] = solid((v >> 10 & 31) << 3, (v >> 5 & 31) << 3, (v & 31) << 3);
            } else a[x] = solid(p[4 * x + 1], p[4 * x + 2], p[4 * x + 3]);
        }
    }
    host::set_hud(g_panel.data(), (int)g_panel_rb, g_panel_depth, alpha);
}

bool item_selected();
void give_test_item();

void draw_panel(PPCContext *c, bool all) {
    qd::Screen sc = qd::screen();
    if (sc.depth != 8 && sc.depth != 16 && sc.depth != 32) { g_valid = false; return; }
    const size_t bytes = (size_t)sc.row_bytes * host::kHudH;
    if (!g_valid || g_panel_depth != sc.depth || g_panel_rb != sc.row_bytes) all = true;
    if (!all) {
        bool dirty = false;
        for (uint32_t i = 0; i < 6; i++) dirty |= ld8(kPanelDirty + i) != 0;
        if (!dirty) return;
    }

    if (all) give_test_item();
    uint32_t gpr[13], lr = c->lr, ctr = c->ctr;
    for (int i = 0; i < 13; i++) gpr[i] = c->r[i];
    c->r[1] -= 64;
    st32(c->r[1], gpr[1]);
    host::hold_present(true);
    uint8_t *screen = g_mem + sc.base + (size_t)sc.row_bytes * kTop;
    std::vector<uint8_t> under(screen, screen + bytes);
    if (!all) memcpy(screen, g_panel.data(), bytes);

    fn_01041D20(c);                               /* _set_port_to_screen_window */
    if (all) {                                    /* as draw_panels does, less its GWorld */
        c->r[3] = 128;
        fn_0100BC40(c);                           /* get_picture_resource_from_images */
        if (uint32_t pict = c->r[3]) {
            qd::draw_picture(pict, {(int16_t)ld16(kPanelRect), (int16_t)ld16(kPanelRect + 2),
                                    (int16_t)ld16(kPanelRect + 4), (int16_t)ld16(kPanelRect + 6)});
            c->r[3] = pict;
            fn_0105EC70(c);                       /* ReleaseResource, as there */
            c->r[2] = gpr[2];
        }
    }
    c->r[3] = all ? 0xFFFFFFFFu : 0;
    fn_0100A890(c);                               /* update_everything */
    fn_01041DBC(c);                               /* _restore_port */

    g_panel.assign(screen, screen + bytes);
    memcpy(screen, under.data(), bytes);
    host::hold_present(false);
    host::set_hud_item(item_selected());
    for (int i = 0; i < 13; i++) c->r[i] = gpr[i];
    c->lr = lr;
    c->ctr = ctr;
    g_panel_depth = sc.depth;
    g_panel_rb = sc.row_bytes;
    g_valid = true;
    panel_alpha(qd::surface_of_port(ld32(ld32(PT_IMAGE_TOC - 31008))));   /* the screen window */
    if (all) logf(LOG_GFX, "hud: panel drawn, %d bits\n", sc.depth);
}

/* the inventory item the player has selected, if any (as update_inventory_panel finds it) */
uint32_t player() { return ld32(ld32(PT_IMAGE_TOC - 31140)) + 436 * ld16(ld32(PT_IMAGE_TOC - 30944)); }
bool item_selected() { return (int16_t)ld16(player() + 234) >= 0; }

/* PT_HUD_ITEM=n (a test): the player has two of item n, and it is selected */
void give_test_item() {
    static const char *v = getenv("PT_HUD_ITEM");
    if (!v) return;
    int n = atoi(v);
    uint32_t items = ld32(PT_IMAGE_TOC - 16268);
    for (int i = 0; i < 40; i++) logf(LOG_GFX, "hud: item %d %.23s\n", i, (const char *)g_mem + items + 68 * i);
    st16(player() + 234, (uint32_t)n);
    st16(player() + 106 + 2 * n, 2);
}

bool hud_live() {
    return g_valid && hud_enabled() && full_screen() && (int16_t)ld16(kGameState) == kGameInProgress;
}

}  // namespace

namespace pt {
bool hud_enabled() {
    if (g_on < 0) {
        const char *v = option("PT_HUD");
        g_on = !(v && *v == '0');
    }
    return g_on != 0;
}
void set_hud_enabled(bool on) {
    g_on = on;
    g_valid = false;
    set_option("PT_HUD", on ? "1" : "0");
    logf(LOG_GFX, "hud %s\n", on ? "on" : "off");
}
double hud_scale() {
    const char *v = option("PT_HUD_SCALE");
    double s = v ? atof(v) : 0;
    return s > 0 ? std::clamp(s, 0.4, 1.0) : 0.75;
}
void init_hud() { host::set_hud_live(hud_live); }
}  // namespace pt

/* draw_interface: the whole panel (a level starts, a game is loaded, the window is redrawn) */
extern "C" int pt_hook_draw_interface(PPCContext *c) {
    if (full_screen() && hud_enabled()) draw_panel(c, true);
    return 0;
}

/* update_interface(ticks): once a tick, what changed; -1: all of it */
extern "C" int pt_hook_update_interface(PPCContext *c) {
    if (full_screen() && hud_enabled()) draw_panel(c, (int16_t)c->r[3] == -1);
    else g_valid = false;
    return 0;
}
