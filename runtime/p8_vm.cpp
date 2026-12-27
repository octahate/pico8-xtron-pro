#include "p8_vm.h"
#include <cstring>
#include <cstdlib>
#include <cstdio>

#include "z8lua/lua.h"
#include "z8lua/lualib.h"
#include "z8lua/lauxlib.h"

/* Classic 16-color PICO-8 RGB565 Palette */
extern "C" const uint16_t P8_PALETTE_RGB565[16] = {
    0x0000u, /*  0: Black       #000000 */
    0x194Au, /*  1: Dark Blue   #1D2B53 */
    0x792Au, /*  2: Dark Purple #7E2553 */
    0x042Au, /*  3: Dark Green  #008751 */
    0xAA86u, /*  4: Brown       #AB5236 */
    0x5AA9u, /*  5: Dark Gray   #5F574F */
    0xC618u, /*  6: Light Gray  #C2C3C7 */
    0xFF9Du, /*  7: White       #FFF1E8 */
    0xF809u, /*  8: Red         #FF004D */
    0xFD00u, /*  9: Orange      #FFA300 */
    0xFF64u, /* 10: Yellow      #FFEC27 */
    0x0726u, /* 11: Green       #00E436 */
    0x2D7Fu, /* 12: Blue        #29ADFF */
    0x83B3u, /* 13: Indigo      #83769C */
    0xFBB5u, /* 14: Pink        #FF77A8 */
    0xFE75u, /* 15: Peach       #FFCCAA */
};

/* Active VM singleton pointer (single active PICO-8 cart on MCU) */
static P8VM *g_vm = nullptr;

/* PICO-8 PRNG state */
static uint32_t g_rng_hi = 0x12345678u;
static uint32_t g_rng_lo = 0x9ABCDEF0u;

/* ============================================================================
 * 4-Channel PICO-8 Integer Audio Synthesizer (11025 Hz -> 32.8 kHz PWM DAC)
 * ============================================================================ */

typedef struct {
    volatile uint32_t phase;      /* 32-bit phase accumulator */
    volatile uint32_t phase_inc;  /* Frequency step per 11025 Hz sample */
    volatile uint8_t  wave;       /* 0:tri 1:tsaw 2:saw 3:sq 4:pulse 5:organ 6:noise 7:phaser */
    volatile uint8_t  vol;        /* 0..7 */
    volatile uint8_t  active;     /* 1 if producing sound */
    int8_t   sfx_id;              /* -1 if idle */
    uint8_t  note_idx;
    uint8_t  note_end;            /* 32 default */
    uint16_t tick_acc;
    uint8_t  is_music;            /* 1 if owned by music() */
    uint8_t  eff;                 /* 0..7 PICO-8 note effect */
    uint32_t base_inc;
    uint32_t prev_inc;
    uint16_t lfsr;                /* Noise LFSR */
} P8SynthCh;

static P8SynthCh g_ch[4];
static int8_t    g_mus_pat = -1;
static uint8_t   g_mus_mask = 0;

/* Precomputed 32-bit phase increments at 11025 Hz: round(hz * 2^32 / 11025) */
static const uint32_t P8_NOTE_INC[64] = {
    25480964u,  26996166u,  28601362u,  30302003u,  32103766u,  34012667u,  36035073u,  38177722u,
    40447786u,  42852822u,  45400865u,  48100409u,  50961928u,  53992332u,  57202724u,  60604006u,
    64207532u,  68025334u,  72070146u,  76355444u,  80895572u,  85705644u,  90801730u,  96200818u,
   101923856u, 107984664u, 114405448u, 121208012u, 128415064u, 136050668u, 144140292u, 152710888u,
   161791144u, 171411288u, 181603460u, 192401636u, 203847712u, 215969328u, 228810896u, 242416024u,
   256830128u, 272101336u, 288280584u, 305421776u, 323582288u, 342822576u, 363206920u, 384803272u,
   407695424u, 431938656u, 457621792u, 484832048u, 513660256u, 544202672u, 576561168u, 610843552u,
   647164576u, 685645152u, 726413840u, 769606544u, 815390848u, 863877312u, 915243584u, 969664096u
};

extern "C" void p8_audio_silence(void) {
    for (int i = 0; i < 4; i++) {
        g_ch[i].active = 0;
        g_ch[i].vol = 0;
        g_ch[i].sfx_id = -1;
        g_ch[i].is_music = 0;
        if (g_ch[i].lfsr == 0) g_ch[i].lfsr = (uint16_t)(0xACE1u + i * 0x1337u);
    }
    g_mus_pat = -1;
}

/* Lock-free 11025 Hz 4-channel integer mixer (runs in TIM2 ISR, ~35 cycles) */
extern "C" int8_t p8_audio_sample(void) {
    int32_t mix = 0;
    for (int i = 0; i < 4; i++) {
        P8SynthCh *c = &g_ch[i];
        if (!c->active || c->vol == 0) continue;
        uint32_t p = c->phase + c->phase_inc;
        c->phase = p;
        uint8_t top = (uint8_t)(p >> 24); /* 0..255 phase */
        int32_t s = 0;
        switch (c->wave) {
            case 0: /* Triangle */
                s = (top < 128u) ? ((int32_t)top * 2 - 128) : (383 - (int32_t)top * 2);
                break;
            case 1: /* Tilted saw (zero-division integer approx: 256/224 ~= 293/256) */
                s = (top < 224u) ? ((((int32_t)top * 293) >> 8) - 128) : (128 - ((int32_t)(top - 224u) << 3));
                break;
            case 2: /* Saw */
                s = (int32_t)top - 128;
                break;
            case 3: /* Square */
                s = (top < 128u) ? 96 : -96;
                break;
            case 4: /* Pulse (25% duty) */
                s = (top < 64u) ? 96 : -96;
                break;
            case 5: /* Organ (fundamental + octave) */
                s = ((top < 128u) ? 64 : -64) + (((top & 127u) < 64u) ? 48 : -48);
                break;
            case 6: { /* Noise */
                if ((p ^ (p - c->phase_inc)) & 0x08000000u) {
                    uint16_t l = c->lfsr;
                    l = (uint16_t)((l >> 1) ^ (-(l & 1u) & 0xB400u));
                    c->lfsr = l ? l : 0xACE1u;
                }
                s = (int32_t)(c->lfsr & 0xFFu) - 128;
                break;
            }
            default: /* Phaser (detuned square pair) */
                s = ((top < 128u) ? 60 : -60) + ((((p + (p >> 7)) >> 24) < 128u) ? 60 : -60);
                break;
        }
        /* Scale by channel volume (0..7) and sum 4 channels without clipping */
        mix += (s * (int32_t)c->vol) >> 5; /* each channel max ~+-28, 4 ch max +-112 */
    }
    if (mix > 127) mix = 127;
    if (mix < -128) mix = -128;
    return (int8_t)mix;
}

/* Compact 3x5 / 4x6 PICO-8 ASCII font (0x20..0x5F, 64 glyphs x 5 rows of 4 bits) */
static const uint8_t P8_FONT[64][5] = {
    {0x0,0x0,0x0,0x0,0x0}, /* ' ' */
    {0x4,0x4,0x4,0x0,0x4}, /* '!' */
    {0xA,0xA,0x0,0x0,0x0}, /* '"' */
    {0xA,0xF,0xA,0xF,0xA}, /* '#' */
    {0x6,0xC,0x6,0x3,0x6}, /* '$' */
    {0x9,0x2,0x4,0x9,0x0}, /* '%' */
    {0x6,0x9,0x6,0x9,0x7}, /* '&' */
    {0x4,0x4,0x0,0x0,0x0}, /* ''' */
    {0x2,0x4,0x4,0x4,0x2}, /* '(' */
    {0x4,0x2,0x2,0x2,0x4}, /* ')' */
    {0x0,0xA,0x4,0xA,0x0}, /* '*' */
    {0x0,0x4,0xE,0x4,0x0}, /* '+' */
    {0x0,0x0,0x0,0x4,0x8}, /* ',' */
    {0x0,0x0,0xE,0x0,0x0}, /* '-' */
    {0x0,0x0,0x0,0x0,0x4}, /* '.' */
    {0x1,0x2,0x4,0x8,0x0}, /* '/' */
    {0x6,0xB,0xD,0x9,0x6}, /* '0' */
    {0x4,0xC,0x4,0x4,0xE}, /* '1' */
    {0xE,0x1,0x6,0x8,0xF}, /* '2' */
    {0xE,0x1,0x6,0x1,0xE}, /* '3' */
    {0x9,0x9,0xF,0x1,0x1}, /* '4' */
    {0xF,0x8,0xE,0x1,0xE}, /* '5' */
    {0x6,0x8,0xE,0x9,0x6}, /* '6' */
    {0xF,0x1,0x2,0x4,0x4}, /* '7' */
    {0x6,0x9,0x6,0x9,0x6}, /* '8' */
    {0x6,0x9,0x7,0x1,0x6}, /* '9' */
    {0x0,0x4,0x0,0x4,0x0}, /* ':' */
    {0x0,0x4,0x0,0x4,0x8}, /* ';' */
    {0x2,0x4,0x8,0x4,0x2}, /* '<' */
    {0x0,0xE,0x0,0xE,0x0}, /* '=' */
    {0x8,0x4,0x2,0x4,0x8}, /* '>' */
    {0xE,0x1,0x6,0x0,0x4}, /* '?' */
    {0x6,0x9,0xB,0x8,0x6}, /* '@' */
    {0x6,0x9,0xF,0x9,0x9}, /* 'A' */
    {0xE,0x9,0xE,0x9,0xE}, /* 'B' */
    {0x7,0x8,0x8,0x8,0x7}, /* 'C' */
    {0xE,0x9,0x9,0x9,0xE}, /* 'D' */
    {0xF,0x8,0xE,0x8,0xF}, /* 'E' */
    {0xF,0x8,0xE,0x8,0x8}, /* 'F' */
    {0x7,0x8,0xB,0x9,0x7}, /* 'G' */
    {0x9,0x9,0xF,0x9,0x9}, /* 'H' */
    {0xE,0x4,0x4,0x4,0xE}, /* 'I' */
    {0x7,0x2,0x2,0xA,0x4}, /* 'J' */
    {0x9,0xA,0xC,0xA,0x9}, /* 'K' */
    {0x8,0x8,0x8,0x8,0xF}, /* 'L' */
    {0x9,0xF,0xF,0x9,0x9}, /* 'M' */
    {0x9,0xD,0xF,0xB,0x9}, /* 'N' */
    {0x6,0x9,0x9,0x9,0x6}, /* 'O' */
    {0xE,0x9,0xE,0x8,0x8}, /* 'P' */
    {0x6,0x9,0x9,0xB,0x7}, /* 'Q' */
    {0xE,0x9,0xE,0xA,0x9}, /* 'R' */
    {0x7,0x8,0x6,0x1,0xE}, /* 'S' */
    {0xE,0x4,0x4,0x4,0x4}, /* 'T' */
    {0x9,0x9,0x9,0x9,0x6}, /* 'U' */
    {0x9,0x9,0x9,0x6,0x6}, /* 'V' */
    {0x9,0x9,0xF,0xF,0x9}, /* 'W' */
    {0x9,0x9,0x6,0x9,0x9}, /* 'X' */
    {0x9,0x9,0x6,0x4,0x4}, /* 'Y' */
    {0xF,0x2,0x4,0x8,0xF}, /* 'Z' */
    {0x6,0x4,0x4,0x4,0x6}, /* '[' */
    {0x8,0x4,0x2,0x1,0x0}, /* '\' */
    {0x6,0x2,0x2,0x2,0x6}, /* ']' */
    {0x4,0xA,0x0,0x0,0x0}, /* '^' */
    {0x0,0x0,0x0,0x0,0xF}, /* '_' */
};

