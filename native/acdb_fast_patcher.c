/*
 * acdb_fast_patcher.c
 *
 * Dynamic Qualcomm AR-ACDB patcher for myron (Redmi K90 Pro Max).
 * Adds ONLY the two speaker PAL1 MiDolbyFast graphs (Instance 0x7f11 and 0x7f12)
 * containing Dolby DAP (MID 0x100108db, TAG 0x0c00fa53) and MFC (MID 0x07001015,
 * TAG 0xc0000019), reusing stock subgraph calibration for all other subgraphs
 * and stock Dolby DAP parameters extracted dynamically from the input ACDB.
 *
 * Leaves earpiece HPCM, MiGameDAP (0x7f01/0x7f02), and every stock graph untouched.
 *
 * Usage:
 *   acdb_fast_patcher patch <input.acdb> <output.acdb>
 *   acdb_fast_patcher check <input.acdb>
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ACDB_MAGIC 0x42444341u /* "ACDB" */

#define KEY_STREAM_TYPE   0xA1000000u
#define KEY_DEVICE_RX     0xA2000000u
#define KEY_INSTANCE      0xAB000000u
#define KEY_VOLUME_STEP   0xAC000000u

#define VAL_PAL1_STREAM   0xA100000Eu
#define VAL_ULL_STREAM    0xA1000011u
#define VAL_SPEAKER_DEV   0xA2000001u
#define VAL_VOL_DEFAULT   0xAC000100u

#define FAST_INST_OFFSET  0x7F10u
#define FAST_INST_1       (1u + FAST_INST_OFFSET) /* 0x7f11 */
#define FAST_INST_2       (2u + FAST_INST_OFFSET) /* 0x7f12 */

#define MID_DOLBY_DAP     0x100108DBu
#define MID_MFC           0x07001015u
#define TAG_DOLBY_DAP     0x0C00FA53u
#define TAG_MFC           0xC0000019u
#define TAG_MFC_ALT       0xC0000039u
#define PID_DOLBY_ENABLE  0x08001026u
#define PID_DOLBY_CHMIX   0x000108DEu
#define PID_MFC_CONFIG    0x0800101Fu
#define PID_MFC_OUT_FMT   0x08001024u
#define PID_MFC_ENABLE    0x0800104Du

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} Buf;

typedef struct {
    uint8_t tag[4];
    Buf body;
} Chunk;

typedef struct {
    uint32_t version;
    Chunk *chunks;
    size_t n_chunks;
} Acdb;

typedef struct {
    uint32_t sgid;
    uint32_t src_sgid;
    uint32_t unk;
    uint32_t scdo_off;
} ScluEntry;

typedef struct {
    uint32_t sgid;
    uint32_t tag;
    uint32_t tmde_off;
} TmluEntry;

typedef struct {
    uint32_t keys[4];
    uint32_t graph_off;
    uint32_t cal_off;
} Gkvl4Entry;

typedef struct {
    uint32_t keys[3];
    uint32_t graph_off;
    uint32_t cal_off;
} Gkvl3Entry;

typedef struct {
    uint32_t sgid;
    uint32_t unk;
    uint32_t payload_sz;
    uint8_t *payload;
} SgitEntry;

typedef struct {
    uint32_t *data;
    size_t len;
    size_t cap;
} U32Vec;

static void die_oom(void) {
    fprintf(stderr, "acdb_fast_patcher: out of memory\n");
    exit(2);
}

static void buf_reserve(Buf *b, size_t need) {
    if (b->len + need <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + need) ncap *= 2;
    uint8_t *p = (uint8_t *)realloc(b->data, ncap);
    if (!p) die_oom();
    b->data = p;
    b->cap = ncap;
}

static void buf_append(Buf *b, const void *src, size_t n) {
    if (n == 0) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void buf_append_u32(Buf *b, uint32_t v) {
    buf_append(b, &v, 4);
}

static void buf_init_copy(Buf *b, const uint8_t *src, size_t n) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    buf_append(b, src, n);
}

static void u32_push(U32Vec *v, uint32_t x) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 128;
        uint32_t *p = (uint32_t *)realloc(v->data, ncap * 4);
        if (!p) die_oom();
        v->data = p;
        v->cap = ncap;
    }
    v->data[v->len++] = x;
}

static int u32_contains(const U32Vec *v, uint32_t x) {
    for (size_t i = 0; i < v->len; i++) {
        if (v->data[i] == x) return 1;
    }
    return 0;
}

static uint32_t rd32(const uint8_t *p, size_t off) {
    uint32_t v;
    memcpy(&v, p + off, 4);
    return v;
}

static void wr32(uint8_t *p, size_t off, uint32_t v) {
    memcpy(p + off, &v, 4);
}

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "acdb_fast_patcher: cannot open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 12 || sz > 64 * 1024 * 1024) {
        fprintf(stderr, "acdb_fast_patcher: invalid file size for %s\n", path);
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) die_oom();
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "acdb_fast_patcher: short read on %s\n", path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static int write_file_atomic(const char *path, const uint8_t *buf, size_t len) {
    size_t plen = strlen(path);
    char *tmp = (char *)malloc(plen + 8);
    if (!tmp) die_oom();
    snprintf(tmp, plen + 8, "%s.tmp", path);

    FILE *f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "acdb_fast_patcher: cannot open %s: %s\n", tmp, strerror(errno));
        free(tmp);
        return -1;
    }
    if (fwrite(buf, 1, len, f) != len || fflush(f) != 0) {
        fprintf(stderr, "acdb_fast_patcher: write failed for %s\n", tmp);
        fclose(f);
        unlink(tmp);
        free(tmp);
        return -1;
    }
    fclose(f);
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "acdb_fast_patcher: rename %s -> %s failed: %s\n", tmp, path, strerror(errno));
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

static void acdb_free(Acdb *a) {
    for (size_t i = 0; i < a->n_chunks; i++) {
        free(a->chunks[i].body.data);
    }
    free(a->chunks);
    a->chunks = NULL;
    a->n_chunks = 0;
}

static Chunk *acdb_find(Acdb *a, const char *name) {
    for (size_t i = 0; i < a->n_chunks; i++) {
        if (memcmp(a->chunks[i].tag, name, 4) == 0) return &a->chunks[i];
    }
    return NULL;
}

static int acdb_parse(const uint8_t *raw, size_t len, Acdb *a) {
    memset(a, 0, sizeof(*a));
    if (len < 12 || rd32(raw, 0) != ACDB_MAGIC) {
        fprintf(stderr, "acdb_fast_patcher: invalid ACDB magic\n");
        return -1;
    }
    a->version = rd32(raw, 4);
    uint32_t body_sz = rd32(raw, 8);
    if ((size_t)body_sz + 12 != len) {
        fprintf(stderr, "acdb_fast_patcher: body size mismatch (%u vs %zu)\n", body_sz, len - 12);
        return -1;
    }
    size_t cap = 0, pos = 12;
    while (pos < len) {
        if (pos + 8 > len) {
            fprintf(stderr, "acdb_fast_patcher: truncated chunk header at 0x%zx\n", pos);
            acdb_free(a);
            return -1;
        }
        uint32_t sz = rd32(raw, pos + 4);
        if (pos + 8 + (size_t)sz > len) {
            fprintf(stderr, "acdb_fast_patcher: truncated chunk %.4s\n", raw + pos);
            acdb_free(a);
            return -1;
        }
        if (a->n_chunks == cap) {
            cap = cap ? cap * 2 : 48;
            a->chunks = (Chunk *)realloc(a->chunks, cap * sizeof(Chunk));
            if (!a->chunks) die_oom();
        }
        Chunk *c = &a->chunks[a->n_chunks++];
        memcpy(c->tag, raw + pos, 4);
        buf_init_copy(&c->body, raw + pos + 8, sz);
        pos += 8 + (size_t)sz;
    }
    return 0;
}

static uint8_t *acdb_serialize(const Acdb *a, size_t *out_len) {
    size_t body_sz = 0;
    for (size_t i = 0; i < a->n_chunks; i++) {
        body_sz += 8 + a->chunks[i].body.len;
    }
    size_t total = 12 + body_sz;
    uint8_t *out = (uint8_t *)malloc(total);
    if (!out) die_oom();
    wr32(out, 0, ACDB_MAGIC);
    wr32(out, 4, a->version);
    wr32(out, 8, (uint32_t)body_sz);
    size_t pos = 12;
    for (size_t i = 0; i < a->n_chunks; i++) {
        memcpy(out + pos, a->chunks[i].tag, 4);
        wr32(out, pos + 4, (uint32_t)a->chunks[i].body.len);
        if (a->chunks[i].body.len > 0) {
            memcpy(out + pos + 8, a->chunks[i].body.data, a->chunks[i].body.len);
        }
        pos += 8 + a->chunks[i].body.len;
    }
    *out_len = total;
    return out;
}

static int find_gkvt_4key_ptr(const Buf *gkvt, size_t *out_ptr_off, uint32_t *out_gkvl_off) {
    if (gkvt->len < 4) return -1;
    /* Scan for exact sorted 4-key signature followed by an offset inside GKVL. */
    const uint32_t sig[4] = {KEY_STREAM_TYPE, KEY_DEVICE_RX, KEY_INSTANCE, KEY_VOLUME_STEP};
    for (size_t off = 4; off + 20 <= gkvt->len; off += 4) {
        if (rd32(gkvt->data, off) == sig[0] &&
            rd32(gkvt->data, off + 4) == sig[1] &&
            rd32(gkvt->data, off + 8) == sig[2] &&
            rd32(gkvt->data, off + 12) == sig[3]) {
            *out_ptr_off = off + 16;
            *out_gkvl_off = rd32(gkvt->data, off + 16);
            return 0;
        }
    }
    return -1;
}

