#include "ch5_bands.h"
#include "pak.h"
#ifdef __TICE__
#include "fast_ops.h"
#endif
#include <compression.h>
#include <fileioc.h>
#include <string.h>
#include <stdlib.h>
#include "perf_memory.h"


/* Layer-local caches keep decoded rows valid while another layer is sampled.
 * On-calc (__TICE__), ch5_band_scratch points into the 19,200B bottom scratch
 * region of gfx_vbuffer during ch5_motion_draw(), saving 6,272 B of .bss. */
#ifdef __TICE__
uint8_t *ch5_band_scratch;
#else
static uint8_t host_band_scratch[2 * 320 * 8 + 2 * 72 * 8];
static uint8_t *ch5_band_scratch = host_band_scratch;
#endif
static uint8_t cached_band[4] = {255,255,255,255};
static struct {
    const uint8_t *data[4];
    uint16_t sizes[4];
    uint8_t flags[15];
    uint8_t hdr_off[4];
    uint8_t raw_lo[4];
    uint8_t raw_cnt[4];
    uint16_t raw_base[4];
} frame_cache;
#define layer_data frame_cache.data
#define ready frame_cache.flags
#define layer_size frame_cache.sizes

bool ch5_band_range_is_raw(uint8_t layer, uint16_t row_lo, uint16_t row_hi) {
    if (layer >= 4 || !frame_cache.flags[0] || !frame_cache.data[layer] || !frame_cache.raw_cnt[layer]) {
        return false;
    }
    if (row_lo > row_hi) return false;
    uint8_t b0 = (row_lo >= 256u) ? 32u : (uint8_t)((uint8_t)row_lo >> 3);
    uint8_t b1 = (row_hi >= 256u) ? 32u : (uint8_t)((uint8_t)row_hi >> 3);
    return b0 >= frame_cache.raw_lo[layer] &&
           (uint8_t)(b1 - frame_cache.raw_lo[layer]) < frame_cache.raw_cnt[layer];
}

uint8_t *resident;


static uint16_t u16(const uint8_t *p) {
    return p[0] | ((uint16_t)p[1] << 8);
}
void ch5_band_begin(void) {
    memset(&frame_cache,0,sizeof frame_cache);
    frame_cache.flags[0]=1;
}
void ch5_band_end(void) {
    /* Archive GC and RAM-variable relocation outside a draw must never leave
     * a stale pointer. No variable mutation is permitted between begin/end. */
    frame_cache.flags[0]=0;
}
void ch5_band_invalidate(void) {
    memset(cached_band,255,sizeof cached_band);
    memset(layer_data,0,sizeof layer_data);
    memset(frame_cache.raw_cnt,0,sizeof frame_cache.raw_cnt);
}
static const uint16_t band_row320[8] = {
    0u, 320u, 640u, 960u, 1280u, 1600u, 1920u, 2240u,
};
static const uint16_t band_row72[8] = {
    0u, 72u, 144u, 216u, 288u, 360u, 432u, 504u,
};
static const uint16_t raw_band320[23] = {
        0u,  2560u,  5120u,  7680u, 10240u, 12800u, 15360u, 17920u,
    20480u, 23040u, 25600u, 28160u, 30720u, 33280u, 35840u, 38400u,
    40960u, 43520u, 46080u, 48640u, 51200u, 53760u, 56320u,
};
static const uint16_t raw_band72[33] = {
        0u,   576u,  1152u,  1728u,  2304u,  2880u,  3456u,  4032u,
     4608u,  5184u,  5760u,  6336u,  6912u,  7488u,  8064u,  8640u,
     9216u,  9792u, 10368u, 10944u, 11520u, 12096u, 12672u, 13248u,
    13824u, 14400u, 14976u, 15552u, 16128u, 16704u, 17280u, 17856u,
    18432u,
};
static const uint16_t layer_scratch_off[4] = {
    0u, 2560u, 5120u, 5696u,
};
static const uint16_t resident_band_off[12] = {
        0u,  2560u,  5120u,  7680u, 10240u, 12800u,
    15360u, 17920u, 20480u, 23040u, 25600u, 28160u,
};