/* ============================================================================
 * Low-level PICO-8 Draw State & Pixel Helpers
 * ============================================================================ */

static inline int16_t cam_x() { return (int16_t)(g_vm->ram[0x5F28] | ((uint16_t)g_vm->ram[0x5F29] << 8)); }
static inline int16_t cam_y() { return (int16_t)(g_vm->ram[0x5F2A] | ((uint16_t)g_vm->ram[0x5F2B] << 8)); }
static inline void set_cam(int16_t x, int16_t y) {
    g_vm->ram[0x5F28] = (uint8_t)(x & 0xFF); g_vm->ram[0x5F29] = (uint8_t)((x >> 8) & 0xFF);
    g_vm->ram[0x5F2A] = (uint8_t)(y & 0xFF); g_vm->ram[0x5F2B] = (uint8_t)((y >> 8) & 0xFF);
}

static void reset_draw_state(P8VM *vm) {
    for (int i = 0; i < 16; i++) {
        vm->ram[0x5F00 + i] = (uint8_t)(i | (i == 0 ? 0x10u : 0x00u)); /* color 0 transparent */
        vm->ram[0x5F10 + i] = (uint8_t)i;
    }
    vm->ram[0x5F20] = 0;   vm->ram[0x5F21] = 0;
    vm->ram[0x5F22] = 128; vm->ram[0x5F23] = 128;
    vm->ram[0x5F25] = 6;   /* default pen color = light gray */
    vm->ram[0x5F26] = 0;   vm->ram[0x5F27] = 0;
    vm->ram[0x5F28] = 0;   vm->ram[0x5F29] = 0;
    vm->ram[0x5F2A] = 0;   vm->ram[0x5F2B] = 0;
    vm->ram[0x5F31] = 0;   vm->ram[0x5F32] = 0; vm->ram[0x5F33] = 0;
}

static inline uint8_t get_pen(lua_State *L, int idx) {
    if (!lua_isnoneornil(L, idx)) {
        uint8_t c = (uint8_t)((int)lua_tonumber(L, idx) & 0xFFu);
        g_vm->ram[0x5F25] = c;
        return c;
    }
    return g_vm->ram[0x5F25];
}

static inline void raw_pset_solid(int x, int y, uint8_t col) {
    if (x < (int)g_vm->ram[0x5F20] || x >= (int)g_vm->ram[0x5F22] ||
        y < (int)g_vm->ram[0x5F21] || y >= (int)g_vm->ram[0x5F23]) return;
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return;
    uint8_t mapped = g_vm->ram[0x5F00 + (col & 0x0Fu)] & 0x0Fu;
    uint32_t addr = 0x6000u + (uint32_t)(y << 6) + (uint32_t)(x >> 1);
    if (x & 1) g_vm->ram[addr] = (uint8_t)((g_vm->ram[addr] & 0x0Fu) | (mapped << 4));
    else       g_vm->ram[addr] = (uint8_t)((g_vm->ram[addr] & 0xF0u) | mapped);
}

static inline void raw_pset(int x, int y, uint8_t col) {
    if (x < (int)g_vm->ram[0x5F20] || x >= (int)g_vm->ram[0x5F22] ||
        y < (int)g_vm->ram[0x5F21] || y >= (int)g_vm->ram[0x5F23]) return;
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return;
    uint16_t fillp = (uint16_t)(g_vm->ram[0x5F31] | ((uint16_t)g_vm->ram[0x5F32] << 8));
    if (fillp != 0) {
        int bit = 15 - ((x & 3) + ((y & 3) << 2));
        if ((fillp >> bit) & 1u) {
            if (g_vm->ram[0x5F33] & 1u) return; /* fillp transparent bit */
            col = (uint8_t)((col >> 4) & 0x0Fu);
        }
    }
    uint8_t mapped = g_vm->ram[0x5F00 + (col & 0x0Fu)] & 0x0Fu;
    uint32_t addr = 0x6000u + (uint32_t)(y << 6) + (uint32_t)(x >> 1);
    if (x & 1) g_vm->ram[addr] = (uint8_t)((g_vm->ram[addr] & 0x0Fu) | (mapped << 4));
    else       g_vm->ram[addr] = (uint8_t)((g_vm->ram[addr] & 0xF0u) | mapped);
}

static inline uint8_t raw_pget(int x, int y) {
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return 0u;
    uint32_t addr = 0x6000u + (uint32_t)(y << 6) + (uint32_t)(x >> 1);
    return (x & 1) ? (uint8_t)(g_vm->ram[addr] >> 4) : (uint8_t)(g_vm->ram[addr] & 0x0Fu);
}

static inline uint8_t raw_sget(int x, int y) {
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return 0u;
    uint32_t addr = (uint32_t)(y << 6) + (uint32_t)(x >> 1);
    return (x & 1) ? (uint8_t)(g_vm->ram[addr] >> 4) : (uint8_t)(g_vm->ram[addr] & 0x0Fu);
}

static inline void raw_sset(int x, int y, uint8_t col) {
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return;
    uint32_t addr = (uint32_t)(y << 6) + (uint32_t)(x >> 1);
    col &= 0x0Fu;
    if (x & 1) g_vm->ram[addr] = (uint8_t)((g_vm->ram[addr] & 0x0Fu) | (col << 4));
    else       g_vm->ram[addr] = (uint8_t)((g_vm->ram[addr] & 0xF0u) | col);
}

static inline uint8_t raw_mget(int x, int y) {
    if ((unsigned)x >= 128u || (unsigned)y >= 64u) return 0u;
    uint32_t addr = (y < 32) ? (0x2000u + (uint32_t)(y << 7) + (uint32_t)x)
                             : (0x1000u + (uint32_t)((y - 32) << 7) + (uint32_t)x);
    return g_vm->ram[addr];
}

static inline void raw_mset(int x, int y, uint8_t v) {
    if ((unsigned)x >= 128u || (unsigned)y >= 64u) return;
    uint32_t addr = (y < 32) ? (0x2000u + (uint32_t)(y << 7) + (uint32_t)x)
                             : (0x1000u + (uint32_t)((y - 32) << 7) + (uint32_t)x);
    g_vm->ram[addr] = v;
}

static inline void draw_hline(int x0, int x1, int y, uint8_t col) {
    if (y < (int)g_vm->ram[0x5F21] || y >= (int)g_vm->ram[0x5F23]) return;
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    int cx0 = (int)g_vm->ram[0x5F20], cx1 = (int)g_vm->ram[0x5F22] - 1;
    if (x0 < cx0) x0 = cx0;
    if (x1 > cx1) x1 = cx1;
    if (x0 > x1) return;
    uint16_t fillp = (uint16_t)(g_vm->ram[0x5F31] | ((uint16_t)g_vm->ram[0x5F32] << 8));
    if (fillp == 0) {
        uint8_t mapped = g_vm->ram[0x5F00 + (col & 0x0Fu)] & 0x0Fu;
        uint8_t *row = &g_vm->ram[0x6000u + (uint32_t)(y << 6)];
        if (x0 & 1) {
            row[x0 >> 1] = (uint8_t)((row[x0 >> 1] & 0x0Fu) | (mapped << 4));
            x0++;
        }
        if (x0 <= x1 && !(x1 & 1)) {
            row[x1 >> 1] = (uint8_t)((row[x1 >> 1] & 0xF0u) | mapped);
            x1--;
        }
        if (x0 <= x1) {
            uint8_t packed = (uint8_t)(mapped | (mapped << 4));
            memset(row + (x0 >> 1), packed, (size_t)((x1 - x0 + 1) >> 1));
        }
    } else {
        for (int x = x0; x <= x1; x++) raw_pset(x, y, col);
    }
}