static int find_gkvt_3key_ptr(const Buf *gkvt, const Buf *gkvl,
                              size_t *out_ptr_off, uint32_t *out_gkvl_off) {
    if (gkvt->len < 4) return -1;
    const uint32_t sig[3] = {KEY_STREAM_TYPE, KEY_DEVICE_RX, KEY_INSTANCE};
    for (size_t off = 4; off + 16 <= gkvt->len; off += 4) {
        if (rd32(gkvt->data, off) == sig[0] &&
            rd32(gkvt->data, off + 4) == sig[1] &&
            rd32(gkvt->data, off + 8) == sig[2]) {
            uint32_t cand = rd32(gkvt->data, off + 12);
            if ((size_t)cand + 8 <= gkvl->len && rd32(gkvl->data, cand) == 3u) {
                *out_ptr_off = off + 12;
                *out_gkvl_off = cand;
                return 0;
            }
        }
    }
    return -1;
}

static int cmp_gkvl4(const void *pa, const void *pb) {
    const Gkvl4Entry *a = (const Gkvl4Entry *)pa;
    const Gkvl4Entry *b = (const Gkvl4Entry *)pb;
    for (int i = 0; i < 4; i++) {
        if (a->keys[i] < b->keys[i]) return -1;
        if (a->keys[i] > b->keys[i]) return 1;
    }
    return 0;
}

static int cmp_gkvl3(const void *pa, const void *pb) {
    const Gkvl3Entry *a = (const Gkvl3Entry *)pa;
    const Gkvl3Entry *b = (const Gkvl3Entry *)pb;
    for (int i = 0; i < 3; i++) {
        if (a->keys[i] < b->keys[i]) return -1;
        if (a->keys[i] > b->keys[i]) return 1;
    }
    return 0;
}

static int cmp_sclu(const void *pa, const void *pb) {
    const ScluEntry *a = (const ScluEntry *)pa;
    const ScluEntry *b = (const ScluEntry *)pb;
    if (a->sgid != b->sgid) return (a->sgid < b->sgid) ? -1 : 1;
    if (a->src_sgid != b->src_sgid) return (a->src_sgid < b->src_sgid) ? -1 : 1;
    return 0;
}

static int cmp_tmlu(const void *pa, const void *pb) {
    const TmluEntry *a = (const TmluEntry *)pa;
    const TmluEntry *b = (const TmluEntry *)pb;
    if (a->sgid != b->sgid) return (a->sgid < b->sgid) ? -1 : 1;
    if (a->tag != b->tag) return (a->tag < b->tag) ? -1 : 1;
    return 0;
}

static int cmp_sgit(const void *pa, const void *pb) {
    const SgitEntry *a = (const SgitEntry *)pa;
    const SgitEntry *b = (const SgitEntry *)pb;
    if (a->sgid != b->sgid) return (a->sgid < b->sgid) ? -1 : 1;
    return 0;
}

/* Locate SGID entry in SGIT and return index, or -1. */
static int find_sgit_entry(const SgitEntry *arr, size_t n, uint32_t sgid) {
    for (size_t i = 0; i < n; i++) {
        if (arr[i].sgid == sgid) return (int)i;
    }
    return -1;
}

/* Verify if a given graph calibration block in POOL contains MID_DOLBY_DAP.
 * Note: POOL graph block starts with a 4-byte byte_length prefix before nsub. */
static int graph_has_mid(const Buf *pool, uint32_t graph_off, const SgitEntry *sgits, size_t n_sgits, uint32_t mid) {
    if ((size_t)graph_off + 8 > pool->len) return 0;
    uint32_t byte_len = rd32(pool->data, graph_off);
    uint32_t n_sg = rd32(pool->data, graph_off + 4);
    if (byte_len < 4 || (size_t)graph_off + 4 + byte_len > pool->len) return 0;
    if (n_sg == 0 || n_sg > 32) return 0;
    size_t pos = (size_t)graph_off + 8;
    for (uint32_t i = 0; i < n_sg; i++) {
        if (pos + 8 > pool->len) return 0;
        uint32_t sgid = rd32(pool->data, pos);
        uint32_t nsrc = rd32(pool->data, pos + 4);
        pos += 8 + (size_t)nsrc * 4;
        if (pos > pool->len) return 0;
        int idx = find_sgit_entry(sgits, n_sgits, sgid);
        if (idx < 0 || sgits[idx].payload_sz < 8) continue;
        uint32_t nmod = rd32(sgits[idx].payload, 4);
        if ((size_t)nmod * 8 + 8 > sgits[idx].payload_sz) continue;
        for (uint32_t m = 0; m < nmod; m++) {
            if (rd32(sgits[idx].payload, 8 + m * 8) == mid) return 1;
        }
    }
    return 0;
}

static int parse_sgit(const Buf *sgit, SgitEntry **out, size_t *out_n) {
    if (sgit->len < 4) return -1;
    uint32_t n = rd32(sgit->data, 0);
    SgitEntry *arr = (SgitEntry *)calloc(n ? n : 1, sizeof(SgitEntry));
    if (!arr) die_oom();
    size_t pos = 4;
    for (uint32_t i = 0; i < n; i++) {
        if (pos + 12 > sgit->len) {
            free(arr);
            return -1;
        }
        uint32_t sgid = rd32(sgit->data, pos);
        uint32_t unk = rd32(sgit->data, pos + 4);
        uint32_t sz = rd32(sgit->data, pos + 8);
        pos += 12;
        if (pos + (size_t)sz > sgit->len) {
            free(arr);
            return -1;
        }
        arr[i].sgid = sgid;
        arr[i].unk = unk;
        arr[i].payload_sz = sz;
        arr[i].payload = (uint8_t *)malloc(sz);
        if (!arr[i].payload) die_oom();
        memcpy(arr[i].payload, sgit->data + pos, sz);
        pos += sz;
    }
    *out = arr;
    *out_n = n;
    return 0;
}

static void free_sgit(SgitEntry *arr, size_t n) {
    if (!arr) return;
    for (size_t i = 0; i < n; i++) free(arr[i].payload);
    free(arr);
}

static void rebuild_sgit(Buf *sgit, SgitEntry *arr, size_t n) {
    qsort(arr, n, sizeof(SgitEntry), cmp_sgit);
    Buf nb = {0};
    buf_append_u32(&nb, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        buf_append_u32(&nb, arr[i].sgid);
        buf_append_u32(&nb, arr[i].unk);
        buf_append_u32(&nb, arr[i].payload_sz);
        buf_append(&nb, arr[i].payload, arr[i].payload_sz);
    }
    free(sgit->data);
    *sgit = nb;
}

/* Locate a CSLU entry matching sgid. Note CSLU format is [count][entries...],
 * where each entry is [sgid, n, unk, cdlu_off_0, cdlu_off_1, ...] (4 + n*4? Wait:
 * stock verified layout is 16 bytes when n==1: [sgid, n, 0, cdlu_off]). */
static int find_cslu_first_cdlu(const Buf *cslu, uint32_t sgid, uint32_t *out_cdlu_off) {
    if (cslu->len < 4) return -1;
    uint32_t cnt = rd32(cslu->data, 0);
    size_t pos = 4;
    for (uint32_t i = 0; i < cnt; i++) {
        if (pos + 16 > cslu->len) return -1;
        uint32_t s = rd32(cslu->data, pos);
        uint32_t n = rd32(cslu->data, pos + 4);
        /* Each entry is [sgid, n, (ckv_flag, cdlu_off) * n] = 8 + n * 8 bytes */
        size_t esz = 8 + (size_t)n * 8;
        if (pos + esz > cslu->len) return -1;
        if (s == sgid && n >= 1) {
            *out_cdlu_off = rd32(cslu->data, pos + 12);
            return 0;
        }
        pos += esz;
    }
    return -1;
}

/* Extract the single-subgraph calibration byte block (excluding [sgid, sz] header)
 * from a graph cal_pool block. */
static int find_cal_subgraph_block(const Buf *pool, uint32_t cal_off, uint32_t sgid,
                                   const uint8_t **out_data, uint32_t *out_sz) {
    if ((size_t)cal_off + 8 > pool->len) return -1;
    uint32_t tot = rd32(pool->data, cal_off);
    uint32_t nsub = rd32(pool->data, cal_off + 4);
    size_t end = (size_t)cal_off + 4 + (size_t)tot;
    if (end > pool->len) return -1;
    size_t cur = (size_t)cal_off + 8;
    for (uint32_t i = 0; i < nsub; i++) {
        if (cur + 8 > end) return -1;
        uint32_t s = rd32(pool->data, cur);
        uint32_t sz = rd32(pool->data, cur + 4);
        cur += 8;
        if (cur + sz > end) return -1;
        if (s == sgid) {
            *out_data = pool->data + cur;
            *out_sz = sz;
            return 0;
        }
        cur += sz;
    }
    return -1;
}

/* Build a 300-byte subgraph calibration definition block matching myron's verified
 * single-module PP subgraph layout (SGID -> CID -> MID/IID). */
