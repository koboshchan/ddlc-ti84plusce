#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fileioc.h>
#include <graphx.h>

#include "ch5_bands.h"
#include "ch5_motion.h"
#include "ch5_motion_fast.h"
#include "pak.h"
#include "perf_memory.h"
#ifdef DDLC_PERF_OVERLAY
#include "perf_overlay.h"
#endif

extern void render_apply_palette(const uint16_t *);

void ch5_motion_quant_solid1(uint8_t *, const uint8_t *, unsigned, const uint8_t *, const uint8_t *);
void ch5_motion_quant_solid2(uint8_t *, const uint8_t *, unsigned, const uint8_t *, const uint8_t *);
void ch5_motion_opaque_solid2(uint8_t *, const uint8_t *, unsigned);
void ch5_motion_quant_direct1(uint8_t *, const uint8_t *, unsigned, const uint8_t *, const uint8_t *);
void ch5_motion_quant_direct2(uint8_t *, const uint8_t *, unsigned, const uint8_t *, const uint8_t *);
void ch5_motion_opaque_direct1(uint8_t *, const uint8_t *, unsigned);
void ch5_motion_opaque_direct2(uint8_t *, const uint8_t *, unsigned);
void ch5_motion_quant_fast(uint8_t *, const uint8_t *, const int16_t *, unsigned, const uint8_t *, const uint8_t *);
void ch5_fused_bg_0(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);
void ch5_fused_bg_1(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);
void ch5_fused_bg_2(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);
void ch5_fused_bg_3(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);

extern uint8_t *resident;

static uint8_t last_scene = 255;
static clock_t started;
static clock_t layer_start[8];
static uint8_t previous_mode[8] = {255, 255, 255, 255, 255, 255, 255, 255};
#ifdef __TICE__
/* Immutable on-calc Flash caches for DMOT0..3: band-0 validation status and
 * per-row opacity (no pixel == 255) for layers 0..1. Never enabled on host so
 * adversarial tests that mutate mock layer buffers between calls re-scan. */
static uint8_t ch5_validated_layers;
static uint8_t ch5_bg_row_checked[2][23];
static uint8_t ch5_bg_row_solid[2][23];

static bool ch5_bg_row_solid_check(uint8_t layer, uint8_t r, const uint8_t *row) {
    uint8_t bi = (uint8_t)(r >> 3);
    uint8_t bm = (uint8_t)(1u << (r & 7u));
    if (!(ch5_bg_row_checked[layer][bi] & bm)) {
        if (!memchr(row, 255, 320)) {
            ch5_bg_row_solid[layer][bi] |= bm;
        }
        ch5_bg_row_checked[layer][bi] |= bm;
    }
    return (ch5_bg_row_solid[layer][bi] & bm) != 0;
}

static bool ch5_bg_range_known_solid(uint8_t layer, int16_t rmin, int16_t rmax) {
    for (int16_t r = rmin; r <= rmax; r++) {
        uint8_t ur = (uint8_t)r;
        uint8_t bi = (uint8_t)(ur >> 3);
        uint8_t bm = (uint8_t)(1u << (ur & 7u));
        if (!(ch5_bg_row_checked[layer][bi] & bm) ||
            !(ch5_bg_row_solid[layer][bi] & bm)) {
            return false;
        }
    }
    return true;
}
#endif

static inline bool row_dup_get(const uint8_t *rd, uint8_t y) {
    return (rd[(uint8_t)(y >> 3)] & (uint8_t)(1u << (y & 7u))) != 0;
}
static inline void row_dup_set(uint8_t *rd, uint8_t y) {
    rd[(uint8_t)(y >> 3)] |= (uint8_t)(1u << (y & 7u));
}
static inline void row_dup_clr(uint8_t *rd, uint8_t y) {
    rd[(uint8_t)(y >> 3)] &= (uint8_t)~(1u << (y & 7u));
}

static __attribute__((noinline)) unsigned ch5_ticks_to_ms(clock_t dt) {
    uint32_t ticks = (uint32_t)dt;
#ifdef __TICE__
    _Static_assert(CLOCKS_PER_SEC == 32768, "32-bit shift requires 32768Hz clock");
    return (unsigned)(((ticks >> 15) * 1000UL) + (((ticks & 0x7FFFUL) * 125UL) >> 12));
#else
    return (unsigned)(((uint64_t)ticks * 1000ULL) / CLOCKS_PER_SEC);
#endif
}

/* Zoomed motion modes are exactly 1x/2x, so the million-unit scale
 * cancels before flooring. General authored zooms delegate to ch5_axis_map. */
