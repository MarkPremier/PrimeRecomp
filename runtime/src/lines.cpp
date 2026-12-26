/* Drawing big polygons on several CPU cores.
 *
 * The texture mapper works a polygon at a time: it fills in tables, one entry per line (rows for
 * floors, ceilings and the sky; columns for walls and sprites), and calls one of its line
 * functions to draw them. The lines of one polygon don't depend on each other, so a big polygon
 * is cut into runs of lines and the game's own function draws each run, on this thread and on
 * helpers. Polygons still go one after another (they overlap), so the picture is the same to the
 * pixel; PT_BENCH checks that. The functions call nothing and take no interrupts (localise in
 * tools/recomp.py, which also sends them here). */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <immintrin.h>

#include "pt/ppc.h"
#include "pt/runtime.h"

namespace {

using namespace pt;

constexpr int kMaxParts = 8;
constexpr int kMinPixels = 24000;      /* smaller polygons are drawn sooner than shared out */
constexpr int kPixelsPerPart = 12000;
constexpr int kMaxLines = 4096;        /* the tables' size (recomp.py's PATCHES) */

struct Job {
    PPCFunc body;
    const PPCContext *c;
    bool columns;
    int smooth;       /* bits a pixel when distant texture is averaged, else 0 */
    int lines;
    uint32_t texture; /* smoothing columns: the texture's first column */
    int from[kMaxParts + 1];
};
Job g_job;

/* the run to draw next: which job (high half), then next part and part count (16 bits each) */
std::atomic<uint64_t> g_state{0};
std::atomic<int> g_done{0}, g_sleeping{0};
std::mutex g_mutex;
std::condition_variable g_wake;
int g_helpers = -1;                    /* threads besides this one; -1: not started */
int g_threads = 0;                     /* as set: 0 automatic, 1 none */
uint32_t g_stack[kMaxParts], g_table[kMaxParts];   /* guest memory for each part */

/* ---------- Smooth Textures ----------
 * The renderer takes one texture pixel per screen pixel. Far away a screen pixel covers many, so
 * distant floors and walls broke up into grain. Here such lines take several samples spread over
 * what the pixel covers and average the shaded colours; a line whose texture isn't finer than the
 * screen shows texture pixels as hard squares: there the four nearest are blended (smooth_close = 0
 * leaves those lines to the game's own function, so everything near looks as before). Textures are
 * square, 128 or 64 pixels a side (some ceilings), one byte a pixel; positions are 32-bit
 * fractions of a side, so they wrap round, and `shift` takes one to whole pixels (25 or 26). */
int g_smooth = -1;
int g_shift = 25;
uint8_t g_across[kMaxLines], g_down[kMaxLines];   /* samples (as powers of two) along and across each line */

bool smooth_on() {
    if (g_smooth < 0) { const char *v = option("PT_SMOOTH_TEXTURES"); g_smooth = !(v && *v == '0'); }
    return g_smooth != 0;
}

int g_close = -1;
bool close_on() {
    if (g_close < 0) { const char *v = option("PT_SMOOTH_CLOSE"); g_close = !(v && *v == '0'); }
    return g_close != 0;
}

/* how many samples (log2, up to `most`) cover a step this big, two to a texture pixel: with one,
 * lines a single texture pixel wide still came out dashed */
int samples(int32_t step, int most) {
    uint32_t a = (step < 0 ? 0u - (uint32_t)step : (uint32_t)step) >> (g_shift - 24);
    int n = 0;
    while (n < most && a > (1u << 23) + (1u << 20)) { a >>= 1; n++; }   /* an eighth over isn't worth it */
    return n;
}

struct Row { uint32_t u, v, du, dv, shade; };
Row row_at(uint32_t table, int i) {
    uint32_t t = table + 20 * (uint32_t)i;
    return {ld32(t), ld32(t + 4), ld32(t + 8), ld32(t + 12), ld32(t + 16)};
}
/* the step from line i to the next one down at the line's first pixel, and its change per pixel */
void row_step(const PPCContext *c, int lines, int i, const Row &r, int32_t &bu, int32_t &bv, int32_t &dbu, int32_t &dbv) {
    int j = i + 1 < lines ? i + 1 : i - 1;
    if (j < 0) { bu = bv = dbu = dbv = 0; return; }
    Row o = row_at(c->r[5], j);
    uint32_t dx = (uint32_t)((int16_t)ld16(c->r[7] + 2 * i) - (int16_t)ld16(c->r[7] + 2 * j));
    bu = (int32_t)(o.u + o.du * dx - r.u); bv = (int32_t)(o.v + o.dv * dx - r.v);
    dbu = (int32_t)(o.du - r.du); dbv = (int32_t)(o.dv - r.dv);
}

/* Columns: where each lies across the texture and the step to the next. The game's table has only
 * whole texture columns, which up close left a wall in upright strips, so the position is worked
 * out again as _pretexture_vertical_polygon_lines does, with its fraction: from the wall's origin
 * (+18, +20) and direction (+24, +26) and the view's half width (+84) and scale (+92). */
uint32_t g_col[kMaxLines];
int32_t g_col_step[kMaxLines];

void place_columns(const PPCContext *c, int n, uint32_t texture) {
    const uint32_t side = 1u << (32 - g_shift), wall = c->r[16], view = ld32(0x01145918), t = c->r[4] + 8;
    auto s16 = [](uint32_t a) { return (double)(int16_t)ld16(a); };
    const double ox = s16(wall + 18), oy = s16(wall + 20), dx = s16(wall + 24), dy = s16(wall + 26);
    const double scale = (int32_t)ld32(view + 92), left = (int16_t)ld16(c->r[4] + 2) - (double)(int32_t)ld32(view + 84);
    auto at = [&](double x, double &den) {   /* in texture pixels, 128 to a world unit */
        den = x * dx - scale * dy;
        return den ? 128 * (scale * oy - x * ox) / den : 0;
    };
    for (int i = 0; i < n; i++) {
        double x = left + i, d0, d, d1, u = at(x, d), u0 = at(x - 0.5, d0), u1 = at(x + 0.5, d1);
        int32_t have = (int32_t)((ld32(t + 16 * i + 4) - texture) >> (32 - g_shift));
        bool good = d0 * d1 > 0 && std::abs(u) < 1e6 && std::abs(u1 - u0) < side / 2;
        if (good) {
            int32_t off = ((int32_t)std::floor(u) - have) & (int32_t)(side - 1);
            good = off <= 1 || off == (int32_t)side - 1;   /* agrees with the game's */
        }
        if (good) {
            g_col[i] = (uint32_t)(int64_t)std::floor(u * (1u << g_shift));
            g_col_step[i] = (int32_t)((u1 - u0) * (1u << g_shift));
        } else {
            int a = std::max(0, i - 1), b = std::min(n - 1, i + 1);
            g_col[i] = ((uint32_t)have << g_shift) + (1u << (g_shift - 1));
            g_col_step[i] = b > a ? (int32_t)((ld32(t + 16 * b + 4) - ld32(t + 16 * a + 4)) << (2 * g_shift - 32)) / (b - a) : 0;
        }
    }
}

/* the samples each line needs; the whole polygon's work in pixels, or 0 to leave it alone */
bool plan(const PPCContext *c, bool columns, int n, uint32_t &texture) {
    bool any = false;
    if (columns) {
        g_shift = (int16_t)ld16(c->r[4]);
        if (g_shift < 24 || g_shift > 28) return false;
        const uint32_t side = 1u << (32 - g_shift);
        /* texture_vertical_polygon has the polygon in r16; its texture bitmap is at +2 */
        uint32_t bitmap = ld32(c->r[16] + 2);
        texture = ld32(bitmap + 26);
        uint32_t t = c->r[4] + 8;
        for (int i = 0; i < n; i++) {
            uint32_t at = ld32(t + 16 * i + 4) - texture;
            if (at >= side * side || (at & (side - 1))) return false;   /* not a plain square texture after all */
        }
        place_columns(c, n, texture);
        for (int i = 0; i < n; i++) {
            g_across[i] = (uint8_t)samples(g_col_step[i], 3);
            g_down[i] = (uint8_t)std::min(samples((int32_t)ld32(t + 16 * i + 12), 5), 6 - g_across[i]);
            any |= g_across[i] || g_down[i];
        }
    } else {
        g_shift = (int)ld32(c->r[2] - 29060);
        if (g_shift < 24 || g_shift > 28 || (int)ld32(c->r[2] - 29064) != 2 * g_shift - 32) return false;
        for (int i = 0; i < n; i++) {
            Row r = row_at(c->r[5], i);
            int32_t bu, bv, dbu, dbv;
            row_step(c, n, i, r, bu, bv, dbu, dbv);
            int len = (int16_t)ld16(c->r[8] + 2 * i) - (int16_t)ld16(c->r[7] + 2 * i), half = len / 2;
            int32_t mu = bu + dbu * half, mv = bv + dbv * half;   /* in the middle: it changes little along the line */
            g_across[i] = (uint8_t)std::max(samples((int32_t)r.du, 3), samples((int32_t)r.dv, 3));
            g_down[i] = (uint8_t)std::min(std::max(samples(mu, 5), samples(mv, 5)), 6 - g_across[i]);
            any |= g_across[i] || g_down[i];
        }
    }
    return any || close_on();
}

/* sums of shaded pixels: at 32 bits two bytes a word, at 16 bits red, green and blue apart */
struct Sums { uint32_t a[kMaxLines], b[kMaxLines]; };
thread_local Sums t_sums;

inline uint32_t spread16(uint16_t be) { uint32_t p = PT_BSWAP16(be); return (p & 0x7C00) << 12 | (p & 0x3E0) << 6 | (p & 31); }

/* one line's samples, each blended from the four texture pixels round it, by its distance to
 * their middles; at 16 bits too the sums are of 8-bit colours, as at 32 */
inline uint32_t wide16(uint16_t be) {   /* to the 32-bit pixel's bytes: x, red, green, blue */
    uint32_t p = PT_BSWAP16(be), r = p >> 10 & 31, g = p >> 5 & 31, b = p & 31;
    return (r << 3 | r >> 2) << 8 | (g << 3 | g >> 2) << 16 | (b << 3 | b >> 2) << 24;
}
template <int Bits>
void add_blended(Sums &s, int n, const uint8_t *shade, const uint8_t *tex, uint32_t u, uint32_t v, uint32_t du, uint32_t dv) {
    const int shift = g_shift, up = 32 - shift;
    const uint32_t mask = (1u << up) - 1, half = 1u << (shift - 1);
    const __m128i zero = _mm_setzero_si128(), round = _mm_set1_epi16(127);
    auto pixel = [&](uint32_t at) {
        if (Bits == 32) { uint32_t p; memcpy(&p, shade + 4 * tex[at], 4); return p; }
        uint16_t p;
        memcpy(&p, shade + 2 * tex[at], 2);
        return wide16(p);
    };
    u -= half;
    v -= half;
    uint32_t last = ~0u;   /* up close, neighbouring pixels lie between the same four */
    __m128i t = zero, b = zero;
    for (int x = 0; x < n; x++, u += du, v += dv) {
        uint32_t u0 = u >> shift, v0 = v >> shift << up;
        int fu = (int)(u >> (shift - 6) & 63), fv = (int)(v >> (shift - 6) & 63);
        if ((v0 | u0) != last) {
            last = v0 | u0;
            uint32_t u1 = (u0 + 1) & mask, v1 = (((v >> shift) + 1) & mask) << up;
            t = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)pixel(v0 | u0)), _mm_cvtsi32_si128((int)pixel(v0 | u1))), zero);
            b = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)pixel(v1 | u0)), _mm_cvtsi32_si128((int)pixel(v1 | u1))), zero);
        }
        __m128i m = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(t, _mm_set1_epi16((short)(64 - fv))), _mm_mullo_epi16(b, _mm_set1_epi16((short)fv))), 4);
        m = _mm_mullo_epi16(m, _mm_unpacklo_epi64(_mm_set1_epi16((short)(64 - fu)), _mm_set1_epi16((short)fu)));
        m = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(m, _mm_srli_si128(m, 8)), round), 8);
        uint32_t p = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(m, m));
        s.a[x] += p & 0x00FF00FF;
        s.b[x] += p >> 8 & 0x00FF00FF;
    }
}
/* lines with one sample a pixel: with more, averaging them hides the squares */
bool blended(int lg) { return close_on() && lg == 0; }
void add_samples(Sums &s, int n, int bits, const uint8_t *shade, const uint8_t *tex, uint32_t u, uint32_t v, uint32_t du, uint32_t dv, bool blend) {
    if (blend) {
        if (bits == 32) add_blended<32>(s, n, shade, tex, u, v, du, dv);
        else add_blended<16>(s, n, shade, tex, u, v, du, dv);
        return;
    }
    const int shift = g_shift, up = 32 - g_shift;
    if (bits == 32) {
        for (int x = 0; x < n; x++, u += du, v += dv) {
            uint32_t p;
            memcpy(&p, shade + 4 * tex[(v >> shift) << up | u >> shift], 4);
            s.a[x] += p & 0x00FF00FF;
            s.b[x] += p >> 8 & 0x00FF00FF;
        }
    } else {
        for (int x = 0; x < n; x++, u += du, v += dv) {
            uint16_t p;
            memcpy(&p, shade + 2 * tex[(v >> shift) << up | u >> shift], 2);
            s.a[x] += spread16(p);
        }
    }
}
void put_blended16(const Sums &s, int n, uint8_t *out, int stride) {
    auto five = [](uint32_t c) { return (c * 31 + 127) / 255; };
    for (int x = 0; x < n; x++, out += stride) {
        uint16_t q = PT_BSWAP16((uint16_t)(five(s.b[x] & 255) << 10 | five(s.a[x] >> 16) << 5 | five(s.b[x] >> 16)));
        memcpy(out, &q, 2);
    }
}