/* Fast-path clipped 8x8 sprite blitter (unflipped aligned fast path for map()!) */
static void draw_sprite_8x8(int n, int sx, int sy, bool flip_x, bool flip_y) {
    if ((unsigned)n > 255u) return;
    int cx0 = (int)g_vm->ram[0x5F20], cy0 = (int)g_vm->ram[0x5F21];
    int cx1 = (int)g_vm->ram[0x5F22], cy1 = (int)g_vm->ram[0x5F23];
    if (sx + 8 <= cx0 || sx >= cx1 || sy + 8 <= cy0 || sy >= cy1) return;

    int tx_byte = (n & 15) * 4;
    int ty_base = (n >> 4) * 8;
    const uint8_t *pal = &g_vm->ram[0x5F00];
    uint8_t *ram = g_vm->ram;

    /* Ultra-fast unflipped, unclipped, even-X path (90% of Celeste/Jelpi map() tiles!) */
    if (!flip_x && !flip_y && sx >= cx0 && sx + 8 <= cx1 && sy >= cy0 && sy + 8 <= cy1 && (sx & 1) == 0) {
        const uint8_t *srow = &ram[(ty_base << 6) + tx_byte];
        uint8_t *drow = &ram[0x6000u + (sy << 6) + (sx >> 1)];
        for (int py = 0; py < 8; py++, srow += 64, drow += 64) {
            for (int bx = 0; bx < 4; bx++) {
                uint8_t sb = srow[bx];
                uint8_t p0 = pal[sb & 0x0Fu];
                uint8_t p1 = pal[sb >> 4];
                if (!((p0 | p1) & 0x10u)) {
                    drow[bx] = (uint8_t)((p0 & 0x0Fu) | ((p1 & 0x0Fu) << 4));
                } else {
                    uint8_t db = drow[bx];
                    if (!(p0 & 0x10u)) db = (uint8_t)((db & 0xF0u) | (p0 & 0x0Fu));
                    if (!(p1 & 0x10u)) db = (uint8_t)((db & 0x0Fu) | ((p1 & 0x0Fu) << 4));
                    drow[bx] = db;
                }
            }
        }
        return;
    }

    int py0 = (sy < cy0) ? (cy0 - sy) : 0;
    int py1 = (sy + 8 > cy1) ? (cy1 - sy) : 8;
    int px0 = (sx < cx0) ? (cx0 - sx) : 0;
    int px1 = (sx + 8 > cx1) ? (cx1 - sx) : 8;

    for (int py = py0; py < py1; py++) {
        int src_y = ty_base + (flip_y ? (7 - py) : py);
        const uint8_t *srow = &ram[(src_y << 6) + tx_byte];
        uint8_t *drow = &ram[0x6000u + ((sy + py) << 6)];
        for (int px = px0; px < px1; px++) {
            int spx = flip_x ? (7 - px) : px;
            uint8_t sb = srow[spx >> 1];
            uint8_t c = (spx & 1) ? (uint8_t)(sb >> 4) : (uint8_t)(sb & 0x0Fu);
            uint8_t p = pal[c];
            if (p & 0x10u) continue; /* transparent */
            int dx = sx + px;
            uint8_t *dp = &drow[dx >> 1];
            if (dx & 1) *dp = (uint8_t)((*dp & 0x0Fu) | ((p & 0x0Fu) << 4));
            else        *dp = (uint8_t)((*dp & 0xF0u) | (p & 0x0Fu));
        }
    }
}

/* ============================================================================
 * PICO-8 Lua C API Bindings
 * ============================================================================ */

static int l_cls(lua_State *L) {
    uint8_t c = lua_isnoneornil(L, 1) ? 0u : (uint8_t)((int)lua_tonumber(L, 1) & 0x0Fu);
    uint8_t packed = (uint8_t)(c | (c << 4));
    memset(&g_vm->ram[0x6000], packed, 0x2000u);
    g_vm->ram[0x5F26] = 0; g_vm->ram[0x5F27] = 0;
    return 0;
}

static int l_pset(lua_State *L) {
    int x = (int)lua_tonumber(L, 1) - cam_x();
    int y = (int)lua_tonumber(L, 2) - cam_y();
    raw_pset(x, y, get_pen(L, 3));
    return 0;
}

static int l_pget(lua_State *L) {
    int x = (int)lua_tonumber(L, 1) - cam_x();
    int y = (int)lua_tonumber(L, 2) - cam_y();
    lua_pushnumber(L, lua_Number((int32_t)raw_pget(x, y)));
    return 1;
}

static int l_line(lua_State *L) {
    int narg = lua_gettop(L);
    if (narg == 0) {
        g_vm->ram[0x5F35] = 0; /* invalidate line endpoint */
        return 0;
    }
    int x0, y0, x1, y1;
    uint8_t col;
    if (narg <= 3) {
        x1 = (int)lua_tonumber(L, 1);
        y1 = (int)lua_tonumber(L, 2);
        col = get_pen(L, 3);
        if (g_vm->ram[0x5F35]) {
            x0 = (int16_t)(g_vm->ram[0x5F3C] | ((uint16_t)g_vm->ram[0x5F3D] << 8));
            y0 = (int16_t)(g_vm->ram[0x5F3E] | ((uint16_t)g_vm->ram[0x5F3F] << 8));
        } else {
            x0 = x1; y0 = y1;
        }
    } else {
        x0 = (int)lua_tonumber(L, 1);
        y0 = (int)lua_tonumber(L, 2);
        x1 = (int)lua_tonumber(L, 3);
        y1 = (int)lua_tonumber(L, 4);
        col = get_pen(L, 5);
    }
    g_vm->ram[0x5F3C] = (uint8_t)(x1 & 0xFF); g_vm->ram[0x5F3D] = (uint8_t)((x1 >> 8) & 0xFF);
    g_vm->ram[0x5F3E] = (uint8_t)(y1 & 0xFF); g_vm->ram[0x5F3F] = (uint8_t)((y1 >> 8) & 0xFF);
    g_vm->ram[0x5F35] = 1;
    x0 -= cam_x(); y0 -= cam_y(); x1 -= cam_x(); y1 -= cam_y();
    int dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;
    while (1) {
        raw_pset(x0, y0, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 <  dx) { err += dx; y0 += sy; }
    }
    return 0;
}

static int l_rect(lua_State *L) {
    int x0 = (int)lua_tonumber(L, 1) - cam_x();
    int y0 = (int)lua_tonumber(L, 2) - cam_y();
    int x1 = (int)lua_tonumber(L, 3) - cam_x();
    int y1 = (int)lua_tonumber(L, 4) - cam_y();
    uint8_t col = get_pen(L, 5);
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    draw_hline(x0, x1, y0, col);
    draw_hline(x0, x1, y1, col);
    for (int y = y0; y <= y1; y++) { raw_pset(x0, y, col); raw_pset(x1, y, col); }
    return 0;
}

static int l_rectfill(lua_State *L) {
    int x0 = (int)lua_tonumber(L, 1) - cam_x();
    int y0 = (int)lua_tonumber(L, 2) - cam_y();
    int x1 = (int)lua_tonumber(L, 3) - cam_x();
    int y1 = (int)lua_tonumber(L, 4) - cam_y();
    uint8_t col = get_pen(L, 5);
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    int cx0 = (int)g_vm->ram[0x5F20], cy0 = (int)g_vm->ram[0x5F21];
    int cx1 = (int)g_vm->ram[0x5F22] - 1, cy1 = (int)g_vm->ram[0x5F23] - 1;
    if (x0 < cx0) x0 = cx0; if (x1 > cx1) x1 = cx1;
    if (y0 < cy0) y0 = cy0; if (y1 > cy1) y1 = cy1;
    for (int y = y0; y <= y1; y++) draw_hline(x0, x1, y, col);
    return 0;
}

static int l_circ(lua_State *L) {
    int cx = (int)lua_tonumber(L, 1) - cam_x();
    int cy = (int)lua_tonumber(L, 2) - cam_y();
    int r  = lua_isnoneornil(L, 3) ? 4 : (int)lua_tonumber(L, 3);
    uint8_t col = get_pen(L, 4);
    if (r < 0) return 0;
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        raw_pset(cx + x, cy + y, col); raw_pset(cx + y, cy + x, col);
        raw_pset(cx - y, cy + x, col); raw_pset(cx - x, cy + y, col);
        raw_pset(cx - x, cy - y, col); raw_pset(cx - y, cy - x, col);
        raw_pset(cx + y, cy - x, col); raw_pset(cx + x, cy - y, col);
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x + 1); }
    }
    return 0;
}

static int l_circfill(lua_State *L) {
    int cx = (int)lua_tonumber(L, 1) - cam_x();
    int cy = (int)lua_tonumber(L, 2) - cam_y();
    int r  = lua_isnoneornil(L, 3) ? 4 : (int)lua_tonumber(L, 3);
    uint8_t col = get_pen(L, 4);
    if (r < 0) return 0;
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        draw_hline(cx - x, cx + x, cy + y, col);
        draw_hline(cx - x, cx + x, cy - y, col);
        draw_hline(cx - y, cx + y, cy + x, col);
        draw_hline(cx - y, cx + y, cy - x, col);
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x + 1); }
    }
    return 0;
}