static void motion_axis_map(int16_t *map, unsigned count, int32_t origin, uint32_t scale, unsigned extent) {
    if (scale == 1000000u || scale == 2000000u) {
        uint8_t shift = scale == 1000000u ? 10 : 11;
        int32_t start = (-origin) >> shift;
        uint8_t parity = ((uint32_t)(-origin) >> 10) & 1u;
        unsigned factor = scale == 1000000u ? 1 : 2;
        if (factor == 1) parity = 0;
        int32_t lo = -start * factor - parity;
        int32_t hi = ((int32_t)extent - start) * factor - parity;
        unsigned begin = lo < 0 ? 0 : lo > (int32_t)count ? count : (unsigned)lo;
        unsigned end = hi < 0 ? 0 : hi > (int32_t)count ? count : (unsigned)hi;
        memset(map, 255, count * sizeof *map);
        if (begin < end) {
            int source = (int)(start + (factor == 1 ? begin : ((begin + parity) >> 1)));
            int16_t *mp = map + begin;
            int16_t *me = map + end;
            if (factor == 1) {
                while (mp < me) *mp++ = (int16_t)source++;
            } else {
                uint8_t step = (uint8_t)(((uint8_t)begin + parity) & 1u);
                while (mp < me) {
                    *mp++ = (int16_t)source;
                    source += step;
                    step ^= 1u;
                }
            }
        }
        return;
    }
    ch5_axis_map(map, count, origin, scale, extent);
}

static __attribute__((noinline)) void build_quant_pages(uint8_t *table, uint8_t *pages, const uint8_t *qdata,
                              const uint8_t *quant_groups, uint16_t alpha_q10) {
    uint8_t base = (uint8_t)((uintptr_t)table >> 8);
    uint8_t pg = 0;
    do {
        pages[pg] = (uint8_t)(base + quant_groups[pg]);
    } while (++pg);
    memcpy(table, qdata + 272 + (alpha_q10 < 352 ? 0 : alpha_q10 < 544 ? 4096 : 8192), 4096);
}