/* the averages of 2^lg samples, to pixels `stride` bytes apart */
void put_means(const Sums &s, int n, int bits, int lg, uint8_t *out, int stride) {
    uint32_t half = lg ? 1u << (lg - 1) : 0;
    if (bits == 32) {
        for (int x = 0; x < n; x++, out += stride) {
            uint32_t p = ((s.a[x] + half * 0x00010001u) >> lg & 0x00FF00FF) | ((s.b[x] + half * 0x00010001u) >> lg & 0x00FF00FF) << 8;
            memcpy(out, &p, 4);
        }
    } else {
        for (int x = 0; x < n; x++, out += stride) {
            uint32_t p = s.a[x] + half * 0x00400801u;
            uint16_t q = PT_BSWAP16((uint16_t)((p >> 22 >> lg & 31) << 10 | (p >> 11 & 0x7FF) >> lg << 5 | (p & 0x7FF) >> lg));
            memcpy(out, &q, 2);
        }
    }
}

void smooth_row(int i, int bits) {
    const PPCContext *c = g_job.c;
    int x0 = (int16_t)ld16(c->r[7] + 2 * i), n = (int16_t)ld16(c->r[8] + 2 * i) - x0;
    if (n <= 0) return;
    Row r = row_at(c->r[5], i);
    int32_t bu, bv, dbu, dbv;
    row_step(c, g_job.lines, i, r, bu, bv, dbu, dbv);
    const uint8_t *shade = g_mem + r.shade, *tex = g_mem + ld32(c->r[3] + 26);
    int la = g_across[i], ld = g_down[i];
    if (bits == 16) ld = std::min(ld, 5 - la);
    const bool blend = blended(la + ld);
    memset(t_sums.a, 0, 4 * (size_t)n);
    memset(t_sums.b, 0, 4 * (size_t)n);
    for (int d = 0; d < 1 << ld; d++) {
        /* offsets from the middle of what the pixel covers, in 1024ths */
        int od = ((2 * d + 1) * 512 >> ld) - 512;
        for (int a = 0; a < 1 << la; a++) {
            int oa = ((2 * a + 1) * 512 >> la) - 512;
            auto mix = [](int32_t s, int o) { return (uint32_t)((int64_t)s * o / 1024); };
            add_samples(t_sums, n, bits, shade, tex, r.u + mix(bu, od) + mix((int32_t)r.du, oa), r.v + mix(bv, od) + mix((int32_t)r.dv, oa),
                        r.du + mix(dbu, od), r.dv + mix(dbv, od), blend);
        }
    }
    uint32_t row = ld32(c->r[4] + 26 + 4 * (c->r[6] + i));
    uint8_t *out = g_mem + row + (uint32_t)x0 * (bits / 8);
    if (blend && bits == 16) put_blended16(t_sums, n, out, 2);
    else put_means(t_sums, n, bits, la + ld, out, bits / 8);
}