static int l_oval_impl(lua_State *L, bool filled) {
    int x0 = (int)lua_tonumber(L, 1) - cam_x();
    int y0 = (int)lua_tonumber(L, 2) - cam_y();
    int x1 = (int)lua_tonumber(L, 3) - cam_x();
    int y1 = (int)lua_tonumber(L, 4) - cam_y();
    uint8_t col = get_pen(L, 5);
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    int rx = (x1 - x0) / 2, ry = (y1 - y0) / 2;
    int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
    if (rx == 0 || ry == 0) {
        for (int y = y0; y <= y1; y++) draw_hline(x0, x1, y, col);
        return 0;
    }
    int64_t rx2 = (int64_t)rx * rx, ry2 = (int64_t)ry * ry;
    int prev_x = rx;
    for (int y = 0; y <= ry; y++) {
        int x = prev_x;
        while (x > 0 && (int64_t)x * x * ry2 + (int64_t)y * y * rx2 > rx2 * ry2) x--;
        if (filled) {
            draw_hline(cx - x, cx + x, cy + y, col);
            draw_hline(cx - x, cx + x, cy - y, col);
        } else {
            int xa = x, xb = prev_x;
            for (int px = xa; px <= xb; px++) {
                raw_pset(cx + px, cy + y, col); raw_pset(cx - px, cy + y, col);
                raw_pset(cx + px, cy - y, col); raw_pset(cx - px, cy - y, col);
            }
        }
        prev_x = x;
    }
    return 0;
}

static int l_oval(lua_State *L)     { return l_oval_impl(L, false); }
static int l_ovalfill(lua_State *L) { return l_oval_impl(L, true);  }

static int l_spr(lua_State *L) {
    int n = (int)lua_tonumber(L, 1);
    int x = (int)lua_tonumber(L, 2) - cam_x();
    int y = (int)lua_tonumber(L, 3) - cam_y();
    int pw = lua_isnoneornil(L, 4) ? 8 : (int)(lua_tonumber(L, 4) * lua_Number(8));
    int ph = lua_isnoneornil(L, 5) ? 8 : (int)(lua_tonumber(L, 5) * lua_Number(8));
    bool fx = lua_toboolean(L, 6) != 0;
    bool fy = lua_toboolean(L, 7) != 0;
    if (pw == 8 && ph == 8) {
        draw_sprite_8x8(n, x, y, fx, fy);
    } else if (pw > 0 && ph > 0) {
        int sx0 = (n & 15) * 8;
        int sy0 = (n >> 4) * 8;
        for (int py = 0; py < ph; py++) {
            int dy = y + (fy ? (ph - 1 - py) : py);
            for (int px = 0; px < pw; px++) {
                uint8_t c = raw_sget(sx0 + px, sy0 + py);
                if (g_vm->ram[0x5F00 + c] & 0x10u) continue;
                raw_pset_solid(x + (fx ? (pw - 1 - px) : px), dy, c);
            }
        }
    }
    return 0;
}

static int l_sspr(lua_State *L) {
    int sx = (int)lua_tonumber(L, 1);
    int sy = (int)lua_tonumber(L, 2);
    int sw = (int)lua_tonumber(L, 3);
    int sh = (int)lua_tonumber(L, 4);
    int dx = (int)lua_tonumber(L, 5) - cam_x();
    int dy = (int)lua_tonumber(L, 6) - cam_y();
    int dw = lua_isnoneornil(L, 7) ? sw : (int)lua_tonumber(L, 7);
    int dh = lua_isnoneornil(L, 8) ? sh : (int)lua_tonumber(L, 8);
    bool fx = lua_toboolean(L, 9) != 0;
    bool fy = lua_toboolean(L, 10) != 0;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return 0;

    int cx0 = (int)g_vm->ram[0x5F20], cy0 = (int)g_vm->ram[0x5F21];
    int cx1 = (int)g_vm->ram[0x5F22], cy1 = (int)g_vm->ram[0x5F23];
    int py0 = (dy < cy0) ? (cy0 - dy) : 0;
    int py1 = (dy + dh > cy1) ? (cy1 - dy) : dh;
    int px0 = (dx < cx0) ? (cx0 - dx) : 0;
    int px1 = (dx + dw > cx1) ? (cx1 - dx) : dw;
    if (px0 >= px1 || py0 >= py1) return 0;

    int32_t step_x = (sw << 16) / dw;
    int32_t step_y = (sh << 16) / dh;
    const uint8_t *pal = &g_vm->ram[0x5F00];
    uint8_t *ram = g_vm->ram;

    int32_t sy_fp = py0 * step_y;
    for (int py = py0; py < py1; py++, sy_fp += step_y) {
        int src_y = sy + (fy ? (sh - 1 - (sy_fp >> 16)) : (sy_fp >> 16));
        if ((unsigned)src_y >= 128u) continue;
        const uint8_t *srow = &ram[src_y << 6];
        uint8_t *drow = &ram[0x6000u + ((dy + py) << 6)];
        int32_t sx_fp = px0 * step_x;
        for (int px = px0; px < px1; px++, sx_fp += step_x) {
            int src_x = sx + (fx ? (sw - 1 - (sx_fp >> 16)) : (sx_fp >> 16));
            if ((unsigned)src_x >= 128u) continue;
            uint8_t sb = srow[src_x >> 1];
            uint8_t c = (src_x & 1) ? (uint8_t)(sb >> 4) : (uint8_t)(sb & 0x0Fu);
            uint8_t p = pal[c];
            if (p & 0x10u) continue;
            int out_x = dx + px;
            uint8_t *dp = &drow[out_x >> 1];
            if (out_x & 1) *dp = (uint8_t)((*dp & 0x0Fu) | ((p & 0x0Fu) << 4));
            else           *dp = (uint8_t)((*dp & 0xF0u) | (p & 0x0Fu));
        }
    }
    return 0;
}

static int l_map(lua_State *L) {
    int celx = (int)lua_tonumber(L, 1);
    int cely = (int)lua_tonumber(L, 2);
    int sx   = (int)lua_tonumber(L, 3) - cam_x();
    int sy   = (int)lua_tonumber(L, 4) - cam_y();
    int celw = lua_isnoneornil(L, 5) ? 128 : (int)lua_tonumber(L, 5);
    int celh = lua_isnoneornil(L, 6) ? 64  : (int)lua_tonumber(L, 6);
    uint8_t layer = lua_isnoneornil(L, 7) ? 0u : (uint8_t)((int)lua_tonumber(L, 7) & 0xFF);
    int cx0 = (int)g_vm->ram[0x5F20], cy0 = (int)g_vm->ram[0x5F21];
    int cx1 = (int)g_vm->ram[0x5F22], cy1 = (int)g_vm->ram[0x5F23];
    for (int ty = 0; ty < celh; ty++) {
        int dy = sy + ty * 8;
        if (dy >= cy1 || dy + 8 <= cy0) continue;
        for (int tx = 0; tx < celw; tx++) {
            int dx = sx + tx * 8;
            if (dx >= cx1 || dx + 8 <= cx0) continue;
            uint8_t n = raw_mget(celx + tx, cely + ty);
            if (n == 0) continue;
            if (layer && (g_vm->ram[0x3000 + n] & layer) != layer) continue;
            draw_sprite_8x8(n, dx, dy, false, false);
        }
    }
    return 0;
}

static int l_mget(lua_State *L) {
    lua_pushnumber(L, lua_Number((int32_t)raw_mget((int)lua_tonumber(L, 1), (int)lua_tonumber(L, 2))));
    return 1;
}

static int l_mset(lua_State *L) {
    raw_mset((int)lua_tonumber(L, 1), (int)lua_tonumber(L, 2), (uint8_t)((int)lua_tonumber(L, 3) & 0xFF));
    return 0;
}

static int l_sget(lua_State *L) {
    lua_pushnumber(L, lua_Number((int32_t)raw_sget((int)lua_tonumber(L, 1), (int)lua_tonumber(L, 2))));
    return 1;
}

static int l_sset(lua_State *L) {
    raw_sset((int)lua_tonumber(L, 1), (int)lua_tonumber(L, 2), get_pen(L, 3));
    return 0;
}

static int l_fget(lua_State *L) {
    int n = (int)lua_tonumber(L, 1) & 0xFF;
    uint8_t flags = g_vm->ram[0x3000 + n];
    if (lua_isnoneornil(L, 2)) {
        lua_pushnumber(L, lua_Number((int32_t)flags));
    } else {
        int f = (int)lua_tonumber(L, 2) & 7;
        lua_pushboolean(L, (flags >> f) & 1);
    }
    return 1;
}

static int l_fset(lua_State *L) {
    int n = (int)lua_tonumber(L, 1) & 0xFF;
    if (lua_isnoneornil(L, 3)) {
        g_vm->ram[0x3000 + n] = (uint8_t)((int)lua_tonumber(L, 2) & 0xFF);
    } else {
        int f = (int)lua_tonumber(L, 2) & 7;
        if (lua_toboolean(L, 3)) g_vm->ram[0x3000 + n] |= (uint8_t)(1u << f);
        else                     g_vm->ram[0x3000 + n] &= (uint8_t)~(1u << f);
    }
    return 0;
}

static int l_pal(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        for (int i = 0; i < 16; i++) {
            g_vm->ram[0x5F00 + i] = (uint8_t)(i | (i == 0 ? 0x10u : 0x00u));
            g_vm->ram[0x5F10 + i] = (uint8_t)i;
        }
        return 0;
    }
    if (lua_istable(L, 1)) {
        int p = lua_isnoneornil(L, 2) ? 0 : (int)lua_tonumber(L, 2);
        lua_pushnil(L);
        while (lua_next(L, 1) != 0) {
            int c0 = (int)lua_tonumber(L, -2) & 0x0F;
            int c1 = (int)lua_tonumber(L, -1) & 0x0F;
            if (p == 0) g_vm->ram[0x5F00 + c0] = (uint8_t)((g_vm->ram[0x5F00 + c0] & 0x10u) | c1);
            else        g_vm->ram[0x5F10 + c0] = (uint8_t)c1;
            lua_pop(L, 1);
        }
        return 0;
    }
    if (lua_isnoneornil(L, 2)) {
        /* 1-arg reset: pal(0) resets draw palette, pal(1) resets screen palette */
        int p = (int)lua_tonumber(L, 1);
        if (p == 0) {
            for (int i = 0; i < 16; i++) g_vm->ram[0x5F00 + i] = (uint8_t)((g_vm->ram[0x5F00 + i] & 0x10u) | i);
        } else {
            for (int i = 0; i < 16; i++) g_vm->ram[0x5F10 + i] = (uint8_t)i;
        }
        return 0;
    }
    int c0 = (int)lua_tonumber(L, 1) & 0x0F;
    int c1 = (int)lua_tonumber(L, 2) & 0x0F;
    int p  = lua_isnoneornil(L, 3) ? 0 : (int)lua_tonumber(L, 3);
    if (p == 0) g_vm->ram[0x5F00 + c0] = (uint8_t)((g_vm->ram[0x5F00 + c0] & 0x10u) | c1);
    else        g_vm->ram[0x5F10 + c0] = (uint8_t)c1;
    return 0;
}

