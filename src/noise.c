/* Ch5 only, quarter-coverage ordered alpha approximation, with vignette
 * attenuation ABOVE the noise. All archived pointers live only while their
 * handles are open; no file operation occurs between begin and end. */
#include "noise.h"
#include "pak.h"
#include "noise_prng.h"
#include <fileioc.h>
#include <graphx.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include "perf_memory.h"
static ti_var_t h[1];
static const uint8_t *meta;
static uint8_t colors[32];
/* Palette change detector: a Fletcher-style pair of 24-bit sums (48 bits).
 * 24-bit `unsigned` is native on the eZ80 and these are plain adds, so the
 * 256-entry scan costs a few thousand cycles. The earlier shift/xor/multiply
 * mixes each compiled to ~5 software helper calls per entry and ran on every
 * noise frame. The running sum makes the digest position-sensitive, so
 * swapped or shifted entries still change it. */
static unsigned cached_palette_hash_a, cached_palette_hash_b;
static bool palette_valid;
/* Proven over all 65535 nonzero LFSR starting states: <=4988 selected
 * blocks in 19200 draws with coverage<=4. Four original bytes/block. */
#define NOISE_UNDO_BYTES 19952u
static uint8_t *undo;
static unsigned undo_size,undo_coverage,undo_rows;
#ifdef NOISE_HOST_GOLDEN
static uint16_t undo_seed;
#endif
static uint8_t *undo_buffer;
#ifdef NOISE_HOST_GOLDEN
/* Native eZ80 unsigned is 24-bit. Keeping the recurrence native avoids
 * 16-bit helper calls, and forced inlining overrides -fno-inline-functions. */
static __attribute__((always_inline)) inline unsigned noise_step_native(unsigned s) {
    return (s >> 1) ^ ((0u - (s & 1u)) & 0xB400u);
}
#else
/* CEdev unsigned/pointer fields are 3-byte native ADL words. ASM preserves
 * IX/IY and uses only bounded 160-column, 10-block-row stripes. */
typedef struct { uint8_t *fb,*saved; unsigned seed,coverage; const uint8_t *mask,*colors; unsigned rows; } noise_asm_context;
_Static_assert(sizeof(noise_asm_context)==21, "ADL context packing");
extern void noise_draw_asm(noise_asm_context *ctx);
extern void noise_restore_asm(uint8_t *fb,uint8_t *saved,unsigned seed,unsigned coverage,unsigned rows);
#endif
#ifndef NOISE_HOST_GOLDEN
/* On-device fast amortized + precomputed-tile static:
 * 192 cells (16 cols x 12 rows of 20x20 px). Each cell owns a fixed 100-byte
 * undo slice in `undo` (192 * 100 = 19,200 B <= NOISE_UNDO_BYTES), so any
 * 1/5 slice of cells can be restored and refreshed independently in ~1-2 ms. */
#define NOISE_CELL_COLS   16u
#define NOISE_CELL_ROWS   12u
#define NOISE_CELLS       192u
#define NOISE_TILES       8u
#define NOISE_TILE_MAX    25u
#define NOISE_CELL_UNDO   100u
#define NOISE_AMORT_SLOTS 5u

/* Pack cell tracking + tile tables inside the dynamic Ch5 undo allocation
 * (20,176 B, allocated only during Ch5 noise and freed on noise_release),
 * reclaiming 976 B of permanent .bss for the entire rest of the game. */
#define NOISE_UNDO_PIXELS (NOISE_CELLS * NOISE_CELL_UNDO)
#define NOISE_OFF_MASK    (NOISE_UNDO_PIXELS)
#define NOISE_OFF_TILE    (NOISE_OFF_MASK + NOISE_CELLS)
#define NOISE_OFF_CNT     (NOISE_OFF_TILE + NOISE_CELLS)
#define NOISE_OFF_TILES   (NOISE_OFF_CNT + NOISE_CELLS)
#define NOISE_ALLOC_BYTES (NOISE_OFF_TILES + NOISE_TILES * NOISE_TILE_MAX * 2u)

#define noise_mask_cache()  (undo + NOISE_OFF_MASK)
#define noise_cell_tile()   (undo + NOISE_OFF_TILE)
#define noise_cell_cnt()    (undo + NOISE_OFF_CNT)
#define noise_tile_ptr(t)   ((uint16_t *)(undo + NOISE_OFF_TILES) + (size_t)(t) * NOISE_TILE_MAX)

