#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ============================================================================
 * 100% Safe Ovobot-FTL-Respecting PICO-8 Persistent cartdata() Store
 *
 * Uses FTL page tag 0x6E and magic "P8SAVE01" — NEVER touches Xtron Pro apps,
 * Arduboy FX (0xAB), Game Boy (0x6B/0x6C), or PICO-8 carts (0x6D)!
 *
 * Stores 256-byte cartdata slots append-only inside ONE 64 KB block (pages
 * 2..254 = 253 slots before recycling), keyed by FNV-1a hash of cartdata ID.
 * ============================================================================ */

#define P8_SAVE_MAGIC_FTL    0x3576348Eu
#define P8_SAVE_VALID_FTL    0x4601C6DCu
#define P8_SAVE_TAG          0x6Eu
#define P8_SAVE_RESERVE_FREE 6u

typedef void (*P8SaveReadFn)(uint32_t addr, uint8_t *buf, uint32_t len);
typedef int  (*P8SaveProgFn)(uint32_t addr, const uint8_t *buf, uint32_t len);
typedef int  (*P8SaveErase64kFn)(uint32_t addr);

typedef struct {
    char     magic[8];     /* "P8SAVE01" */
    uint32_t version;      /* 1 */
    uint32_t reserved;
} __attribute__((packed)) P8SaveBlockHdr;

typedef struct {
    uint32_t magic;        /* 0x50385356 ('P8SV') */
    uint32_t id_hash;      /* FNV-1a 32-bit hash of cartdata(id) */
    uint32_t seq;          /* Monotonic sequence number */
    uint32_t crc32;        /* CRC32 of data[240] (or 256 -> split 2 pages) */
} __attribute__((packed)) P8SaveSlotHdr;

/* Each cartdata save is 256 bytes, stored as 2 consecutive 256-byte pages:
 *   Page N:   P8SaveSlotHdr (16 bytes) + first 240 bytes of cartdata
 *   Page N+1: last 16 bytes of cartdata + 240 bytes 0xFF
 * 126 slots per 64 KB block (pages 2..253)! */
static inline uint32_t p8_save_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t p8_save_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t p8_save_hash(const char *id) {
    uint32_t h = 2166136261u;
    while (*id) {
        h ^= (uint8_t)(*id++);
        h *= 16777619u;
    }
    return h;
}

static uint32_t p8_save_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

/* Find existing P8SAVE01 physical block (0..255), or -1 if none yet */
static int p8_save_find_block(P8SaveReadFn read_fn) {
    uint8_t hdr[20], stat[256];
    P8SaveBlockHdr bh;
    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t base = p << 16;
        read_fn(base, hdr, 20u);
        if (p8_save_le32(hdr) != P8_SAVE_MAGIC_FTL || p8_save_le32(hdr + 16) != P8_SAVE_VALID_FTL) continue;
        if (p8_save_le16(hdr + 6) == 0xFFFFu) continue;
        read_fn(base + 0xFF00u, stat, 256u);
        if (stat[1] != P8_SAVE_TAG) continue;
        read_fn(base + 256u, (uint8_t *)&bh, sizeof(bh));
        if (memcmp(bh.magic, "P8SAVE01", 8) == 0) return (int)p;
    }
    return -1;
}

/* Load latest 256-byte cartdata for `id` into dst[256]. Returns 0 if found, -1 if not. */
static int p8_save_load(P8SaveReadFn read_fn, const char *id, uint8_t dst[256]) {
    int blk = p8_save_find_block(read_fn);
    if (blk < 0) return -1;
    uint32_t base = (uint32_t)blk << 16;
    uint32_t target = p8_save_hash(id);
    uint32_t best_seq = 0;
    int found = 0;
    uint8_t p0[256], p1[256], tmp[256];

    for (uint32_t slot = 0; slot < 126u; slot++) {
        uint32_t pg = 2u + slot * 2u;
        read_fn(base + pg * 256u, p0, 256u);
        P8SaveSlotHdr sh;
        memcpy(&sh, p0, sizeof(sh));
        if (sh.magic == 0xFFFFFFFFu) break; /* reached unwritten tail */
        if (sh.magic != 0x50385356u || sh.id_hash != target) continue;
        read_fn(base + (pg + 1u) * 256u, p1, 256u);
        memcpy(tmp, p0 + 16, 240u);
        memcpy(tmp + 240u, p1, 16u);
        if (p8_save_crc32(tmp, 256u) == sh.crc32 && sh.seq >= best_seq) {
            best_seq = sh.seq;
            memcpy(dst, tmp, 256u);
            found = 1;
        }
    }
    return found ? 0 : -1;
}