static int l_palt(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        for (int i = 0; i < 16; i++) {
            if (i == 0) g_vm->ram[0x5F00 + i] |= 0x10u;
            else        g_vm->ram[0x5F00 + i] &= 0x0Fu;
        }
        return 0;
    }
    if (lua_isnoneornil(L, 2)) {
        uint16_t mask = (uint16_t)((int)lua_tonumber(L, 1));
        for (int i = 0; i < 16; i++) {
            if ((mask >> (15 - i)) & 1u) g_vm->ram[0x5F00 + i] |= 0x10u;
            else                         g_vm->ram[0x5F00 + i] &= 0x0Fu;
        }
        return 0;
    }
    int c = (int)lua_tonumber(L, 1) & 0x0F;
    if (lua_toboolean(L, 2)) g_vm->ram[0x5F00 + c] |= 0x10u;
    else                     g_vm->ram[0x5F00 + c] &= 0x0Fu;
    return 0;
}

static int l_camera(lua_State *L) {
    int16_t ox = cam_x(), oy = cam_y();
    int16_t x = lua_isnoneornil(L, 1) ? 0 : (int16_t)lua_tonumber(L, 1);
    int16_t y = lua_isnoneornil(L, 2) ? 0 : (int16_t)lua_tonumber(L, 2);
    set_cam(x, y);
    lua_pushnumber(L, lua_Number((int32_t)ox));
    lua_pushnumber(L, lua_Number((int32_t)oy));
    return 2;
}

static int l_clip(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        g_vm->ram[0x5F20] = 0; g_vm->ram[0x5F21] = 0;
        g_vm->ram[0x5F22] = 128; g_vm->ram[0x5F23] = 128;
        return 0;
    }
    int x = (int)lua_tonumber(L, 1);
    int y = (int)lua_tonumber(L, 2);
    int w = (int)lua_tonumber(L, 3);
    int h = (int)lua_tonumber(L, 4);
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    int x1 = x + w, y1 = y + h;
    if (x1 > 128) x1 = 128; if (y1 > 128) y1 = 128;
    if (x1 < x) x1 = x;     if (y1 < y) y1 = y;
    g_vm->ram[0x5F20] = (uint8_t)x;  g_vm->ram[0x5F21] = (uint8_t)y;
    g_vm->ram[0x5F22] = (uint8_t)x1; g_vm->ram[0x5F23] = (uint8_t)y1;
    return 0;
}

static int l_color(lua_State *L) {
    uint8_t old = g_vm->ram[0x5F25];
    g_vm->ram[0x5F25] = lua_isnoneornil(L, 1) ? 6u : (uint8_t)((int)lua_tonumber(L, 1) & 0xFFu);
    lua_pushnumber(L, lua_Number((int32_t)old));
    return 1;
}

static int l_cursor(lua_State *L) {
    uint8_t ox = g_vm->ram[0x5F26], oy = g_vm->ram[0x5F27], oc = g_vm->ram[0x5F25];
    g_vm->ram[0x5F26] = lua_isnoneornil(L, 1) ? 0u : (uint8_t)((int)lua_tonumber(L, 1) & 0xFFu);
    g_vm->ram[0x5F27] = lua_isnoneornil(L, 2) ? 0u : (uint8_t)((int)lua_tonumber(L, 2) & 0xFFu);
    if (!lua_isnoneornil(L, 3)) g_vm->ram[0x5F25] = (uint8_t)((int)lua_tonumber(L, 3) & 0xFFu);
    lua_pushnumber(L, lua_Number((int32_t)ox));
    lua_pushnumber(L, lua_Number((int32_t)oy));
    lua_pushnumber(L, lua_Number((int32_t)oc));
    return 3;
}

static int l_fillp(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        g_vm->ram[0x5F31] = 0; g_vm->ram[0x5F32] = 0; g_vm->ram[0x5F33] = 0;
        return 0;
    }
    int32_t bits = lua_tonumber(L, 1).bits();
    uint16_t pat = (uint16_t)((bits >> 16) & 0xFFFF);
    g_vm->ram[0x5F31] = (uint8_t)(pat & 0xFF);
    g_vm->ram[0x5F32] = (uint8_t)(pat >> 8);
    g_vm->ram[0x5F33] = (bits & 0x8000) ? 1u : 0u;
    return 0;
}

static int l_print(lua_State *L) {
    const char *s = luaL_tolstring(L, 1, nullptr);
    int x, y;
    uint8_t col;
    if (lua_isnoneornil(L, 2)) {
        x = g_vm->ram[0x5F26];
        y = g_vm->ram[0x5F27];
        col = g_vm->ram[0x5F25] & 0x0Fu;
    } else if (lua_isnoneornil(L, 3)) {
        x = g_vm->ram[0x5F26];
        y = g_vm->ram[0x5F27];
        col = (uint8_t)((int)lua_tonumber(L, 2) & 0x0Fu);
        g_vm->ram[0x5F25] = col;
    } else {
        x = (int)lua_tonumber(L, 2);
        y = (int)lua_tonumber(L, 3);
        col = get_pen(L, 4);
    }
    int cx = x - cam_x(), cy = y - cam_y();
    int start_cx = cx;
    if (s) {
        while (*s) {
            uint8_t u = (uint8_t)*s++;
            if (u == '\n') { cx = start_cx; cy += 6; continue; }
            /* Decode PICO-8 UTF-8 button emojis & P8SCII glyphs (0x83,0x8B,0x8E,0x91,0x94,0x97) */
            char mapped_ch = 0;
            if (u == 0xE2u && (uint8_t)s[0] == 0x9Du && (uint8_t)s[1] == 0x8Eu) { /* ❎ */
                s += 2; mapped_ch = 'X';
            } else if (u == 0xF0u && (uint8_t)s[0] == 0x9Fu && (uint8_t)s[1] == 0x85u && (uint8_t)s[2] == 0xBEu) { /* 🅾 */
                s += 3; mapped_ch = 'O';
            } else if (u == 0xE2u && (uint8_t)s[0] == 0xACu && (uint8_t)s[1] == 0x85u) { /* ⬅ */
                s += 2; mapped_ch = '<';
            } else if (u == 0xE2u && (uint8_t)s[0] == 0x9Eu && (uint8_t)s[1] == 0xA1u) { /* ➡ */
                s += 2; mapped_ch = '>';
            } else if (u == 0xE2u && (uint8_t)s[0] == 0xACu && (uint8_t)s[1] == 0x86u) { /* ⬆ */
                s += 2; mapped_ch = '^';
            } else if (u == 0xE2u && (uint8_t)s[0] == 0xACu && (uint8_t)s[1] == 0x87u) { /* ⬇ */
                s += 2; mapped_ch = 'V';
            } else if (u == 0xEFu && (uint8_t)s[0] == 0xB8u && (uint8_t)s[1] == 0x8Fu) { /* variation selector-16 */
                s += 2; continue;
            } else if (u == 0x8Eu) { mapped_ch = 'O'; }
            else if (u == 0x97u)   { mapped_ch = 'X'; }
            else if (u == 0x8Bu)   { mapped_ch = '<'; }
            else if (u == 0x91u)   { mapped_ch = '>'; }
            else if (u == 0x94u)   { mapped_ch = '^'; }
            else if (u == 0x83u)   { mapped_ch = 'V'; }
            else if (u >= 0x80u)   { continue; }
            else {
                mapped_ch = (char)u;
                if (mapped_ch >= 'a' && mapped_ch <= 'z') mapped_ch = (char)(mapped_ch - 'a' + 'A');
            }
            if (mapped_ch >= 32 && mapped_ch < 96) {
                const uint8_t *g = P8_FONT[mapped_ch - 32];
                for (int r = 0; r < 5; r++) {
                    uint8_t bits = g[r];
                    for (int c = 0; c < 4; c++) {
                        if (bits & (8u >> c)) raw_pset_solid(cx + c, cy + r, col);
                    }
                }
            }
            cx += 4;
        }
    }
    g_vm->ram[0x5F26] = (uint8_t)x;
    g_vm->ram[0x5F27] = (uint8_t)(y + 6);
    lua_pop(L, 1); /* pop tolstring result */
    lua_pushnumber(L, lua_Number((int32_t)(cx + cam_x())));
    return 1;
}

static int l_btn(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        lua_pushnumber(L, lua_Number((int32_t)g_vm->btns_cur));
        return 1;
    }
    int b = (int)lua_tonumber(L, 1);
    int p = lua_isnoneornil(L, 2) ? 0 : (int)lua_tonumber(L, 2);
    bool pressed = (p == 0 && b >= 0 && b < 6) ? ((g_vm->btns_cur & (1u << b)) != 0) : false;
    lua_pushboolean(L, pressed ? 1 : 0);
    return 1;
}