extern void noise_tile_draw_cell(uint8_t *cell_fb, uint8_t *cell_undo,
                                 const uint16_t *entries, uint8_t count,
                                 uint8_t c_dark, uint8_t c_light);
extern void noise_tile_restore_cell(uint8_t *cell_fb, const uint8_t *cell_undo,
                                    const uint16_t *entries, uint8_t count);

static bool tiles_ready;
static bool mask_cached;
static uint8_t amort_slot;
static bool frame_ready;
static uint8_t xorshift_hi = 0xACu;
static uint8_t xorshift_lo = 0xE1u;

/* Exact 8-bit implementation of the 16-bit xorshift(7, 9, 8) PRNG.
 * Avoids 6 calls per invocation to CEdev's 16-bit software shift/xor helpers
 * (__sshl/__sshru/__sxor) while producing the identical 65535-state cycle. */
static uint16_t noise_xorshift16(void) {
    uint8_t hi = xorshift_hi;
    uint8_t lo = xorshift_lo;
    hi ^= (uint8_t)((lo >> 1) | ((hi & 1u) << 7));
    lo ^= (uint8_t)((lo & 1u) << 7);
    lo ^= (uint8_t)(hi >> 1);
    hi ^= lo;
    if ((hi | lo) == 0u) {
        hi = 0xACu;
        lo = 0xE1u;
    }
    xorshift_hi = hi;
    xorshift_lo = lo;
    return (uint16_t)(((uint16_t)hi << 8) | lo);
}

static const unsigned noise_row_off[NOISE_CELL_ROWS] = {
        0u,  6400u, 12800u, 19200u, 25600u, 32000u,
    38400u, 44800u, 51200u, 57600u, 64000u, 70400u,
};
static const uint16_t noise_col_off[NOISE_CELL_COLS] = {
      0u,  20u,  40u,  60u,  80u, 100u, 120u, 140u,
    160u, 180u, 200u, 220u, 240u, 260u, 280u, 300u,
};
static const uint16_t noise_tile_off[NOISE_TILES] = {
    0u, 25u, 50u, 75u, 100u, 125u, 150u, 175u,
};

#undef noise_tile_ptr
#define noise_tile_ptr(t)   ((uint16_t *)(undo + NOISE_OFF_TILES) + noise_tile_off[(uint8_t)(t)])

static __attribute__((noinline)) void noise_build_tile(uint8_t t) {
    /* Pick NOISE_TILE_MAX distinct 2x2 blocks inside a 10x10 block cell (20x20 px).
     * Even indices render c_dark, odd indices render c_light (branchless ASM). */
    uint8_t used[100];
    uint16_t *dst = noise_tile_ptr(t);
    memset(used, 0, sizeof(used));
    for (uint8_t k = 0; k < NOISE_TILE_MAX; k++) {
        uint8_t idx = (uint8_t)(noise_xorshift16() % 100u);
        while (used[idx]) {
            if (++idx >= 100u) idx = 0;
        }
        used[idx] = 1;
        uint8_t by = (uint8_t)(idx / 10u);
        uint8_t bx = (uint8_t)(idx - by * 10u);
        dst[k] = (uint16_t)((uint16_t)by * 640u + (uint16_t)bx * 2u);
    }
}

static void noise_ensure_tiles(void) {
    if (tiles_ready || !undo) return;
    for (uint8_t t = 0; t < NOISE_TILES; t++) {
        noise_build_tile(t);
    }
    tiles_ready = true;
}

static uint8_t *noise_cell_ptr(uint8_t *fb, uint8_t cell) {
    return fb + noise_row_off[(uint8_t)(cell >> 4)] + noise_col_off[(uint8_t)(cell & 15u)];
}
#endif