void smooth_column(int i, int bits) {
    const PPCContext *c = g_job.c;
    int y0 = (int16_t)ld16(c->r[5] + 2 * i), n = (int16_t)ld16(c->r[6] + 2 * i) - y0;
    if (n <= 0) return;
    uint32_t t = c->r[4] + 8, e = t + 16 * (uint32_t)i;
    const uint8_t *shade = g_mem + ld32(e), *tex = g_mem + g_job.texture;
    int32_t du = g_col_step[i];
    uint32_t col = g_col[i], y = ld32(e + 8), dy = ld32(e + 12);
    int la = g_across[i], ld = g_down[i];
    if (bits == 16) ld = std::min(ld, 5 - la);
    const bool blend = blended(la + ld);
    memset(t_sums.a, 0, 4 * (size_t)n);
    memset(t_sums.b, 0, 4 * (size_t)n);
    for (int a = 0; a < 1 << la; a++) {
        uint32_t u = col + (uint32_t)((int64_t)du * (((2 * a + 1) * 512 >> la) - 512) / 1024);
        for (int d = 0; d < 1 << ld; d++)   /* texture columns are the bitmap's rows */
            add_samples(t_sums, n, bits, shade, tex, y + (uint32_t)((int64_t)(int32_t)dy * (((2 * d + 1) * 512 >> ld) - 512) / 1024), u, dy, 0, blend);
    }
    uint32_t screen = c->r[3];
    int x = (int16_t)ld16(c->r[4] + 2) + i;
    uint8_t *out = g_mem + ld32(screen + 26 + 4 * (uint32_t)y0) + (uint32_t)x * (bits / 8);
    int stride = (int16_t)ld16(screen + 4);
    if (blend && bits == 16) put_blended16(t_sums, n, out, stride);
    else put_means(t_sums, n, bits, la + ld, out, stride);
}