static void append_pp_subgraph_cal_def(Buf *pool, uint32_t sgid, uint32_t cid,
                                       uint32_t mid, uint32_t iid) {
    const uint32_t words[75] = {
        0x00000024u, sgid,        0x00000002u,
        0x08000001u, 0x00000008u, 0x00000002u, 0x00000000u,
        0x08000010u, 0x00000004u, 0x00000003u,
        0x00000100u, 0x00000001u,
        0x08001001u, 0x00000030u, 0x00000001u,
        sgid,        0x00000003u,
        0x0800100eu, 0x00000004u, 0x00000002u,
        0x0800100fu, 0x00000004u, 0x00000002u,
        0x08001010u, 0x00000004u, 0x00000001u,
        0x00000001u, 0x08001000u, 0x00000064u, 0x00000001u,
        cid,         0x00000007u,
        0x08001011u, 0x00000008u, 0x00000001u, 0x0b001000u,
        0x08001012u, 0x00000004u, 0x00000002u,
        0x08001013u, 0x00000004u, 0x00002000u,
        0x08001014u, 0x00000004u, 0x00000002u,
        0x08001174u, 0x00000004u, 0x00000001u,
        0x080010cbu, 0x00000004u, 0xffffffffu,
        0x0800124du, 0x00000004u, 0x00000001u, 0x00000000u,
        0x00000001u, 0x08001002u, 0x00000018u, 0x00000001u,
        sgid,        cid,         0x00000001u,
        mid,         iid,         0x00000001u,
        0x08001003u, 0x0000001cu, 0x00000001u,
        iid,         0x00000001u,
        0x08001015u, 0x00000008u, 0x00000001u, 0x00000001u, 0x00000000u
    };
    buf_append_u32(pool, sgid);
    buf_append_u32(pool, (uint32_t)sizeof(words));
    buf_append(pool, words, sizeof(words));
}

/* Build the 4-channel speaker matrix override for Dolby DAP PID 0x000108de (204 bytes).
 * Matches myron's verified speaker PAL1 Dolby matrix while preserving all other bytes
 * from stock Dolby calibration. */
static void apply_dolby_2to4_matrix(uint8_t *entry, size_t len) {
    if (len < 204 || rd32(entry, 0) != 0xC8u) return;
    wr32(entry, 0x08, 0x00000004u);
    wr32(entry, 0x14, 0x00002000u);
    wr32(entry, 0x24, 0x00002000u);
    wr32(entry, 0x2C, 0x00000000u);
    wr32(entry, 0x30, 0x00000000u);
    wr32(entry, 0x3C, 0x00000000u);
    wr32(entry, 0x40, 0x00000000u);
    wr32(entry, 0x44, 0x00000000u);
    wr32(entry, 0x48, 0x00000000u);
    wr32(entry, 0x54, 0x00000000u);
    wr32(entry, 0x68, 0x00000000u);
    wr32(entry, 0x74, 0x00000000u);
    wr32(entry, 0x88, 0x00000000u);
    wr32(entry, 0x8C, 0x00000000u);
    wr32(entry, 0xA0, 0x00000000u);
    wr32(entry, 0xB4, 0x00000000u);
    wr32(entry, 0xC8, 0x00000000u);
}

/* Locate the stock 80-byte MFC 2ch->4ch config blob (PID 0x0800101f, sz=0x4c, ver=2) in POOL. */
static int find_stock_mfc80_blob(const Buf *pool, const uint8_t **out_blob) {
    static const uint8_t prefix[20] = {
        0x4c, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x04, 0x00, 0x01, 0x00, 0x02, 0x00,
        0x03, 0x00, 0x01, 0x00
    };
    for (size_t off = 0; off + 80 <= pool->len; off += 4) {
        if (memcmp(pool->data + off, prefix, sizeof(prefix)) == 0) {
            *out_blob = pool->data + off;
            return 0;
        }
    }
    return -1;
}

/* Parse stock speaker 4-key graph entry list and check patch state. */
static int check_and_load_4key(Acdb *a, SgitEntry *sgits, size_t n_sgits,
                               size_t *out_gkvt_ptr_off, Gkvl4Entry **out_entries,
                               size_t *out_n, int *out_fast_mask,
                               Gkvl4Entry *out_stock1, Gkvl4Entry *out_stock2) {
    Chunk *gkvt = acdb_find(a, "GKVT");
    Chunk *gkvl = acdb_find(a, "GKVL");
    Chunk *pool = acdb_find(a, "POOL");
    if (!gkvt || !gkvl || !pool) return -1;

    uint32_t gkvl_off = 0;
    if (find_gkvt_4key_ptr(&gkvt->body, out_gkvt_ptr_off, &gkvl_off) != 0) {
        fprintf(stderr, "acdb_fast_patcher: cannot find 4-key speaker GKVT group\n");
        return -1;
    }
    if ((size_t)gkvl_off + 8 > gkvl->body.len) {
        fprintf(stderr, "acdb_fast_patcher: invalid GKVL offset 0x%x\n", gkvl_off);
        return -1;
    }
    uint32_t nkeys = rd32(gkvl->body.data, gkvl_off);
    uint32_t nrec = rd32(gkvl->body.data, gkvl_off + 4);
    if (nkeys != 4 || (size_t)gkvl_off + 8 + (size_t)nrec * 24 > gkvl->body.len) {
        fprintf(stderr, "acdb_fast_patcher: malformed GKVL 4-key group\n");
        return -1;
    }

    Gkvl4Entry *arr = (Gkvl4Entry *)calloc(nrec + 2, sizeof(Gkvl4Entry));
    if (!arr) die_oom();
    int found_s1 = 0, found_s2 = 0, fast_mask = 0;
    for (uint32_t i = 0; i < nrec; i++) {
        size_t o = (size_t)gkvl_off + 8 + (size_t)i * 24;
        arr[i].keys[0] = rd32(gkvl->body.data, o);
        arr[i].keys[1] = rd32(gkvl->body.data, o + 4);
        arr[i].keys[2] = rd32(gkvl->body.data, o + 8);
        arr[i].keys[3] = rd32(gkvl->body.data, o + 12);
        arr[i].graph_off = rd32(gkvl->body.data, o + 16);
        arr[i].cal_off = rd32(gkvl->body.data, o + 20);
        if (arr[i].keys[0] == VAL_PAL1_STREAM &&
            arr[i].keys[1] == VAL_SPEAKER_DEV &&
            arr[i].keys[3] == VAL_VOL_DEFAULT) {
            if (arr[i].keys[2] == 1u) {
                *out_stock1 = arr[i];
                found_s1 = 1;
            } else if (arr[i].keys[2] == 2u) {
                *out_stock2 = arr[i];
                found_s2 = 1;
            } else if (arr[i].keys[2] == FAST_INST_1) {
                if (graph_has_mid(&pool->body, arr[i].graph_off, sgits, n_sgits, MID_DOLBY_DAP)) {
                    fast_mask |= 1;
                }
            } else if (arr[i].keys[2] == FAST_INST_2) {
                if (graph_has_mid(&pool->body, arr[i].graph_off, sgits, n_sgits, MID_DOLBY_DAP)) {
                    fast_mask |= 2;
                }
            }
        }
    }
    if (!found_s1 || !found_s2) {
        fprintf(stderr, "acdb_fast_patcher: missing stock PAL1 speaker graph (s1=%d s2=%d)\n",
                found_s1, found_s2);
        free(arr);
        return -1;
    }
    *out_entries = arr;
    *out_n = nrec;
    *out_fast_mask = fast_mask;
    return 0;
}

/* Parse stock speaker 3-key ULL graph entry list and check patch state. */
static int check_and_load_3key(Acdb *a, SgitEntry *sgits, size_t n_sgits,
                               size_t *out_gkvt_ptr_off, Gkvl3Entry **out_entries,
                               size_t *out_n, int *out_fast_mask,
                               Gkvl3Entry *out_stock1, Gkvl3Entry *out_stock2) {
    Chunk *gkvt = acdb_find(a, "GKVT");
    Chunk *gkvl = acdb_find(a, "GKVL");
    Chunk *pool = acdb_find(a, "POOL");
    if (!gkvt || !gkvl || !pool) return -1;

    uint32_t gkvl_off = 0;
    if (find_gkvt_3key_ptr(&gkvt->body, &gkvl->body, out_gkvt_ptr_off, &gkvl_off) != 0) {
        fprintf(stderr, "acdb_fast_patcher: cannot find 3-key speaker GKVT group\n");
        return -1;
    }
    if ((size_t)gkvl_off + 8 > gkvl->body.len) {
        fprintf(stderr, "acdb_fast_patcher: invalid 3-key GKVL offset 0x%x\n", gkvl_off);
        return -1;
    }
    uint32_t nkeys = rd32(gkvl->body.data, gkvl_off);
    uint32_t nrec = rd32(gkvl->body.data, gkvl_off + 4);
    if (nkeys != 3 || (size_t)gkvl_off + 8 + (size_t)nrec * 20 > gkvl->body.len) {
        fprintf(stderr, "acdb_fast_patcher: malformed GKVL 3-key group\n");
        return -1;
    }

    Gkvl3Entry *arr = (Gkvl3Entry *)calloc(nrec + 2, sizeof(Gkvl3Entry));
    if (!arr) die_oom();
    int found_s1 = 0, found_s2 = 0, fast_mask = 0;
    for (uint32_t i = 0; i < nrec; i++) {
        size_t o = (size_t)gkvl_off + 8 + (size_t)i * 20;
        arr[i].keys[0] = rd32(gkvl->body.data, o);
        arr[i].keys[1] = rd32(gkvl->body.data, o + 4);
        arr[i].keys[2] = rd32(gkvl->body.data, o + 8);
        arr[i].graph_off = rd32(gkvl->body.data, o + 12);
        arr[i].cal_off = rd32(gkvl->body.data, o + 16);
        if (arr[i].keys[0] == VAL_ULL_STREAM &&
            arr[i].keys[1] == VAL_SPEAKER_DEV) {
            if (arr[i].keys[2] == 1u) {
                *out_stock1 = arr[i];
                found_s1 = 1;
            } else if (arr[i].keys[2] == 2u) {
                *out_stock2 = arr[i];
                found_s2 = 1;
            } else if (arr[i].keys[2] == FAST_INST_1) {
                if (graph_has_mid(&pool->body, arr[i].graph_off, sgits, n_sgits, MID_DOLBY_DAP)) {
                    fast_mask |= 1;
                }
            } else if (arr[i].keys[2] == FAST_INST_2) {
                if (graph_has_mid(&pool->body, arr[i].graph_off, sgits, n_sgits, MID_DOLBY_DAP)) {
                    fast_mask |= 2;
                }
            }
        }
    }
    if (!found_s1 || !found_s2) {
        fprintf(stderr, "acdb_fast_patcher: missing stock ULL speaker graph (s1=%d s2=%d)\n",
                found_s1, found_s2);
        free(arr);
        return -1;
    }
    *out_entries = arr;
    *out_n = nrec;
    *out_fast_mask = fast_mask;
    return 0;
}

