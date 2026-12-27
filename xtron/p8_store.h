#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ============================================================================
 * 100% Safe Ovobot-FTL-Respecting PICO-8 Cart Pack Storage (W25Q128 16 MB)
 *
 * Uses FTL page tag 0x6D and magic "P8CART01" — NEVER touches Xtron Pro apps,
 * Arduboy FX ("ABFXCART" / 0xAB), or Game Boy ("GBROMS01" / 0x6B, "GBSAVE01" / 0x6C)!
 * ============================================================================ */

#define P8_STORE_MAGIC_FTL    0x3576348Eu
#define P8_STORE_VALID_FTL    0x4601C6DCu
#define P8_STORE_TAG          0x6Du
#define P8_STORE_CHUNK_MAX    (253u * 256u) /* 64,768 bytes payload per 64 KB block */
#define P8_STORE_MAX_CHUNKS   220u
#define P8_STORE_RESERVE_FREE 6u
#define P8_PACK_MAX_CARTS     63u

typedef void (*P8FlashReadFn)(uint32_t addr, uint8_t *buf, uint32_t len);
typedef int  (*P8FlashProgFn)(uint32_t addr, const uint8_t *buf, uint32_t len);
typedef int  (*P8FlashErase64kFn)(uint32_t addr);

typedef struct {
    char     magic[8];     /* "P8CART01" */
    uint32_t chunk_idx;
    uint32_t total_size;
    uint32_t chunk_len;
    uint32_t crc32;
} __attribute__((packed)) P8ChunkHeader;

typedef struct {
    char     name[32];     /* Display name */
    uint32_t offset;       /* Byte offset in P8PACK01 (0x4300 ROM + lua_len bytes) */
    uint32_t lua_len;      /* Lua source length in bytes */
    uint8_t  reserved[24];
} __attribute__((packed)) P8CartEntry;

typedef struct {
    uint16_t valid_ftl_blocks;
    uint16_t free_blocks;
    uint16_t p8_blocks;
    uint16_t other_blocks;       /* Xtron + Arduboy FX + Game Boy (PROTECTED!) */
    uint16_t spare_blocks;
    uint16_t reclaimable_blocks;
    uint32_t p8_total_size;
    uint16_t chunk_to_phys[P8_STORE_MAX_CHUNKS];
    uint8_t  free_list[256];
    uint8_t  reclaim_list[256];
    uint8_t  p8_phys_list[256];
} P8StoreMap;

static uint32_t p8_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static inline uint32_t p8_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t p8_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void p8_store_scan(P8StoreMap *m, P8FlashReadFn read_fn) {
    memset(m, 0, sizeof(*m));
    for (uint32_t i = 0; i < P8_STORE_MAX_CHUNKS; i++) m->chunk_to_phys[i] = 0xFFFFu;

    uint8_t hdr[20], stat[256];
    P8ChunkHeader ch;

    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t base = p << 16;
        read_fn(base, hdr, 20u);
        uint32_t magic = p8_le32(hdr + 0);
        uint16_t lbid  = p8_le16(hdr + 6);
        uint32_t vmag  = p8_le32(hdr + 16);

        if (magic != P8_STORE_MAGIC_FTL) continue;
        m->valid_ftl_blocks++;
        if (lbid == 0xFFFFu || vmag != P8_STORE_VALID_FTL) {
            m->spare_blocks++;
            continue;
        }

        read_fn(base + 0xFF00u, stat, 256u);
        int all_free = 1, all_p8_tag = 1, has_live = 0;
        for (int pg = 1; pg <= 254; pg++) {
            uint8_t s = stat[pg];
            if (s == 0xFFu) {}
            else if (s == 0x00u) { all_free = 0; }
            else { all_free = 0; has_live = 1; }
            if (s != P8_STORE_TAG) all_p8_tag = 0;
        }

        if (all_free) {
            m->free_list[m->free_blocks++] = (uint8_t)p;
        } else if (all_p8_tag) {
            read_fn(base + 256u, (uint8_t *)&ch, sizeof(ch));
            if (memcmp(ch.magic, "P8CART01", 8) == 0 && ch.chunk_idx < P8_STORE_MAX_CHUNKS) {
                m->chunk_to_phys[ch.chunk_idx] = (uint16_t)p;
                if (ch.chunk_idx == 0 || m->p8_total_size == 0) m->p8_total_size = ch.total_size;
                m->p8_phys_list[m->p8_blocks++] = (uint8_t)p;
            } else {
                m->other_blocks++;
            }
        } else if (!has_live) {
            m->reclaim_list[m->reclaimable_blocks++] = (uint8_t)p;
        } else {
            m->other_blocks++;
        }
    }
}