/* one run of lines, as its own call of the line function */
void draw_plain(int part, int from, int n) {
    PPCContext c = *g_job.c;
    c.r[1] = g_stack[part];
    if (g_job.columns) {
        /* (screen, table, y0s, y1s): the table is a header (shift, first column, count) and 16
         * bytes a column; a run needs a header of its own, so its part is copied */
        uint32_t src = c.r[4], dst = g_table[part];
        memcpy(g_mem + dst, g_mem + src, 8);
        st16(dst + 2, (uint32_t)((int16_t)ld16(src + 2) + from));
        st16(dst + 4, (uint32_t)n);
        memcpy(g_mem + dst + 8, g_mem + src + 8 + 16 * from, (size_t)16 * n);
        c.r[4] = dst;
        c.r[5] += 2 * from;
        c.r[6] += 2 * from;
    } else {
        /* (texture, screen, table, y0, x0s, x1s, count): 20 bytes a row */
        c.r[5] += 20 * from;
        c.r[6] += from;
        c.r[7] += 2 * from;
        c.r[8] += 2 * from;
        c.r[9] = (uint32_t)n;
    }
    g_job.body(&c);
}

/* a part of the polygon */
void draw(int part) {
    int from = g_job.from[part], to = g_job.from[part + 1];
    if (!g_job.smooth) {
        if (to > from) draw_plain(part, from, to - from);
        return;
    }
    const bool all = close_on();
    for (int i = from; i < to;) {
        if (all || g_across[i] || g_down[i]) {
            if (g_job.columns) smooth_column(i, g_job.smooth); else smooth_row(i, g_job.smooth);
            i++;
            continue;
        }
        int j = i + 1;
        while (j < to && !g_across[j] && !g_down[j]) j++;
        draw_plain(part, i, j - i);
        i = j;
    }
}