static int l_btnp(lua_State *L) {
    /* Real PICO-8 btnp repeat: 15/4 frames at 30 FPS, 30/8 frames at 60 FPS */
    uint8_t delay = (g_vm->target_fps == 60) ? 30u : 15u;
    uint8_t rep   = (g_vm->target_fps == 60) ? 8u  : 4u;
    uint8_t mask = 0;
    for (int i = 0; i < 6; i++) {
        uint8_t h = g_vm->btn_hold[i];
        if (h == 1u || (h >= delay && ((h - delay) % rep) == 0u)) mask |= (uint8_t)(1u << i);
    }
    if (lua_isnoneornil(L, 1)) {
        lua_pushnumber(L, lua_Number((int32_t)mask));
        return 1;
    }
    int b = (int)lua_tonumber(L, 1);
    int p = lua_isnoneornil(L, 2) ? 0 : (int)lua_tonumber(L, 2);
    bool pressed = (p == 0 && b >= 0 && b < 6) ? ((mask & (1u << b)) != 0) : false;
    lua_pushboolean(L, pressed ? 1 : 0);
    return 1;
}

static int l_rnd(lua_State *L) {
    g_rng_hi = (g_rng_hi << 16) | (g_rng_hi >> 16);
    g_rng_hi += g_rng_lo;
    g_rng_lo += g_rng_hi;
    if (lua_istable(L, 1)) {
        int n = (int)lua_rawlen(L, 1);
        if (n <= 0) { lua_pushnil(L); return 1; }
        lua_rawgeti(L, 1, (int)(g_rng_hi % (uint32_t)n) + 1);
        return 1;
    }
    int32_t max_bits = lua_isnoneornil(L, 1) ? 0x10000 : lua_tonumber(L, 1).bits();
    if (max_bits <= 0) { lua_pushnumber(L, lua_Number(0)); return 1; }
    int32_t r = (int32_t)(g_rng_hi % (uint32_t)max_bits);
    lua_pushnumber(L, lua_Number::frombits(r));
    return 1;
}

static int l_srand(lua_State *L) {
    uint32_t s = (uint32_t)lua_tonumber(L, 1).bits();
    if (s == 0) { g_rng_hi = 0x60009755u; g_rng_lo = 0xDEAD53EDu; }
    else        { g_rng_hi = s ^ 0xBEAD29BAu; g_rng_lo = s; }
    for (int i = 0; i < 8; i++) {
        g_rng_hi = (g_rng_hi << 16) | (g_rng_hi >> 16);
        g_rng_hi += g_rng_lo; g_rng_lo += g_rng_hi;
    }
    return 0;
}

static int l_peek(lua_State *L) {
    uint32_t a = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    int n = lua_isnoneornil(L, 2) ? 1 : (int)lua_tonumber(L, 2);
    if (n < 1) return 0;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        lua_pushnumber(L, lua_Number((int32_t)g_vm->ram[(a + (uint32_t)i) & 0x7FFFu]));
    }
    return n;
}

static int l_poke(lua_State *L) {
    uint32_t a = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    int top = lua_gettop(L);
    for (int i = 2; i <= top; i++) {
        g_vm->ram[(a + (uint32_t)(i - 2)) & 0x7FFFu] = (uint8_t)((int)lua_tonumber(L, i) & 0xFF);
    }
    return 0;
}

static int l_peek2(lua_State *L) {
    uint32_t a = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    int16_t v = (int16_t)(g_vm->ram[a] | ((uint16_t)g_vm->ram[(a + 1u) & 0x7FFFu] << 8));
    lua_pushnumber(L, lua_Number((int32_t)v));
    return 1;
}

static int l_poke2(lua_State *L) {
    uint32_t a = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    uint16_t v = (uint16_t)((int)lua_tonumber(L, 2));
    g_vm->ram[a] = (uint8_t)(v & 0xFF);
    g_vm->ram[(a + 1u) & 0x7FFFu] = (uint8_t)(v >> 8);
    return 0;
}

static int l_peek4(lua_State *L) {
    uint32_t a = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    int32_t v = (int32_t)((uint32_t)g_vm->ram[a] |
                          ((uint32_t)g_vm->ram[(a + 1u) & 0x7FFFu] << 8) |
                          ((uint32_t)g_vm->ram[(a + 2u) & 0x7FFFu] << 16) |
                          ((uint32_t)g_vm->ram[(a + 3u) & 0x7FFFu] << 24));
    lua_pushnumber(L, lua_Number::frombits(v));
    return 1;
}

static int l_poke4(lua_State *L) {
    uint32_t a = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    uint32_t v = (uint32_t)lua_tonumber(L, 2).bits();
    g_vm->ram[a] = (uint8_t)v;
    g_vm->ram[(a + 1u) & 0x7FFFu] = (uint8_t)(v >> 8);
    g_vm->ram[(a + 2u) & 0x7FFFu] = (uint8_t)(v >> 16);
    g_vm->ram[(a + 3u) & 0x7FFFu] = (uint8_t)(v >> 24);
    return 0;
}

static int l_memcpy(lua_State *L) {
    uint32_t dst = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    uint32_t src = (uint32_t)((int)lua_tonumber(L, 2)) & 0x7FFFu;
    int len = (int)lua_tonumber(L, 3);
    if (len <= 0) return 0;
    if (dst + (uint32_t)len > 0x8000u) len = (int)(0x8000u - dst);
    if (src + (uint32_t)len > 0x8000u) len = (int)(0x8000u - src);
    if (len > 0) memmove(&g_vm->ram[dst], &g_vm->ram[src], (size_t)len);
    return 0;
}

