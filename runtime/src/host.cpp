/* SDL2 host layer.
 *
 * Presentation: the guest framebuffer (8/16/32 bpp, Mac pixel formats) is
 * converted through the screen's live colour table every present, so palette
 * animation (fades) shows up immediately. The Mac cursor is composited on top.
 *
 * Input: SDL keys map to Mac virtual key codes (Apple Extended Keyboard).
 * Left Alt is Command, Right Alt / Windows is Option, Ctrl is Control.
 * When the guest hides the cursor (gameplay), the mouse is captured in
 * relative mode and the game's own recentring (RawMouse/CrsrNew) is honoured.
 */
#define SDL_MAIN_HANDLED
#include <SDL.h>

#include <algorithm>
#include <cctype>
#include <intrin.h>
#include <tmmintrin.h>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <deque>
#include <mutex>

#include "pt/host.h"
#include "pt/qd.h"
#include "pt/runtime.h"

namespace pt::host {

const int kAudioRate = 44100;

static SDL_Window *g_win;
static SDL_Renderer *g_ren;
static SDL_Texture *g_tex;
/* Widescreen: the presented frame is g_w x 480, the 640x480 Mac screen in the middle and
 * g_ext columns either side. The sides show the game's widened 3D view (widescreen.cpp
 * fills g_side) while g_sides_live says so, and are black otherwise. */
constexpr int kMaxW = 1280;   /* 2.67:1, past 21:9 monitors (2.39); the renderer allows 4096 columns since the hires patches */
static int g_w = 640, g_ext = 0;
static uint32_t g_rgba[kMaxW * 480];
static uint32_t g_side[480][2 * (kMaxW - 640) / 2 + 2];
static bool (*g_sides_live)() = nullptr;
/* High resolution (widescreen.cpp): the 3D view at full size, presented instead of the
 * g_w x 480 frame while g_hires_live says so. */
static uint32_t g_hires_base = 0;          /* the frame in guest memory (widescreen.cpp's world bitmap) */
static int g_hires_w = 0, g_hires_h = 0, g_hires_rb = 0, g_hires_depth = 0;
static SDL_Texture *g_hires_tex = nullptr;
static int g_hires_tex_w = 0, g_hires_tex_h = 0;
static bool (*g_hires_live)() = nullptr;
/* the last present: just before SDL_RenderPresent, and when it returned (with vsync, a refresh) */
static std::chrono::steady_clock::time_point g_present_begin, g_present_end;
static uint64_t g_last_present = 0;
static std::deque<MacEvent> g_events;
static uint8_t g_keys[16];
static uint8_t g_script_keys[16];   /* held by PT_INPUT (hold/release) */
static int g_mx = 320, g_my = 240;
static std::atomic<int> g_dx_acc{0}, g_dy_acc{0};   /* raw motion since take_mouse_delta (mouse look) */
/* Raw motion over time, for the frames between ticks: a mouse reports at its own rate (125 Hz
 * is common) and a 144 Hz display then gets 0, 1 or 2 reports a frame, so a slow pan jittered.
 * Frames read the motion a report interval in the past, interpolated between reports. */
struct MotionSample {
    std::chrono::steady_clock::time_point t;
    int64_t x, y;   /* raw counts so far */
};
static std::deque<MotionSample> g_motion;
static int64_t g_cum_x = 0, g_cum_y = 0, g_cum_taken_x = 0, g_cum_taken_y = 0;
static double g_motion_iv = 0.008;   /* smoothed time between reports (seconds) */

static void add_motion(int dx, int dy) {
    if (!dx && !dy) return;
    g_dx_acc += dx;
    g_dy_acc += dy;
    g_cum_x += dx;
    g_cum_y += dy;
    auto now = std::chrono::steady_clock::now();
    if (!g_motion.empty()) {
        double iv = std::chrono::duration<double>(now - g_motion.back().t).count();
        if (iv > 0.0002 && iv < 0.05) g_motion_iv += 0.05 * (iv - g_motion_iv);   /* while moving */
    }
    if (!g_motion.empty() && g_motion.back().t == now) {
        g_motion.back().x = g_cum_x;
        g_motion.back().y = g_cum_y;
    } else {
        g_motion.push_back({now, g_cum_x, g_cum_y});
    }
    while (g_motion.size() > 2 && now - g_motion.front().t > std::chrono::milliseconds(250)) g_motion.pop_front();
}
static double g_mouse_div = 1.0;                     /* raw counts per guest pixel (init) */
static bool g_button = false;
static int g_cursor_level = 0;     /* < 0 hidden */
static bool g_obscured = false;
static uint8_t g_cursor[68];
static bool g_have_cursor = false;
static bool g_relative = false;
static AudioFill g_audio_fill = nullptr;
static SDL_AudioDeviceID g_audio = 0;
static std::mutex g_audio_mutex;

static int mac_keycode(SDL_Scancode s) {
    switch (s) {
    case SDL_SCANCODE_A: return 0x00; case SDL_SCANCODE_S: return 0x01; case SDL_SCANCODE_D: return 0x02;
    case SDL_SCANCODE_F: return 0x03; case SDL_SCANCODE_H: return 0x04; case SDL_SCANCODE_G: return 0x05;
    case SDL_SCANCODE_Z: return 0x06; case SDL_SCANCODE_X: return 0x07; case SDL_SCANCODE_C: return 0x08;
    case SDL_SCANCODE_V: return 0x09; case SDL_SCANCODE_B: return 0x0B; case SDL_SCANCODE_Q: return 0x0C;
    case SDL_SCANCODE_W: return 0x0D; case SDL_SCANCODE_E: return 0x0E; case SDL_SCANCODE_R: return 0x0F;
    case SDL_SCANCODE_Y: return 0x10; case SDL_SCANCODE_T: return 0x11; case SDL_SCANCODE_1: return 0x12;
    case SDL_SCANCODE_2: return 0x13; case SDL_SCANCODE_3: return 0x14; case SDL_SCANCODE_4: return 0x15;
    case SDL_SCANCODE_6: return 0x16; case SDL_SCANCODE_5: return 0x17; case SDL_SCANCODE_EQUALS: return 0x18;
    case SDL_SCANCODE_9: return 0x19; case SDL_SCANCODE_7: return 0x1A; case SDL_SCANCODE_MINUS: return 0x1B;
    case SDL_SCANCODE_8: return 0x1C; case SDL_SCANCODE_0: return 0x1D; case SDL_SCANCODE_RIGHTBRACKET: return 0x1E;
    case SDL_SCANCODE_O: return 0x1F; case SDL_SCANCODE_U: return 0x20; case SDL_SCANCODE_LEFTBRACKET: return 0x21;
    case SDL_SCANCODE_I: return 0x22; case SDL_SCANCODE_P: return 0x23; case SDL_SCANCODE_RETURN: return 0x24;
    case SDL_SCANCODE_L: return 0x25; case SDL_SCANCODE_J: return 0x26; case SDL_SCANCODE_APOSTROPHE: return 0x27;
    case SDL_SCANCODE_K: return 0x28; case SDL_SCANCODE_SEMICOLON: return 0x29; case SDL_SCANCODE_BACKSLASH: return 0x2A;
    case SDL_SCANCODE_COMMA: return 0x2B; case SDL_SCANCODE_SLASH: return 0x2C; case SDL_SCANCODE_N: return 0x2D;
    case SDL_SCANCODE_M: return 0x2E; case SDL_SCANCODE_PERIOD: return 0x2F; case SDL_SCANCODE_TAB: return 0x30;
    case SDL_SCANCODE_SPACE: return 0x31; case SDL_SCANCODE_GRAVE: return 0x32; case SDL_SCANCODE_BACKSPACE: return 0x33;
    case SDL_SCANCODE_ESCAPE: return 0x35; case SDL_SCANCODE_LALT: return 0x37; case SDL_SCANCODE_LSHIFT: return 0x38;
    case SDL_SCANCODE_CAPSLOCK: return 0x39; case SDL_SCANCODE_RALT: return 0x3A; case SDL_SCANCODE_LGUI: return 0x3A;
    case SDL_SCANCODE_LCTRL: return 0x3B; case SDL_SCANCODE_RSHIFT: return 0x3C; case SDL_SCANCODE_RCTRL: return 0x3E;
    case SDL_SCANCODE_KP_PERIOD: return 0x41; case SDL_SCANCODE_KP_MULTIPLY: return 0x43; case SDL_SCANCODE_KP_PLUS: return 0x45;
    case SDL_SCANCODE_NUMLOCKCLEAR: return 0x47; case SDL_SCANCODE_KP_DIVIDE: return 0x4B; case SDL_SCANCODE_KP_ENTER: return 0x4C;
    case SDL_SCANCODE_KP_MINUS: return 0x4E; case SDL_SCANCODE_KP_EQUALS: return 0x51; case SDL_SCANCODE_KP_0: return 0x52;
    case SDL_SCANCODE_KP_1: return 0x53; case SDL_SCANCODE_KP_2: return 0x54; case SDL_SCANCODE_KP_3: return 0x55;
    case SDL_SCANCODE_KP_4: return 0x56; case SDL_SCANCODE_KP_5: return 0x57; case SDL_SCANCODE_KP_6: return 0x58;
    case SDL_SCANCODE_KP_7: return 0x59; case SDL_SCANCODE_KP_8: return 0x5B; case SDL_SCANCODE_KP_9: return 0x5C;
    case SDL_SCANCODE_F5: return 0x60; case SDL_SCANCODE_F6: return 0x61; case SDL_SCANCODE_F7: return 0x62;
    case SDL_SCANCODE_F3: return 0x63; case SDL_SCANCODE_F8: return 0x64; case SDL_SCANCODE_F9: return 0x65;
    case SDL_SCANCODE_F11: return 0x67; case SDL_SCANCODE_F13: return 0x69; case SDL_SCANCODE_F14: return 0x6B;
    case SDL_SCANCODE_F10: return 0x6D; case SDL_SCANCODE_F12: return 0x6F; case SDL_SCANCODE_F15: return 0x71;
    case SDL_SCANCODE_INSERT: return 0x72; case SDL_SCANCODE_HOME: return 0x73; case SDL_SCANCODE_PAGEUP: return 0x74;
    case SDL_SCANCODE_DELETE: return 0x75; case SDL_SCANCODE_F4: return 0x76; case SDL_SCANCODE_END: return 0x77;
    case SDL_SCANCODE_F2: return 0x78; case SDL_SCANCODE_PAGEDOWN: return 0x79; case SDL_SCANCODE_F1: return 0x7A;
    case SDL_SCANCODE_LEFT: return 0x7B; case SDL_SCANCODE_RIGHT: return 0x7C; case SDL_SCANCODE_DOWN: return 0x7D;
    case SDL_SCANCODE_UP: return 0x7E;
    default: return -1;
    }
}

static uint8_t mac_char(SDL_Keycode k, int code, bool shift) {
    switch (code) {
    case 0x24: return 0x0D; case 0x4C: return 0x03; case 0x30: return 0x09; case 0x35: return 0x1B;
    case 0x33: return 0x08; case 0x75: return 0x7F; case 0x7B: return 0x1C; case 0x7C: return 0x1D;
    case 0x7E: return 0x1E; case 0x7D: return 0x1F; case 0x73: return 0x01; case 0x77: return 0x04;
    case 0x74: return 0x0B; case 0x79: return 0x0C; case 0x72: return 0x05;
    /* keypad: the Mac types its characters whatever Num Lock says */
    case 0x52: return '0'; case 0x53: return '1'; case 0x54: return '2'; case 0x55: return '3';
    case 0x56: return '4'; case 0x57: return '5'; case 0x58: return '6'; case 0x59: return '7';
    case 0x5B: return '8'; case 0x5C: return '9'; case 0x41: return '.'; case 0x45: return '+';
    case 0x4E: return '-'; case 0x43: return '*'; case 0x4B: return '/'; case 0x51: return '=';
    }
    if (k >= SDLK_a && k <= SDLK_z) return (uint8_t)(shift ? k - 32 : k);
    if (k >= 32 && k < 127) {
        if (!shift) return (uint8_t)k;
        static const char *from = "1234567890-=[]\\;',./`", *to = "!@#$%^&*()_+{}|:\"<>?~";
        const char *p = strchr(from, (char)k);
        return p ? (uint8_t)to[p - from] : (uint8_t)k;
    }
    if (code >= 0x60 && code <= 0x7A) return 0x10;   /* function keys */
    return 0;
}

uint16_t modifiers() {
    uint16_t m = g_button ? 0 : 0x80;   /* btnState is set when the button is UP */
    auto down = [](int k) { return (g_keys[k >> 3] >> (k & 7)) & 1; };
    if (down(0x37)) m |= 0x0100;
    if (down(0x38) || down(0x3C)) m |= 0x0200;
    if (down(0x39)) m |= 0x0400;
    if (down(0x3A) || down(0x3D)) m |= 0x0800;
    if (down(0x3B) || down(0x3E)) m |= 0x1000;
    return m;
}

static void open_audio();

/* widescreen = auto (the monitor's shape; the default), 0 (the original 4:3), or a shape such
 * as 16:9 or 1.6: sets g_w / g_ext */
static void choose_width() {
    double aspect = 0;
    const char *ws = option("PT_WIDESCREEN");
    std::string v = ws ? ws : "auto";
    if (v == "0" || v == "off") aspect = 4.0 / 3;
    else if (size_t colon = v.find(':'); colon != std::string::npos) {
        double a = atof(v.c_str()), b = atof(v.c_str() + colon + 1);
        aspect = a > 0 && b > 0 ? a / b : 0;
    } else if (v != "auto" && v != "1") aspect = atof(v.c_str());
    if (aspect <= 0) {
        SDL_DisplayMode dm;
        aspect = SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.h > 0 ? (double)dm.w / dm.h : 4.0 / 3;
    }
    int w = (int)(480 * aspect + 0.5);
    w = w < 640 ? 640 : w > kMaxW ? kMaxW : w;
    g_ext = (w - 640) / 2;
    g_w = 640 + 2 * g_ext;
    logf(LOG_GFX, "screen: %dx480 (aspect %.3f)\n", g_w, aspect);
}

/* the widescreen option changed (Preferences > Graphics): new width, texture and window */
void reconfigure_width() {
    int old_w = g_w;
    choose_width();
    if (!g_ren || g_w == old_w) return;
    SDL_RenderSetLogicalSize(g_ren, g_w, 480);
    if (g_tex) SDL_DestroyTexture(g_tex);
    g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, g_w, 480);
    std::fill(g_rgba, g_rgba + kMaxW * 480, 0xFF000000u);
    if (!is_fullscreen() && !getenv("PT_NO_FULLSCREEN")) {   /* keep the window's height and scale */
        int ww, wh;
        SDL_GetWindowSize(g_win, &ww, &wh);
        SDL_SetWindowSize(g_win, (int)(wh * (double)g_w / 480 + 0.5), wh);
    }
    present(true);
}