/* take and draw one run of the current job; false when there are none left */
bool take() {
    uint64_t s = g_state.load(std::memory_order_acquire);
    for (;;) {
        uint32_t next = (uint32_t)(s >> 16) & 0xFFFF, parts = (uint32_t)s & 0xFFFF;
        if (next >= parts) return false;
        if (g_state.compare_exchange_weak(s, s + 0x10000, std::memory_order_acq_rel, std::memory_order_acquire)) {
            draw((int)next);   /* the job stays put until every run taken is done */
            g_done.fetch_add(1, std::memory_order_release);
            return true;
        }
    }
}

bool work_waiting() {
    uint64_t s = g_state.load();
    return ((s >> 16) & 0xFFFF) < (s & 0xFFFF);
}

void helper() {
    for (;;) {
        /* polygons come a few microseconds apart while a picture is drawn: look out for the next
         * one briefly, then sleep until there is one */
        bool found = false;
        for (int i = 0; i < 3000 && !found; i++) {
            found = take();
            if (!found) _mm_pause();
        }
        if (found) continue;
        std::unique_lock<std::mutex> lk(g_mutex);
        g_sleeping.fetch_add(1);
        g_wake.wait(lk, work_waiting);
        g_sleeping.fetch_sub(1);
    }
}

void start() {
    int cores = (int)std::thread::hardware_concurrency();
    int n = std::min(kMaxParts, std::max(1, cores / 2));   /* leave room for sound and the system */
    if (const char *v = option("PT_THREADS"); v && atoi(v) > 0) n = std::min(kMaxParts, atoi(v));
    for (int i = 0; i < n; i++) {
        g_stack[i] = sys_alloc(4096, 16) + 4096 - 256;
        g_table[i] = sys_alloc(8 + 16 * kMaxLines, 16);
    }
    g_helpers = n - 1;
    for (int i = 0; i < g_helpers; i++) std::thread(helper).detach();
    logf(LOG_GFX, "drawing on %d threads\n", n);
}