static uint32_t alloc_unique_u32(U32Vec *used, uint32_t candidate, uint32_t step) {
    while (u32_contains(used, candidate)) {
        candidate += step;
    }
    u32_push(used, candidate);
    return candidate;
}

/* Parse a stock graph topology [byte_len, nsub, sg_0, nsrc_0, src_0..., ...] and verify the
 * expected 4-subgraph PAL1 chain: src -> hub -> pp -> dev. */
static int parse_stock_chain(const Buf *pool, uint32_t graph_off,
                             uint32_t *out_src, uint32_t *out_hub,
                             uint32_t *out_pp, uint32_t *out_dev) {
    if ((size_t)graph_off + 8 > pool->len) return -1;
    uint32_t byte_len = rd32(pool->data, graph_off);
    uint32_t nsub = rd32(pool->data, graph_off + 4);
    if (byte_len != 0x30u || nsub != 4 || (size_t)graph_off + 4 + byte_len > pool->len) return -1;
    uint32_t sg[4] = {0}, src_of[4] = {0};
    size_t pos = (size_t)graph_off + 8;
    for (int i = 0; i < 4; i++) {
        if (pos + 8 > pool->len) return -1;
        sg[i] = rd32(pool->data, pos);
        uint32_t nsrc = rd32(pool->data, pos + 4);
        pos += 8;
        if (i == 0 && nsrc != 0) return -1;
        if (i > 0 && nsrc != 1) return -1;
        if (nsrc == 1) {
            if (pos + 4 > pool->len) return -1;
            src_of[i] = rd32(pool->data, pos);
            pos += 4;
        }
    }
    if (src_of[1] != sg[0] || src_of[2] != sg[1] || src_of[3] != sg[2]) return -1;
    *out_src = sg[0];
    *out_hub = sg[1];
    *out_pp  = sg[2];
    *out_dev = sg[3];
    return 0;
}

/* Parse a stock 3-subgraph ULL chain: src -> pp -> dev. */
static int parse_stock_ull_chain(const Buf *pool, uint32_t graph_off,
                                 uint32_t *out_src, uint32_t *out_pp,
                                 uint32_t *out_dev) {
    if ((size_t)graph_off + 8 > pool->len) return -1;
    uint32_t byte_len = rd32(pool->data, graph_off);
    uint32_t nsub = rd32(pool->data, graph_off + 4);
    if (byte_len != 0x24u || nsub != 3 || (size_t)graph_off + 4 + byte_len > pool->len) return -1;
    uint32_t sg[3] = {0}, src_of[3] = {0};
    size_t pos = (size_t)graph_off + 8;
    for (int i = 0; i < 3; i++) {
        if (pos + 8 > pool->len) return -1;
        sg[i] = rd32(pool->data, pos);
        uint32_t nsrc = rd32(pool->data, pos + 4);
        pos += 8;
        if (i == 0 && nsrc != 0) return -1;
        if (i > 0 && nsrc != 1) return -1;
        if (nsrc == 1) {
            if (pos + 4 > pool->len) return -1;
            src_of[i] = rd32(pool->data, pos);
            pos += 4;
        }
    }
    if (src_of[1] != sg[0] || src_of[2] != sg[1]) return -1;
    *out_src = sg[0];
    *out_pp  = sg[1];
    *out_dev = sg[2];
    return 0;
}

static int tmlu_has_tag(const TmluEntry *arr, size_t n, uint32_t sgid, uint32_t tag) {
    for (size_t i = 0; i < n; i++) {
        if (arr[i].sgid == sgid && arr[i].tag == tag) return 1;
    }
    return 0;
}

static int find_scdo_block(const Buf *sclu, const Buf *scdo, const Buf *pool,
                           uint32_t dst_sgid, uint32_t src_sgid,
                           uint32_t *out_dst_iid, uint32_t *out_dst_port,
                           uint32_t *out_src_iid, uint32_t *out_src_port) {
    if (sclu->len < 4) return -1;
    uint32_t cnt = rd32(sclu->data, 0);
    for (uint32_t i = 0; i < cnt; i++) {
        size_t o = 4 + (size_t)i * 16;
        if (o + 16 > sclu->len) return -1;
        if (rd32(sclu->data, o) == dst_sgid && rd32(sclu->data, o + 4) == src_sgid) {
            uint32_t scdo_off = rd32(sclu->data, o + 12);
            if ((size_t)scdo_off + 8 > scdo->len) return -1;
            uint32_t pool_off = rd32(scdo->data, scdo_off + 4);
            if ((size_t)pool_off + 24 > pool->len) return -1;
            *out_dst_iid  = rd32(pool->data, pool_off + 8);
            *out_dst_port = rd32(pool->data, pool_off + 12);
            *out_src_iid  = rd32(pool->data, pool_off + 16);
            *out_src_port = rd32(pool->data, pool_off + 20);
            return 0;
        }
    }
    return -1;
}

static uint32_t append_scdo_conn(Buf *pool, Buf *scdo,
                                 uint32_t dst_iid, uint32_t dst_port,
                                 uint32_t src_iid, uint32_t src_port) {
    uint32_t pool_off = (uint32_t)pool->len;
    buf_append_u32(pool, 0x14u);
    buf_append_u32(pool, 1u);
    buf_append_u32(pool, dst_iid);
    buf_append_u32(pool, dst_port);
    buf_append_u32(pool, src_iid);
    buf_append_u32(pool, src_port);
    uint32_t scdo_off = (uint32_t)scdo->len;
    buf_append_u32(scdo, 1u);
    buf_append_u32(scdo, pool_off);
    return scdo_off;
}

static uint32_t append_tmde_tag(Buf *tmde, uint32_t mid, uint32_t iid) {
    uint32_t off = (uint32_t)tmde->len;
    buf_append_u32(tmde, 1u);
    buf_append_u32(tmde, mid);
    buf_append_u32(tmde, iid);
    return off;
}