void noise_restore(void){
    if(!undo_size)return;
#ifndef NOISE_HOST_GOLDEN
    if (undo && undo_buffer) {
        uint8_t *cc = noise_cell_cnt();
        uint8_t *ct = noise_cell_tile();
        uint8_t *cu = undo;
        for (uint8_t c = 0; c < NOISE_CELLS; c++, cu += NOISE_CELL_UNDO) {
            uint8_t cnt = cc[c];
            if (!cnt) continue;
            noise_tile_restore_cell(noise_cell_ptr(undo_buffer, c),
                                    cu,
                                    noise_tile_ptr(ct[c]), cnt);
            cc[c] = 0;
        }
    }
#else
    unsigned row,col,n=0;unsigned seed=undo_seed;
    for(row=0;row<undo_rows;row+=2){
        uint8_t *d=undo_buffer+row*320u;
        for(col=0;col<320;col+=2){
            seed=noise_step_native(seed);
            if((seed&15u)>=undo_coverage)continue;
            if(n+4>undo_size){undo_size=0;return;}
            d[col]=undo[n++];d[col+1]=undo[n++];
            d[col+320]=undo[n++];d[col+321]=undo[n++];
        }
    }
#endif
    undo_size=0;
}
void noise_release(void){
    noise_restore();free(undo);undo=0;
#ifndef NOISE_HOST_GOLDEN
    mask_cached = false;
    tiles_ready = false;
#endif
}


/* Nearest-to-gray palette search used to build `colors[]`.
 *
 * Channels are 5 bits, so each per-channel distance is 0..31 and its square
 * comes from a 32-entry table instead of three software 24-bit multiplies per
 * palette entry. Tie-breaking is unchanged: ascending index, strict `<`, so the
 * result is identical to the original squared-distance loop. */
static const uint16_t noise_sq[32] = {
      0,   1,   4,   9,  16,  25,  36,  49,  64,  81, 100, 121, 144, 169, 196, 225,
    256, 289, 324, 361, 400, 441, 484, 529, 576, 625, 676, 729, 784, 841, 900, 961,
};

static __attribute__((noinline)) uint8_t noise_nearest_gray(const uint16_t *pal, unsigned target)
{
    unsigned best = 65535u;
    uint8_t found = 0;
    const int t = (int)target;
    for (unsigned i = 0; i < 256; i++) {
        const unsigned p = pal[i];
        int dr = (int)((p >> 10) & 31u) - t;
        int dg = (int)((p >> 5) & 31u) - t;
        int db = (int)(p & 31u) - t;
        if (dr < 0) dr = -dr;
        if (dg < 0) dg = -dg;
        if (db < 0) db = -db;
        const unsigned d = (unsigned)noise_sq[dr] + noise_sq[dg] + noise_sq[db];
        if (d < best) {
            best = d;
            found = (uint8_t)i;
        }
    }
    return found;
}

#ifdef DDLC_VERIFY_NOISE
/* Self-check build: the original multiply-based search, kept verbatim as the
 * reference, plus counters a harness can read out of emulator RAM. */
__attribute__((used)) volatile uint24_t ddlc_vn_recalc;   /* palette changes seen */
__attribute__((used)) volatile uint24_t ddlc_vn_checks;   /* tables compared      */
__attribute__((used)) volatile uint24_t ddlc_vn_fail;     /* tables that differed */
__attribute__((used)) volatile uint24_t ddlc_vn_hits;     /* digest said unchanged */
__attribute__((used)) volatile uint24_t ddlc_vn_stale;    /* ...but the palette HAD changed */
static uint16_t ddlc_vn_shadow[256];                      /* last palette the digest accepted */

static __attribute__((noinline)) void noise_quantize_ref(const uint16_t *pal, uint8_t *out)
{
    for (unsigned k = 0; k < 32; k++) {
        unsigned target = k < 16 ? 0 : 31 - (k - 16) * 23 / 15;
        unsigned best = 65535;
        for (unsigned i = 0; i < 256; i++) {
            unsigned p = pal[i], r = (p >> 10) & 31, g = (p >> 5) & 31, bl = p & 31;
            int dr = (int)r - target, dg = (int)g - target, db = (int)bl - target;
            unsigned d = dr * dr + dg * dg + db * db;
            if (d < best) { best = d; out[k] = (uint8_t)i; }
        }
    }
}
#endif