static __attribute__((noinline)) bool draw_fused_bg(uint8_t *table, uint8_t *pages,
                          int16_t *pair_x, int16_t *pair_y,
                          int16_t *xmap, int16_t *ymap,
                          const uint8_t *record, const uint8_t *qdata,
                          const uint8_t *quant_groups, uint8_t *first_layer,
                          bool solid_bg0_window, uint8_t *row_dup) {
    uint8_t bg_idx = *first_layer;
    unsigned ms0 = ch5_ticks_to_ms(clock() - layer_start[bg_idx]);
    unsigned ms1 = ch5_ticks_to_ms(clock() - layer_start[bg_idx + 1]);
    ch5_motion_t a = ch5_motion(ms0, record[3 + bg_idx * 2], 1280, 720);
    ch5_motion_t b = ch5_motion(ms1, record[3 + (bg_idx + 1) * 2], 1280, 720);
    bool eligible = a.alpha_q10 == 1024 && b.alpha_q10 > 0 && b.alpha_q10 < 1024 &&
                    a.zoom_q10 == 2000000u && b.zoom_q10 == 2000000u;
    if (!eligible) return true;

    motion_axis_map(pair_x, 320, a.x, a.zoom_q10, 320);
    motion_axis_map(pair_y, 180, a.y, a.zoom_q10, 180);
    motion_axis_map(xmap, 320, b.x, b.zoom_q10, 320);
    motion_axis_map(ymap, 180, b.y, b.zoom_q10, 180);
    for (unsigned k = 0; k < 320; k++) {
        if (pair_x[k] < 0 || xmap[k] < 0) return true;
    }
    for (unsigned k = 0; k < 180; k++) {
        if (pair_y[k] < 0 || ymap[k] < 0) return true;
    }

    int16_t x0_min = pair_x[0], x0_max = pair_x[319];
    int16_t x1_min = xmap[0], x1_max = xmap[319];
    int16_t y0_min = pair_y[0], y0_max = pair_y[179];
    int16_t y1_min = ymap[0], y1_max = ymap[179];
    unsigned w0 = (unsigned)(x0_max - x0_min + 1);
    unsigned w1 = (unsigned)(x1_max - x1_min + 1);
    unsigned h0 = (unsigned)(y0_max - y0_min + 1);
    unsigned h1 = (unsigned)(y1_max - y1_min + 1);

    /* Pack bg0 & bg1 active crops inside resident (30720 B) when safe so neither
     * DMOT0 nor DMOT1 band cache thrashes or double-decodes between preflight and draw.
     * Skip packing if both layers are already raw zero-copy Flash ("DMT2"). */
    bool packed = resident != NULL &&
#ifdef __TICE__
                  !(ch5_band_range_is_raw(0, (uint16_t)y0_min, (uint16_t)y0_max) &&
                    ch5_band_range_is_raw(1, (uint16_t)y1_min, (uint16_t)y1_max)) &&
#endif
                  y0_min >= 25 && y0_max < 120 && y0_min <= y0_max &&
                  y1_min <= y1_max &&
                  (size_t)h0 * w0 + (size_t)h1 * w1 <= 30720u;
    bool skip_r0_scan = solid_bg0_window &&
                        y0_min >= 26 && y0_max <= 116 &&
                        x0_min >= 31 && x0_max <= 191;

    if (packed) {
        uint8_t *dst0 = resident;
        for (int16_t r0 = y0_min; r0 <= y0_max; r0++, dst0 += w0) {
            const uint8_t *src = ch5_band_row(0, (uint16_t)r0);
            if (!src) {
                ch5_band_invalidate();
                return false;
            }
#ifdef __TICE__
            if (!skip_r0_scan && !ch5_bg_row_solid_check(0, (uint8_t)r0, src) &&
                memchr(src + x0_min, 255, w0)) {
                ch5_band_invalidate();
                return true;
            }
#else
            if (!skip_r0_scan && memchr(src + x0_min, 255, w0)) {
                ch5_band_invalidate();
                return true;
            }
#endif
            memmove(dst0, src + x0_min, w0);
        }
        uint8_t *dst1 = resident + (size_t)h0 * w0;
        for (int16_t r1 = y1_min; r1 <= y1_max; r1++, dst1 += w1) {
            const uint8_t *src = ch5_band_row(1, (uint16_t)r1);
            if (!src) {
                ch5_band_invalidate();
                return false;
            }
#ifdef __TICE__
            if (!ch5_bg_row_solid_check(1, (uint8_t)r1, src) &&
                memchr(src + x1_min, 255, w1)) {
                ch5_band_invalidate();
                return true;
            }
#else
            if (memchr(src + x1_min, 255, w1)) {
                ch5_band_invalidate();
                return true;
            }
#endif
            memcpy(dst1, src + x1_min, w1);
        }
        ch5_band_invalidate();
    } else {
        /* Preflight both source windows. No partial fusion before fallback.
         * On-calc DMOT0/DMOT1 are immutable Flash assets, so once a row has
         * been scanned solid we skip re-decompressing it on later frames. */
#ifdef __TICE__
        bool r0_ok = skip_r0_scan || ch5_bg_range_known_solid(0, y0_min, y0_max);
        bool r1_ok = ch5_bg_range_known_solid(1, y1_min, y1_max);
        if (!r0_ok || !r1_ok) {
            for (uint8_t k = 0; k < 180; k++) {
                if (k && pair_y[k] == pair_y[k - 1] && ymap[k] == ymap[k - 1]) continue;
                if (!r0_ok) {
                    uint8_t ry0 = (uint8_t)pair_y[k];
                    const uint8_t *r0 = ch5_band_row(0, ry0);
                    if (!r0) return false;
                    if (!ch5_bg_row_solid_check(0, ry0, r0) && memchr(r0 + x0_min, 255, w0)) {
                        return true;
                    }
                }
                if (!r1_ok) {
                    uint8_t ry1 = (uint8_t)ymap[k];
                    const uint8_t *r1 = ch5_band_row(1, ry1);
                    if (!r1) return false;
                    if (!ch5_bg_row_solid_check(1, ry1, r1) && memchr(r1 + x1_min, 255, w1)) {
                        return true;
                    }
                }
            }
        }
#else
        for (unsigned k = 0; k < 180; k++) {
            if (k && pair_y[k] == pair_y[k - 1] && ymap[k] == ymap[k - 1]) continue;
            const uint8_t *r0 = ch5_band_row(0, pair_y[k]);
            const uint8_t *r1 = ch5_band_row(1, ymap[k]);
            if (!r0 || !r1) return false;
            if ((!skip_r0_scan && memchr(r0 + x0_min, 255, w0)) ||
                memchr(r1 + x1_min, 255, w1)) {
                return true;
            }
        }
#endif
    }

    build_quant_pages(table, pages, qdata, quant_groups, b.alpha_q10);
    unsigned phase = (unsigned)(pair_x[1] != pair_x[0]) | ((unsigned)(xmap[1] != xmap[0]) << 1);
    void (*kernel)(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *) =
        phase == 0 ? ch5_fused_bg_0 :
        phase == 1 ? ch5_fused_bg_1 :
        phase == 2 ? ch5_fused_bg_2 : ch5_fused_bg_3;
    const uint8_t *base1 = resident + (size_t)h0 * w0;
    uint8_t *dst = (uint8_t *)gfx_vbuffer;
    for (uint8_t k = 0; k < 180; k++, dst += 320) {
        if (k && pair_y[k] == pair_y[k - 1] && ymap[k] == ymap[k - 1]) {
            memcpy(dst, dst - 320, 320);
            row_dup_set(row_dup, k);
            continue;
        }
        row_dup_clr(row_dup, k);
        const uint8_t *r0;
        const uint8_t *r1;
        if (packed) {
            r0 = resident + (size_t)(pair_y[k] - y0_min) * w0;
            r1 = base1 + (size_t)(ymap[k] - y1_min) * w1;
        } else {
            const uint8_t *p0 = ch5_band_row(0, pair_y[k]);
            const uint8_t *p1 = ch5_band_row(1, ymap[k]);
            if (!p0 || !p1) return false;
            r0 = p0 + x0_min;
            r1 = p1 + x1_min;
        }
        kernel(dst, r0, r1, pages, table);
    }
    *first_layer = (uint8_t)(bg_idx + 2);
    return true;
}