static int l_memset(lua_State *L) {
    uint32_t dst = (uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu;
    uint8_t val  = (uint8_t)((int)lua_tonumber(L, 2) & 0xFF);
    int len = (int)lua_tonumber(L, 3);
    if (len <= 0) return 0;
    if (dst + (uint32_t)len > 0x8000u) len = (int)(0x8000u - dst);
    if (len > 0) memset(&g_vm->ram[dst], val, (size_t)len);
    return 0;
}

static int l_reload(lua_State *L) {
    uint32_t dst = lua_isnoneornil(L, 1) ? 0u : ((uint32_t)((int)lua_tonumber(L, 1)) & 0x7FFFu);
    uint32_t src = lua_isnoneornil(L, 2) ? 0u : ((uint32_t)((int)lua_tonumber(L, 2)) & 0x7FFFu);
    uint32_t len = lua_isnoneornil(L, 3) ? P8_ROM_DATA_SIZE : (uint32_t)((int)lua_tonumber(L, 3));
    uint32_t base_off = g_vm->cart_base_off;
    if (!lua_isnoneornil(L, 4) && g_vm->lookup_cb) {
        const char *fname = lua_tostring(L, 4);
        uint32_t other_off = 0, other_lua = 0;
        if (fname && g_vm->lookup_cb(g_vm->lookup_ctx, fname, &other_off, &other_lua) == 0) {
            base_off = other_off;
        }
    }
    if (src < P8_ROM_DATA_SIZE && g_vm->read_cb) {
        if (src + len > P8_ROM_DATA_SIZE) len = P8_ROM_DATA_SIZE - src;
        if (dst + len > 0x8000u) len = 0x8000u - dst;
        g_vm->read_cb(g_vm->read_ctx, base_off + src, &g_vm->ram[dst], len);
    }
    return 0;
}

static int l_load(lua_State *L) {
    const char *fname = lua_tostring(L, 1);
    if (fname && fname[0]) {
        strncpy(g_vm->next_cart, fname, sizeof(g_vm->next_cart) - 1);
        g_vm->next_cart[sizeof(g_vm->next_cart) - 1] = '\0';
        g_vm->load_requested = 1;
    }
    return 0;
}

static int l_cartdata(lua_State *L) {
    const char *id = lua_tostring(L, 1);
    if (!id || !id[0]) return 0;
    strncpy(g_vm->cartdata_id, id, sizeof(g_vm->cartdata_id) - 1);
    g_vm->cartdata_id[sizeof(g_vm->cartdata_id) - 1] = '\0';
    g_vm->cartdata_active = 1;
    if (g_vm->cartdata_cb) {
        g_vm->cartdata_cb(g_vm->cartdata_ctx, g_vm->cartdata_id, &g_vm->ram[0x5E00u]);
    }
    return 0;
}

static int l_dget(lua_State *L) {
    uint32_t idx = (uint32_t)((int)lua_tonumber(L, 1)) & 63u;
    uint32_t a = 0x5E00u + idx * 4u;
    int32_t v = (int32_t)((uint32_t)g_vm->ram[a] | ((uint32_t)g_vm->ram[a + 1] << 8) |
                          ((uint32_t)g_vm->ram[a + 2] << 16) | ((uint32_t)g_vm->ram[a + 3] << 24));
    lua_pushnumber(L, lua_Number::frombits(v));
    return 1;
}

static int l_dset(lua_State *L) {
    uint32_t idx = (uint32_t)((int)lua_tonumber(L, 1)) & 63u;
    uint32_t a = 0x5E00u + idx * 4u;
    uint32_t v = (uint32_t)lua_tonumber(L, 2).bits();
    g_vm->ram[a] = (uint8_t)v; g_vm->ram[a + 1] = (uint8_t)(v >> 8);
    g_vm->ram[a + 2] = (uint8_t)(v >> 16); g_vm->ram[a + 3] = (uint8_t)(v >> 24);
    g_vm->cartdata_dirty = 1;
    return 0;
}

static int l_time(lua_State *L) {
    int32_t secs_fx = (int32_t)(((int64_t)g_vm->frame_count << 16) / (int64_t)g_vm->target_fps);
    lua_pushnumber(L, lua_Number::frombits(secs_fx));
    return 1;
}

static void start_ch_sfx(int ch, int sfx_id, int offset, int length, uint8_t is_music) {
    if (ch < 0 || ch >= 4 || sfx_id < 0 || sfx_id >= 64) return;
    P8SynthCh *c = &g_ch[ch];
    c->active = 0;
    c->sfx_id = (int8_t)sfx_id;
    c->note_idx = (offset >= 0 && offset < 32) ? (uint8_t)offset : 0u;
    int end = (length > 0) ? (c->note_idx + length) : 32;
    if (end > 32) end = 32;
    c->note_end = (uint8_t)end;
    c->tick_acc = 0;
    c->is_music = is_music;
    c->prev_inc = 0;
    if (c->lfsr == 0) c->lfsr = (uint16_t)(0xACE1u + ch * 0x1337u);
}

static int l_sfx(lua_State *L) {
    int n   = (int)lua_tonumber(L, 1);
    int ch  = lua_isnoneornil(L, 2) ? -1 : (int)lua_tonumber(L, 2);
    int off = lua_isnoneornil(L, 3) ? 0  : (int)lua_tonumber(L, 3);
    int len = lua_isnoneornil(L, 4) ? 0  : (int)lua_tonumber(L, 4);

    if (n == -1) {
        if (ch >= 0 && ch < 4) { g_ch[ch].active = 0; g_ch[ch].sfx_id = -1; }
        else { for (int i = 0; i < 4; i++) { g_ch[i].active = 0; g_ch[i].sfx_id = -1; } }
        return 0;
    }
    if (n == -2) {
        if (ch >= 0 && ch < 4) g_ch[ch].is_music = 0;
        return 0;
    }
    if (n < 0 || n >= 64) return 0;

    if (ch < 0 || ch >= 4) {
        /* Auto-pick: prefer idle non-masked channel, else channel 3 */
        ch = 3;
        for (int i = 0; i < 4; i++) {
            if (!(g_mus_mask & (1u << i)) && g_ch[i].sfx_id < 0) { ch = i; break; }
        }
        if (g_ch[ch].sfx_id >= 0) {
            for (int i = 3; i >= 0; i--) {
                if (!(g_mus_mask & (1u << i))) { ch = i; break; }
            }
        }
    }
    start_ch_sfx(ch, n, off, len, 0);
    return 0;
}

static void start_music_pattern(P8VM *vm, int pat_idx) {
    if (pat_idx < 0 || pat_idx >= 64) {
        g_mus_pat = -1;
        for (int i = 0; i < 4; i++) if (g_ch[i].is_music) { g_ch[i].active = 0; g_ch[i].sfx_id = -1; g_ch[i].is_music = 0; }
        return;
    }
    g_mus_pat = (int8_t)pat_idx;
    const uint8_t *pat = &vm->ram[0x3100u + (uint32_t)pat_idx * 4u];
    for (int i = 0; i < 4; i++) {
        if ((pat[i] & 0x40u) == 0) {
            start_ch_sfx(i, pat[i] & 0x3Fu, 0, 32, 1);
        } else if (g_ch[i].is_music) {
            g_ch[i].active = 0; g_ch[i].sfx_id = -1; g_ch[i].is_music = 0;
        }
    }
}

static int l_music(lua_State *L) {
    int n = (int)lua_tonumber(L, 1);
    g_mus_mask = lua_isnoneornil(L, 3) ? 0u : (uint8_t)((int)lua_tonumber(L, 3) & 0x0F);
    start_music_pattern(g_vm, n);
    return 0;
}

static int l_stat(lua_State *L) {
    int n = (int)lua_tonumber(L, 1);
    if (n == 7) lua_pushnumber(L, lua_Number((int32_t)g_vm->target_fps));
    else if (n >= 16 && n <= 19) lua_pushnumber(L, lua_Number((int32_t)g_ch[n - 16].sfx_id));
    else if (n >= 20 && n <= 23) lua_pushnumber(L, lua_Number((int32_t)g_ch[n - 20].note_idx));
    else if (n == 24) lua_pushnumber(L, lua_Number((int32_t)g_mus_pat));
    else lua_pushnumber(L, lua_Number(0));
    return 1;
}

static int l_flip(lua_State *L) {
    (void)L;
    if (g_vm->flip_cb) g_vm->flip_cb(g_vm->flip_ctx);
    return 0;
}

static int l_noop(lua_State *L) { (void)L; return 0; }

/* Tick all 4 PICO-8 synthesizer channels + music sequencer once per frame (30/60 Hz) */
static void tick_p8_audio(P8VM *vm) {
    uint16_t step_ticks = (vm->target_fps == 60) ? 2u : 4u; /* ~120 Hz note clock */
    int mus_done = 0;

    for (int i = 0; i < 4; i++) {
        P8SynthCh *c = &g_ch[i];
        if (c->sfx_id < 0 || c->sfx_id >= 64) { c->active = 0; continue; }

        const uint8_t *sfx = &vm->ram[0x3200u + (uint32_t)c->sfx_id * 68u];
        uint8_t speed = sfx[65]; if (speed == 0) speed = 1;
        uint8_t loop_s = sfx[66], loop_e = sfx[67];

        uint16_t nw = (uint16_t)(sfx[c->note_idx * 2] | ((uint16_t)sfx[c->note_idx * 2 + 1] << 8));
        uint8_t pitch = nw & 0x3Fu;
        uint8_t wave  = (nw >> 6) & 7u;
        uint8_t vol   = (nw >> 9) & 7u;
        uint8_t eff   = (nw >> 12) & 7u;

        uint32_t inc = P8_NOTE_INC[pitch];
        if (c->tick_acc == 0) {
            c->base_inc = inc;
            if (c->prev_inc == 0) c->prev_inc = inc;
        }
        /* Apply PICO-8 per-note effects (slide, vibrato, drop, fade-in, fade-out) */
        uint32_t eff_inc = inc;
        uint8_t  eff_vol = vol;
        uint32_t frac = (c->tick_acc << 8) / speed; if (frac > 255u) frac = 255u;
        if (eff == 1 && c->prev_inc) { /* Slide */
            eff_inc = c->prev_inc + (uint32_t)(((int64_t)((int32_t)inc - (int32_t)c->prev_inc) * (int64_t)frac) >> 8);
        } else if (eff == 2) { /* Vibrato */
            int32_t delta = (int32_t)(inc >> 6);
            eff_inc = ((vm->frame_count & 2u) ? (inc + (uint32_t)delta) : (inc - (uint32_t)delta));
        } else if (eff == 3) { /* Drop */
            eff_inc = (uint32_t)(((uint64_t)inc * (256u - frac)) >> 8);
        } else if (eff == 4) { /* Fade in */
            eff_vol = (uint8_t)((vol * frac) >> 8);
        } else if (eff == 5) { /* Fade out */
            eff_vol = (uint8_t)((vol * (256u - frac)) >> 8);
        } else if (eff == 6 || eff == 7) { /* Fast / Slow Arpeggio (4-note group) */
            uint32_t arp_step = (eff == 6) ? (vm->frame_count & 3u) : ((vm->frame_count >> 1) & 3u);
            uint8_t aidx = (uint8_t)((c->note_idx & ~3u) | arp_step);
            uint16_t anw = (uint16_t)(sfx[aidx * 2] | ((uint16_t)sfx[aidx * 2 + 1] << 8));
            eff_inc = P8_NOTE_INC[anw & 0x3Fu];
        }

        c->wave = wave;
        c->phase_inc = eff_inc;
        c->vol = eff_vol;
        c->active = (eff_vol > 0) ? 1u : 0u;

        c->tick_acc += step_ticks;
        if (c->tick_acc >= speed) {
            c->tick_acc = 0;
            c->prev_inc = inc;
            c->note_idx++;
            if (!c->is_music && loop_e > loop_s && c->note_idx >= loop_e) {
                c->note_idx = loop_s;
            } else if (c->note_idx >= c->note_end) {
                if (c->is_music) {
                    mus_done = 1;
                } else {
                    c->sfx_id = -1;
                    c->active = 0;
                }
            }
        }
    }

    if (mus_done && g_mus_pat >= 0 && g_mus_pat < 64) {
        const uint8_t *pat = &vm->ram[0x3100u + (uint32_t)g_mus_pat * 4u];
        if (pat[2] & 0x80u) {
            start_music_pattern(vm, -1);
        } else if (pat[1] & 0x80u) {
            int p = g_mus_pat;
            while (p > 0 && !(vm->ram[0x3100u + (uint32_t)p * 4u] & 0x80u)) p--;
            start_music_pattern(vm, p);
        } else {
            start_music_pattern(vm, (g_mus_pat + 1 < 64) ? (g_mus_pat + 1) : -1);
        }
    }
}

/* Streaming Lua reader: feeds Lua source in 256-byte chunks straight from flash (0 KB source RAM!) */
typedef struct {
    P8VM    *vm;
    uint32_t pos;
    uint8_t  buf[256];
} P8StreamCtx;

static const char *p8_lua_reader(lua_State *L, void *ud, size_t *sz) {
    (void)L;
    P8StreamCtx *st = (P8StreamCtx *)ud;
    if (st->pos >= st->vm->lua_len) { *sz = 0; return nullptr; }
    uint32_t want = st->vm->lua_len - st->pos;
    if (want > sizeof(st->buf)) want = sizeof(st->buf);
    uint32_t got = st->vm->read_cb(st->vm->read_ctx, st->vm->lua_off + st->pos, st->buf, want);
    st->pos += got;
    *sz = got;
    return (const char *)st->buf;
}

/* Standard PICO-8 table/iterator globals (tiny bootstrap, ~300 bytes) */
static const char P8_BOOTSTRAP_LUA[] =
    "function add(t,v,i) if t==nil then return end if i then table.insert(t,i,v) else t[#t+1]=v end return v end\n"
    "function del(t,v) if t==nil then return end for i=1,#t do if t[i]==v then table.remove(t,i) return v end end end\n"
    "function deli(t,i) if t==nil then return end return table.remove(t,i) end\n"
    "function count(t,v) if t==nil then return 0 end if v==nil then return #t end local c=0 for i=1,#t do if t[i]==v then c+=1 end end return c end\n"
    "function all(t) if t==nil then return function() end end local i,prev=0,nil return function() if t[i]==prev then i+=1 end while t[i]==nil and i<=#t do i+=1 end prev=t[i] return prev end end\n"
    "function foreach(t,f) if t==nil then return end for v in all(t) do f(v) end end\n"
    "sub=string.sub\n"
    "pack=table.pack\n"
    "unpack=table.unpack\n"
    "cocreate=coroutine.create\n"
    "coresume=coroutine.resume\n"
    "costatus=coroutine.status\n"
    "yield=coroutine.yield\n"
    "stop=function() end\n";

static const luaL_Reg P8_FUNCS[] = {
    {"cls",      l_cls},      {"pset",     l_pset},     {"pget",     l_pget},
    {"line",     l_line},     {"rect",     l_rect},     {"rectfill", l_rectfill},
    {"circ",     l_circ},     {"circfill", l_circfill}, {"oval",     l_oval},
    {"ovalfill", l_ovalfill}, {"spr",      l_spr},      {"sspr",     l_sspr},
    {"map",      l_map},      {"mapdraw",  l_map},      {"mget",     l_mget},
    {"mset",     l_mset},     {"sget",     l_sget},     {"sset",     l_sset},
    {"fget",     l_fget},     {"fset",     l_fset},     {"pal",      l_pal},
    {"palt",     l_palt},     {"camera",   l_camera},   {"clip",     l_clip},
    {"color",    l_color},    {"cursor",   l_cursor},   {"fillp",    l_fillp},
    {"print",    l_print},    {"btn",      l_btn},      {"btnp",     l_btnp},
    {"rnd",      l_rnd},      {"srand",    l_srand},    {"peek",     l_peek},
    {"poke",     l_poke},     {"peek2",    l_peek2},    {"poke2",    l_poke2},
    {"peek4",    l_peek4},    {"poke4",    l_poke4},    {"memcpy",   l_memcpy},
    {"memset",   l_memset},   {"reload",   l_reload},   {"cstore",   l_noop},
    {"dget",     l_dget},     {"dset",     l_dset},     {"cartdata", l_cartdata},
    {"load",     l_load},     {"run",      l_noop},
    {"time",     l_time},     {"t",        l_time},     {"sfx",      l_sfx},
    {"music",    l_music},    {"stat",     l_stat},     {"flip",     l_flip},
    {"printh",   l_noop},     {"menuitem", l_noop},     {"extcmd",   l_noop},
    {"tline",    l_noop},
    {nullptr,    nullptr}
};

static void record_err(P8VM *vm, lua_State *L) {
    const char *e = lua_tostring(L, -1);
    if (!e) e = "LUA ERROR";
    strncpy(vm->last_err, e, sizeof(vm->last_err) - 1);
    vm->last_err[sizeof(vm->last_err) - 1] = '\0';
    lua_pop(L, 1);
}

extern "C" void p8_vm_set_hooks(P8VM *vm, P8LookupCartCb lookup_cb, void *lookup_ctx,
                                P8CartdataLoadCb cartdata_cb, void *cartdata_ctx) {
    vm->lookup_cb = lookup_cb;
    vm->lookup_ctx = lookup_ctx;
    vm->cartdata_cb = cartdata_cb;
    vm->cartdata_ctx = cartdata_ctx;
}

/* Custom Lua allocator with a hard 180 KB cap on STM32F412 (256 KB SRAM):
 * triggers Lua's built-in emergency GC before OOM and guarantees a >= 24 KB
 * stack cushion so no cart can ever hard-freeze the MCU! */
#define P8_LUA_MEM_LIMIT (180u * 1024u)
static uint32_t g_lua_mem_used = 0;

static void *p8_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    size_t old_sz = ptr ? osize : 0;
    if (nsize == 0) {
        if (ptr) {
            if (g_lua_mem_used >= old_sz) g_lua_mem_used -= (uint32_t)old_sz;
            else g_lua_mem_used = 0;
            free(ptr);
        }
        return nullptr;
    }
    if (nsize > old_sz && (g_lua_mem_used + (nsize - old_sz)) > P8_LUA_MEM_LIMIT) {
        return nullptr;
    }
    void *np = realloc(ptr, nsize);
    if (!np) return nullptr;
    if (nsize >= old_sz) g_lua_mem_used += (uint32_t)(nsize - old_sz);
    else if (g_lua_mem_used >= (old_sz - nsize)) g_lua_mem_used -= (uint32_t)(old_sz - nsize);
    else g_lua_mem_used = 0;
    return np;
}