void noise_end(void) {
    unsigned i; for(i=0;i<1;i++) { if(h[i]) ti_Close(h[i]); h[i]=0; }
    meta=0;
}
bool noise_begin(uint8_t scene) {
    unsigned i,k;
    (void)i;
    noise_end();
#ifndef NOISE_HOST_GOLDEN
    if (!undo) {
        undo = malloc(NOISE_ALLOC_BYTES);
        if (!undo) return false;
        memset(noise_cell_cnt(), 0, NOISE_CELLS);
        mask_cached = false;
        tiles_ready = false;
    }
    if (!mask_cached) {
        if (!pak_read_asset("DNFX", 256, noise_mask_cache(), NOISE_CELLS)) {
            return false;
        }
        mask_cached = true;
    }
#else
    const char *names[1]={"DNFX"};
    for(i=0;i<1;i++) {
        h[i]=ti_Open(names[i],"r");
        if(!h[i] || ti_GetSize(h[i]) != 448) { noise_end(); return false; }
    }
    meta=ti_GetDataPtr(h[0]);
#endif
    (void)scene; /* explicit VM lifetime flag, never inferred from scene */
#ifdef __TICE__
    extern const uint16_t *render_active_palette(void);
    const uint16_t *pal = render_active_palette();
#else
    const uint16_t *pal = gfx_palette;
#endif
    unsigned ha = 0, hb = 0;
    for (unsigned p = 0; p < 256; p++) {
        ha += pal[p];      /* max 256*65535 < 2^24: no wrap */
        hb += ha;          /* position-weighted running sum  */
    }
    if (palette_valid && ha == cached_palette_hash_a && hb == cached_palette_hash_b) {
#ifdef DDLC_VERIFY_NOISE
        ddlc_vn_hits++;
        if (memcmp(ddlc_vn_shadow, pal, sizeof(ddlc_vn_shadow)) != 0) ddlc_vn_stale++;
#endif
        return true;
    }
    cached_palette_hash_a = ha;
    cached_palette_hash_b = hb;
    palette_valid=true;
#ifdef DDLC_VERIFY_NOISE
    memcpy(ddlc_vn_shadow, pal, sizeof(ddlc_vn_shadow));
    ddlc_vn_recalc++;
#endif
    colors[0] = noise_nearest_gray(pal, 0);
    for (k = 1; k < 16; k++) colors[k] = colors[0];   /* identical target: identical search */
    for (k = 16; k < 32; k++) {
        colors[k] = noise_nearest_gray(pal, 31 - (k - 16) * 23 / 15);
    }
#ifdef DDLC_VERIFY_NOISE
    {
        uint8_t ref[32];
        noise_quantize_ref(pal, ref);
        ddlc_vn_checks++;
        if (memcmp(ref, colors, sizeof(ref)) != 0) ddlc_vn_fail++;
    }
#endif
    return true;
}
static void noise_frame_rows(unsigned elapsed_ms,unsigned frame_rows) {
    unsigned coverage = elapsed_ms >= 3000u ? 4u
                      : elapsed_ms >= 2250u ? 3u
                      : elapsed_ms >= 1500u ? 2u
                      : elapsed_ms >=  750u ? 1u : 0u;
#ifndef NOISE_HOST_GOLDEN
    if(!coverage){ noise_restore(); frame_ready = true; return; }
    if(!undo){ frame_ready = true; return; }
    noise_ensure_tiles();

    uint8_t *fb = (uint8_t*)gfx_vbuffer;
    uint8_t active_cells = (frame_rows >= 240u) ? NOISE_CELLS : (uint8_t)(16u * 9u);
    static const uint8_t cov_counts[5] = { 0, 6, 12, 19, 25 };
    uint8_t cnt = cov_counts[coverage];
    uint8_t *cc = noise_cell_cnt();
    uint8_t *ct = noise_cell_tile();
    const uint8_t *mc = noise_mask_cache();

    /* If framebuffer pointer changed (e.g. after gfx_SwapDraw), re-anchor
     * undo_buffer without restoring since gfx_BlitScreen already synced it. */
    if (undo_size && undo_buffer != fb) {
        undo_buffer = fb;
    }
    /* If shrinking from 240 -> 180 rows, restore bottom dialogue cells cleanly. */
    if (undo_size && active_cells < NOISE_CELLS) {
        uint8_t *cu = undo + (size_t)active_cells * NOISE_CELL_UNDO;
        for (uint8_t c = active_cells; c < NOISE_CELLS; c++, cu += NOISE_CELL_UNDO) {
            if (!cc[c]) continue;
            noise_tile_restore_cell(noise_cell_ptr(fb, c),
                                    cu,
                                    noise_tile_ptr(ct[c]), cc[c]);
            cc[c] = 0;
        }
    }

    undo_buffer = fb;
    undo_coverage = coverage;
    undo_rows = frame_rows;

    if (!undo_size) {
        /* Fresh background frame: clear cell tracking and start slice 0 of 5. */
        memset(cc, 0, NOISE_CELLS);
        amort_slot = 0;
    }

    /* Generate exactly 1/5 of the screen's noise cells per tick into the
     * off-screen back buffer. Only mark frame_ready on the 5th slice (slot == 4)
     * so the caller swaps the completed frame atomically with gfx_SwapDraw(). */
    uint8_t slot = amort_slot;
    uint8_t *cu = undo + (size_t)slot * NOISE_CELL_UNDO;
    for (uint8_t c = slot; c < active_cells; c += NOISE_AMORT_SLOTS, cu += NOISE_AMORT_SLOTS * NOISE_CELL_UNDO) {
        uint8_t *cfb = noise_cell_ptr(fb, c);
        if (cc[c]) {
            noise_tile_restore_cell(cfb, cu, noise_tile_ptr(ct[c]), cc[c]);
        }
        uint8_t t = (uint8_t)noise_xorshift16() & (NOISE_TILES - 1u);
        if (cc[c] && t == ct[c]) {
            t = (uint8_t)(t + 1u) & (NOISE_TILES - 1u);
        }
        uint8_t mv = mc[c];
        noise_tile_draw_cell(cfb, cu, noise_tile_ptr(t), cnt,
                             colors[mv], colors[mv + 16u]);
        ct[c] = t;
        cc[c] = cnt;
    }
    undo_size = (unsigned)active_cells * NOISE_CELL_UNDO;
    if (++amort_slot >= NOISE_AMORT_SLOTS) {
        amort_slot = 0;
        frame_ready = true;
    } else {
        frame_ready = false;
    }
#else
    unsigned row,seed=(0xDD1Cu^(elapsed_ms/100u)*40503u)&65535u;
    if(!seed)seed=1;
    noise_restore();
    if(!coverage)return;
    if(!undo)undo=malloc(NOISE_UNDO_BYTES);
    if(!undo)return;
    undo_seed=seed;undo_coverage=coverage;undo_rows=frame_rows;
    undo_buffer=(uint8_t*)gfx_vbuffer;
    unsigned saved=0;
    uint8_t mask_columns[160];
    unsigned col,mask_row=255;
    for(row=0;row<frame_rows;row+=2){
        uint8_t *d=(uint8_t*)gfx_vbuffer+row*320u;
        unsigned current_mask_row=row/20u;
        if(current_mask_row!=mask_row){
            mask_row=current_mask_row;
            const uint8_t *mask=meta+256+mask_row*16u;
            for(unsigned band=0;band<16;band++)
                memset(mask_columns+band*10u,mask[band],10);
        }
        for(col=0;col<320;col+=2){
            seed=noise_step_native(seed);
            if((seed&15u)>=coverage)continue;
            uint8_t color=colors[mask_columns[col>>1]+((seed>>4)&16u)];
            if(saved+4>NOISE_UNDO_BYTES){undo_size=saved;noise_restore();return;}
            undo[saved++]=d[col];undo[saved++]=d[col+1];
            undo[saved++]=d[col+320];undo[saved++]=d[col+321];
            d[col]=d[col+1]=d[col+320]=d[col+321]=color;
        }
    }
    undo_size=saved;
#endif
}

/* Full-frame API retained for standalone/golden callers. The scene-only API
 * is valid ONLY when the caller unconditionally repaints rows 180..239 before
 * presentation. Restore remembers each frame's extent, even across API changes. */
void noise_frame(unsigned elapsed_ms) { noise_frame_rows(elapsed_ms,240u); }
void noise_frame_scene(unsigned elapsed_ms) { noise_frame_rows(elapsed_ms,180u); }
bool noise_is_fullscreen(void) { return undo_size != 0 && undo_rows == 240u; }
bool noise_frame_ready(void) {
#ifndef NOISE_HOST_GOLDEN
    return frame_ready;
#else
    return true;
#endif
}