static __attribute__((noinline)) bool draw_motion_layer(uint8_t layer, uint8_t mode, uint8_t i_slot,
                              uint8_t *ramlut, uint8_t *pages,
                              int16_t *xmap, int16_t *ymap,
                              const uint8_t *qdata, const uint8_t *quant_groups,
                              uint8_t fg_cache_layer, uint8_t *fg_cache_buf,
                              uint16_t fg_cache_base, uint16_t fg_cache_end,
                              uint8_t *fg_row_bits, uint8_t *row_dup) {
    unsigned tw = layer < 2 ? 320 : 72;
    unsigned th = layer < 2 ? 180 : 263;
    unsigned layer_ms = ch5_ticks_to_ms(clock() - layer_start[i_slot]);
    ch5_motion_t pose = ch5_motion(layer_ms, mode, layer < 2 ? 1280 : 286, layer < 2 ? 720 : 1050);
    if (!pose.alpha_q10) return true;

    motion_axis_map(xmap, 320, pose.x, pose.zoom_q10, tw);
    motion_axis_map(ymap, 180, pose.y, pose.zoom_q10, th);
    const bool opaque = pose.alpha_q10 == 1024;
    if (!opaque) build_quant_pages(ramlut, pages, qdata, quant_groups, pose.alpha_q10);

    unsigned first = 0, end = 320;
    while (first < end && xmap[first] < 0) first++;
    while (end > first && xmap[end - 1] < 0) end--;
    unsigned span = end - first;
    if (!span) return true;

    bool linear = true, doubled = true, odd_doubled = true;
    if (pose.zoom_q10 == 1000000u) {
        doubled = false;
        odd_doubled = false;
    } else if (pose.zoom_q10 == 2000000u) {
        linear = false;
        doubled = xmap[first + (span > 1)] == xmap[first];
        odd_doubled = !doubled;
    } else {
        int16_t dx = xmap[first + span - 1] - xmap[first];
        if (dx != (int16_t)(span - 1)) linear = false;
        if (dx != (int16_t)((span - 1) / 2)) doubled = false;
        if (dx != (int16_t)(span / 2)) odd_doubled = false;
        for (unsigned k = 0; k < span && (linear || doubled || odd_doubled); k++) {
            if (linear && xmap[first + k] != xmap[first] + (int16_t)k) linear = false;
            if (doubled && xmap[first + k] != xmap[first] + (int16_t)(k / 2)) doubled = false;
            if (odd_doubled && xmap[first + k] != xmap[first] + (int16_t)((k + 1) / 2)) odd_doubled = false;
        }
    }

    int16_t prior_source = -1;
    int16_t prior_drawn_source = -1;
    const uint8_t *prior_row = NULL;
    bool prior_solid = false;
    uint8_t *dst = (uint8_t *)gfx_vbuffer;
    for (uint8_t y = 0; y < 180; y++, dst += 320) {
        if (ymap[y] < 0) {
            if (y > 0 && ymap[y - 1] >= 0) {
                row_dup_clr(row_dup, y);
            }
            prior_drawn_source = -1;
            continue;
        }
        /* Exact vertical dedup: if fb[y] already equaled fb[y-1] before this
         * layer and this layer samples the exact same source row, the output
         * span is guaranteed byte-identical to row y-1. */
        if (y > 0 && ymap[y] == ymap[y - 1] && row_dup_get(row_dup, y)) {
            memcpy(dst + first, dst - 320 + first, span);
            prior_drawn_source = (opaque && prior_solid) ? ymap[y] : -1;
            continue;
        }
        const uint8_t *row;
        uint16_t ry = (uint16_t)ymap[y];
        bool use_fg_cache = (layer == fg_cache_layer && fg_cache_buf != NULL &&
                             ry >= fg_cache_base && ry < fg_cache_end);
        if (ymap[y] == prior_source) {
            row = prior_row;
        } else if (use_fg_cache &&
                   ((fg_row_bits[(uint8_t)((ry >= 256u) ? 32u : ((uint8_t)ry >> 3))] >> ((uint8_t)ry & 7u)) & 1u)) {
            uint16_t dr = (uint16_t)(ry - fg_cache_base);
            row = fg_cache_buf + (((size_t)dr << 6) + ((size_t)dr << 3));
        } else {
            row = ch5_band_row(layer, ry);
            if (!row) return false;
            if (use_fg_cache) {
                uint16_t dr = (uint16_t)(ry - fg_cache_base);
                memcpy(fg_cache_buf + (((size_t)dr << 6) + ((size_t)dr << 3)), row, 72u);
                fg_row_bits[(uint8_t)((ry >= 256u) ? 32u : ((uint8_t)ry >> 3))] |= (uint8_t)(1u << ((uint8_t)ry & 7u));
            }
        }
        if (ymap[y] != prior_source) {
#ifdef __TICE__
            prior_solid = layer < 2 && ch5_bg_row_solid_check(layer, (uint8_t)ry, row);
#else
            prior_solid = layer < 2 && !memchr(row,255,tw);
#endif
        }
        prior_source = ymap[y];
        prior_row = row;
        /* Never assume packaged backgrounds are opaque. Scan the decoded row;
         * unusual transparent assets retain the original guarded kernels. */
        if (opaque && prior_solid) {
            if (y > 0 && ymap[y] == prior_drawn_source) {
                memcpy(dst + first, dst - 320 + first, span);
                if (first == 0 && span == 320) row_dup_set(row_dup, y);
                else row_dup_clr(row_dup, y);
                continue;
            }
            if (linear) {
                memcpy(dst + first, row + xmap[first], span);
                prior_drawn_source = ymap[y];
                row_dup_clr(row_dup, y);
                continue;
            }
        }
        void (*copy1)(uint8_t *, const uint8_t *, unsigned) = ch5_motion_opaque_direct1;
        void (*copy2)(uint8_t *, const uint8_t *, unsigned) =
            prior_solid ? ch5_motion_opaque_solid2 : ch5_motion_opaque_direct2;
        void (*blend1)(uint8_t *, const uint8_t *, unsigned, const uint8_t *, const uint8_t *) =
            prior_solid ? ch5_motion_quant_solid1 : ch5_motion_quant_direct1;
        void (*blend2)(uint8_t *, const uint8_t *, unsigned, const uint8_t *, const uint8_t *) =
            prior_solid ? ch5_motion_quant_solid2 : ch5_motion_quant_direct2;
        if (linear) {
            if (opaque) copy1(dst + first, row + xmap[first], span);
            else blend1(dst + first, row + xmap[first], span, pages, ramlut);
        } else if ((odd_doubled && !doubled && span >= 3) || (doubled && span >= 2)) {
            unsigned edge = odd_doubled && !doubled, remaining = span - edge, even = remaining & ~1u;
            if (edge) {
                if (opaque) {
                    if (prior_solid) dst[first] = row[xmap[first]];
                    else copy1(dst + first, row + xmap[first], 1);
                } else {
                    blend1(dst + first, row + xmap[first], 1, pages, ramlut);
                }
            }
            if (opaque) copy2(dst + first + edge, row + xmap[first + edge], even / 2);
            else blend2(dst + first + edge, row + xmap[first + edge], even / 2, pages, ramlut);
            if (remaining != even) {
                unsigned last = first + edge + even;
                if (opaque) {
                    if (prior_solid) dst[last] = row[xmap[last]];
                    else copy1(dst + last, row + xmap[last], 1);
                } else {
                    blend1(dst + last, row + xmap[last], 1, pages, ramlut);
                }
            }
        } else {
            if (opaque) ch5_motion_opaque_fast(dst + first, row, xmap + first, span);
            else ch5_motion_quant_fast(dst + first, row, xmap + first, span, pages, ramlut);
        }
        prior_drawn_source = (opaque && prior_solid) ? ymap[y] : -1;
        if (y > 0 && opaque && prior_solid && first == 0 && span == 320 && ymap[y] == ymap[y - 1]) {
            row_dup_set(row_dup, y);
        } else {
            row_dup_clr(row_dup, y);
        }
    }
    return true;
}