void init() {
    SDL_SetMainReady();
    /* Mouse look takes raw motion: SDL would otherwise scale it by the window's size over the
     * logical 480 lines, so turning got slower the bigger the window. It is scaled once, by the
     * monitor's height over 480, so every window size turns as full screen does. */
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SCALING, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0)
        fatal("SDL_Init: %s", SDL_GetError());
    {
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.h > 480) g_mouse_div = dm.h / 480.0;
    }
    int scale = 2;
    if (const char *s = option("PT_SCALE")) scale = atoi(s) > 0 ? atoi(s) : 2;
    choose_width();
    g_win = SDL_CreateWindow("Prime Target", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, g_w * scale, 480 * scale,
                             SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_HIDDEN);
    if (!g_win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    /* The game owned the whole screen on the Mac and draws its own pointer, so keep the
     * Windows pointer inside the window while it has focus (Alt+Tab leaves). mouse_grab = 0 turns it off. */
    if (const char *g = option("PT_MOUSE_GRAB"); !(g && *g == '0')) SDL_SetWindowMouseGrab(g_win, SDL_TRUE);
    if (const char *f = option("PT_FULLSCREEN"); f && *f == '1') set_fullscreen(true);
    /* vsync: frames (30 or, interpolated, up to the refresh rate) land on refreshes, without
     * tearing or uneven pacing. vsync = 0 turns it off. */
    const char *vs = option("PT_VSYNC");
    uint32_t sync = vs && *vs == '0' ? 0 : SDL_RENDERER_PRESENTVSYNC;
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED | sync);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, sync);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, 0);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    SDL_RenderSetLogicalSize(g_ren, g_w, 480);
    g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, g_w, 480);
    SDL_ShowCursor(SDL_DISABLE);

    open_audio();
    st16(0x0172, 0x80);   /* MBState: up */
}