/* Nothing may be drawn outside the picture, whatever the tables say: the rows' addresses come
 * from a table that would be read past its ends, and the pixels go into other memory. A line that
 * reaches out of it is left out. False if the whole polygon is. */
bool keep_inside(PPCContext *c, int columns, int n) {
    uint32_t screen = columns ? c->r[3] : c->r[4], a = columns ? c->r[5] : c->r[7], b = columns ? c->r[6] : c->r[8];
    int width = (int16_t)ld16(screen), height = (int16_t)ld16(screen + 2);
    int first = columns ? (int16_t)ld16(c->r[4] + 2) : (int32_t)c->r[6];
    int bad = 0;
    if (n > 0 && (first < 0 || first + n > (columns ? width : height) || n > kMaxLines)) {
        bad = n;
    } else {
        int limit = columns ? height : width;
        for (int i = 0; i < n; i++) {
            int from = (int16_t)ld16(a + 2 * i), to = (int16_t)ld16(b + 2 * i);
            if (to <= from || (from >= 0 && to <= limit)) continue;
            st16(b + 2 * i, (uint32_t)from);
            bad++;
        }
    }
    static int reported = 0;
    if (bad && reported < 20) {
        reported++;
        logf(LOG_UNIMPL | LOG_GFX, "drawing: %d of %d %s reach outside the %dx%d picture, left out (LR %08X)\n", bad, n,
             columns ? "columns" : "rows", width, height, c->lr);
    }
    return bad < n || n <= 0;
}

}  // namespace