static uint32_t p8_store_read(const P8StoreMap *m, P8FlashReadFn read_fn, uint32_t offset, uint8_t *dst, uint32_t len) {
    if (offset >= m->p8_total_size) return 0;
    if (offset + len > m->p8_total_size) len = m->p8_total_size - offset;
    uint32_t done = 0;
    while (done < len) {
        uint32_t pos = offset + done;
        uint32_t ci = pos / P8_STORE_CHUNK_MAX;
        uint32_t co = pos % P8_STORE_CHUNK_MAX;
        if (ci >= P8_STORE_MAX_CHUNKS || m->chunk_to_phys[ci] == 0xFFFFu) break;
        uint32_t take = P8_STORE_CHUNK_MAX - co;
        if (take > len - done) take = len - done;
        uint32_t phys = ((uint32_t)m->chunk_to_phys[ci] << 16) + 512u + co;
        read_fn(phys, dst + done, take);
        done += take;
    }
    return done;
}

static int p8_store_clear_blocks(P8StoreMap *m, P8FlashReadFn read_fn, P8FlashProgFn prog_fn, P8FlashErase64kFn erase_fn) {
    uint8_t hdr[20], verify[20];
    P8ChunkHeader ch;
    for (uint32_t i = 0; i < m->p8_blocks; i++) {
        uint32_t base = (uint32_t)m->p8_phys_list[i] << 16;
        read_fn(base, hdr, 20u);
        if (p8_le32(hdr) != P8_STORE_MAGIC_FTL || p8_le32(hdr + 16) != P8_STORE_VALID_FTL) continue;
        read_fn(base + 256u, (uint8_t *)&ch, sizeof(ch));
        if (memcmp(ch.magic, "P8CART01", 8) != 0) continue;
        uint32_t ec = p8_le32(hdr + 8) + 1u;
        hdr[8] = (uint8_t)ec; hdr[9] = (uint8_t)(ec >> 8);
        hdr[10] = (uint8_t)(ec >> 16); hdr[11] = (uint8_t)(ec >> 24);
        if (erase_fn(base) != 0) return -1;
        if (prog_fn(base, hdr, 20u) != 0) return -2;
        read_fn(base, verify, 20u);
        if (memcmp(hdr, verify, 20u) != 0) return -3;
    }
    p8_store_scan(m, read_fn);
    return 0;
}