/* the default output device; again if Windows takes it away (headphones unplugged, device
 * disabled), since the game's synchronous sounds wait on the mixer running */
static void open_audio() {
    if (g_audio) { SDL_CloseAudioDevice(g_audio); g_audio = 0; }
    SDL_AudioSpec want{}, have{};
    want.freq = kAudioRate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = [](void *, Uint8 *stream, int len) {
        std::lock_guard<std::mutex> lk(g_audio_mutex);
        if (g_audio_fill) g_audio_fill((int16_t *)stream, len / 4);
        else memset(stream, 0, len);
        /* PT_AUDIO_DUMP=file.raw: raw 44.1 kHz stereo s16 capture for checking the mixer */
        static FILE *dump = getenv("PT_AUDIO_DUMP") ? fopen(getenv("PT_AUDIO_DUMP"), "wb") : nullptr;
        if (dump) { fwrite(stream, 1, len, dump); fflush(dump); }
    };
    g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (g_audio) SDL_PauseAudioDevice(g_audio, 0);
    else logf(LOG_UNIMPL, "audio device unavailable: %s\n", SDL_GetError());
}

bool audio_running() { return g_audio && SDL_GetAudioDeviceStatus(g_audio) == SDL_AUDIO_PLAYING; }

void set_audio_fill(AudioFill fn) { std::lock_guard<std::mutex> lk(g_audio_mutex); g_audio_fill = fn; }
void lock_audio() { g_audio_mutex.lock(); }
void unlock_audio() { g_audio_mutex.unlock(); }

void post_event(const MacEvent &e) {
    if (g_events.size() < 64) g_events.push_back(e);
}

static Play (*g_play)() = nullptr;
void set_play_state(Play (*fn)()) { g_play = fn; }

/* Escape pauses the game and carries on; while it is paused Q ends it, asking first. Both are the
 * game's own Command keys (Pause P, Quit Q). Elsewhere (menus, dialogs, movies) they are plain. */
static bool pause_key(int code) {
    Play s = g_play ? g_play() : Play::Elsewhere;
    bool q = code == 0x0C && s == Play::Paused;
    if (!(code == 0x35 && s != Play::Elsewhere) && !q) return false;
    post_event({3, q ? 0x0Cu << 8 | 'q' : 0x23u << 8 | 'p', ticks(), (int16_t)g_my, (int16_t)g_mx, (uint16_t)(modifiers() | 0x0100)});
    return true;
}

static void key_event(const SDL_KeyboardEvent &k, bool down) {
    int code = mac_keycode(k.keysym.scancode);
    if (code < 0) return;
    if (down && !k.repeat && !(modifiers() & 0x0100) && pause_key(code)) return;
    bool was = (g_keys[code >> 3] >> (code & 7)) & 1;
    if (down) g_keys[code >> 3] |= (uint8_t)(1 << (code & 7));
    else g_keys[code >> 3] &= (uint8_t)~(1 << (code & 7));
    if (code >= 0x37 && code <= 0x3E) return;   /* modifiers alone generate no events */
    bool shift = (modifiers() & 0x0200) != 0;
    uint8_t ch = mac_char(k.keysym.sym, code, shift);
    MacEvent e{};
    e.what = down ? (was || k.repeat ? 5 : 3) : 4;   /* autoKey, keyDown, keyUp */
    e.message = (uint32_t)code << 8 | ch;
    e.when = ticks();
    e.v = (int16_t)g_my;
    e.h = (int16_t)g_mx;
    e.modifiers = modifiers();
    post_event(e);
}