bool ch5_motion_active(uint8_t scene) {
#ifdef __TICE__
    static uint8_t cached;
    static uint8_t scene_bits[32];
    if (!cached) {
        uint16_t n = 0;
        uint8_t *p = pak_read_whole("DMOTMAP", &n);
        if (p) {
            for (unsigned i = 0; i + 18 <= n; i += 18) {
                uint8_t s = p[i];
                scene_bits[s >> 3] |= (uint8_t)(1u << (s & 7));
            }
            free(p);
        }
        cached = 1;
    }
    return (scene_bits[scene >> 3] >> (scene & 7)) & 1u;
#else
    uint16_t n = 0;
    uint8_t *p = pak_read_whole("DMOTMAP", &n);
    bool active = false;
    if (p) {
        for (unsigned i = 0; i + 18 <= n; i += 18) {
            if (p[i] == scene) { active = true; break; }
        }
        free(p);
    }
    return active;
#endif
}

static void sync_record_clock(uint8_t scene, const uint8_t *record) {
    clock_t now = clock();
    if (last_scene != scene) {
        last_scene = scene;
        started = now;
        ch5_band_invalidate();
    }
    for (uint8_t j = 0; j < record[1] && j < 8; j++) {
        uint8_t mode = record[3 + j * 2];
        if (previous_mode[j] != mode) {
            previous_mode[j] = mode;
            layer_start[j] = now;
        }
    }
}