namespace pt {
bool smooth_textures_enabled() { return smooth_on(); }
void set_smooth_textures(bool on) {
    g_smooth = on;
    set_option("PT_SMOOTH_TEXTURES", on ? "1" : "0");
}
void lines_smooth(int on) { g_smooth = on; }
int lines_threads(int n) {
    int was = g_threads;
    if (n >= 0) g_threads = n;
    return was;
}
}  // namespace pt

/* a line function was called. kind: bit 0 columns (walls and sprites; else rows), bits 1 and 2 a
 * solid texture at 32 or 16 bits */
extern "C" void pt_lines(PPCContext *c, PPCFunc body, int kind) {
    int columns = kind & 1;
    if (g_helpers < 0) start();
    int n = columns ? (int16_t)ld16(c->r[4] + 4) : (int32_t)c->r[9];
    if (!keep_inside(c, columns, n)) return;
    int bits = kind & 2 ? 32 : kind & 4 ? 16 : 0;
    uint32_t texture = 0;
    if (n < 1 || n > kMaxLines || !bits || !smooth_on() || !plan(c, columns != 0, n, texture)) bits = 0;
    bool alone = g_helpers == 0 || g_threads == 1 || n < 8 || n > kMaxLines;
    if (alone && !bits) { body(c); return; }

    uint32_t a = columns ? c->r[5] : c->r[7], b = columns ? c->r[6] : c->r[8];
    static int upto[kMaxLines + 1];    /* work before each line, in pixels */
    int total = 0;
    for (int i = 0; i < n; i++) {
        upto[i] = total;
        int len = std::max(0, (int16_t)ld16(b + 2 * i) - (int16_t)ld16(a + 2 * i));
        total += !bits ? len : blended(g_across[i] + g_down[i]) ? 2 * len << (g_across[i] + g_down[i]) : len << (g_across[i] + g_down[i]);
    }
    upto[n] = total;
    int parts = alone || total < kMinPixels ? 1 : std::max(1, std::min({g_helpers + 1, total / kPixelsPerPart, n / 4}));
    if (parts < 2 && !bits) { body(c); return; }

    /* equal shares of the work; columns are drawn in fours from a multiple of four on */
    g_job.body = body;
    g_job.c = c;
    g_job.columns = columns != 0;
    g_job.smooth = bits;
    g_job.lines = n;
    g_job.texture = texture;
    g_job.from[0] = 0;
    int first = columns ? (int16_t)ld16(c->r[4] + 2) : 0;
    for (int p = 1; p < parts; p++) {
        int at = (int)(std::lower_bound(upto, upto + n, (int)((int64_t)total * p / parts)) - upto);
        if (columns) at = ((first + at + 3) & ~3) - first;
        g_job.from[p] = std::min(n, std::max(at, g_job.from[p - 1]));
    }
    g_job.from[parts] = n;
    if (parts == 1) { draw(0); return; }
    g_done.store(0, std::memory_order_relaxed);
    uint64_t job = (g_state.load(std::memory_order_relaxed) >> 32) + 1;
    g_state.store(job << 32 | (uint32_t)parts);
    if (g_sleeping.load() > 0) {
        { std::lock_guard<std::mutex> lk(g_mutex); }
        g_wake.notify_all();
    }
    while (take()) {}
    while (g_done.load(std::memory_order_acquire) < parts) _mm_pause();
}