static void set_relative(bool on) {
    if (on == g_relative) return;
    g_relative = on;
    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
    logf(LOG_EVT, "relative mouse %s\n", on ? "on" : "off");
}

/* SDL's renderer already rewrites mouse event coordinates into the g_w x 480 logical
 * space (SDL_RenderSetLogicalSize); the Mac screen starts g_ext columns in */
static void window_to_guest(int wx, int wy, int &gx, int &gy) {
    gx = wx - g_ext;
    gy = wy;
}

/* PT_INPUT="t_ms action args; ...": scripted input for automated testing.
 * actions: move X Y | click X Y | down | up | key NAME (return, esc, space, up, down, left, right, tab, or a letter) */
struct Scripted { uint64_t t; std::string op; int a, b; std::string key; };
static std::vector<Scripted> g_script;
static size_t g_script_pos = 0;
static void load_script() {
    const char *env = getenv("PT_INPUT");
    if (!env) return;
    std::string s(env);
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find(';', p);
        std::string item = s.substr(p, e == std::string::npos ? std::string::npos : e - p);
        Scripted x{0, "", 0, 0, ""};
        char op[32] = {0}, key[32] = {0};
        unsigned long long t = 0;
        int n = sscanf(item.c_str(), " %llu %31s %d %d", &t, op, &x.a, &x.b);
        if (n >= 2) {
            x.t = t; x.op = op;
            if (x.op == "key" || x.op == "hold" || x.op == "release") { sscanf(item.c_str(), " %*llu %*s %31s", key); x.key = key; }
            g_script.push_back(x);
        }
        if (e == std::string::npos) break;
        p = e + 1;
    }
}
static int key_code_named(const std::string &k) {
    static const struct { const char *n; int c; uint8_t ch; } t[] = {
        {"return", 0x24, 0x0D}, {"esc", 0x35, 0x1B}, {"space", 0x31, ' '}, {"tab", 0x30, 9},
        {"up", 0x7E, 0x1E}, {"down", 0x7D, 0x1F}, {"left", 0x7B, 0x1C}, {"right", 0x7C, 0x1D}};
    for (auto &x : t) if (k == x.n) return x.c << 8 | x.ch;
    if (k.size() == 3 && k[0] == 'k' && k[1] == 'p' && k[2] >= '0' && k[2] <= '9') {
        static const int kp[10] = {0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5B, 0x5C};
        return kp[k[2] - '0'] << 8 | k[2];
    }
    if (k.size() >= 2 && k[0] == 'f' && isdigit((unsigned char)k[1])) {   /* f1..f12 */
        static const int fk[12] = {0x7A, 0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6D, 0x67, 0x6F};
        int n = atoi(k.c_str() + 1);
        if (n >= 1 && n <= 12) return fk[n - 1] << 8 | 0x10;
    }
    if (k == "shift") return 0x38 << 8;
    if (k == "ctrl") return 0x3B << 8;
    if (k == "option") return 0x3A << 8;
    if (k == "cmd") return 0x37 << 8;
    static const char *letters = "asdfhgzxcv?bqweryt123465=97-80]ou[ip?lj'k;\\,/nm.";   /* Mac key codes 0x00.. */
    if (k.size() == 1) { const char *p = strchr(letters, k[0]); if (p) return (int)(p - letters) << 8 | k[0]; }
    return -1;
}
static void run_script() {
    static bool loaded = false;
    if (!loaded) { loaded = true; load_script(); }
    uint64_t now = SDL_GetTicks64();
    while (g_script_pos < g_script.size() && g_script[g_script_pos].t <= now) {
        Scripted &x = g_script[g_script_pos++];
        if (x.op == "move" || x.op == "click") {
            add_motion((int)lround((x.a - g_mx) * g_mouse_div), (int)lround((x.b - g_my) * g_mouse_div));
            g_mx = x.a;
            g_my = x.b;
        }
        if (x.op == "raw") {     /* raw mouse counts, as a real mouse sends them */
            add_motion(x.a, x.b);
        }
        if (x.op == "nudge") {   /* relative motion in guest pixels, as raw mouse counts */
            add_motion((int)lround(x.a * g_mouse_div), (int)lround(x.b * g_mouse_div));
        }
        if (x.op == "click" || x.op == "down") { g_button = true; post_event({1, 0, ticks(), (int16_t)g_my, (int16_t)g_mx, modifiers()}); }
        if (x.op == "click" || x.op == "up") {
            if (x.op == "click") { g_button = false; post_event({2, 0, ticks(), (int16_t)g_my, (int16_t)g_mx, modifiers()}); }
            else { g_button = false; post_event({2, 0, ticks(), (int16_t)g_my, (int16_t)g_mx, modifiers()}); }
        }
        if (x.op == "hold" || x.op == "release") {
            int kc = key_code_named(x.key);
            if (kc >= 0) {
                int code = kc >> 8;
                if (x.op == "hold") g_keys[code >> 3] |= (uint8_t)(1 << (code & 7));
                else g_keys[code >> 3] &= (uint8_t)~(1 << (code & 7));
                if (x.op == "hold") g_script_keys[code >> 3] |= (uint8_t)(1 << (code & 7));
                else g_script_keys[code >> 3] &= (uint8_t)~(1 << (code & 7));
            }
        }
        if (x.op == "key") {
            int kc = key_code_named(x.key);
            if (kc >= 0 && !(!(modifiers() & 0x0100) && pause_key(kc >> 8))) {
                post_event({3, (uint32_t)kc, ticks(), (int16_t)g_my, (int16_t)g_mx, modifiers()});
                post_event({4, (uint32_t)kc, ticks(), (int16_t)g_my, (int16_t)g_mx, modifiers()});
            }
        }
    }
}