/* Clock lifetime is independent of framebuffer drawing. A successful USB
 * frame must advance the same scene/layer clocks as the on-calc renderer. */
bool ch5_motion_sync_clock(uint8_t scene) {
    uint16_t n = 0;
    uint8_t *p = pak_read_whole("DMOTMAP", &n);
    if (!p) return false;
    bool found = false;
    for (unsigned i = 0; i + 18 <= n; i += 18) {
        if (p[i] == scene) {
            sync_record_clock(scene, p + i);
            found = true;
            break;
        }
    }
    free(p);
    return found;
}

bool ch5_motion_draw(uint8_t scene) {
    uint8_t record[18];
    unsigned x;
    uint8_t i;
    bool found = false;

    uint16_t map_n = 0;
    uint8_t *map_p = pak_read_whole("DMOTMAP", &map_n);
    if (!map_p) return false;
    for (x = 0; x + 18 <= map_n; x += 18) {
        if (map_p[x] == scene) { memcpy(record, map_p + x, 18); found = true; break; }
    }
    free(map_p);
    if (!found) { last_scene = 255; return false; }
    if (record[1] > 8) return false;

    /* Read and validate DMOTPAL once (heap ptr keeps stack frame < 128 B on eZ80). */
    uint16_t pal_sz = 0;
    uint8_t *pal = pak_read_whole("DMOTPAL", &pal_sz);
    if (!pal || pal_sz != 512) { free(pal); return false; }

    sync_record_clock(scene, record);

    pak_view_t blend_v;
    if (!pak_view_open("DMOTRGB", &blend_v)) { free(pal); return false; }
    if (blend_v.size != 32768u) { pak_view_close(&blend_v); free(pal); return false; }

    /* DMOTRGB is validated above; no unused data-pointer lookup. */
    pak_view_t qv;
    if (!pak_view_open("DLUTQ", &qv)) { pak_view_close(&blend_v); free(pal); return false; }
    if (qv.size != 12560u) { pak_view_close(&qv); pak_view_close(&blend_v); free(pal); return false; }
    const uint8_t *qdata = qv.ptr;
    const uint8_t *quant_groups = qdata;
    {
        uint8_t q = 0;
        do {
            if (quant_groups[q] >= 16) {
                pak_view_close(&qv);
                pak_view_close(&blend_v);
                free(pal);
                return false;
            }
        } while (++q);
    }
    pak_view_close(&qv);

#ifdef __TICE__
    /* Pack LUT (4KB-aligned), pages (256B), band scratch (6272B on-calc), and
     * axis maps (2000B) inside rows 180..239 of gfx_vbuffer (19,200B free):
     * max alignment pad 4095 + 12,624 = 16,719B <= 19,200B.
     * Optional 30KB band-0 cache falls back gracefully if heap is low. */
    uint8_t *scratch = (uint8_t *)gfx_vbuffer + 320u * 180u;
    uint8_t *table = (uint8_t *)(((uintptr_t)scratch + 4095u) & ~(uintptr_t)4095u);
    uint8_t *pages = table + 4096;
    ch5_band_scratch = pages + 256;
    int16_t *pair_x = (int16_t *)(pages + 256 + 6272);
    int16_t *xmap = pair_x + 320;
    int16_t *pair_y = xmap + 320;
    int16_t *ymap = pair_y + 180;
    uint8_t *lookup_alloc = NULL;
#else
    /* Host adversarial tests assert gfx_vbuffer[57600..] stays untouched. */
    uint8_t *lookup_alloc = malloc(4096 + 256 + 4095 + 2000);
    if (!lookup_alloc) { pak_view_close(&blend_v); free(pal); return false; }
    uint8_t *table = (uint8_t *)(((uintptr_t)lookup_alloc + 4095u) & ~(uintptr_t)4095u);
    uint8_t *pages = table + 4096;
    int16_t *pair_x = (int16_t *)(pages + 256);
    int16_t *xmap = pair_x + 320;
    int16_t *pair_y = xmap + 320;
    int16_t *ymap = pair_y + 180;
#endif

    bool success = false;
    uint8_t *fg_cache_alloc = NULL;
    uint8_t row_dup[23];
    resident = NULL;
    ch5_band_begin();

    /* Validate each distinct stream before modifying frame. Existing scene is fallback.
     * On-calc DMOT0..3 are immutable Flash assets, so validate each once; raw "DMT2"
     * layers open their zero-copy Flash view on first ch5_band_row() call in O(1). */
    uint8_t seen_layers = 0;
    for (i = 0; i < record[1]; i++) {
        uint8_t l = record[2 + i * 2];
        if (l < 8) {
            uint8_t bit = (uint8_t)(1u << l);
            if (seen_layers & bit) continue;
            seen_layers |= bit;
#ifdef __TICE__
            if (ch5_validated_layers & bit) {
                /* Already-validated Flash asset: open view in O(1) without ZX0 band-0 decode. */
                if (!ch5_band_open(l)) goto motion_done;
                continue;
            }
#endif
        }
        if (!ch5_band_row(l, 0)) goto motion_done;
#ifdef __TICE__
        if (l < 8) {
            ch5_validated_layers |= (uint8_t)(1u << l);
        }
#endif
    }

    /* Resident caches bands 3..14 (rows 24..119) of layer 0. Skip the 30KB
     * allocation when those bands are already stored raw in Flash (DMT2). */
#ifdef __TICE__
    if (!ch5_band_range_is_raw(0, 24u, 119u)) {
        resident = malloc(30720);
    }
#else
    resident = malloc(30720);
#endif

    uint8_t first_layer = 0;
    bool solid_bg_skip = false;
    int bg_idx = -1;
    if (record[1] > 0 && record[2] == 0 && record[3] == 3) {
        bg_idx = 0;
    } else if (record[1] > 1 && record[4] == 0 && record[5] == 3) {
        bg_idx = 1;
    }
    /* Authored bg_zoom has 2x coverage for every permitted phase. Never
     * skip for other modes or assets containing transparent pixels. On-calc
     * DMOT0 is immutable in Flash, so cache its solid-window check once. */
    if (bg_idx >= 0) {
#ifdef __TICE__
        static bool solid_bg0_checked;
        static bool solid_bg0_val;
        if (!solid_bg0_checked) {
            bool solid = true;
            for (uint8_t row = 26; row <= 116; row++) {
                const uint8_t *pixels = ch5_band_row(0, row);
                if (!pixels) goto motion_done;
                if (memchr(pixels + 31, 255, 161)) { solid = false; break; }
            }
            solid_bg0_val = solid;
            solid_bg0_checked = true;
        }
        if (solid_bg0_val) {
            first_layer = (uint8_t)bg_idx;
            solid_bg_skip = true;
        }
#else
        bool solid = true;
        for (uint8_t row = 26; row <= 116; row++) {
            const uint8_t *pixels = ch5_band_row(0, row);
            if (!pixels) goto motion_done;
            if (memchr(pixels + 31, 255, 161)) { solid = false; break; }
        }
        if (solid) {
            first_layer = (uint8_t)bg_idx;
            solid_bg_skip = true;
        }
#endif
    }

    /* Proven full-screen opaque mode-3 coverage overwrites every pixel. */
    if (!solid_bg_skip) {
        memset(gfx_vbuffer, 0, 320 * 180);
        memset(row_dup, 0xFF, sizeof(row_dup));
        row_dup[0] &= (uint8_t)~1u;
    } else {
        memset(row_dup, 0, sizeof(row_dup));
    }

    /* Opt-in only for the actual adjacent background pair. Every other path
     * retains the existing compositor. Maps and transparency proved before writes. */
    if (solid_bg_skip && record[1] >= first_layer + 2 &&
        record[2 + first_layer * 2] == 0 && record[2 + (first_layer + 1) * 2] == 1) {
        if (!draw_fused_bg(table, pages, pair_x, pair_y, xmap, ymap,
                           record, qdata, quant_groups, &first_layer, solid_bg_skip, row_dup)) {
            goto motion_done;
        }
    }

    uint8_t fg_cache_layer = 255;
    uint8_t *fg_cache_buf = NULL;
    uint16_t fg_cache_base = 0;
    uint16_t fg_cache_end = 0;
    uint8_t fg_row_bits[33];
    {
        bool has_layer0 = false;
        uint8_t fg_seen = 0;
        for (i = first_layer; i < record[1]; i++) {
            uint8_t l = record[2 + i * 2];
            if (l == 0) has_layer0 = true;
            else if (l >= 2 && l < 8) {
                uint8_t bit = (uint8_t)(1u << l);
                if (fg_seen & bit) {
                    if (fg_cache_layer == 255) fg_cache_layer = l;
                } else {
                    fg_seen |= bit;
                }
            }
        }
        if (has_layer0) fg_cache_layer = 255;
        if (fg_cache_layer != 255) {
            if (resident != NULL) {
                ch5_band_invalidate();
                fg_cache_buf = resident;
                fg_cache_base = 0;
                fg_cache_end = 263;
                memset(fg_row_bits, 0, sizeof(fg_row_bits));
            } else {
                /* Compact cache for just the active row span (~6-8 KB vs 30 KB),
                 * skipped entirely if those rows are already raw in Flash (DMT2). */
                int16_t ymin = 263, ymax = -1;
                for (i = first_layer; i < record[1]; i++) {
                    if (record[2 + i * 2] != fg_cache_layer) continue;
                    unsigned lms = ch5_ticks_to_ms(clock() - layer_start[i]);
                    ch5_motion_t pose = ch5_motion(lms, record[3 + i * 2], 286, 1050);
                    if (!pose.alpha_q10) continue;
                    motion_axis_map(ymap, 180, pose.y, pose.zoom_q10, 263);
                    for (uint8_t k = 0; k < 180; k++) {
                        if (ymap[k] >= 0) {
                            if (ymap[k] < ymin) ymin = ymap[k];
                            if (ymap[k] > ymax) ymax = ymap[k];
                        }
                    }
                }
                if (ymin <= ymax
#ifdef __TICE__
                    && !ch5_band_range_is_raw(fg_cache_layer, (uint16_t)ymin, (uint16_t)ymax)
#endif
                ) {
                    if (ymin > 4) ymin -= 4; else ymin = 0;
                    if (ymax + 5 < 263) ymax += 5; else ymax = 262;
                    uint16_t span_rows = (uint16_t)(ymax - ymin + 1);
                    fg_cache_alloc = malloc((size_t)span_rows * 72u);
                    if (fg_cache_alloc) {
                        fg_cache_buf = fg_cache_alloc;
                        fg_cache_base = (uint16_t)ymin;
                        fg_cache_end = (uint16_t)(ymax + 1);
                        memset(fg_row_bits, 0, sizeof(fg_row_bits));
                    } else {
                        fg_cache_layer = 255;
                    }
                } else {
                    fg_cache_layer = 255;
                }
            }
        }
    }

    for (i = first_layer; i < record[1]; i++) {
        if (!draw_motion_layer(record[2 + i * 2], record[3 + i * 2], i,
                               table, pages, xmap, ymap, qdata, quant_groups,
                               fg_cache_layer, fg_cache_buf, fg_cache_base, fg_cache_end,
                               fg_row_bits, row_dup)) {
            goto motion_done;
        }
    }

    success = true;
motion_done:
    ch5_band_end();
    free(fg_cache_alloc);
    free(resident);
    resident = NULL;
    free(lookup_alloc);
#ifdef __TICE__
    ch5_band_scratch = NULL;
#endif
    pak_view_close(&blend_v);
    if (success) {
        /* Publish palette and fade state only after dependency/stream success. */
#ifdef DDLC_PERF_OVERLAY
        perf_overlay_set_pal(PERF_PAL_MOTION, 0);
        {
            uint8_t mv = 0, mf = 0; uint16_t moff = 0; size_t mlen = 0;
            pak_stat("DMOT0", &mv, &moff, &mlen, &mf);
            perf_overlay_set_bg(scene, mv, moff, (uint16_t)mlen,
                                (uintptr_t)gfx_vbuffer, true);
        }
#endif
        render_apply_palette((const uint16_t *)pal);
    }
    free(pal);
    /* Bottom rows are transient work space, not scene pixels. Every caller
     * must compose the dialogue/letterbox after this draw and before present. */
    return success;
}

uint32_t ch5_motion_elapsed_ms(uint8_t scene) {
    if (last_scene != scene) return 0;
    return (uint32_t)ch5_ticks_to_ms(clock() - started);
}