/* Format a free block (keeping >= P8_SAVE_RESERVE_FREE free blocks!) as P8SAVE01 */
static int p8_save_alloc_block(P8SaveReadFn read_fn, P8SaveProgFn prog_fn) {
    uint8_t hdr[20], stat[256], page[256];
    uint32_t free_cnt = 0;
    int pick = -1;
    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t base = p << 16;
        read_fn(base, hdr, 20u);
        if (p8_save_le32(hdr) != P8_SAVE_MAGIC_FTL || p8_save_le32(hdr + 16) != P8_SAVE_VALID_FTL) continue;
        if (p8_save_le16(hdr + 6) == 0xFFFFu) continue;
        read_fn(base + 0xFF00u, stat, 256u);
        int all_ff = 1;
        for (int pg = 1; pg <= 254; pg++) if (stat[pg] != 0xFFu) { all_ff = 0; break; }
        if (all_ff) { free_cnt++; pick = (int)p; }
    }
    if (pick < 0 || free_cnt <= P8_SAVE_RESERVE_FREE) return -1;

    uint32_t base = (uint32_t)pick << 16;
    memset(page, 0xFF, sizeof(page));
    P8SaveBlockHdr *bh = (P8SaveBlockHdr *)page;
    memcpy(bh->magic, "P8SAVE01", 8);
    bh->version = 1u;
    bh->reserved = 0u;
    if (prog_fn(base + 256u, page, 256u) != 0) return -1;

    memset(stat, 0xFF, sizeof(stat));
    for (int pg = 1; pg <= 254; pg++) stat[pg] = P8_SAVE_TAG;
    if (prog_fn(base + 0xFF00u, stat, 256u) != 0) return -1;
    return pick;
}

/* Persist 256-byte cartdata for `id`. Appends to free slot; recycles block only when full. */
static int p8_save_store(P8SaveReadFn read_fn, P8SaveProgFn prog_fn, P8SaveErase64kFn erase_fn,
                         const char *id, const uint8_t src[256]) {
    int blk = p8_save_find_block(read_fn);
    if (blk < 0) blk = p8_save_alloc_block(read_fn, prog_fn);
    if (blk < 0) return -1;

    uint32_t base = (uint32_t)blk << 16;
    uint32_t max_seq = 0;
    int free_slot = -1;
    uint8_t p0[256], p1[256];

    for (uint32_t slot = 0; slot < 126u; slot++) {
        uint32_t pg = 2u + slot * 2u;
        read_fn(base + pg * 256u, p0, 16u);
        P8SaveSlotHdr sh;
        memcpy(&sh, p0, sizeof(sh));
        if (sh.magic == 0xFFFFFFFFu) { free_slot = (int)slot; break; }
        if (sh.magic == 0x50385356u && sh.seq > max_seq) max_seq = sh.seq;
    }

    if (free_slot < 0) {
        /* Block full (126 saves): erase & re-stamp FTL header + P8SAVE01 header */
        uint8_t hdr[20], verify[20], stat[256];
        read_fn(base, hdr, 20u);
        if (p8_save_le32(hdr) != P8_SAVE_MAGIC_FTL || p8_save_le32(hdr + 16) != P8_SAVE_VALID_FTL) return -2;
        uint32_t ec = p8_save_le32(hdr + 8) + 1u;
        hdr[8] = (uint8_t)ec; hdr[9] = (uint8_t)(ec >> 8);
        hdr[10] = (uint8_t)(ec >> 16); hdr[11] = (uint8_t)(ec >> 24);
        if (erase_fn(base) != 0) return -3;
        if (prog_fn(base, hdr, 20u) != 0) return -4;
        read_fn(base, verify, 20u);
        if (memcmp(hdr, verify, 20u) != 0) return -5;

        memset(p0, 0xFF, sizeof(p0));
        P8SaveBlockHdr *bh = (P8SaveBlockHdr *)p0;
        memcpy(bh->magic, "P8SAVE01", 8); bh->version = 1u; bh->reserved = 0u;
        if (prog_fn(base + 256u, p0, 256u) != 0) return -6;
        memset(stat, 0xFF, sizeof(stat));
        for (int pg = 1; pg <= 254; pg++) stat[pg] = P8_SAVE_TAG;
        if (prog_fn(base + 0xFF00u, stat, 256u) != 0) return -7;
        free_slot = 0;
    }

    uint32_t pg = 2u + (uint32_t)free_slot * 2u;
    P8SaveSlotHdr sh;
    sh.magic   = 0x50385356u;
    sh.id_hash = p8_save_hash(id);
    sh.seq     = max_seq + 1u;
    sh.crc32   = p8_save_crc32(src, 256u);

    memset(p0, 0xFF, sizeof(p0));
    memcpy(p0, &sh, sizeof(sh));
    memcpy(p0 + 16, src, 240u);
    memset(p1, 0xFF, sizeof(p1));
    memcpy(p1, src + 240u, 16u);

    if (prog_fn(base + pg * 256u, p0, 256u) != 0) return -8;
    if (prog_fn(base + (pg + 1u) * 256u, p1, 256u) != 0) return -9;
    return 0;
}