void pump() {
    /* The game recentres the mouse by writing RawMouse/MTemp and setting CrsrNew. Apply that
     * before this pump's motion, so movement since the game last looked adds to the new centre
     * rather than being thrown away (mouse control felt jerky). */
    if (g_mem[0x08CE]) {
        g_my = (int16_t)ld16(0x082C);
        g_mx = (int16_t)ld16(0x082E);
        g_mem[0x08CE] = 0;
    }
    run_script();
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_QUIT: {
            /* behave like Command-Q */
            MacEvent e{3, 0x0C << 8 | 'q', ticks(), (int16_t)g_my, (int16_t)g_mx, (uint16_t)(modifiers() | 0x0100)};
            post_event(e);
            static int quits = 0;
            if (++quits >= 2) { SDL_Quit(); std::_Exit(0); }
            break;
        }
        case SDL_KEYDOWN:
            if (ev.key.keysym.sym == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT)) {
                set_fullscreen(!is_fullscreen());
                break;
            }
            key_event(ev.key, true);
            break;
        case SDL_KEYUP: key_event(ev.key, false); break;
        case SDL_MOUSEMOTION:
            add_motion(ev.motion.xrel, ev.motion.yrel);
            if (g_relative) { g_mx += ev.motion.xrel; g_my += ev.motion.yrel; }
            else window_to_guest(ev.motion.x, ev.motion.y, g_mx, g_my);
            g_obscured = false;
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: {
            if (ev.button.button != SDL_BUTTON_LEFT) break;
            if (!g_relative) window_to_guest(ev.button.x, ev.button.y, g_mx, g_my);
            g_button = ev.type == SDL_MOUSEBUTTONDOWN;
            MacEvent e{(uint16_t)(g_button ? 1 : 2), 0, ticks(), (int16_t)g_my, (int16_t)g_mx, modifiers()};
            post_event(e);
            break;
        }
        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                memcpy(g_keys, g_script_keys, sizeof g_keys);   /* PT_INPUT's held keys stay held */
                g_button = false;
                set_relative(false);
            }
            break;
        case SDL_AUDIODEVICEREMOVED:
            if (!ev.adevice.iscapture && ev.adevice.which == g_audio) {
                logf(LOG_SND, "audio device removed; reopening the default\n");
                open_audio();
            }
            break;
        }
    }
    if (!g_relative) {
        g_mx = g_mx < 0 ? 0 : g_mx > 639 ? 639 : g_mx;
        g_my = g_my < 0 ? 0 : g_my > 479 ? 479 : g_my;
    }
    bool want_rel = g_cursor_level < 0 && (SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS);
    set_relative(want_rel);
    /* low-memory mirrors */
    st32(0x016A, ticks());                             /* Ticks */
    memcpy(g_mem + 0x0174, g_keys, 16);                /* KeyMap */
    st16(0x0172, g_button ? 0x00 : 0x80);              /* MBState */
    st16(0x0830, (uint16_t)g_my); st16(0x0832, (uint16_t)g_mx);   /* Mouse */
    if (!g_mem[0x08CE]) { st16(0x082C, (uint16_t)g_my); st16(0x082E, (uint16_t)g_mx); st16(0x0828, (uint16_t)g_my); st16(0x082A, (uint16_t)g_mx); }
    present(false);
}

bool next_event(uint16_t mask, MacEvent &out, bool remove) {
    for (auto it = g_events.begin(); it != g_events.end(); ++it) {
        if (mask & (1u << it->what)) {
            out = *it;
            if (remove) g_events.erase(it);
            return true;
        }
    }
    return false;
}
void flush_events(uint16_t mask) {
    for (auto it = g_events.begin(); it != g_events.end();)
        if (mask & (1u << it->what)) it = g_events.erase(it);
        else ++it;
}
void key_map(uint8_t out[16]) { memcpy(out, g_keys, 16); }
void mouse_global(int16_t &v, int16_t &h) { v = (int16_t)g_my; h = (int16_t)g_mx; }
bool mouse_down() { return g_button; }
/* raw counts to guest pixels (see init), keeping the remainder for next time */
static double g_rem_x = 0, g_rem_y = 0;
void take_mouse_delta(int &dx, int &dy) {
    g_cum_taken_x = g_cum_x;
    g_cum_taken_y = g_cum_y;
    double x = g_dx_acc.exchange(0) / g_mouse_div + g_rem_x, y = g_dy_acc.exchange(0) / g_mouse_div + g_rem_y;
    dx = (int)x;
    dy = (int)y;
    g_rem_x = x - dx;
    g_rem_y = y - dy;
}
void peek_mouse_delta(int &dx, int &dy) {
    dx = (int)(g_dx_acc.load() / g_mouse_div + g_rem_x);
    dy = (int)(g_dy_acc.load() / g_mouse_div + g_rem_y);
}
/* the same, unrounded (what take_mouse_delta would hand out plus the remainder it would keep),
 * as the motion stood a report interval ago, between the reports either side */
void peek_mouse_delta_exact(double &dx, double &dy) {
    double cx = (double)g_cum_x, cy = (double)g_cum_y;
    if (g_motion.size() >= 2) {
        double delay = std::min(std::max(g_motion_iv, 0.001), 0.012);
        auto at = std::chrono::steady_clock::now() - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                          std::chrono::duration<double>(delay));
        size_t i = g_motion.size();
        while (i > 0 && g_motion[i - 1].t > at) i--;   /* g_motion[i - 1] is the last report by `at` */
        if (i == 0) {
            cx = (double)g_motion.front().x;
            cy = (double)g_motion.front().y;
        } else if (i < g_motion.size()) {
            const MotionSample &a = g_motion[i - 1], &b = g_motion[i];
            /* after a rest, motion starts a report interval before its first report, not at the last one */
            auto from = std::max(a.t, b.t - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                std::chrono::duration<double>(g_motion_iv * 1.5)));
            double span = std::chrono::duration<double>(b.t - from).count();
            double f = span > 0 ? std::chrono::duration<double>(at - from).count() / span : 1.0;
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            cx = a.x + (b.x - a.x) * f;
            cy = a.y + (b.y - a.y) * f;
        } else {
            cx = (double)g_motion.back().x;
            cy = (double)g_motion.back().y;
        }
    }
    dx = (cx - (double)g_cum_taken_x) / g_mouse_div + g_rem_x;
    dy = (cy - (double)g_cum_taken_y) / g_mouse_div + g_rem_y;
}
static bool g_fake_fullscreen = false;   /* PT_NO_FULLSCREEN (tests): decisions only */
bool is_fullscreen() {
    if (getenv("PT_NO_FULLSCREEN")) return g_fake_fullscreen;
    return g_win && (SDL_GetWindowFlags(g_win) & SDL_WINDOW_FULLSCREEN_DESKTOP);
}
/* The window stays hidden until the game sets its screen up, a moment after starting, and by then
 * its Window Size is known: a full-screen game covers the monitor from the first picture on (the
 * intro movie used to run in a window). present() shows it anyway if that doesn't come. */
void screen_ready(bool full) {
    if (!g_win) return;
    if (full) set_fullscreen(true);
    SDL_ShowWindow(g_win);
    SDL_RaiseWindow(g_win);
}
static uint64_t g_movie_until = 0;
void movie_shown() { g_movie_until = SDL_GetTicks64() + 400; }