static int p8_store_write_chunk(
    P8StoreMap *m, P8FlashReadFn read_fn, P8FlashProgFn prog_fn, P8FlashErase64kFn erase_fn,
    uint32_t chunk_idx, uint32_t total_size, const uint8_t *payload, uint32_t chunk_len,
    uint32_t expected_crc, uint16_t *out_phys_block
) {
    if (chunk_idx >= P8_STORE_MAX_CHUNKS || chunk_len == 0 || chunk_len > P8_STORE_CHUNK_MAX) return -1;
    if (p8_crc32(payload, chunk_len) != expected_crc) return -2;

    int needs_erase = 0;
    uint8_t phys;
    int updating_existing = 0;
    if (m->chunk_to_phys[chunk_idx] != 0xFFFFu) {
        P8ChunkHeader existing;
        read_fn(((uint32_t)m->chunk_to_phys[chunk_idx] << 16) + 256u, (uint8_t *)&existing, sizeof(existing));
        if (memcmp(existing.magic, "P8CART01", 8) == 0 && existing.chunk_idx == chunk_idx &&
            existing.total_size == total_size && existing.chunk_len == chunk_len && existing.crc32 == expected_crc) {
            if (out_phys_block) *out_phys_block = m->chunk_to_phys[chunk_idx];
            return 0;
        }
        if (memcmp(existing.magic, "P8CART01", 8) != 0) return -3;
        phys = (uint8_t)m->chunk_to_phys[chunk_idx];
        needs_erase = 1;
        updating_existing = 1;
    } else {
        uint32_t total_avail = (uint32_t)m->free_blocks + (uint32_t)m->reclaimable_blocks;
        if (total_avail <= P8_STORE_RESERVE_FREE) return -4;
        if (m->free_blocks > 0) phys = m->free_list[--m->free_blocks];
        else { phys = m->reclaim_list[--m->reclaimable_blocks]; needs_erase = 1; }
    }
    uint32_t base = (uint32_t)phys << 16;

    uint8_t hdr[20], stat[256], page_buf[256], verify_buf[256];
    read_fn(base, hdr, 20u);
    if (p8_le32(hdr) != P8_STORE_MAGIC_FTL || p8_le32(hdr + 16) != P8_STORE_VALID_FTL) return -5;
    if (p8_le16(hdr + 6) == 0xFFFFu) return -5;
    read_fn(base + 0xFF00u, stat, 256u);
    if (!updating_existing) {
        for (int pg = 1; pg <= 254; pg++) {
            if (needs_erase) { if (stat[pg] != 0xFFu && stat[pg] != 0x00u) return -6; }
            else             { if (stat[pg] != 0xFFu) return -6; }
        }
    }

    if (needs_erase) {
        if (!erase_fn) return -13;
        uint32_t ec = p8_le32(hdr + 8) + 1u;
        hdr[8] = (uint8_t)ec; hdr[9] = (uint8_t)(ec >> 8);
        hdr[10] = (uint8_t)(ec >> 16); hdr[11] = (uint8_t)(ec >> 24);
        if (erase_fn(base) != 0) return -14;
        if (prog_fn(base, hdr, 20u) != 0) return -15;
        read_fn(base, verify_buf, 20u);
        if (memcmp(hdr, verify_buf, 20u) != 0) return -16;
        memset(stat, 0xFF, sizeof(stat));
    }

    memset(page_buf, 0xFF, sizeof(page_buf));
    P8ChunkHeader *ch = (P8ChunkHeader *)page_buf;
    memcpy(ch->magic, "P8CART01", 8);
    ch->chunk_idx = chunk_idx;
    ch->total_size = total_size;
    ch->chunk_len = chunk_len;
    ch->crc32 = expected_crc;
    if (prog_fn(base + 256u, page_buf, 256u) != 0) return -7;

    uint32_t written = 0;
    for (uint32_t pg = 2u; pg <= 254u && written < chunk_len; pg++) {
        uint32_t take = chunk_len - written;
        if (take > 256u) take = 256u;
        memset(page_buf, 0xFF, sizeof(page_buf));
        memcpy(page_buf, payload + written, take);
        if (prog_fn(base + pg * 256u, page_buf, 256u) != 0) return -9;
        written += take;
    }

    for (int pg = 1; pg <= 254; pg++) stat[pg] = P8_STORE_TAG;
    if (prog_fn(base + 0xFF00u, stat, 256u) != 0) return -11;

    m->chunk_to_phys[chunk_idx] = phys;
    m->p8_total_size = total_size;
    if (!updating_existing) m->p8_phys_list[m->p8_blocks++] = phys;
    if (out_phys_block) *out_phys_block = phys;
    return 0;
}

static uint32_t p8_store_list_carts(const P8StoreMap *m, P8FlashReadFn read_fn, P8CartEntry *out, uint32_t max_carts) {
    if (m->p8_blocks == 0 || m->p8_total_size < 4096u) return 0;
    uint8_t hdr[16];
    if (p8_store_read(m, read_fn, 0u, hdr, 16u) != 16u) return 0;
    if (memcmp(hdr, "P8PACK01", 8) != 0) return 0;
    uint32_t n = p8_le32(hdr + 8);
    if (n > P8_PACK_MAX_CARTS) n = P8_PACK_MAX_CARTS;
    if (n > max_carts) n = max_carts;
    for (uint32_t i = 0; i < n; i++) {
        p8_store_read(m, read_fn, 16u + i * 64u, (uint8_t *)&out[i], sizeof(P8CartEntry));
        out[i].name[31] = '\0';
    }
    return n;
}
