#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PICO-8 Button bitmasks (matches PICO-8 btn(0..5) indices) */
#define P8_BTN_LEFT   (1u << 0)
#define P8_BTN_RIGHT  (1u << 1)
#define P8_BTN_UP     (1u << 2)
#define P8_BTN_DOWN   (1u << 3)
#define P8_BTN_O      (1u << 4)
#define P8_BTN_X      (1u << 5)

/* Callback to stream cart bytes from flash or memory */
typedef uint32_t (*P8ReadCb)(void *ctx, uint32_t offset, uint8_t *dst, uint32_t len);
typedef void     (*P8FlipCb)(void *ctx);
/* Lookup another cart in the pack by filename (returns 0 if found, writes base_off & lua_len) */
typedef int      (*P8LookupCartCb)(void *ctx, const char *name, uint32_t *out_base_off, uint32_t *out_lua_len);
/* Load 256 bytes of persistent cartdata for `id` into dst (returns 0 if found) */
typedef int      (*P8CartdataLoadCb)(void *ctx, const char *id, uint8_t dst[256]);

/* Binary P8CART01 header stored for each cart (packed by upload_p8_carts.py):
 *   offset 0..0x42FF (17,152 bytes): initial ROM data (gfx 8K + map 4K + flags 256B + music 256B + sfx 4352B)
 *   offset 0x4300..:                 Lua source code (lua_len bytes)
 */
#define P8_ROM_DATA_SIZE 0x4300u

typedef struct {
    uint8_t  ram[0x8000];      /* 32 KB PICO-8 virtual RAM (0x6000..0x7FFF = 128x128 4-bit screen) */
    uint8_t  btns_cur;
    uint8_t  btns_prev;
    uint8_t  btn_hold[6];      /* Frames held for btnp() repeat */
    uint32_t frame_count;
    uint8_t  target_fps;       /* 30 if _update(), 60 if _update60() */
    uint32_t tone_hz;          /* Fallback primary frequency (0 = silent) */
    uint8_t  cartdata_active;  /* 1 if cartdata(id) was called */
    uint8_t  cartdata_dirty;   /* 1 if dset() modified 0x5E00..0x5EFF */
    char     cartdata_id[32];  /* Active cartdata() identifier */
    uint8_t  load_requested;   /* 1 if cart called load("other.p8") */
    char     next_cart[32];    /* Target cart name for load() */
    char     last_err[96];     /* Last Lua error string if cart fails */
    void    *lua_state;        /* Opaque lua_State* */
    P8ReadCb         read_cb;
    void            *read_ctx;
    uint32_t         cart_base_off;
    uint32_t         lua_off;
    uint32_t         lua_len;
    P8FlipCb         flip_cb;
    void            *flip_ctx;
    P8LookupCartCb   lookup_cb;
    void            *lookup_ctx;
    P8CartdataLoadCb cartdata_cb;
    void            *cartdata_ctx;
} P8VM;

/* Initialize VM, load ROM data (0x0000..0x42FF), compile Lua from stream, and run _init().
 * Returns 0 on success, non-zero on error (check vm->last_err). */
int  p8_vm_init(P8VM *vm, P8ReadCb read_cb, void *read_ctx,
                uint32_t cart_base_off, uint32_t lua_len,
                P8FlipCb flip_cb, void *flip_ctx);

/* Optional hooks for multi-cart load()/reload() and persistent cartdata() */
void p8_vm_set_hooks(P8VM *vm, P8LookupCartCb lookup_cb, void *lookup_ctx,
                     P8CartdataLoadCb cartdata_cb, void *cartdata_ctx);

/* Close Lua VM and free all heap memory */
void p8_vm_close(P8VM *vm);

/* Step one frame: updates input, runs _update()/_update60() and _draw(), ticks audio.
 * Returns 0 on success, non-zero on runtime Lua error. */
int  p8_vm_step_frame(P8VM *vm, uint8_t btns);

/* Generate one signed 8-bit audio sample (-128..+127) at 11025 Hz from the 4-channel PICO-8 synth.
 * Safe to call from TIM2 ISR (uses pure integer math, zero locks, zero heap). */
int8_t p8_audio_sample(void);
void   p8_audio_silence(void);

/* Classic 16-color PICO-8 RGB565 palette */
extern const uint16_t P8_PALETTE_RGB565[16];

#ifdef __cplusplus
}
#endif