void set_fullscreen(bool on) {
    if (!g_win || on == is_fullscreen()) return;
    logf(LOG_GFX, "window: %s\n", on ? "full screen" : "windowed");
    if (getenv("PT_NO_FULLSCREEN")) { g_fake_fullscreen = on; return; }
    SDL_SetWindowFullscreen(g_win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}
int side_width() { return g_ext; }
uint32_t *side_row(int y) { return y >= 0 && y < 480 ? g_side[y] : nullptr; }
void set_sides_live(bool (*fn)()) { g_sides_live = fn; }
void set_hires_source(uint32_t base, int w, int h, int row_bytes, int depth) {
    g_hires_base = base;
    g_hires_w = w;
    g_hires_h = h;
    g_hires_rb = row_bytes;
    g_hires_depth = depth;
}

static bool have_ssse3() {
    static const bool yes = [] {
        int r[4];
        __cpuid(r, 1);
        return (r[2] & (1 << 9)) != 0;
    }();
    return yes;
}

/* The high-resolution frame, read from the game's world bitmap as it is now, through the
 * display's colours now (the screen's colour table at 8 bits, the driver's ramps, which fade,
 * at 16 and 32), into rows of ARGB `pitch` bytes apart. At 32 bits with no fade running the
 * ramps change nothing: the guest's big-endian xRGB pixels just swap to ARGB (16 at a time). */
static void convert_pixels(const uint8_t *src, int w, int h, int rb, int depth, uint8_t *out, int pitch) {
    if (depth == 8) {
        auto pal = qd::screen_palette();
        uint32_t lut[256];
        for (int i = 0; i < 256; i++) {
            qd::RGB c = i < (int)pal.size() ? pal[i] : qd::RGB{0, 0, 0};
            lut[i] = 0xFF000000u | (uint32_t)(c.r >> 8) << 16 | (uint32_t)(c.g >> 8) << 8 | (c.b >> 8);
        }
        for (int y = 0; y < h; y++) {
            const uint8_t *p = src + (size_t)y * rb;
            uint32_t *o = (uint32_t *)(out + (size_t)y * pitch);
            for (int x = 0; x < w; x++) o[x] = lut[p[x]];
        }
        return;
    }
    uint8_t mr[256], mg[256], mb[256];
    qd::direct_maps(depth, mr, mg, mb);
    if (depth == 16) {
        static uint32_t lut[32768];
        for (uint32_t v = 0; v < 32768; v++)
            lut[v] = 0xFF000000u | (uint32_t)mr[(v >> 10) & 31] << 16 | (uint32_t)mg[(v >> 5) & 31] << 8 | mb[v & 31];
        for (int y = 0; y < h; y++) {
            const uint8_t *p = src + (size_t)y * rb;
            uint32_t *o = (uint32_t *)(out + (size_t)y * pitch);
            for (int x = 0; x < w; x++) o[x] = lut[((uint32_t)p[2 * x] << 8 | p[2 * x + 1]) & 0x7FFF];
        }
        return;
    }
    bool identity = true;
    for (int i = 0; i < 256 && identity; i++) identity = mr[i] == i && mg[i] == i && mb[i] == i;
    if (identity && have_ssse3()) {
        const __m128i swap = _mm_setr_epi8(3, 2, 1, -1, 7, 6, 5, -1, 11, 10, 9, -1, 15, 14, 13, -1);
        const __m128i alpha = _mm_set1_epi32((int)0xFF000000u);
        for (int y = 0; y < h; y++) {
            const uint8_t *p = src + (size_t)y * rb;
            uint8_t *o = out + (size_t)y * pitch;
            int x = 0;
            for (; x + 4 <= w; x += 4) {
                __m128i v = _mm_loadu_si128((const __m128i *)(p + 4 * x));
                _mm_storeu_si128((__m128i *)(o + 4 * x), _mm_or_si128(_mm_shuffle_epi8(v, swap), alpha));
            }
            for (; x < w; x++) ((uint32_t *)o)[x] = 0xFF000000u | (uint32_t)p[4 * x + 1] << 16 | (uint32_t)p[4 * x + 2] << 8 | p[4 * x + 3];
        }
        return;
    }
    for (int y = 0; y < h; y++) {
        const uint8_t *p = src + (size_t)y * rb;
        uint32_t *o = (uint32_t *)(out + (size_t)y * pitch);
        for (int x = 0; x < w; x++, p += 4) o[x] = 0xFF000000u | (uint32_t)mr[p[1]] << 16 | (uint32_t)mg[p[2]] << 8 | mb[p[3]];
    }
}
static void convert_hires(uint8_t *out, int pitch) {
    convert_pixels(g_mem + g_hires_base, g_hires_w, g_hires_h, g_hires_rb, g_hires_depth, out, pitch);
}
void set_hires_live(bool (*fn)()) { g_hires_live = fn; }

/* ---------- the control panel over the full-screen view ---------- */
static const uint8_t *g_hud = nullptr, *g_hud_alpha = nullptr;
static int g_hud_rb = 0, g_hud_depth = 0;
static bool (*g_hud_live)() = nullptr;
static bool g_hold = false;
void set_hud(const uint8_t *pixels, int row_bytes, int depth, const uint8_t *alpha) {
    g_hud = pixels;
    g_hud_rb = row_bytes;
    g_hud_depth = depth;
    g_hud_alpha = alpha;
}
void set_hud_live(bool (*fn)()) { g_hud_live = fn; }
static bool g_hud_item = false;
void set_hud_item(bool shown) { g_hud_item = shown; }
void hold_present(bool on) { g_hold = on; }

/* The figure and weapon left of its middle go in the left corner, and the right half (the other
 * figure, name, access cards) in the right one. The box for the selected inventory item, the
 * panel's left end, comes after the weapon, and only while there is an item in it. It is enlarged in whole steps first and then brought to its
 * size smoothly, which keeps the small lettering even and sharp. */
static void draw_hud() {
    constexpr int kItem = 170, kSplit = 404, kUp = 3;
    if (!g_hud || !g_hud_live || !g_hud_live()) return;
    static SDL_Texture *panel = nullptr, *big = nullptr;
    if (!panel) {
        panel = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, kHudW, kHudH);
        big = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, kHudW * kUp, kHudH * kUp);
        if (panel) { SDL_SetTextureBlendMode(panel, SDL_BLENDMODE_NONE); SDL_SetTextureScaleMode(panel, SDL_ScaleModeNearest); }
        if (big) { SDL_SetTextureBlendMode(big, SDL_BLENDMODE_BLEND); SDL_SetTextureScaleMode(big, SDL_ScaleModeLinear); }
    }
    if (!panel) return;
    static uint32_t px[kHudW * kHudH];
    convert_pixels(g_hud, kHudW, kHudH, g_hud_rb, g_hud_depth, (uint8_t *)px, kHudW * 4);
    for (int i = 0; i < kHudW * kHudH; i++) px[i] = (px[i] & 0xFFFFFFu) | (uint32_t)g_hud_alpha[i] << 24;
    SDL_UpdateTexture(panel, nullptr, px, kHudW * 4);
    SDL_Texture *from = panel;
    int up = 1;
    if (big && SDL_SetRenderTarget(g_ren, big) == 0) {
        SDL_RenderCopy(g_ren, panel, nullptr, nullptr);
        SDL_SetRenderTarget(g_ren, nullptr);
        from = big;
        up = kUp;
    } else {
        SDL_SetTextureBlendMode(panel, SDL_BLENDMODE_BLEND);
    }
    uint8_t lit = world_shaded ? 110 : 255;   /* paused: as dark as the view */
    SDL_SetTextureColorMod(from, lit, lit, lit);
    /* on a 4:3 screen, no bigger than leaves the weapon in hand clear */
    float s = std::min((float)hud_scale(), (g_w / 2 - 55) / (float)kSplit), h = kHudH * s;
    SDL_Rect i{0, 0, kItem * up, kHudH * up}, l{kItem * up, 0, (kSplit - kItem) * up, kHudH * up}, r{kSplit * up, 0, (kHudW - kSplit) * up, kHudH * up};
    SDL_FRect dl{0, 480 - h, (kSplit - kItem) * s, h}, di{dl.w, 480 - h, kItem * s, h}, dr{g_w - (kHudW - kSplit) * s, 480 - h, (kHudW - kSplit) * s, h};
    SDL_RenderCopyF(g_ren, from, &l, &dl);
    if (g_hud_item) SDL_RenderCopyF(g_ren, from, &i, &di);
    SDL_RenderCopyF(g_ren, from, &r, &dr);
}
void last_present(std::chrono::steady_clock::time_point &begin, std::chrono::steady_clock::time_point &end) {
    begin = g_present_begin;
    end = g_present_end;
}
bool vsync_on() {
    const char *vs = option("PT_VSYNC");
    return !(vs && *vs == '0');
}
int refresh_rate() {
    SDL_DisplayMode m;
    int d = g_win ? SDL_GetWindowDisplayIndex(g_win) : 0;
    return SDL_GetCurrentDisplayMode(d < 0 ? 0 : d, &m) == 0 && m.refresh_rate > 0 ? m.refresh_rate : 60;
}