extern "C" int p8_vm_init(P8VM *vm, P8ReadCb read_cb, void *read_ctx,
                          uint32_t cart_base_off, uint32_t lua_len,
                          P8FlipCb flip_cb, void *flip_ctx) {
    P8LookupCartCb   saved_lookup = vm->lookup_cb;
    void            *saved_lctx   = vm->lookup_ctx;
    P8CartdataLoadCb saved_cdata  = vm->cartdata_cb;
    void            *saved_cctx   = vm->cartdata_ctx;
    memset(vm, 0, sizeof(*vm));
    vm->lookup_cb = saved_lookup; vm->lookup_ctx = saved_lctx;
    vm->cartdata_cb = saved_cdata; vm->cartdata_ctx = saved_cctx;
    g_vm = vm;
    vm->read_cb = read_cb;
    vm->read_ctx = read_ctx;
    vm->cart_base_off = cart_base_off;
    vm->lua_off = cart_base_off + P8_ROM_DATA_SIZE;
    vm->lua_len = lua_len;
    vm->flip_cb = flip_cb;
    vm->flip_ctx = flip_ctx;
    vm->target_fps = 30;
    p8_audio_silence();

    /* Load ROM data (0x0000..0x42FF: gfx, map, flags, music, sfx) into PICO-8 RAM */
    if (read_cb) {
        read_cb(read_ctx, cart_base_off, vm->ram, P8_ROM_DATA_SIZE);
    }
    reset_draw_state(vm);

    g_lua_mem_used = 0;
    lua_State *L = lua_newstate(p8_lua_alloc, nullptr);
    if (!L) {
        strcpy(vm->last_err, "OUT OF MEMORY (LUA)");
        return -1;
    }
    vm->lua_state = L;
    lua_setpico8memory(L, vm->ram);

    /* Aggressive GC tuning to stay comfortably inside STM32F412 256 KB SRAM */
    lua_gc(L, LUA_GCSETPAUSE, 110);
    lua_gc(L, LUA_GCSETSTEPMUL, 400);

    /* Open core z8lua libraries (skip debug & eris to save RAM!) */
    luaL_requiref(L, "_G", luaopen_base, 1); lua_pop(L, 1);
    luaL_requiref(L, "_G", luaopen_pico8, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_COLIBNAME, luaopen_coroutine, 1); lua_pop(L, 1);

    /* Register PICO-8 API globals */
    lua_pushglobaltable(L);
    luaL_setfuncs(L, P8_FUNCS, 0);
    lua_pop(L, 1);

    if (luaL_dostring(L, P8_BOOTSTRAP_LUA) != LUA_OK) {
        record_err(vm, L);
        p8_vm_close(vm);
        return -2;
    }

    /* Stream-compile cart Lua source directly from flash */
    P8StreamCtx sctx = { vm, 0, {0} };
    if (lua_load(L, p8_lua_reader, &sctx, "=cart", "t") != LUA_OK) {
        record_err(vm, L);
        p8_vm_close(vm);
        return -3;
    }

    /* Execute top-level chunk (defines _init, _update/_update60, _draw) */
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
        record_err(vm, L);
        p8_vm_close(vm);
        return -4;
    }
    lua_gc(L, LUA_GCCOLLECT, 0);

    /* Detect 60 FPS mode (_update60) vs 30 FPS mode (_update) */
    lua_getglobal(L, "_update60");
    if (lua_isfunction(L, -1)) vm->target_fps = 60;
    lua_pop(L, 1);

    /* Call _init() if defined */
    lua_getglobal(L, "_init");
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            record_err(vm, L);
            p8_vm_close(vm);
            return -5;
        }
    } else {
        lua_pop(L, 1);
    }
    lua_gc(L, LUA_GCCOLLECT, 0);
    return 0;
}

extern "C" void p8_vm_close(P8VM *vm) {
    if (vm->lua_state) {
        lua_close((lua_State *)vm->lua_state);
        vm->lua_state = nullptr;
    }
    if (g_vm == vm) g_vm = nullptr;
}

extern "C" int p8_vm_step_frame(P8VM *vm, uint8_t btns) {
    lua_State *L = (lua_State *)vm->lua_state;
    if (!L) return -1;
    g_vm = vm;

    vm->btns_prev = vm->btns_cur;
    vm->btns_cur  = btns;
    uint8_t rep_delay = (vm->target_fps == 60) ? 30u : 15u;
    uint8_t rep_rate  = (vm->target_fps == 60) ? 8u  : 4u;
    for (int i = 0; i < 6; i++) {
        if (btns & (1u << i)) {
            vm->btn_hold[i]++;
            if (vm->btn_hold[i] >= (uint8_t)(rep_delay + rep_rate)) {
                vm->btn_hold[i] = rep_delay;
            }
        } else {
            vm->btn_hold[i] = 0u;
        }
    }

    /* Call _update60() or _update() */
    lua_getglobal(L, (vm->target_fps == 60) ? "_update60" : "_update");
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            record_err(vm, L);
            return -2;
        }
    } else {
        lua_pop(L, 1);
    }

    /* Call _draw() */
    lua_getglobal(L, "_draw");
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            record_err(vm, L);
            return -3;
        }
    } else {
        lua_pop(L, 1);
    }

    vm->frame_count++;
    tick_p8_audio(vm);
    lua_gc(L, LUA_GCSTEP, 4);
    return 0;
}