static bool open_layer_view(uint8_t layer, const uint8_t **out_data, uint16_t *out_size,
                            uint8_t *out_hdr, uint8_t *out_raw_lo, uint8_t *out_raw_cnt,
                            uint16_t *out_raw_base) {
    uint16_t width = layer < 2 ? 320u : 72u;
    uint16_t height = layer < 2 ? 180u : 263u;
    uint8_t nbands = layer < 2 ? 23u : 33u;
    char name[] = "DMOT0";
    pak_view_t v;
    name[4] = (char)('0' + layer);
    if (!pak_view_open(name, &v)) return false;
    uint16_t size = (uint16_t)v.size;
    const uint8_t *data = v.ptr;
    uint8_t hdr = 10u, raw_lo = 0u, raw_cnt = 0u;
    uint16_t raw_base = 0u;

    if (size >= 12u && !memcmp(data, "DMT2", 4)) {
        uint8_t rlo = data[10], rhi = data[11];
        if (u16(data + 4) != width || u16(data + 6) != height ||
            data[8] != 8u || data[9] != nbands ||
            rlo > rhi || rhi >= nbands ||
            size < (uint16_t)(12u + 2u * nbands)) {
            pak_view_close(&v);
            return false;
        }
        if (rhi > rlo) {
            uint16_t stride = layer < 2 ? 2560u : 576u;
            uint16_t base = u16(data + 12u + 2u * rlo);
            uint16_t expected = base;
            if (base < (uint16_t)(12u + 2u * nbands)) {
                pak_view_close(&v);
                return false;
            }
            for (uint8_t b = rlo; b < rhi; b++) {
                if (u16(data + 12u + 2u * b) != expected) {
                    pak_view_close(&v);
                    return false;
                }
                expected = (uint16_t)(expected + stride);
            }
            if (u16(data + 12u + 2u * rhi) != expected || expected > size) {
                pak_view_close(&v);
                return false;
            }
            raw_lo = rlo;
            raw_cnt = (uint8_t)(rhi - rlo);
            raw_base = base;
        }
        hdr = 12u;
    } else if (size < 12u || memcmp(data, "DMT1", 4) ||
               u16(data + 4) != width || u16(data + 6) != height ||
               data[8] != 8u || data[9] != nbands ||
               size < (uint16_t)(10u + 2u * nbands)) {
        pak_view_close(&v);
        return false;
    }
    pak_view_close(&v);
    if (frame_cache.flags[0]) {
        layer_data[layer] = data;
        layer_size[layer] = size;
        frame_cache.hdr_off[layer] = hdr;
        frame_cache.raw_lo[layer] = raw_lo;
        frame_cache.raw_cnt[layer] = raw_cnt;
        frame_cache.raw_base[layer] = raw_base;
    }
    if (out_data) *out_data = data;
    if (out_size) *out_size = size;
    if (out_hdr) *out_hdr = hdr;
    if (out_raw_lo) *out_raw_lo = raw_lo;
    if (out_raw_cnt) *out_raw_cnt = raw_cnt;
    if (out_raw_base) *out_raw_base = raw_base;
    return true;
}

bool ch5_band_open(uint8_t layer) {
    if (layer > 3) return false;
    if (frame_cache.flags[0] && layer_data[layer]) return true;
    return open_layer_view(layer, NULL, NULL, NULL, NULL, NULL, NULL);
}

const uint8_t *ch5_band_row(uint8_t layer,uint16_t row) {
    uint8_t band, sub, hdr, raw_lo, raw_cnt;
    uint16_t height,size,offset,next,row_off,raw_base;
    const uint8_t *data;
    /* Validate before a cache hit, including the short final band. */
    if(layer>3)return 0;
    height=layer<2?180u:263u;
    if(row>=height)return 0;

    /* row < 263: rows 256..262 are all band 32; 8-bit shift avoids __sshru. */
    band = (row >= 256u) ? 32u : (uint8_t)((uint8_t)row >> 3);
    sub = (uint8_t)row & 7u;
    row_off = layer < 2 ? band_row320[sub] : band_row72[sub];

    /* Fast path for already-open DMT2 raw band in Flash: direct pointer,
     * zero scratch copy, zero ZX0 decompression, and zero helper shifts. */
    if (frame_cache.flags[0] && layer_data[layer] &&
        (uint8_t)(band - frame_cache.raw_lo[layer]) < frame_cache.raw_cnt[layer]) {
        uint8_t rb = (uint8_t)(band - frame_cache.raw_lo[layer]);
        uint16_t off = (uint16_t)(frame_cache.raw_base[layer] +
            (layer < 2 ? raw_band320[rb] : raw_band72[rb]) + row_off);
        return layer_data[layer] + off;
    }

    if (!ch5_band_scratch) return 0;
    uint8_t *pixels = ch5_band_scratch + layer_scratch_off[layer];
    bool keep = layer == 0 && (uint8_t)(band - 3u) < 12u && resident != NULL;
    if (keep) pixels = resident + resident_band_off[(uint8_t)(band - 3u)];
    if((keep && ready[band]) || (!keep && cached_band[layer]==band))return pixels + row_off;
    data=frame_cache.flags[0]?layer_data[layer]:0;
    if(data) {
        size=layer_size[layer];
        hdr=frame_cache.hdr_off[layer];
        raw_lo=frame_cache.raw_lo[layer];
        raw_cnt=frame_cache.raw_cnt[layer];
        raw_base=frame_cache.raw_base[layer];
    } else {
        if (!open_layer_view(layer, &data, &size, &hdr, &raw_lo, &raw_cnt, &raw_base)) {
            return 0;
        }
    }
    if ((uint8_t)(band - raw_lo) < raw_cnt) {
        uint8_t rb = (uint8_t)(band - raw_lo);
        uint16_t off = (uint16_t)(raw_base +
            (layer < 2 ? raw_band320[rb] : raw_band72[rb]) + row_off);
        return data + off;
    }
    offset=u16(data+hdr+2*band);
    next=band+1<data[9]?u16(data+hdr+2+2*band):size;
    if(offset<(uint16_t)(hdr+2*data[9]) || offset>=next || next>size)return 0;
    /* Trusted packaged ZX0 streams are checked by the asset generator/audit. */
#ifdef __TICE__
    fast_zx0_decompress(pixels,data+offset);
#else
    zx0_Decompress(pixels,data+offset);
#endif
    if(keep)ready[band]=1;else cached_band[layer]=band;
    return pixels + row_off;
}