void set_cursor(const uint8_t data[68]) { memcpy(g_cursor, data, 68); g_have_cursor = true; }
void hide_cursor() { g_cursor_level--; }
void show_cursor() { if (g_cursor_level < 0) g_cursor_level++; }
void init_cursor() { g_cursor_level = 0; g_obscured = false; }
void obscure_cursor() { g_obscured = true; }

/* PT_LOG=gfx: where a high-resolution present's time goes (ms, summed; hires_stats reads them) */
static double g_st_mac = 0, g_st_conv = 0, g_st_upload = 0, g_st_present = 0;
static int g_st_n = 0;
static double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

void present(bool force) {
    if (g_hold) return;
    uint64_t now = SDL_GetTicks64();
    static uint64_t last_forced = 0;
    if (force) last_forced = now;
    /* While the game is presenting its own frames (gameplay), the routine presents from the
     * event pump would only add vsync waits; they keep menus, dialogs and movies on screen. */
    else if (now - g_last_present < 15 || now - last_forced < 100) return;
    g_last_present = now;
    if (now > 5000 && (SDL_GetWindowFlags(g_win) & SDL_WINDOW_HIDDEN)) SDL_ShowWindow(g_win);
    auto st0 = std::chrono::steady_clock::now();
    qd::Screen sc = qd::screen();
    const uint8_t *fb = g_mem + sc.base;
    /* the full-size 3D view replaces the Mac screen, its sides and the (hidden) cursor */
    const bool hi = g_hires_live && g_hires_w > 0 && g_hires_base && g_hires_live();
    if (!hi) {
    if (sc.depth == 8) {
        auto pal = qd::screen_palette();
        uint32_t lut[256];
        for (int i = 0; i < 256; i++) {
            qd::RGB c = i < (int)pal.size() ? pal[i] : qd::RGB{0, 0, 0};
            lut[i] = 0xFF000000u | (uint32_t)(c.r >> 8) << 16 | (uint32_t)(c.g >> 8) << 8 | (c.b >> 8);
        }
        for (int y = 0; y < 480; y++)
            for (int x = 0; x < 640; x++) g_rgba[y * g_w + g_ext + x] = lut[fb[y * sc.row_bytes + x]];
    } else if (sc.depth == 16) {
        uint8_t mr[256], mg[256], mb[256];   /* through the driver's ramp, as the Mac's display did */
        qd::direct_maps(16, mr, mg, mb);
        for (int y = 0; y < 480; y++)
            for (int x = 0; x < 640; x++) {
                uint32_t v = (uint32_t)fb[y * sc.row_bytes + 2 * x] << 8 | fb[y * sc.row_bytes + 2 * x + 1];
                g_rgba[y * g_w + g_ext + x] = 0xFF000000u | (uint32_t)mr[(v >> 10) & 31] << 16 |
                                              (uint32_t)mg[(v >> 5) & 31] << 8 | mb[v & 31];
            }
    } else if (sc.depth == 32) {
        uint8_t mr[256], mg[256], mb[256];
        qd::direct_maps(32, mr, mg, mb);
        for (int y = 0; y < 480; y++)
            for (int x = 0; x < 640; x++) {
                const uint8_t *p = fb + y * sc.row_bytes + 4 * x;
                g_rgba[y * g_w + g_ext + x] = 0xFF000000u | (uint32_t)mr[p[1]] << 16 | (uint32_t)mg[p[2]] << 8 | mb[p[3]];
            }
    } else {
        for (int y = 0; y < 480; y++)
            for (int x = 0; x < 640; x++) {
                int bit = (fb[y * sc.row_bytes + (x * sc.depth >> 3)] >> (8 - sc.depth - (x * sc.depth & 7))) & ((1 << sc.depth) - 1);
                g_rgba[y * g_w + g_ext + x] = bit ? 0xFF000000u : 0xFFFFFFFFu;
            }
    }
    /* the widescreen sides: the game's widened 3D view, and elsewhere the game's black as the
     * display shows it now (on a Mac bigger than 640x480 the area round the game was black, and
     * fades such as the red flash when hurt tinted it with everything else) */
    if (g_ext) {
        bool live = g_sides_live && g_sides_live();
        uint32_t bar = qd::display_black_argb();
        for (int y = 0; y < 480; y++) {
            uint32_t *row = g_rgba + y * g_w;
            if (live) {
                memcpy(row, g_side[y], g_ext * 4);
                memcpy(row + g_ext + 640, g_side[y] + g_ext, g_ext * 4);
                for (int x = 0; x < g_ext; x++) {
                    if (!row[x]) row[x] = bar;   /* 0: background (widescreen.cpp) */
                    if (!row[g_ext + 640 + x]) row[g_ext + 640 + x] = bar;
                }
            } else {
                std::fill(row, row + g_ext, bar);
                std::fill(row + g_ext + 640, row + g_w, bar);
            }
        }
    }
    /* composite the Mac cursor */
    if (g_have_cursor && g_cursor_level >= 0 && !g_obscured) {
        int hy = (int16_t)(g_cursor[64] << 8 | g_cursor[65]), hx = (int16_t)(g_cursor[66] << 8 | g_cursor[67]);
        for (int y = 0; y < 16; y++) {
            uint16_t d = (uint16_t)(g_cursor[2 * y] << 8 | g_cursor[2 * y + 1]);
            uint16_t m = (uint16_t)(g_cursor[32 + 2 * y] << 8 | g_cursor[33 + 2 * y]);
            for (int x = 0; x < 16; x++) {
                int px = g_mx - hx + x, py = g_my - hy + y;
                if (px < 0 || px >= 640 || py < 0 || py >= 480) continue;
                bool db = (d >> (15 - x)) & 1, mb = (m >> (15 - x)) & 1;
                uint32_t &o = g_rgba[py * g_w + g_ext + px];
                if (mb) o = db ? 0xFF000000u : 0xFFFFFFFFu;
                else if (db) o ^= 0x00FFFFFFu;
            }
        }
    }
    }   /* !hi */
    /* debugging aids: periodic screenshots and a run-time limit */
    static const char *shot_dir = getenv("PT_SHOT_DIR");
    static const char *run_secs = getenv("PT_RUN_SECONDS");
    static uint64_t last_shot = 0;
    static int shot_n = 0;
    static const uint64_t shot_ms = getenv("PT_SHOT_MS") ? (uint64_t)atoi(getenv("PT_SHOT_MS")) : 2000;
    static const uint64_t shot_from = getenv("PT_SHOT_FROM") ? (uint64_t)atoi(getenv("PT_SHOT_FROM")) : 0;   /* ms */
    static const uint64_t shot_to = getenv("PT_SHOT_TO") ? (uint64_t)atoi(getenv("PT_SHOT_TO")) : UINT64_MAX;
    double st_mac = ms_since(st0);
    if (shot_dir && now >= shot_from && now <= shot_to && now - last_shot >= shot_ms) {
        last_shot = now;
        std::vector<uint32_t> shot;
        if (hi) {
            shot.resize((size_t)g_hires_w * g_hires_h);
            convert_hires((uint8_t *)shot.data(), g_hires_w * 4);
        }
        SDL_Surface *surf = hi ? SDL_CreateRGBSurfaceWithFormatFrom(shot.data(), g_hires_w, g_hires_h, 32, g_hires_w * 4,
                                                                    SDL_PIXELFORMAT_ARGB8888)
                               : SDL_CreateRGBSurfaceWithFormatFrom(g_rgba, g_w, 480, 32, g_w * 4, SDL_PIXELFORMAT_ARGB8888);
        char path[512];
        if (shot_from || shot_to != UINT64_MAX)   /* a window of dense shots: name them by time (ms) */
            snprintf(path, sizeof path, "%s/shot_%03d_%llu.bmp", shot_dir, shot_n++, (unsigned long long)now);
        else
            snprintf(path, sizeof path, "%s/shot_%03d.bmp", shot_dir, shot_n++);
        SDL_SaveBMP(surf, path);
        SDL_FreeSurface(surf);
        if (sc.depth == 8) {
            auto pal = qd::screen_palette();
            unsigned hist[256] = {0};
            for (int y = 0; y < 480; y++)
                for (int x = 0; x < 640; x++) hist[fb[y * sc.row_bytes + x]]++;
            int top = 0;
            for (int i = 1; i < 256; i++) if (hist[i] > hist[top]) top = i;
            unsigned lit = 0;
            for (size_t i = 0; i < pal.size(); i++) if (pal[i].r | pal[i].g | pal[i].b) lit++;
            fprintf(stderr, "[shot %d] most common index %d (%u px) rgb %04X %04X %04X; %u non-black palette entries\n",
                    shot_n - 1, top, hist[top], pal.size() > (size_t)top ? pal[top].r : 0,
                    pal.size() > (size_t)top ? pal[top].g : 0, pal.size() > (size_t)top ? pal[top].b : 0, lit);
        }
    }
    if (run_secs && now > (uint64_t)atoi(run_secs) * 1000) { SDL_Quit(); std::_Exit(0); }
    auto st2 = std::chrono::steady_clock::now();
    double st_conv = 0;
    SDL_RenderClear(g_ren);
    if (hi) {
        if (!g_hires_tex || g_hires_tex_w != g_hires_w || g_hires_tex_h != g_hires_h) {
            if (g_hires_tex) SDL_DestroyTexture(g_hires_tex);
            g_hires_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, g_hires_w, g_hires_h);
            g_hires_tex_w = g_hires_w;
            g_hires_tex_h = g_hires_h;
        }
        void *pixels = nullptr;
        int pitch = 0;
        if (SDL_LockTexture(g_hires_tex, nullptr, &pixels, &pitch) == 0) {   /* convert straight into it */
            convert_hires((uint8_t *)pixels, pitch);
            SDL_UnlockTexture(g_hires_tex);
        }
        st_conv = ms_since(st2);
        SDL_RenderCopy(g_ren, g_hires_tex, nullptr, nullptr);   /* the logical g_w x 480, at the window's pixels */
    } else {
        SDL_UpdateTexture(g_tex, nullptr, g_rgba, g_w * 4);
        SDL_SetTextureScaleMode(g_tex, now < g_movie_until ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
        SDL_RenderCopy(g_ren, g_tex, nullptr, nullptr);
    }
    draw_hud();
    /* PT_SHOT_WINDOW: ... and what the window shows, the control panel over the view included */
    static const bool shot_window = getenv("PT_SHOT_WINDOW") != nullptr;
    if (shot_window && shot_dir && last_shot == now) {
        int ow = 0, oh = 0;
        SDL_GetRendererOutputSize(g_ren, &ow, &oh);
        if (SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, ow, oh, 32, SDL_PIXELFORMAT_ARGB8888)) {
            char path[512];
            snprintf(path, sizeof path, "%s/window_%03d.bmp", shot_dir, shot_n - 1);
            if (SDL_RenderReadPixels(g_ren, nullptr, SDL_PIXELFORMAT_ARGB8888, surf->pixels, surf->pitch) == 0) SDL_SaveBMP(surf, path);
            SDL_FreeSurface(surf);
        }
    }
    g_present_begin = std::chrono::steady_clock::now();
    double st_upload = std::chrono::duration<double, std::milli>(g_present_begin - st2).count() - st_conv;
    SDL_RenderPresent(g_ren);
    g_present_end = std::chrono::steady_clock::now();
    if (hi) {
        g_st_mac += st_mac;
        g_st_conv += st_conv;
        g_st_upload += st_upload;
        g_st_present += std::chrono::duration<double, std::milli>(g_present_end - g_present_begin).count();
        g_st_n++;
    }
}

bool hires_stats(double &mac, double &conv, double &upload, double &pres) {
    if (!g_st_n) return false;
    mac = g_st_mac / g_st_n; conv = g_st_conv / g_st_n; upload = g_st_upload / g_st_n; pres = g_st_present / g_st_n;
    g_st_mac = g_st_conv = g_st_upload = g_st_present = 0;
    g_st_n = 0;
    return true;
}

}  // namespace pt::host