static int patch_acdb(Acdb *a, int *already_patched) {
    const char *req[] = {"GKVT", "GKVL", "CSLU", "CDLU", "CDDE", "CDDO",
                         "SCLU", "SCDO", "TMLU", "TMDE", "SGIT", "POOL"};
    for (size_t i = 0; i < sizeof(req) / sizeof(req[0]); i++) {
        if (!acdb_find(a, req[i])) {
            fprintf(stderr, "acdb_fast_patcher: missing required chunk %s\n", req[i]);
            return -1;
        }
    }

    Chunk *gkvt = acdb_find(a, "GKVT");
    Chunk *gkvl = acdb_find(a, "GKVL");
    Chunk *cslu = acdb_find(a, "CSLU");
    Chunk *cdlu = acdb_find(a, "CDLU");
    Chunk *cdde = acdb_find(a, "CDDE");
    Chunk *cddo = acdb_find(a, "CDDO");
    Chunk *sclu = acdb_find(a, "SCLU");
    Chunk *scdo = acdb_find(a, "SCDO");
    Chunk *tmlu = acdb_find(a, "TMLU");
    Chunk *tmde = acdb_find(a, "TMDE");
    Chunk *sgit = acdb_find(a, "SGIT");
    Chunk *pool = acdb_find(a, "POOL");

    SgitEntry *sgits = NULL;
    size_t n_sgits = 0;
    if (parse_sgit(&sgit->body, &sgits, &n_sgits) != 0) {
        fprintf(stderr, "acdb_fast_patcher: malformed SGIT chunk\n");
        return -1;
    }

    size_t gkvt_ptr_off = 0, n_gkvl = 0;
    Gkvl4Entry *gkvl_arr = NULL;
    Gkvl4Entry stock[2] = {0};
    int fast_mask_ll = 0;
    if (check_and_load_4key(a, sgits, n_sgits, &gkvt_ptr_off, &gkvl_arr, &n_gkvl,
                            &fast_mask_ll, &stock[0], &stock[1]) != 0) {
        free_sgit(sgits, n_sgits);
        return -1;
    }

    size_t gkvt3_ptr_off = 0, n_gkvl3 = 0;
    Gkvl3Entry *gkvl3_arr = NULL;
    Gkvl3Entry stock_ull[2] = {0};
    int fast_mask_ull = 0;
    if (check_and_load_3key(a, sgits, n_sgits, &gkvt3_ptr_off, &gkvl3_arr, &n_gkvl3,
                            &fast_mask_ull, &stock_ull[0], &stock_ull[1]) != 0) {
        free(gkvl_arr);
        free_sgit(sgits, n_sgits);
        return -1;
    }

    if (fast_mask_ll == 3 && fast_mask_ull == 3) {
        *already_patched = 1;
        free(gkvl3_arr);
        free(gkvl_arr);
        free_sgit(sgits, n_sgits);
        return 0;
    }
    if ((fast_mask_ll != 0 && fast_mask_ll != 3) ||
        (fast_mask_ull != 0 && fast_mask_ull != 3)) {
        fprintf(stderr, "acdb_fast_patcher: input is partially patched (ll=%d/3 ull=%d/3); refusing\n",
                fast_mask_ll, fast_mask_ull);
        free(gkvl3_arr);
        free(gkvl_arr);
        free_sgit(sgits, n_sgits);
        return -1;
    }
    *already_patched = 0;

    /* Find stock Dolby DAP (MID 0x100108db) 95-param calibration template.
     * Prefer the instance whose PID 0x000108f3 equals 0xC8 (matching speaker fast
     * config), falling back to the first 95-param instance found. */
    uint32_t tmpl_dolby_sgid = 0, tmpl_dolby_iid = 0;
    uint32_t fallback_sgid = 0, fallback_iid = 0;
    for (size_t i = 0; i < n_sgits; i++) {
        if (sgits[i].payload_sz < 8) continue;
        uint32_t nmod = rd32(sgits[i].payload, 4);
        if ((size_t)nmod * 8 + 8 > sgits[i].payload_sz) continue;
        for (uint32_t m = 0; m < nmod; m++) {
            if (rd32(sgits[i].payload, 8 + m * 8) == MID_DOLBY_DAP) {
                uint32_t cid = sgits[i].sgid;
                uint32_t ciid = rd32(sgits[i].payload, 12 + m * 8);
                uint32_t cdlu_o = 0;
                if (find_cslu_first_cdlu(&cslu->body, cid, &cdlu_o) == 0 &&
                    (size_t)cdlu_o + 20 <= cdlu->body.len) {
                    uint32_t co = rd32(cdlu->body.data, cdlu_o + 8);
                    uint32_t d_o = rd32(cdlu->body.data, cdlu_o + 12);
                    if ((size_t)co + 4 <= cdde->body.len && (size_t)d_o + 4 <= cddo->body.len) {
                        uint32_t cnt = rd32(cdde->body.data, co);
                        size_t matched = 0;
                        int is_preferred = 0;
                        for (uint32_t p = 0; p < cnt; p++) {
                            if (rd32(cdde->body.data, co + 4 + p * 8) != ciid) continue;
                            matched++;
                            uint32_t pid = rd32(cdde->body.data, co + 8 + p * 8);
                            if (pid == 0x000108F3u) {
                                uint32_t po = rd32(cddo->body.data, d_o + 4 + p * 4);
                                if ((size_t)po + 8 <= pool->body.len && rd32(pool->body.data, po + 4) == 0xC8u) {
                                    is_preferred = 1;
                                }
                            }
                        }
                        if (matched == 95) {
                            if (!fallback_sgid) {
                                fallback_sgid = cid;
                                fallback_iid = ciid;
                            }
                            if (is_preferred) {
                                tmpl_dolby_sgid = cid;
                                tmpl_dolby_iid = ciid;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (tmpl_dolby_sgid) break;
    }
    if (!tmpl_dolby_sgid) {
        tmpl_dolby_sgid = fallback_sgid;
        tmpl_dolby_iid = fallback_iid;
    }
    if (!tmpl_dolby_sgid) {
        fprintf(stderr, "acdb_fast_patcher: cannot find 95-param stock Dolby DAP (0x100108db) template\n");
        free(gkvl3_arr);
        free(gkvl_arr);
        free_sgit(sgits, n_sgits);
        return -1;
    }

    const uint8_t *mfc80_blob = NULL;
    if (find_stock_mfc80_blob(&pool->body, &mfc80_blob) != 0) {
        fprintf(stderr, "acdb_fast_patcher: cannot find stock 80-byte MFC 2->4ch config blob\n");
        free(gkvl3_arr);
        free(gkvl_arr);
        free_sgit(sgits, n_sgits);
        return -1;
    }
    uint8_t mfc80_copy[80];
    memcpy(mfc80_copy, mfc80_blob, 80);

    /* Extract template Dolby DAP (pid, payload) entries in order. */
    uint32_t tmpl_cdlu_off = 0;
    find_cslu_first_cdlu(&cslu->body, tmpl_dolby_sgid, &tmpl_cdlu_off);
    uint32_t tmpl_cdde_off = rd32(cdlu->body.data, tmpl_cdlu_off + 8);
    uint32_t tmpl_cddo_off = rd32(cdlu->body.data, tmpl_cdlu_off + 12);
    uint32_t tmpl_n = rd32(cdde->body.data, tmpl_cdde_off);
    uint32_t dolby_pids[95];
    uint8_t *dolby_blobs[95];
    uint32_t dolby_lens[95];
    size_t d_idx = 0;
    for (uint32_t i = 0; i < tmpl_n && d_idx < 95; i++) {
        uint32_t iid = rd32(cdde->body.data, tmpl_cdde_off + 4 + i * 8);
        uint32_t pid = rd32(cdde->body.data, tmpl_cdde_off + 8 + i * 8);
        if (iid != tmpl_dolby_iid) continue;
        uint32_t po = rd32(cddo->body.data, tmpl_cddo_off + 4 + i * 4);
        if ((size_t)po + 4 > pool->body.len) {
            fprintf(stderr, "acdb_fast_patcher: truncated Dolby template param 0x%x\n", pid);
            for (size_t k = 0; k < d_idx; k++) free(dolby_blobs[k]);
            free(gkvl3_arr);
            free(gkvl_arr);
            free_sgit(sgits, n_sgits);
            return -1;
        }
        uint32_t sz = rd32(pool->body.data, po);
        uint32_t total = 4 + sz;
        if ((size_t)po + total > pool->body.len) {
            fprintf(stderr, "acdb_fast_patcher: truncated Dolby param body 0x%x\n", pid);
            for (size_t k = 0; k < d_idx; k++) free(dolby_blobs[k]);
            free(gkvl3_arr);
            free(gkvl_arr);
            free_sgit(sgits, n_sgits);
            return -1;
        }
        uint8_t *copy = (uint8_t *)malloc(total);
        if (!copy) die_oom();
        memcpy(copy, pool->body.data + po, total);
        if (pid == PID_DOLBY_CHMIX) apply_dolby_2to4_matrix(copy, total);
        if (pid == PID_DOLBY_ENABLE && total == 8) wr32(copy, 4, 0u);
        dolby_pids[d_idx] = pid;
        dolby_blobs[d_idx] = copy;
        dolby_lens[d_idx] = total;
        d_idx++;
    }
    if (d_idx != 95) {
        fprintf(stderr, "acdb_fast_patcher: expected 95 Dolby params, got %zu\n", d_idx);
        for (size_t k = 0; k < d_idx; k++) free(dolby_blobs[k]);
        free(gkvl3_arr);
        free(gkvl_arr);
        free_sgit(sgits, n_sgits);
        return -1;
    }

    /* Collect all existing SGIDs, CIDs, and IIDs to guarantee zero collisions. */
    U32Vec used_sgid = {0}, used_iid = {0};
    uint32_t max_iid = 0x5B00u;
    for (size_t i = 0; i < n_sgits; i++) {
        u32_push(&used_sgid, sgits[i].sgid);
        if (sgits[i].payload_sz >= 8) {
            uint32_t nmod = rd32(sgits[i].payload, 4);
            if ((size_t)nmod * 8 + 8 <= sgits[i].payload_sz) {
                for (uint32_t m = 0; m < nmod; m++) {
                    uint32_t iid = rd32(sgits[i].payload, 12 + m * 8);
                    u32_push(&used_iid, iid);
                    if (iid + 1 > max_iid) max_iid = iid + 1;
                }
            }
        }
    }
    /* Also scan existing TMLU to guard against any SGID reuse */
    uint32_t n_tmlu_orig = rd32(tmlu->body.data, 0);
    TmluEntry *tmlu_arr = (TmluEntry *)calloc(n_tmlu_orig + 12, sizeof(TmluEntry));
    if (!tmlu_arr) die_oom();
    for (uint32_t i = 0; i < n_tmlu_orig; i++) {
        size_t o = 4 + (size_t)i * 12;
        tmlu_arr[i].sgid = rd32(tmlu->body.data, o);
        tmlu_arr[i].tag = rd32(tmlu->body.data, o + 4);
        tmlu_arr[i].tmde_off = rd32(tmlu->body.data, o + 8);
    }
    size_t n_tmlu = n_tmlu_orig;

    uint32_t n_sclu_orig = rd32(sclu->body.data, 0);
    ScluEntry *sclu_arr = (ScluEntry *)calloc(n_sclu_orig + 16, sizeof(ScluEntry));
    if (!sclu_arr) die_oom();
    for (uint32_t i = 0; i < n_sclu_orig; i++) {
        size_t o = 4 + (size_t)i * 16;
        sclu_arr[i].sgid = rd32(sclu->body.data, o);
        sclu_arr[i].src_sgid = rd32(sclu->body.data, o + 4);
        sclu_arr[i].unk = rd32(sclu->body.data, o + 8);
        sclu_arr[i].scdo_off = rd32(sclu->body.data, o + 12);
    }
    size_t n_sclu = n_sclu_orig;

    SgitEntry *sgit_new = (SgitEntry *)realloc(sgits, (n_sgits + 10) * sizeof(SgitEntry));
    if (!sgit_new) die_oom();
    sgits = sgit_new;

    uint32_t cslu_cnt = rd32(cslu->body.data, 0);

    static const uint32_t mfc_out_fmt[5] = {0x10u, 48000u, 0x00030020u, 0x00020001u, 0x00000003u};
    static const uint32_t mfc_enable[4]  = {0x0cu, 0u, 0u, 0u};

    if (fast_mask_ll == 0) {
        for (int g = 0; g < 2; g++) {
        uint32_t src_sg = 0, hub_sg = 0, pp_sg = 0, dev_sg = 0;
        if (parse_stock_chain(&pool->body, stock[g].graph_off, &src_sg, &hub_sg, &pp_sg, &dev_sg) != 0) {
            fprintf(stderr, "acdb_fast_patcher: unexpected stock PAL1 speaker graph chain inst=%d\n", g + 1);
            goto fail;
        }
        uint32_t dev_iid = 0, dev_port = 0, pp_out_iid = 0, pp_out_port = 0;
        uint32_t pp_in_iid = 0, pp_in_port = 0, hub_iid = 0, hub_port = 0;
        if (find_scdo_block(&sclu->body, &scdo->body, &pool->body, dev_sg, pp_sg,
                            &dev_iid, &dev_port, &pp_out_iid, &pp_out_port) != 0 ||
            find_scdo_block(&sclu->body, &scdo->body, &pool->body, pp_sg, hub_sg,
                            &pp_in_iid, &pp_in_port, &hub_iid, &hub_port) != 0) {
            fprintf(stderr, "acdb_fast_patcher: missing SCDO edges for inst=%d\n", g + 1);
            goto fail;
        }

        const uint8_t *blk_src = NULL, *blk_hub = NULL, *blk_dev = NULL;
        uint32_t sz_src = 0, sz_hub = 0, sz_dev = 0;
        if (find_cal_subgraph_block(&pool->body, stock[g].cal_off, src_sg, &blk_src, &sz_src) != 0 ||
            find_cal_subgraph_block(&pool->body, stock[g].cal_off, hub_sg, &blk_hub, &sz_hub) != 0 ||
            find_cal_subgraph_block(&pool->body, stock[g].cal_off, dev_sg, &blk_dev, &sz_dev) != 0) {
            fprintf(stderr, "acdb_fast_patcher: missing stock subgraph cal blocks for inst=%d\n", g + 1);
            goto fail;
        }

        /* Allocate collision-free IDs: Dolby SGID + IID, MFC SGID + IID */
        uint32_t dolby_sgid = alloc_unique_u32(&used_sgid, 0xB0007F80u + (uint32_t)g * 0x10u, 0x100u);
        uint32_t mfc_sgid   = alloc_unique_u32(&used_sgid, 0xB0007F61u + (uint32_t)g * 0x10u, 0x100u);
        uint32_t dolby_cid  = 0xE0000000u | (dolby_sgid & 0x0FFFFFFFu);
        uint32_t mfc_cid    = 0xE0000000u | (mfc_sgid & 0x0FFFFFFFu);
        uint32_t dolby_iid  = alloc_unique_u32(&used_iid, max_iid, 1u);
        max_iid = dolby_iid + 1;
        uint32_t mfc_iid    = alloc_unique_u32(&used_iid, max_iid, 1u);
        max_iid = mfc_iid + 1;

        /* 1. Write Dolby DAP calibration params into POOL/CDDE/CDDO/CDLU/CSLU */
        uint32_t d_pool_off = (uint32_t)pool->body.len;
        uint32_t d_cdde_off = (uint32_t)cdde->body.len;
        uint32_t d_cddo_off = (uint32_t)cddo->body.len;
        buf_append_u32(&cdde->body, 95u);
        buf_append_u32(&cddo->body, 95u);
        for (size_t k = 0; k < 95; k++) {
            uint32_t po = (uint32_t)pool->body.len;
            buf_append(&pool->body, dolby_blobs[k], dolby_lens[k]);
            buf_append_u32(&cdde->body, dolby_iid);
            buf_append_u32(&cdde->body, dolby_pids[k]);
            buf_append_u32(&cddo->body, po);
        }
        uint32_t d_cdlu_off = (uint32_t)cdlu->body.len;
        buf_append_u32(&cdlu->body, 0u);
        buf_append_u32(&cdlu->body, 1u);
        buf_append_u32(&cdlu->body, d_cdde_off);
        buf_append_u32(&cdlu->body, d_cddo_off);
        buf_append_u32(&cdlu->body, d_pool_off);

        buf_append_u32(&cslu->body, dolby_sgid);
        buf_append_u32(&cslu->body, 1u);
        buf_append_u32(&cslu->body, 0u);
        buf_append_u32(&cslu->body, d_cdlu_off);
        cslu_cnt++;

        /* 2. Write MFC calibration params into POOL/CDDE/CDDO/CDLU/CSLU */
        uint32_t m_pool_off = (uint32_t)pool->body.len;
        uint32_t m_po0 = (uint32_t)pool->body.len;
        buf_append(&pool->body, mfc80_copy, sizeof(mfc80_copy));
        uint32_t m_po1 = (uint32_t)pool->body.len;
        buf_append(&pool->body, mfc_out_fmt, sizeof(mfc_out_fmt));
        uint32_t m_po2 = (uint32_t)pool->body.len;
        buf_append(&pool->body, mfc_enable, sizeof(mfc_enable));

        uint32_t m_cdde_off = (uint32_t)cdde->body.len;
        buf_append_u32(&cdde->body, 3u);
        buf_append_u32(&cdde->body, mfc_iid); buf_append_u32(&cdde->body, PID_MFC_CONFIG);
        buf_append_u32(&cdde->body, mfc_iid); buf_append_u32(&cdde->body, PID_MFC_OUT_FMT);
        buf_append_u32(&cdde->body, mfc_iid); buf_append_u32(&cdde->body, PID_MFC_ENABLE);

        uint32_t m_cddo_off = (uint32_t)cddo->body.len;
        buf_append_u32(&cddo->body, 3u);
        buf_append_u32(&cddo->body, m_po0);
        buf_append_u32(&cddo->body, m_po1);
        buf_append_u32(&cddo->body, m_po2);

        uint32_t m_cdlu_off = (uint32_t)cdlu->body.len;
        buf_append_u32(&cdlu->body, 0u);
        buf_append_u32(&cdlu->body, 1u);
        buf_append_u32(&cdlu->body, m_cdde_off);
        buf_append_u32(&cdlu->body, m_cddo_off);
        buf_append_u32(&cdlu->body, m_pool_off);

        buf_append_u32(&cslu->body, mfc_sgid);
        buf_append_u32(&cslu->body, 1u);
        buf_append_u32(&cslu->body, 0u);
        buf_append_u32(&cslu->body, m_cdlu_off);
        cslu_cnt++;

        /* 3. Write 5-subgraph topology block in POOL: [byte_len=0x3c, 5, src->hub->mfc->dolby->dev] */
        uint32_t new_graph_off = (uint32_t)pool->body.len;
        const uint32_t topo[16] = {
            0x3Cu,      5u,
            src_sg,     0u,
            hub_sg,     1u, src_sg,
            mfc_sgid,   1u, hub_sg,
            dolby_sgid, 1u, mfc_sgid,
            dev_sg,     1u, dolby_sgid
        };
        buf_append(&pool->body, topo, sizeof(topo));

        /* 4. Write 5-subgraph calibration block in POOL */
        Buf cal_blk = {0};
        buf_append_u32(&cal_blk, 5u);
        buf_append_u32(&cal_blk, src_sg); buf_append_u32(&cal_blk, sz_src); buf_append(&cal_blk, blk_src, sz_src);
        buf_append_u32(&cal_blk, hub_sg); buf_append_u32(&cal_blk, sz_hub); buf_append(&cal_blk, blk_hub, sz_hub);
        append_pp_subgraph_cal_def(&cal_blk, mfc_sgid, mfc_cid, MID_MFC, mfc_iid);
        append_pp_subgraph_cal_def(&cal_blk, dolby_sgid, dolby_cid, MID_DOLBY_DAP, dolby_iid);
        buf_append_u32(&cal_blk, dev_sg); buf_append_u32(&cal_blk, sz_dev); buf_append(&cal_blk, blk_dev, sz_dev);

        uint32_t new_cal_off = (uint32_t)pool->body.len;
        buf_append_u32(&pool->body, (uint32_t)cal_blk.len);
        buf_append(&pool->body, cal_blk.data, cal_blk.len);
        free(cal_blk.data);

        /* 5. Add SGIT entries for MFC and Dolby */
        uint32_t sg_mfc_pl[4]   = {2u, 1u, MID_MFC, mfc_iid};
        uint32_t sg_dolby_pl[4] = {2u, 1u, MID_DOLBY_DAP, dolby_iid};
        sgits[n_sgits].sgid = mfc_sgid;
        sgits[n_sgits].unk = 1u;
        sgits[n_sgits].payload_sz = 16u;
        sgits[n_sgits].payload = (uint8_t *)malloc(16u);
        memcpy(sgits[n_sgits].payload, sg_mfc_pl, 16u);
        n_sgits++;

        sgits[n_sgits].sgid = dolby_sgid;
        sgits[n_sgits].unk = 1u;
        sgits[n_sgits].payload_sz = 16u;
        sgits[n_sgits].payload = (uint8_t *)malloc(16u);
        memcpy(sgits[n_sgits].payload, sg_dolby_pl, 16u);
        n_sgits++;

        /* 6. Add TMLU/TMDE entries for TAG_MFC and TAG_DOLBY_DAP */
        tmlu_arr[n_tmlu].sgid = mfc_sgid;
        tmlu_arr[n_tmlu].tag = TAG_MFC;
        tmlu_arr[n_tmlu].tmde_off = append_tmde_tag(&tmde->body, MID_MFC, mfc_iid);
        n_tmlu++;

        tmlu_arr[n_tmlu].sgid = dolby_sgid;
        tmlu_arr[n_tmlu].tag = TAG_DOLBY_DAP;
        tmlu_arr[n_tmlu].tmde_off = append_tmde_tag(&tmde->body, MID_DOLBY_DAP, dolby_iid);
        n_tmlu++;

        /* 7. Add SCLU/SCDO connections: dev <- dolby <- mfc <- hub */
        uint32_t sc0 = append_scdo_conn(&pool->body, &scdo->body, dev_iid, dev_port, dolby_iid, 2u);
        uint32_t sc1 = append_scdo_conn(&pool->body, &scdo->body, dolby_iid, 1u, mfc_iid, 2u);
        uint32_t sc2 = append_scdo_conn(&pool->body, &scdo->body, mfc_iid, 1u, hub_iid, hub_port);

        sclu_arr[n_sclu++] = (ScluEntry){dev_sg, dolby_sgid, 0u, sc0};
        sclu_arr[n_sclu++] = (ScluEntry){dolby_sgid, mfc_sgid, 0u, sc1};
        sclu_arr[n_sclu++] = (ScluEntry){mfc_sgid, hub_sg, 0u, sc2};

        /* 8. Add new 4-key graph record (inst + 0x7f10) */
        Gkvl4Entry *ne = &gkvl_arr[n_gkvl++];
        ne->keys[0] = VAL_PAL1_STREAM;
        ne->keys[1] = VAL_SPEAKER_DEV;
        ne->keys[2] = (uint32_t)(g + 1) + FAST_INST_OFFSET;
        ne->keys[3] = VAL_VOL_DEFAULT;
        ne->graph_off = new_graph_off;
        ne->cal_off = new_cal_off;
        }
    }

    if (fast_mask_ull == 0) {
        for (int g = 0; g < 2; g++) {
            uint32_t src_sg = 0, pp_sg = 0, dev_sg = 0;
            if (parse_stock_ull_chain(&pool->body, stock_ull[g].graph_off,
                                      &src_sg, &pp_sg, &dev_sg) != 0) {
                fprintf(stderr, "acdb_fast_patcher: unexpected stock ULL speaker graph chain inst=%d\n", g + 1);
                goto fail;
            }
            uint32_t dev_iid = 0, dev_port = 0, pp_out_iid = 0, pp_out_port = 0;
            uint32_t pp_in_iid = 0, pp_in_port = 0, spk_iid = 0, spk_port = 0;
            if (find_scdo_block(&sclu->body, &scdo->body, &pool->body, dev_sg, pp_sg,
                                &dev_iid, &dev_port, &pp_out_iid, &pp_out_port) != 0 ||
                find_scdo_block(&sclu->body, &scdo->body, &pool->body, pp_sg, src_sg,
                                &pp_in_iid, &pp_in_port, &spk_iid, &spk_port) != 0) {
                fprintf(stderr, "acdb_fast_patcher: missing ULL SCDO edges for inst=%d\n", g + 1);
                goto fail;
            }

            const uint8_t *blk_src = NULL, *blk_dev = NULL;
            uint32_t sz_src = 0, sz_dev = 0;
            if (find_cal_subgraph_block(&pool->body, stock_ull[g].cal_off, src_sg, &blk_src, &sz_src) != 0 ||
                find_cal_subgraph_block(&pool->body, stock_ull[g].cal_off, dev_sg, &blk_dev, &sz_dev) != 0) {
                fprintf(stderr, "acdb_fast_patcher: missing stock ULL subgraph cal blocks for inst=%d\n", g + 1);
                goto fail;
            }

            uint32_t dolby_sgid = alloc_unique_u32(&used_sgid, 0xB0007FA0u + (uint32_t)g * 0x10u, 0x100u);
            uint32_t mfc_sgid   = alloc_unique_u32(&used_sgid, 0xB0007FA1u + (uint32_t)g * 0x10u, 0x100u);
            uint32_t dolby_cid  = 0xE0000000u | (dolby_sgid & 0x0FFFFFFFu);
            uint32_t mfc_cid    = 0xE0000000u | (mfc_sgid & 0x0FFFFFFFu);
            uint32_t dolby_iid  = alloc_unique_u32(&used_iid, max_iid, 1u);
            max_iid = dolby_iid + 1;
            uint32_t mfc_iid    = alloc_unique_u32(&used_iid, max_iid, 1u);
            max_iid = mfc_iid + 1;

            /* 1. Dolby DAP 95-param calibration */
            uint32_t d_pool_off = (uint32_t)pool->body.len;
            uint32_t d_cdde_off = (uint32_t)cdde->body.len;
            uint32_t d_cddo_off = (uint32_t)cddo->body.len;
            buf_append_u32(&cdde->body, 95u);
            buf_append_u32(&cddo->body, 95u);
            for (size_t k = 0; k < 95; k++) {
                uint32_t po = (uint32_t)pool->body.len;
                buf_append(&pool->body, dolby_blobs[k], dolby_lens[k]);
                buf_append_u32(&cdde->body, dolby_iid);
                buf_append_u32(&cdde->body, dolby_pids[k]);
                buf_append_u32(&cddo->body, po);
            }
            uint32_t d_cdlu_off = (uint32_t)cdlu->body.len;
            buf_append_u32(&cdlu->body, 0u);
            buf_append_u32(&cdlu->body, 1u);
            buf_append_u32(&cdlu->body, d_cdde_off);
            buf_append_u32(&cdlu->body, d_cddo_off);
            buf_append_u32(&cdlu->body, d_pool_off);

            buf_append_u32(&cslu->body, dolby_sgid);
            buf_append_u32(&cslu->body, 1u);
            buf_append_u32(&cslu->body, 0u);
            buf_append_u32(&cslu->body, d_cdlu_off);
            cslu_cnt++;

            /* 2. MFC 3-param calibration */
            uint32_t m_pool_off = (uint32_t)pool->body.len;
            uint32_t m_po0 = (uint32_t)pool->body.len;
            buf_append(&pool->body, mfc80_copy, sizeof(mfc80_copy));
            uint32_t m_po1 = (uint32_t)pool->body.len;
            buf_append(&pool->body, mfc_out_fmt, sizeof(mfc_out_fmt));
            uint32_t m_po2 = (uint32_t)pool->body.len;
            buf_append(&pool->body, mfc_enable, sizeof(mfc_enable));

            uint32_t m_cdde_off = (uint32_t)cdde->body.len;
            buf_append_u32(&cdde->body, 3u);
            buf_append_u32(&cdde->body, mfc_iid); buf_append_u32(&cdde->body, PID_MFC_CONFIG);
            buf_append_u32(&cdde->body, mfc_iid); buf_append_u32(&cdde->body, PID_MFC_OUT_FMT);
            buf_append_u32(&cdde->body, mfc_iid); buf_append_u32(&cdde->body, PID_MFC_ENABLE);

            uint32_t m_cddo_off = (uint32_t)cddo->body.len;
            buf_append_u32(&cddo->body, 3u);
            buf_append_u32(&cddo->body, m_po0);
            buf_append_u32(&cddo->body, m_po1);
            buf_append_u32(&cddo->body, m_po2);

            uint32_t m_cdlu_off = (uint32_t)cdlu->body.len;
            buf_append_u32(&cdlu->body, 0u);
            buf_append_u32(&cdlu->body, 1u);
            buf_append_u32(&cdlu->body, m_cdde_off);
            buf_append_u32(&cdlu->body, m_cddo_off);
            buf_append_u32(&cdlu->body, m_pool_off);

            buf_append_u32(&cslu->body, mfc_sgid);
            buf_append_u32(&cslu->body, 1u);
            buf_append_u32(&cslu->body, 0u);
            buf_append_u32(&cslu->body, m_cdlu_off);
            cslu_cnt++;

            /* 3. 4-subgraph topology block: [byte_len=0x30, 4, src->mfc->dolby->dev] */
            uint32_t new_graph_off = (uint32_t)pool->body.len;
            const uint32_t topo[13] = {
                0x30u,      4u,
                src_sg,     0u,
                mfc_sgid,   1u, src_sg,
                dolby_sgid, 1u, mfc_sgid,
                dev_sg,     1u, dolby_sgid
            };
            buf_append(&pool->body, topo, sizeof(topo));

            /* 4. 4-subgraph calibration block */
            Buf cal_blk = {0};
            buf_append_u32(&cal_blk, 4u);
            buf_append_u32(&cal_blk, src_sg); buf_append_u32(&cal_blk, sz_src); buf_append(&cal_blk, blk_src, sz_src);
            append_pp_subgraph_cal_def(&cal_blk, mfc_sgid, mfc_cid, MID_MFC, mfc_iid);
            append_pp_subgraph_cal_def(&cal_blk, dolby_sgid, dolby_cid, MID_DOLBY_DAP, dolby_iid);
            buf_append_u32(&cal_blk, dev_sg); buf_append_u32(&cal_blk, sz_dev); buf_append(&cal_blk, blk_dev, sz_dev);

            uint32_t new_cal_off = (uint32_t)pool->body.len;
            buf_append_u32(&pool->body, (uint32_t)cal_blk.len);
            buf_append(&pool->body, cal_blk.data, cal_blk.len);
            free(cal_blk.data);

            /* 5. SGIT entries */
            uint32_t sg_mfc_pl[4]   = {2u, 1u, MID_MFC, mfc_iid};
            uint32_t sg_dolby_pl[4] = {2u, 1u, MID_DOLBY_DAP, dolby_iid};
            sgits[n_sgits].sgid = mfc_sgid;
            sgits[n_sgits].unk = 1u;
            sgits[n_sgits].payload_sz = 16u;
            sgits[n_sgits].payload = (uint8_t *)malloc(16u);
            memcpy(sgits[n_sgits].payload, sg_mfc_pl, 16u);
            n_sgits++;

            sgits[n_sgits].sgid = dolby_sgid;
            sgits[n_sgits].unk = 1u;
            sgits[n_sgits].payload_sz = 16u;
            sgits[n_sgits].payload = (uint8_t *)malloc(16u);
            memcpy(sgits[n_sgits].payload, sg_dolby_pl, 16u);
            n_sgits++;

            /* 6. TMLU/TMDE entries */
            uint32_t mfc_tmde = append_tmde_tag(&tmde->body, MID_MFC, mfc_iid);
            tmlu_arr[n_tmlu++] = (TmluEntry){mfc_sgid, TAG_MFC, mfc_tmde};
            if (tmlu_has_tag(tmlu_arr, n_tmlu_orig, pp_sg, TAG_MFC_ALT)) {
                tmlu_arr[n_tmlu++] = (TmluEntry){mfc_sgid, TAG_MFC_ALT, mfc_tmde};
            }
            tmlu_arr[n_tmlu++] = (TmluEntry){dolby_sgid, TAG_DOLBY_DAP,
                                             append_tmde_tag(&tmde->body, MID_DOLBY_DAP, dolby_iid)};

            /* 7. SCLU/SCDO connections: dev <- dolby <- mfc <- src */
            uint32_t sc0 = append_scdo_conn(&pool->body, &scdo->body, dev_iid, dev_port, dolby_iid, 2u);
            uint32_t sc1 = append_scdo_conn(&pool->body, &scdo->body, dolby_iid, 1u, mfc_iid, 2u);
            uint32_t sc2 = append_scdo_conn(&pool->body, &scdo->body, mfc_iid, 1u, spk_iid, spk_port);

            sclu_arr[n_sclu++] = (ScluEntry){dev_sg, dolby_sgid, 0u, sc0};
            sclu_arr[n_sclu++] = (ScluEntry){dolby_sgid, mfc_sgid, 0u, sc1};
            sclu_arr[n_sclu++] = (ScluEntry){mfc_sgid, src_sg, 0u, sc2};

            /* 8. Add new 3-key graph record (inst + 0x7f10) */
            Gkvl3Entry *ne = &gkvl3_arr[n_gkvl3++];
            ne->keys[0] = VAL_ULL_STREAM;
            ne->keys[1] = VAL_SPEAKER_DEV;
            ne->keys[2] = (uint32_t)(g + 1) + FAST_INST_OFFSET;
            ne->graph_off = new_graph_off;
            ne->cal_off = new_cal_off;
        }
    }

    /* Update CSLU count */
    wr32(cslu->body.data, 0, cslu_cnt);

    /* Rebuild sorted TMLU */
    qsort(tmlu_arr, n_tmlu, sizeof(TmluEntry), cmp_tmlu);
    {
        Buf nb = {0};
        buf_append_u32(&nb, (uint32_t)n_tmlu);
        for (size_t i = 0; i < n_tmlu; i++) {
            buf_append_u32(&nb, tmlu_arr[i].sgid);
            buf_append_u32(&nb, tmlu_arr[i].tag);
            buf_append_u32(&nb, tmlu_arr[i].tmde_off);
        }
        free(tmlu->body.data);
        tmlu->body = nb;
    }

    /* Rebuild sorted SCLU */
    qsort(sclu_arr, n_sclu, sizeof(ScluEntry), cmp_sclu);
    {
        Buf nb = {0};
        buf_append_u32(&nb, (uint32_t)n_sclu);
        for (size_t i = 0; i < n_sclu; i++) {
            buf_append_u32(&nb, sclu_arr[i].sgid);
            buf_append_u32(&nb, sclu_arr[i].src_sgid);
            buf_append_u32(&nb, sclu_arr[i].unk);
            buf_append_u32(&nb, sclu_arr[i].scdo_off);
        }
        free(sclu->body.data);
        sclu->body = nb;
    }

    /* Rebuild sorted SGIT */
    rebuild_sgit(&sgit->body, sgits, n_sgits);

    /* Append new sorted 4-key group to GKVL if modified */
    if (fast_mask_ll == 0) {
        qsort(gkvl_arr, n_gkvl, sizeof(Gkvl4Entry), cmp_gkvl4);
        uint32_t new_gkvl_off = (uint32_t)gkvl->body.len;
        buf_append_u32(&gkvl->body, 4u);
        buf_append_u32(&gkvl->body, (uint32_t)n_gkvl);
        for (size_t i = 0; i < n_gkvl; i++) {
            buf_append_u32(&gkvl->body, gkvl_arr[i].keys[0]);
            buf_append_u32(&gkvl->body, gkvl_arr[i].keys[1]);
            buf_append_u32(&gkvl->body, gkvl_arr[i].keys[2]);
            buf_append_u32(&gkvl->body, gkvl_arr[i].keys[3]);
            buf_append_u32(&gkvl->body, gkvl_arr[i].graph_off);
            buf_append_u32(&gkvl->body, gkvl_arr[i].cal_off);
        }
        wr32(gkvt->body.data, gkvt_ptr_off, new_gkvl_off);
    }

    /* Append new sorted 3-key ULL group to GKVL if modified */
    if (fast_mask_ull == 0) {
        qsort(gkvl3_arr, n_gkvl3, sizeof(Gkvl3Entry), cmp_gkvl3);
        uint32_t new_gkvl3_off = (uint32_t)gkvl->body.len;
        buf_append_u32(&gkvl->body, 3u);
        buf_append_u32(&gkvl->body, (uint32_t)n_gkvl3);
        for (size_t i = 0; i < n_gkvl3; i++) {
            buf_append_u32(&gkvl->body, gkvl3_arr[i].keys[0]);
            buf_append_u32(&gkvl->body, gkvl3_arr[i].keys[1]);
            buf_append_u32(&gkvl->body, gkvl3_arr[i].keys[2]);
            buf_append_u32(&gkvl->body, gkvl3_arr[i].graph_off);
            buf_append_u32(&gkvl->body, gkvl3_arr[i].cal_off);
        }
        wr32(gkvt->body.data, gkvt3_ptr_off, new_gkvl3_off);
    }

    for (size_t k = 0; k < 95; k++) free(dolby_blobs[k]);
    free(used_sgid.data);
    free(used_iid.data);
    free(tmlu_arr);
    free(sclu_arr);
    free(gkvl3_arr);
    free(gkvl_arr);
    free_sgit(sgits, n_sgits);
    return 0;

fail:
    for (size_t k = 0; k < 95; k++) free(dolby_blobs[k]);
    free(used_sgid.data);
    free(used_iid.data);
    free(tmlu_arr);
    free(sclu_arr);
    free(gkvl3_arr);
    free(gkvl_arr);
    free_sgit(sgits, n_sgits);
    return -1;
}

static int check_acdb(Acdb *a) {
    Chunk *sgit = acdb_find(a, "SGIT");
    if (!sgit) {
        fprintf(stderr, "acdb_fast_patcher: missing SGIT\n");
        return -1;
    }
    SgitEntry *sgits = NULL;
    size_t n_sgits = 0;
    if (parse_sgit(&sgit->body, &sgits, &n_sgits) != 0) return -1;
    size_t gkvt_ptr_off = 0, n_gkvl = 0;
    Gkvl4Entry *gkvl_arr = NULL;
    Gkvl4Entry stock[2] = {0};
    int fast_mask_ll = 0;
    int rc = check_and_load_4key(a, sgits, n_sgits, &gkvt_ptr_off, &gkvl_arr, &n_gkvl,
                                 &fast_mask_ll, &stock[0], &stock[1]);
    size_t gkvt3_ptr_off = 0, n_gkvl3 = 0;
    Gkvl3Entry *gkvl3_arr = NULL;
    Gkvl3Entry stock_ull[2] = {0};
    int fast_mask_ull = 0;
    if (rc == 0) {
        rc = check_and_load_3key(a, sgits, n_sgits, &gkvt3_ptr_off, &gkvl3_arr, &n_gkvl3,
                                 &fast_mask_ull, &stock_ull[0], &stock_ull[1]);
    }
    free(gkvl3_arr);
    free(gkvl_arr);
    free_sgit(sgits, n_sgits);
    if (rc != 0) return -1;
    if (fast_mask_ll == 3 && fast_mask_ull == 3) {
        printf("patched\n");
        return 0;
    } else if (fast_mask_ll == 0 && fast_mask_ull == 0) {
        printf("stock\n");
        return 0;
    } else {
        printf("partial:ll=%d,ull=%d\n", fast_mask_ll, fast_mask_ull);
        return 1;
    }
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "check") == 0) {
        size_t len = 0;
        uint8_t *raw = read_file(argv[2], &len);
        if (!raw) return 2;
        Acdb a;
        int rc = acdb_parse(raw, len, &a);
        free(raw);
        if (rc != 0) return 2;
        rc = check_acdb(&a);
        acdb_free(&a);
        return rc;
    }
    if (argc == 4 && strcmp(argv[1], "patch") == 0) {
        size_t len = 0;
        uint8_t *raw = read_file(argv[2], &len);
        if (!raw) return 2;
        Acdb a;
        if (acdb_parse(raw, len, &a) != 0) {
            free(raw);
            return 2;
        }
        int already = 0;
        if (patch_acdb(&a, &already) != 0) {
            acdb_free(&a);
            free(raw);
            return 1;
        }
        if (already) {
            int rc = write_file_atomic(argv[3], raw, len);
            if (rc == 0) {
                printf("acdb_fast_patcher: already patched (idempotent copy, %zu bytes)\n", len);
            }
            acdb_free(&a);
            free(raw);
            return rc == 0 ? 0 : 1;
        }
        free(raw);
        size_t out_len = 0;
        uint8_t *out = acdb_serialize(&a, &out_len);
        acdb_free(&a);
        int rc = write_file_atomic(argv[3], out, out_len);
        free(out);
        if (rc != 0) return 1;
        printf("acdb_fast_patcher: patched speaker MiDolbyFast (%zu -> %zu bytes, +%zd bytes)\n",
               len, out_len, (ptrdiff_t)out_len - (ptrdiff_t)len);
        return 0;
    }
    fprintf(stderr, "Usage:\n  %s patch <input.acdb> <output.acdb>\n  %s check <input.acdb>\n",
            argv[0], argv[0]);
    return 2;
}
