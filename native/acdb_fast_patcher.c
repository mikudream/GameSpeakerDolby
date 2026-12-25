/*
 * acdb_fast_patcher.c
 *
 * Capability-based Qualcomm AR-ACDB patcher for GameSpeakerDolby (v1.1).
 * Dynamically discovers the speaker Dolby DAP (MID 0x100108db) template,
 * its post-Dolby MFC (MID 0x07001015) channel/rate/bit-depth config,
 * speaker LL devpp (0xAC000000 key), and available LL/ULL instances.
 *
 * Applies the 2ch->4ch Dolby matrix override (PID 0x000108de) ONLY when
 * post_mfc_in_ch == 4, keeping stock matrix untouched for 1ch/2ch speakers.
 * Leaves earpiece HPCM, MiGameDAP (0x7f01/0x7f02), and every stock graph untouched.
 *
 * Usage:
 *   acdb_fast_patcher inspect <input.acdb>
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

#define VAL_DEEP_BUFFER_STREAM 0xA1000001u
#define VAL_COMPRESSED_STREAM  0xA100000Au
#define VAL_PAL1_STREAM        0xA100000Eu
#define VAL_PCM_OFFLOAD_STREAM 0xA100000Fu
#define VAL_ULL_STREAM         0xA1000011u
#define VAL_SPEAKER_DEV        0xA2000001u
#define VAL_VOL_DEFAULT        0xAC000100u

#define MAX_MODULE_PARAMS 256u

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

static uint16_t rd16(const uint8_t *p, size_t off) {
    uint16_t v;
    memcpy(&v, p + off, 2);
    return v;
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
            for (uint32_t j = 0; j < i; j++) free(arr[j].payload);
            free(arr);
            return -1;
        }
        uint32_t sgid = rd32(sgit->data, pos);
        uint32_t unk = rd32(sgit->data, pos + 4);
        uint32_t sz = rd32(sgit->data, pos + 8);
        pos += 12;
        if (pos + (size_t)sz > sgit->len) {
            for (uint32_t j = 0; j < i; j++) free(arr[j].payload);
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

typedef struct {
    uint32_t pid;
    uint8_t *blob;
    uint32_t len;
} ParamBlob;

typedef struct {
    int found;
    uint32_t dolby_sgid;
    uint32_t dolby_iid;
    uint32_t devpp_val;
    uint32_t cal_off;
} DolbyTemplate;

typedef struct {
    int found;
    int post_mfc_in_ch;
    int speaker_channels;
    uint32_t speaker_sr;
    int speaker_bits;
    uint32_t mfc_sgid;
    uint32_t mfc_iid;
    ParamBlob *params;
    size_t n_params;
} MfcInfo;

static void free_param_blobs(ParamBlob *arr, size_t n) {
    if (!arr) return;
    for (size_t i = 0; i < n; i++) free(arr[i].blob);
    free(arr);
}

static int find_mid_in_sg(const SgitEntry *sgits, size_t n_sgits, uint32_t sgid,
                          uint32_t mid, uint32_t *out_iid) {
    int idx = find_sgit_entry(sgits, n_sgits, sgid);
    if (idx < 0 || sgits[idx].payload_sz < 8) return 0;
    uint32_t nmod = rd32(sgits[idx].payload, 4);
    if ((size_t)nmod * 8 + 8 > sgits[idx].payload_sz) return 0;
    for (uint32_t m = 0; m < nmod; m++) {
        if (rd32(sgits[idx].payload, 8 + m * 8) == mid) {
            if (out_iid) *out_iid = rd32(sgits[idx].payload, 12 + m * 8);
            return 1;
        }
    }
    return 0;
}

static int find_graph_mid(const Buf *pool, uint32_t graph_off,
                          const SgitEntry *sgits, size_t n_sgits,
                          uint32_t mid, uint32_t *out_sgid, uint32_t *out_iid) {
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
        uint32_t iid = 0;
        if (find_mid_in_sg(sgits, n_sgits, sgid, mid, &iid)) {
            if (out_sgid) *out_sgid = sgid;
            if (out_iid) *out_iid = iid;
            return 1;
        }
    }
    return 0;
}

static int extract_module_params(const Buf *cslu, const Buf *cdlu,
                                 const Buf *cdde, const Buf *cddo,
                                 const Buf *pool, uint32_t sgid,
                                 uint32_t target_iid, int pad_mfc_out_fmt,
                                 ParamBlob **out_params, size_t *out_n) {
    uint32_t cdlu_o = 0;
    if (find_cslu_first_cdlu(cslu, sgid, &cdlu_o) != 0) return -1;
    if ((size_t)cdlu_o + 20 > cdlu->len) return -1;
    uint32_t co = rd32(cdlu->data, cdlu_o + 8);
    uint32_t d_o = rd32(cdlu->data, cdlu_o + 12);
    if ((size_t)co + 4 > cdde->len || (size_t)d_o + 4 > cddo->len) return -1;
    uint32_t cnt = rd32(cdde->data, co);
    if ((size_t)co + 4 + (size_t)cnt * 8 > cdde->len ||
        (size_t)d_o + 4 + (size_t)cnt * 4 > cddo->len) return -1;

    size_t cap = 16, n = 0;
    ParamBlob *arr = (ParamBlob *)calloc(cap, sizeof(ParamBlob));
    if (!arr) die_oom();

    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t iid = rd32(cdde->data, co + 4 + i * 8);
        if (iid != target_iid) continue;
        if (n >= MAX_MODULE_PARAMS) {
            free_param_blobs(arr, n);
            return -1;
        }
        uint32_t pid = rd32(cdde->data, co + 8 + i * 8);
        uint32_t po = rd32(cddo->data, d_o + 4 + i * 4);
        if ((size_t)po + 4 > pool->len) {
            free_param_blobs(arr, n);
            return -1;
        }
        uint32_t sz = rd32(pool->data, po);
        uint32_t raw_total = 4u + sz;
        if ((size_t)po + raw_total > pool->len) {
            free_param_blobs(arr, n);
            return -1;
        }
        uint32_t out_sz = sz;
        if (pad_mfc_out_fmt && pid == PID_MFC_OUT_FMT && (sz % 4u) != 0u) {
            out_sz = (sz + 3u) & ~3u;
        }
        uint32_t out_total = 4u + out_sz;
        uint8_t *copy = (uint8_t *)calloc(1, out_total);
        if (!copy) die_oom();
        memcpy(copy, pool->data + po, raw_total);
        if (out_sz != sz) {
            wr32(copy, 0, out_sz);
        }
        if (n == cap) {
            cap *= 2;
            ParamBlob *na = (ParamBlob *)realloc(arr, cap * sizeof(ParamBlob));
            if (!na) die_oom();
            arr = na;
        }
        arr[n].pid = pid;
        arr[n].blob = copy;
        arr[n].len = out_total;
        n++;
    }

    if (n == 0) {
        free(arr);
        return -1;
    }
    *out_params = arr;
    *out_n = n;
    return 0;
}

static void parse_mfc_blob_info(const ParamBlob *params, size_t n_params, MfcInfo *info) {
    info->post_mfc_in_ch = 0;
    info->speaker_channels = 0;
    info->speaker_sr = 0;
    info->speaker_bits = 0;
    int cfg_out_ch = 0;

    for (size_t i = 0; i < n_params; i++) {
        uint32_t pid = params[i].pid;
        const uint8_t *b = params[i].blob;
        uint32_t len = params[i].len;
        if (pid == PID_MFC_OUT_FMT && len >= 12) {
            uint32_t sz = rd32(b, 0);
            if (sz >= 8) {
                uint32_t sr = rd32(b, 4);
                uint16_t bits = rd16(b, 8);
                uint16_t out_ch = rd16(b, 10);
                if (sr != 0xFFFFFFFFu && sr > 0) info->speaker_sr = sr;
                if (bits != 0xFFFFu && bits > 0) info->speaker_bits = (int)bits;
                if (out_ch != 0xFFFFu && out_ch >= 1 && out_ch <= 4) {
                    info->speaker_channels = (int)out_ch;
                }
            }
        } else if (pid == PID_MFC_CONFIG && len >= 12) {
            uint32_t ver = rd32(b, 4);
            if (ver == 2u) {
                uint16_t out_ch_cfg = rd16(b, 8);
                uint16_t in_ch_cfg = rd16(b, 10);
                if (in_ch_cfg >= 1 && in_ch_cfg <= 8) info->post_mfc_in_ch = (int)in_ch_cfg;
                if (out_ch_cfg >= 1 && out_ch_cfg <= 4) cfg_out_ch = (int)out_ch_cfg;
            }
        }
    }
    if (info->speaker_channels == 0 && cfg_out_ch > 0) {
        info->speaker_channels = cfg_out_ch;
    }
}

static int mfc_has_concrete_fmt(const ParamBlob *params, size_t n_params) {
    for (size_t i = 0; i < n_params; i++) {
        if (params[i].pid == PID_MFC_OUT_FMT && params[i].len >= 12) {
            uint16_t out_ch = rd16(params[i].blob, 10);
            if (out_ch >= 1 && out_ch <= 4) return 1;
        }
    }
    return 0;
}

static int try_load_mfc_candidate(const Buf *cslu, const Buf *cdlu,
                                  const Buf *cdde, const Buf *cddo,
                                  const Buf *pool, uint32_t sgid, uint32_t iid,
                                  int require_concrete, MfcInfo *out) {
    ParamBlob *params = NULL;
    size_t n = 0;
    if (extract_module_params(cslu, cdlu, cdde, cddo, pool, sgid, iid, 1, &params, &n) != 0) {
        return 0;
    }
    if (require_concrete && !mfc_has_concrete_fmt(params, n)) {
        free_param_blobs(params, n);
        return 0;
    }
    MfcInfo tmp;
    memset(&tmp, 0, sizeof(tmp));
    parse_mfc_blob_info(params, n, &tmp);
    if (tmp.speaker_channels < 1 || tmp.speaker_channels > 4) {
        free_param_blobs(params, n);
        return 0;
    }
    tmp.found = 1;
    tmp.mfc_sgid = sgid;
    tmp.mfc_iid = iid;
    tmp.params = params;
    tmp.n_params = n;
    if (tmp.speaker_sr == 0) tmp.speaker_sr = 48000u;
    if (tmp.speaker_bits == 0) tmp.speaker_bits = 32;
    *out = tmp;
    return 1;
}

static int find_sgid_by_mid_iid(const SgitEntry *sgits, size_t n_sgits,
                                uint32_t mid, uint32_t target_iid,
                                uint32_t *out_sgid) {
    for (size_t i = 0; i < n_sgits; i++) {
        if (sgits[i].payload_sz < 8) continue;
        uint32_t nmod = rd32(sgits[i].payload, 4);
        if ((size_t)nmod * 8 + 8 > sgits[i].payload_sz) continue;
        for (uint32_t m = 0; m < nmod; m++) {
            if (rd32(sgits[i].payload, 8 + m * 8) == mid &&
                rd32(sgits[i].payload, 12 + m * 8) == target_iid) {
                *out_sgid = sgits[i].sgid;
                return 1;
            }
        }
    }
    return 0;
}

/* Discover the stock speaker Dolby DAP (MID 0x100108db) template from 4-key
 * speaker (0xA2000001) graphs, preferring DEEP_BUFFER -> PCM_OFFLOAD -> COMPRESSED. */
static int discover_speaker_dolby_template(const Buf *gkvt, const Buf *gkvl,
                                           const Buf *cslu, const Buf *cdlu,
                                           const Buf *cdde, const Buf *cddo,
                                           const Buf *pool,
                                           const SgitEntry *sgits, size_t n_sgits,
                                           DolbyTemplate *out) {
    memset(out, 0, sizeof(*out));
    size_t ptr_off = 0;
    uint32_t gkvl_off = 0;
    if (find_gkvt_4key_ptr(gkvt, &ptr_off, &gkvl_off) == 0 &&
        (size_t)gkvl_off + 8 <= gkvl->len) {
        uint32_t nkeys = rd32(gkvl->data, gkvl_off);
        uint32_t nrec = rd32(gkvl->data, gkvl_off + 4);
        if (nkeys == 4 && (size_t)gkvl_off + 8 + (size_t)nrec * 24 <= gkvl->len) {
            const uint32_t prefs[4] = {
                VAL_DEEP_BUFFER_STREAM,
                VAL_PCM_OFFLOAD_STREAM,
                VAL_COMPRESSED_STREAM,
                0u
            };
            for (int p = 0; p < 4; p++) {
                for (uint32_t i = 0; i < nrec; i++) {
                    size_t o = (size_t)gkvl_off + 8 + (size_t)i * 24;
                    uint32_t stream = rd32(gkvl->data, o);
                    uint32_t dev = rd32(gkvl->data, o + 4);
                    uint32_t vol = rd32(gkvl->data, o + 12);
                    uint32_t goff = rd32(gkvl->data, o + 16);
                    uint32_t coff = rd32(gkvl->data, o + 20);
                    if (dev != VAL_SPEAKER_DEV) continue;
                    if (prefs[p] != 0u && stream != prefs[p]) continue;
                    uint32_t sgid = 0, iid = 0;
                    if (find_graph_mid(pool, goff, sgits, n_sgits, MID_DOLBY_DAP, &sgid, &iid)) {
                        ParamBlob *tmp = NULL;
                        size_t tn = 0;
                        if (extract_module_params(cslu, cdlu, cdde, cddo, pool,
                                                  sgid, iid, 0, &tmp, &tn) == 0) {
                            free_param_blobs(tmp, tn);
                            out->found = 1;
                            out->dolby_sgid = sgid;
                            out->dolby_iid = iid;
                            out->devpp_val = vol;
                            out->cal_off = coff;
                            return 0;
                        }
                    }
                }
            }
        }
    }

    /* Fallback: scan all SGIT entries for MID_DOLBY_DAP with valid calibration. */
    uint32_t fb_sgid = 0, fb_iid = 0;
    for (size_t i = 0; i < n_sgits; i++) {
        if (sgits[i].payload_sz < 8) continue;
        uint32_t nmod = rd32(sgits[i].payload, 4);
        if ((size_t)nmod * 8 + 8 > sgits[i].payload_sz) continue;
        for (uint32_t m = 0; m < nmod; m++) {
            if (rd32(sgits[i].payload, 8 + m * 8) != MID_DOLBY_DAP) continue;
            uint32_t cid = sgits[i].sgid;
            uint32_t ciid = rd32(sgits[i].payload, 12 + m * 8);
            ParamBlob *tmp = NULL;
            size_t tn = 0;
            if (extract_module_params(cslu, cdlu, cdde, cddo, pool,
                                      cid, ciid, 0, &tmp, &tn) != 0) {
                continue;
            }
            int is_pref = 0;
            for (size_t k = 0; k < tn; k++) {
                if (tmp[k].pid == 0x000108F3u && tmp[k].len >= 8 &&
                    rd32(tmp[k].blob, 4) == 0xC8u) {
                    is_pref = 1;
                    break;
                }
            }
            free_param_blobs(tmp, tn);
            if (!fb_sgid) {
                fb_sgid = cid;
                fb_iid = ciid;
            }
            if (is_pref) {
                out->found = 1;
                out->dolby_sgid = cid;
                out->dolby_iid = ciid;
                out->devpp_val = 0;
                return 0;
            }
        }
    }
    if (fb_sgid) {
        out->found = 1;
        out->dolby_sgid = fb_sgid;
        out->dolby_iid = fb_iid;
        out->devpp_val = 0;
        return 0;
    }
    return -1;
}

/* 3-tier post-Dolby MFC discovery:
 *   Tier 1: POOL connection (tmpl_dolby_iid, 1) -> (cand_iid, 2) where cand_iid is MID_MFC
 *   Tier 2: concrete 1..4ch 0x08001024 MID_MFC inside tmpl_dolby_sgid
 *   Tier 3: stock LL pp_sg MID_MFC (if stock_ll_pp_sg != 0)
 */
static int discover_post_dolby_mfc(const Buf *cslu, const Buf *cdlu,
                                   const Buf *cdde, const Buf *cddo,
                                   const Buf *pool,
                                   const SgitEntry *sgits, size_t n_sgits,
                                   const DolbyTemplate *dt,
                                   uint32_t stock_ll_pp_sg,
                                   MfcInfo *out) {
    memset(out, 0, sizeof(*out));

    /* Tier 1a: connection inside template speaker graph's cal block for dt->dolby_sgid */
    int d_idx = find_sgit_entry(sgits, n_sgits, dt->dolby_sgid);
    if (dt->cal_off != 0 && d_idx >= 0) {
        const uint8_t *blk = NULL;
        uint32_t bsz = 0;
        if (find_cal_subgraph_block(pool, dt->cal_off, dt->dolby_sgid, &blk, &bsz) == 0) {
            for (size_t off = 0; off + 16 <= (size_t)bsz; off += 4) {
                if (rd32(blk, off) == dt->dolby_iid &&
                    rd32(blk, off + 4) == 1u &&
                    rd32(blk, off + 12) == 2u) {
                    uint32_t cand_iid = rd32(blk, off + 8);
                    uint32_t cand_sgid = 0;
                    if (find_sgid_by_mid_iid(&sgits[d_idx], 1, MID_MFC, cand_iid, &cand_sgid)) {
                        if (try_load_mfc_candidate(cslu, cdlu, cdde, cddo, pool,
                                                   cand_sgid, cand_iid, 0, out)) {
                            return 0;
                        }
                    }
                }
            }
        }
    }

    /* Tier 1b: fallback connection scan inside POOL to a MID_MFC inside dt->dolby_sgid */
    for (size_t off = 0; off + 16 <= pool->len; off += 4) {
        if (rd32(pool->data, off) == dt->dolby_iid &&
            rd32(pool->data, off + 4) == 1u &&
            rd32(pool->data, off + 12) == 2u) {
            uint32_t cand_iid = rd32(pool->data, off + 8);
            uint32_t cand_sgid = 0;
            if (d_idx >= 0 && find_sgid_by_mid_iid(&sgits[d_idx], 1, MID_MFC, cand_iid, &cand_sgid)) {
                if (try_load_mfc_candidate(cslu, cdlu, cdde, cddo, pool,
                                           cand_sgid, cand_iid, 0, out)) {
                    return 0;
                }
            }
        }
    }
    /* Tier 1c: exact connection inside POOL to any MID_MFC in SGIT */
    for (size_t off = 0; off + 16 <= pool->len; off += 4) {
        if (rd32(pool->data, off) == dt->dolby_iid &&
            rd32(pool->data, off + 4) == 1u &&
            rd32(pool->data, off + 12) == 2u) {
            uint32_t cand_iid = rd32(pool->data, off + 8);
            uint32_t cand_sgid = 0;
            if (find_sgid_by_mid_iid(sgits, n_sgits, MID_MFC, cand_iid, &cand_sgid)) {
                if (try_load_mfc_candidate(cslu, cdlu, cdde, cddo, pool,
                                           cand_sgid, cand_iid, 0, out)) {
                    return 0;
                }
            }
        }
    }

    /* Tier 2: concrete 1..4ch 0x08001024 MID_MFC inside tmpl_dolby_sgid */
    if (d_idx >= 0 && sgits[d_idx].payload_sz >= 8) {
        uint32_t nmod = rd32(sgits[d_idx].payload, 4);
        if ((size_t)nmod * 8 + 8 <= sgits[d_idx].payload_sz) {
            for (uint32_t m = 0; m < nmod; m++) {
                if (rd32(sgits[d_idx].payload, 8 + m * 8) == MID_MFC) {
                    uint32_t cand_iid = rd32(sgits[d_idx].payload, 12 + m * 8);
                    if (try_load_mfc_candidate(cslu, cdlu, cdde, cddo, pool,
                                               dt->dolby_sgid, cand_iid, 1, out)) {
                        return 0;
                    }
                }
            }
        }
    }

    /* Tier 3: stock LL pp_sg MID_MFC */
    if (stock_ll_pp_sg != 0) {
        int p_idx = find_sgit_entry(sgits, n_sgits, stock_ll_pp_sg);
        if (p_idx >= 0 && sgits[p_idx].payload_sz >= 8) {
            uint32_t nmod = rd32(sgits[p_idx].payload, 4);
            if ((size_t)nmod * 8 + 8 <= sgits[p_idx].payload_sz) {
                for (uint32_t m = 0; m < nmod; m++) {
                    if (rd32(sgits[p_idx].payload, 8 + m * 8) == MID_MFC) {
                        uint32_t cand_iid = rd32(sgits[p_idx].payload, 12 + m * 8);
                        if (try_load_mfc_candidate(cslu, cdlu, cdde, cddo, pool,
                                                   stock_ll_pp_sg, cand_iid, 1, out)) {
                            return 0;
                        }
                    }
                }
            }
        }
    }

    return -1;
}

static uint32_t detect_ll_devpp(const Buf *gkvt, const Buf *gkvl, uint32_t tmpl_devpp_val) {
    size_t ptr_off = 0;
    uint32_t gkvl_off = 0;
    if (find_gkvt_4key_ptr(gkvt, &ptr_off, &gkvl_off) != 0) return 0;
    if ((size_t)gkvl_off + 8 > gkvl->len) return 0;
    uint32_t nkeys = rd32(gkvl->data, gkvl_off);
    uint32_t nrec = rd32(gkvl->data, gkvl_off + 4);
    if (nkeys != 4 || (size_t)gkvl_off + 8 + (size_t)nrec * 24 > gkvl->len) return 0;

    const uint32_t cands[4] = {tmpl_devpp_val, 0xAC000100u, 0xAC000001u, 0xAC000002u};
    for (int c = 0; c < 4; c++) {
        if (cands[c] == 0) continue;
        for (uint32_t i = 0; i < nrec; i++) {
            size_t o = (size_t)gkvl_off + 8 + (size_t)i * 24;
            if (rd32(gkvl->data, o) == VAL_PAL1_STREAM &&
                rd32(gkvl->data, o + 4) == VAL_SPEAKER_DEV &&
                rd32(gkvl->data, o + 8) == 1u &&
                rd32(gkvl->data, o + 12) == cands[c]) {
                return cands[c];
            }
        }
    }
    for (uint32_t i = 0; i < nrec; i++) {
        size_t o = (size_t)gkvl_off + 8 + (size_t)i * 24;
        if (rd32(gkvl->data, o) == VAL_PAL1_STREAM &&
            rd32(gkvl->data, o + 4) == VAL_SPEAKER_DEV &&
            rd32(gkvl->data, o + 8) == 1u) {
            return rd32(gkvl->data, o + 12);
        }
    }
    return 0;
}

static int popcount_u32(int m) {
    int c = 0;
    while (m) {
        c += (m & 1);
        m >>= 1;
    }
    return c;
}

/* Parse stock speaker 4-key graph entry list and check patch state. */
static int check_and_load_4key(Acdb *a, SgitEntry *sgits, size_t n_sgits,
                               uint32_t ll_devpp,
                               size_t *out_gkvt_ptr_off, Gkvl4Entry **out_entries,
                               size_t *out_n, int *out_stock_mask, int *out_fast_mask,
                               Gkvl4Entry *out_stock1, Gkvl4Entry *out_stock2) {
    *out_entries = NULL;
    *out_n = 0;
    *out_stock_mask = 0;
    *out_fast_mask = 0;
    if (ll_devpp == 0) return -1;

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
    int stock_mask = 0, fast_mask = 0;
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
            arr[i].keys[3] == ll_devpp) {
            if (arr[i].keys[2] == 1u) {
                *out_stock1 = arr[i];
                stock_mask |= 1;
            } else if (arr[i].keys[2] == 2u) {
                *out_stock2 = arr[i];
                stock_mask |= 2;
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
    if ((stock_mask & 1) == 0) {
        fprintf(stderr, "acdb_fast_patcher: missing stock PAL1 speaker graph inst=1 (devpp=0x%x)\n",
                ll_devpp);
        free(arr);
        return -1;
    }
    *out_entries = arr;
    *out_n = nrec;
    *out_stock_mask = stock_mask;
    *out_fast_mask = fast_mask;
    return 0;
}

/* Parse stock speaker 3-key ULL graph entry list and check patch state.
 * Missing 3-key ULL group is NOT fatal (stock_mask=0, fast_mask=0). */
static int check_and_load_3key(Acdb *a, SgitEntry *sgits, size_t n_sgits,
                               size_t *out_gkvt_ptr_off, Gkvl3Entry **out_entries,
                               size_t *out_n, int *out_stock_mask, int *out_fast_mask,
                               Gkvl3Entry *out_stock1, Gkvl3Entry *out_stock2) {
    *out_entries = NULL;
    *out_n = 0;
    *out_stock_mask = 0;
    *out_fast_mask = 0;

    Chunk *gkvt = acdb_find(a, "GKVT");
    Chunk *gkvl = acdb_find(a, "GKVL");
    Chunk *pool = acdb_find(a, "POOL");
    if (!gkvt || !gkvl || !pool) return -1;

    uint32_t gkvl_off = 0;
    if (find_gkvt_3key_ptr(&gkvt->body, &gkvl->body, out_gkvt_ptr_off, &gkvl_off) != 0) {
        return 0;
    }
    if ((size_t)gkvl_off + 8 > gkvl->body.len) {
        return 0;
    }
    uint32_t nkeys = rd32(gkvl->body.data, gkvl_off);
    uint32_t nrec = rd32(gkvl->body.data, gkvl_off + 4);
    if (nkeys != 3 || (size_t)gkvl_off + 8 + (size_t)nrec * 20 > gkvl->body.len) {
        return 0;
    }

    Gkvl3Entry *arr = (Gkvl3Entry *)calloc(nrec + 2, sizeof(Gkvl3Entry));
    if (!arr) die_oom();
    int stock_mask = 0, fast_mask = 0;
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
                stock_mask |= 1;
            } else if (arr[i].keys[2] == 2u) {
                *out_stock2 = arr[i];
                stock_mask |= 2;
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
    if (stock_mask == 0) {
        free(arr);
        return 0;
    }
    *out_entries = arr;
    *out_n = nrec;
    *out_stock_mask = stock_mask;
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

typedef struct {
    SgitEntry *sgits;
    size_t n_sgits;
    DolbyTemplate dt;
    size_t dolby_params;
    MfcInfo mfc;
    uint32_t ll_devpp;
    int ll_loaded;
    size_t gkvt_ptr_off, n_gkvl;
    Gkvl4Entry *gkvl_arr;
    Gkvl4Entry stock[2];
    int ll_stock_mask, ll_fast_mask;
    size_t gkvt3_ptr_off, n_gkvl3;
    Gkvl3Entry *gkvl3_arr;
    Gkvl3Entry stock_ull[2];
    int ull_stock_mask, ull_fast_mask;
    uint32_t ll_pp_sg;
    char err[192];
} Analysis;

static void free_analysis(Analysis *an) {
    free_sgit(an->sgits, an->n_sgits);
    free(an->gkvl_arr);
    free(an->gkvl3_arr);
    free_param_blobs(an->mfc.params, an->mfc.n_params);
    memset(an, 0, sizeof(*an));
}

static int ll_graph_is_patchable(const Buf *pool, const Buf *sclu, const Buf *scdo,
                                 const Gkvl4Entry *e, uint32_t *out_pp_sg) {
    uint32_t src_sg = 0, hub_sg = 0, pp_sg = 0, dev_sg = 0;
    if (parse_stock_chain(pool, e->graph_off, &src_sg, &hub_sg, &pp_sg, &dev_sg) != 0) return 0;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    if (find_scdo_block(sclu, scdo, pool, dev_sg, pp_sg, &a, &b, &c, &d) != 0 ||
        find_scdo_block(sclu, scdo, pool, pp_sg, hub_sg, &a, &b, &c, &d) != 0) {
        return 0;
    }
    const uint8_t *blk = NULL;
    uint32_t sz = 0;
    if (find_cal_subgraph_block(pool, e->cal_off, src_sg, &blk, &sz) != 0 ||
        find_cal_subgraph_block(pool, e->cal_off, hub_sg, &blk, &sz) != 0 ||
        find_cal_subgraph_block(pool, e->cal_off, dev_sg, &blk, &sz) != 0) {
        return 0;
    }
    if (out_pp_sg) *out_pp_sg = pp_sg;
    return 1;
}

static int ull_graph_is_patchable(const Buf *pool, const Buf *sclu, const Buf *scdo,
                                  const Gkvl3Entry *e) {
    uint32_t src_sg = 0, pp_sg = 0, dev_sg = 0;
    if (parse_stock_ull_chain(pool, e->graph_off, &src_sg, &pp_sg, &dev_sg) != 0) return 0;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    if (find_scdo_block(sclu, scdo, pool, dev_sg, pp_sg, &a, &b, &c, &d) != 0 ||
        find_scdo_block(sclu, scdo, pool, pp_sg, src_sg, &a, &b, &c, &d) != 0) {
        return 0;
    }
    const uint8_t *blk = NULL;
    uint32_t sz = 0;
    if (find_cal_subgraph_block(pool, e->cal_off, src_sg, &blk, &sz) != 0 ||
        find_cal_subgraph_block(pool, e->cal_off, dev_sg, &blk, &sz) != 0) {
        return 0;
    }
    return 1;
}

/* Discover all speaker capabilities from the ACDB. Returns 0 only when every
 * capability needed for patching was found; partial info is kept for inspect. */
static int analyze_acdb(Acdb *a, Analysis *an) {
    memset(an, 0, sizeof(*an));
    const char *req[] = {"GKVT", "GKVL", "CSLU", "CDLU", "CDDE", "CDDO",
                         "SCLU", "SCDO", "TMLU", "TMDE", "SGIT", "POOL"};
    for (size_t i = 0; i < sizeof(req) / sizeof(req[0]); i++) {
        if (!acdb_find(a, req[i])) {
            snprintf(an->err, sizeof(an->err), "missing_chunk_%s", req[i]);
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
    Chunk *sgit = acdb_find(a, "SGIT");
    Chunk *pool = acdb_find(a, "POOL");

    if (parse_sgit(&sgit->body, &an->sgits, &an->n_sgits) != 0) {
        snprintf(an->err, sizeof(an->err), "malformed_sgit");
        return -1;
    }

    if (discover_speaker_dolby_template(&gkvt->body, &gkvl->body, &cslu->body, &cdlu->body,
                                        &cdde->body, &cddo->body, &pool->body,
                                        an->sgits, an->n_sgits, &an->dt) != 0) {
        snprintf(an->err, sizeof(an->err), "no_speaker_dolby_dap");
        return -1;
    }
    {
        ParamBlob *tmp = NULL;
        size_t tn = 0;
        if (extract_module_params(&cslu->body, &cdlu->body, &cdde->body, &cddo->body,
                                  &pool->body, an->dt.dolby_sgid, an->dt.dolby_iid, 0,
                                  &tmp, &tn) == 0) {
            an->dolby_params = tn;
            free_param_blobs(tmp, tn);
        }
    }

    an->ll_devpp = detect_ll_devpp(&gkvt->body, &gkvl->body, an->dt.devpp_val);
    if (an->ll_devpp == 0) {
        snprintf(an->err, sizeof(an->err), "no_speaker_ll_graph");
        return -1;
    }

    if (check_and_load_4key(a, an->sgits, an->n_sgits, an->ll_devpp, &an->gkvt_ptr_off,
                            &an->gkvl_arr, &an->n_gkvl, &an->ll_stock_mask, &an->ll_fast_mask,
                            &an->stock[0], &an->stock[1]) != 0) {
        snprintf(an->err, sizeof(an->err), "bad_speaker_ll_group");
        return -1;
    }
    /* Filter LL/ULL stock masks with full topology/SCDO/cal checks so inspect, patch, and check agree. */
    for (int g = 0; g < 2; g++) {
        if ((an->ll_stock_mask & (1 << g)) == 0) continue;
        uint32_t pp = 0;
        if (!ll_graph_is_patchable(&pool->body, &sclu->body, &scdo->body, &an->stock[g], &pp)) {
            an->ll_stock_mask &= ~(1 << g);
            an->ll_fast_mask &= ~(1 << g);
        } else if (g == 0) {
            an->ll_pp_sg = pp;
        }
    }
    if ((an->ll_stock_mask & 1) == 0) {
        snprintf(an->err, sizeof(an->err), "unsupported_ll_topology");
        return -1;
    }
    an->ll_loaded = 1;

    check_and_load_3key(a, an->sgits, an->n_sgits, &an->gkvt3_ptr_off, &an->gkvl3_arr,
                        &an->n_gkvl3, &an->ull_stock_mask, &an->ull_fast_mask,
                        &an->stock_ull[0], &an->stock_ull[1]);
    for (int g = 0; g < 2; g++) {
        if ((an->ull_stock_mask & (1 << g)) == 0) continue;
        if (!ull_graph_is_patchable(&pool->body, &sclu->body, &scdo->body, &an->stock_ull[g])) {
            an->ull_stock_mask &= ~(1 << g);
            an->ull_fast_mask &= ~(1 << g);
        }
    }

    if (discover_post_dolby_mfc(&cslu->body, &cdlu->body, &cdde->body, &cddo->body,
                                &pool->body, an->sgits, an->n_sgits, &an->dt,
                                an->ll_pp_sg, &an->mfc) != 0) {
        snprintf(an->err, sizeof(an->err), "no_speaker_mfc");
        return -1;
    }
    return 0;
}

static int mfc_pid_rank(uint32_t pid) {
    if (pid == PID_MFC_CONFIG) return 0;
    if (pid == PID_MFC_OUT_FMT) return 1;
    if (pid == PID_MFC_ENABLE) return 2;
    return 3;
}

/* Stable insertion sort into canonical MFC order: CONFIG, OUT_FMT, ENABLE, others. */
static void sort_mfc_params(ParamBlob *p, size_t n) {
    for (size_t i = 1; i < n; i++) {
        ParamBlob cur = p[i];
        size_t j = i;
        while (j > 0 && mfc_pid_rank(p[j - 1].pid) > mfc_pid_rank(cur.pid)) {
            p[j] = p[j - 1];
            j--;
        }
        p[j] = cur;
    }
}

/* Emit a module calibration set into POOL/CDDE/CDDO/CDLU/CSLU. */
static void emit_module_cal(Buf *pool, Buf *cdde, Buf *cddo, Buf *cdlu, Buf *cslu,
                            uint32_t *cslu_cnt, uint32_t sgid, uint32_t iid,
                            const ParamBlob *params, size_t n) {
    uint32_t pool_off = (uint32_t)pool->len;
    uint32_t cdde_off = (uint32_t)cdde->len;
    uint32_t cddo_off = (uint32_t)cddo->len;
    buf_append_u32(cdde, (uint32_t)n);
    buf_append_u32(cddo, (uint32_t)n);
    for (size_t k = 0; k < n; k++) {
        uint32_t po = (uint32_t)pool->len;
        buf_append(pool, params[k].blob, params[k].len);
        buf_append_u32(cdde, iid);
        buf_append_u32(cdde, params[k].pid);
        buf_append_u32(cddo, po);
    }
    uint32_t cdlu_off = (uint32_t)cdlu->len;
    buf_append_u32(cdlu, 0u);
    buf_append_u32(cdlu, 1u);
    buf_append_u32(cdlu, cdde_off);
    buf_append_u32(cdlu, cddo_off);
    buf_append_u32(cdlu, pool_off);

    buf_append_u32(cslu, sgid);
    buf_append_u32(cslu, 1u);
    buf_append_u32(cslu, 0u);
    buf_append_u32(cslu, cdlu_off);
    (*cslu_cnt)++;
}

static void add_sgit_single(SgitEntry *sgits, size_t *n_sgits, uint32_t sgid,
                            uint32_t mid, uint32_t iid) {
    uint32_t pl[4] = {2u, 1u, mid, iid};
    sgits[*n_sgits].sgid = sgid;
    sgits[*n_sgits].unk = 1u;
    sgits[*n_sgits].payload_sz = 16u;
    sgits[*n_sgits].payload = (uint8_t *)malloc(16u);
    if (!sgits[*n_sgits].payload) die_oom();
    memcpy(sgits[*n_sgits].payload, pl, 16u);
    (*n_sgits)++;
}

static int patch_acdb(Acdb *a, int *already_patched) {
    Analysis an;
    if (analyze_acdb(a, &an) != 0) {
        fprintf(stderr, "acdb_fast_patcher: capability check failed: %s\n", an.err);
        free_analysis(&an);
        return -1;
    }

    if (an.ll_fast_mask == an.ll_stock_mask && an.ull_fast_mask == an.ull_stock_mask) {
        *already_patched = 1;
        free_analysis(&an);
        return 0;
    }
    if (an.ll_fast_mask != 0 || an.ull_fast_mask != 0) {
        fprintf(stderr, "acdb_fast_patcher: input is partially patched (ll=%d/%d ull=%d/%d); refusing\n",
                an.ll_fast_mask, an.ll_stock_mask, an.ull_fast_mask, an.ull_stock_mask);
        free_analysis(&an);
        return -1;
    }
    *already_patched = 0;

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

    /* Dolby DAP params: copy stock template, disable by default, and apply the
     * 2ch->4ch matrix ONLY when the post-Dolby MFC consumes 4 channels. */
    ParamBlob *dolby = NULL;
    size_t n_dolby = 0;
    if (extract_module_params(&cslu->body, &cdlu->body, &cdde->body, &cddo->body, &pool->body,
                              an.dt.dolby_sgid, an.dt.dolby_iid, 0, &dolby, &n_dolby) != 0) {
        fprintf(stderr, "acdb_fast_patcher: cannot extract Dolby template params\n");
        free_analysis(&an);
        return -1;
    }
    for (size_t k = 0; k < n_dolby; k++) {
        if (dolby[k].pid == PID_DOLBY_CHMIX && an.mfc.post_mfc_in_ch == 4) {
            apply_dolby_2to4_matrix(dolby[k].blob, dolby[k].len);
        }
        if (dolby[k].pid == PID_DOLBY_ENABLE && dolby[k].len == 8) {
            wr32(dolby[k].blob, 4, 0u);
        }
    }
    sort_mfc_params(an.mfc.params, an.mfc.n_params);

    SgitEntry *sgits = an.sgits;
    size_t n_sgits = an.n_sgits;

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
    if (tmlu->body.len < 4 || sclu->body.len < 4 || cslu->body.len < 4) {
        fprintf(stderr, "acdb_fast_patcher: truncated TMLU/SCLU/CSLU chunk\n");
        free_param_blobs(dolby, n_dolby);
        free(used_sgid.data);
        free(used_iid.data);
        free_analysis(&an);
        return -1;
    }
    uint32_t n_tmlu_orig = rd32(tmlu->body.data, 0);
    if (4u + (size_t)n_tmlu_orig * 12u > tmlu->body.len) {
        fprintf(stderr, "acdb_fast_patcher: malformed TMLU chunk\n");
        free_param_blobs(dolby, n_dolby);
        free(used_sgid.data);
        free(used_iid.data);
        free_analysis(&an);
        return -1;
    }
    TmluEntry *tmlu_arr = (TmluEntry *)calloc(n_tmlu_orig + 16, sizeof(TmluEntry));
    if (!tmlu_arr) die_oom();
    for (uint32_t i = 0; i < n_tmlu_orig; i++) {
        size_t o = 4 + (size_t)i * 12;
        tmlu_arr[i].sgid = rd32(tmlu->body.data, o);
        tmlu_arr[i].tag = rd32(tmlu->body.data, o + 4);
        tmlu_arr[i].tmde_off = rd32(tmlu->body.data, o + 8);
    }
    size_t n_tmlu = n_tmlu_orig;

    uint32_t n_sclu_orig = rd32(sclu->body.data, 0);
    if (4u + (size_t)n_sclu_orig * 16u > sclu->body.len) {
        fprintf(stderr, "acdb_fast_patcher: malformed SCLU chunk\n");
        free_param_blobs(dolby, n_dolby);
        free(used_sgid.data);
        free(used_iid.data);
        free(tmlu_arr);
        free_analysis(&an);
        return -1;
    }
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
    an.sgits = sgits;

    uint32_t cslu_cnt = rd32(cslu->body.data, 0);
    int ll_added = 0, ull_added = 0;

    for (int g = 0; g < 2; g++) {
        if ((an.ll_stock_mask & (1 << g)) == 0) continue;
        uint32_t src_sg = 0, hub_sg = 0, pp_sg = 0, dev_sg = 0;
        if (parse_stock_chain(&pool->body, an.stock[g].graph_off, &src_sg, &hub_sg, &pp_sg, &dev_sg) != 0) {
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
        if (find_cal_subgraph_block(&pool->body, an.stock[g].cal_off, src_sg, &blk_src, &sz_src) != 0 ||
            find_cal_subgraph_block(&pool->body, an.stock[g].cal_off, hub_sg, &blk_hub, &sz_hub) != 0 ||
            find_cal_subgraph_block(&pool->body, an.stock[g].cal_off, dev_sg, &blk_dev, &sz_dev) != 0) {
            fprintf(stderr, "acdb_fast_patcher: missing stock subgraph cal blocks for inst=%d\n", g + 1);
            goto fail;
        }
        /* Copy reused cal blocks before POOL grows (realloc may move it). */
        uint8_t *c_src = (uint8_t *)malloc(sz_src ? sz_src : 1);
        uint8_t *c_hub = (uint8_t *)malloc(sz_hub ? sz_hub : 1);
        uint8_t *c_dev = (uint8_t *)malloc(sz_dev ? sz_dev : 1);
        if (!c_src || !c_hub || !c_dev) die_oom();
        memcpy(c_src, blk_src, sz_src);
        memcpy(c_hub, blk_hub, sz_hub);
        memcpy(c_dev, blk_dev, sz_dev);

        uint32_t dolby_sgid = alloc_unique_u32(&used_sgid, 0xB0007F80u + (uint32_t)g * 0x10u, 0x100u);
        uint32_t mfc_sgid   = alloc_unique_u32(&used_sgid, 0xB0007F61u + (uint32_t)g * 0x10u, 0x100u);
        uint32_t dolby_cid  = 0xE0000000u | (dolby_sgid & 0x0FFFFFFFu);
        uint32_t mfc_cid    = 0xE0000000u | (mfc_sgid & 0x0FFFFFFFu);
        uint32_t dolby_iid  = alloc_unique_u32(&used_iid, max_iid, 1u);
        max_iid = dolby_iid + 1;
        uint32_t mfc_iid    = alloc_unique_u32(&used_iid, max_iid, 1u);
        max_iid = mfc_iid + 1;

        emit_module_cal(&pool->body, &cdde->body, &cddo->body, &cdlu->body, &cslu->body,
                        &cslu_cnt, dolby_sgid, dolby_iid, dolby, n_dolby);
        emit_module_cal(&pool->body, &cdde->body, &cddo->body, &cdlu->body, &cslu->body,
                        &cslu_cnt, mfc_sgid, mfc_iid, an.mfc.params, an.mfc.n_params);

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

        Buf cal_blk = {0};
        buf_append_u32(&cal_blk, 5u);
        buf_append_u32(&cal_blk, src_sg); buf_append_u32(&cal_blk, sz_src); buf_append(&cal_blk, c_src, sz_src);
        buf_append_u32(&cal_blk, hub_sg); buf_append_u32(&cal_blk, sz_hub); buf_append(&cal_blk, c_hub, sz_hub);
        append_pp_subgraph_cal_def(&cal_blk, mfc_sgid, mfc_cid, MID_MFC, mfc_iid);
        append_pp_subgraph_cal_def(&cal_blk, dolby_sgid, dolby_cid, MID_DOLBY_DAP, dolby_iid);
        buf_append_u32(&cal_blk, dev_sg); buf_append_u32(&cal_blk, sz_dev); buf_append(&cal_blk, c_dev, sz_dev);
        free(c_src);
        free(c_hub);
        free(c_dev);

        uint32_t new_cal_off = (uint32_t)pool->body.len;
        buf_append_u32(&pool->body, (uint32_t)cal_blk.len);
        buf_append(&pool->body, cal_blk.data, cal_blk.len);
        free(cal_blk.data);

        add_sgit_single(sgits, &n_sgits, mfc_sgid, MID_MFC, mfc_iid);
        add_sgit_single(sgits, &n_sgits, dolby_sgid, MID_DOLBY_DAP, dolby_iid);
        an.n_sgits = n_sgits;

        tmlu_arr[n_tmlu++] = (TmluEntry){mfc_sgid, TAG_MFC, append_tmde_tag(&tmde->body, MID_MFC, mfc_iid)};
        tmlu_arr[n_tmlu++] = (TmluEntry){dolby_sgid, TAG_DOLBY_DAP,
                                         append_tmde_tag(&tmde->body, MID_DOLBY_DAP, dolby_iid)};

        uint32_t sc0 = append_scdo_conn(&pool->body, &scdo->body, dev_iid, dev_port, dolby_iid, 2u);
        uint32_t sc1 = append_scdo_conn(&pool->body, &scdo->body, dolby_iid, 1u, mfc_iid, 2u);
        uint32_t sc2 = append_scdo_conn(&pool->body, &scdo->body, mfc_iid, 1u, hub_iid, hub_port);
        sclu_arr[n_sclu++] = (ScluEntry){dev_sg, dolby_sgid, 0u, sc0};
        sclu_arr[n_sclu++] = (ScluEntry){dolby_sgid, mfc_sgid, 0u, sc1};
        sclu_arr[n_sclu++] = (ScluEntry){mfc_sgid, hub_sg, 0u, sc2};

        Gkvl4Entry *ne = &an.gkvl_arr[an.n_gkvl++];
        ne->keys[0] = VAL_PAL1_STREAM;
        ne->keys[1] = VAL_SPEAKER_DEV;
        ne->keys[2] = (uint32_t)(g + 1) + FAST_INST_OFFSET;
        ne->keys[3] = an.ll_devpp;
        ne->graph_off = new_graph_off;
        ne->cal_off = new_cal_off;
        ll_added++;
    }

    for (int g = 0; g < 2; g++) {
        if ((an.ull_stock_mask & (1 << g)) == 0) continue;
        uint32_t src_sg = 0, pp_sg = 0, dev_sg = 0;
        if (parse_stock_ull_chain(&pool->body, an.stock_ull[g].graph_off, &src_sg, &pp_sg, &dev_sg) != 0) {
            fprintf(stderr, "acdb_fast_patcher: unexpected stock ULL speaker graph chain inst=%d; skipping ULL\n", g + 1);
            continue;
        }
        uint32_t dev_iid = 0, dev_port = 0, pp_out_iid = 0, pp_out_port = 0;
        uint32_t pp_in_iid = 0, pp_in_port = 0, spk_iid = 0, spk_port = 0;
        if (find_scdo_block(&sclu->body, &scdo->body, &pool->body, dev_sg, pp_sg,
                            &dev_iid, &dev_port, &pp_out_iid, &pp_out_port) != 0 ||
            find_scdo_block(&sclu->body, &scdo->body, &pool->body, pp_sg, src_sg,
                            &pp_in_iid, &pp_in_port, &spk_iid, &spk_port) != 0) {
            fprintf(stderr, "acdb_fast_patcher: missing ULL SCDO edges for inst=%d; skipping ULL\n", g + 1);
            continue;
        }
        const uint8_t *blk_src = NULL, *blk_dev = NULL;
        uint32_t sz_src = 0, sz_dev = 0;
        if (find_cal_subgraph_block(&pool->body, an.stock_ull[g].cal_off, src_sg, &blk_src, &sz_src) != 0 ||
            find_cal_subgraph_block(&pool->body, an.stock_ull[g].cal_off, dev_sg, &blk_dev, &sz_dev) != 0) {
            fprintf(stderr, "acdb_fast_patcher: missing stock ULL cal blocks for inst=%d; skipping ULL\n", g + 1);
            continue;
        }
        uint8_t *c_src = (uint8_t *)malloc(sz_src ? sz_src : 1);
        uint8_t *c_dev = (uint8_t *)malloc(sz_dev ? sz_dev : 1);
        if (!c_src || !c_dev) die_oom();
        memcpy(c_src, blk_src, sz_src);
        memcpy(c_dev, blk_dev, sz_dev);

        uint32_t dolby_sgid = alloc_unique_u32(&used_sgid, 0xB0007FA0u + (uint32_t)g * 0x10u, 0x100u);
        uint32_t mfc_sgid   = alloc_unique_u32(&used_sgid, 0xB0007FA1u + (uint32_t)g * 0x10u, 0x100u);
        uint32_t dolby_cid  = 0xE0000000u | (dolby_sgid & 0x0FFFFFFFu);
        uint32_t mfc_cid    = 0xE0000000u | (mfc_sgid & 0x0FFFFFFFu);
        uint32_t dolby_iid  = alloc_unique_u32(&used_iid, max_iid, 1u);
        max_iid = dolby_iid + 1;
        uint32_t mfc_iid    = alloc_unique_u32(&used_iid, max_iid, 1u);
        max_iid = mfc_iid + 1;

        emit_module_cal(&pool->body, &cdde->body, &cddo->body, &cdlu->body, &cslu->body,
                        &cslu_cnt, dolby_sgid, dolby_iid, dolby, n_dolby);
        emit_module_cal(&pool->body, &cdde->body, &cddo->body, &cdlu->body, &cslu->body,
                        &cslu_cnt, mfc_sgid, mfc_iid, an.mfc.params, an.mfc.n_params);

        uint32_t new_graph_off = (uint32_t)pool->body.len;
        const uint32_t topo[13] = {
            0x30u,      4u,
            src_sg,     0u,
            mfc_sgid,   1u, src_sg,
            dolby_sgid, 1u, mfc_sgid,
            dev_sg,     1u, dolby_sgid
        };
        buf_append(&pool->body, topo, sizeof(topo));

        Buf cal_blk = {0};
        buf_append_u32(&cal_blk, 4u);
        buf_append_u32(&cal_blk, src_sg); buf_append_u32(&cal_blk, sz_src); buf_append(&cal_blk, c_src, sz_src);
        append_pp_subgraph_cal_def(&cal_blk, mfc_sgid, mfc_cid, MID_MFC, mfc_iid);
        append_pp_subgraph_cal_def(&cal_blk, dolby_sgid, dolby_cid, MID_DOLBY_DAP, dolby_iid);
        buf_append_u32(&cal_blk, dev_sg); buf_append_u32(&cal_blk, sz_dev); buf_append(&cal_blk, c_dev, sz_dev);
        free(c_src);
        free(c_dev);

        uint32_t new_cal_off = (uint32_t)pool->body.len;
        buf_append_u32(&pool->body, (uint32_t)cal_blk.len);
        buf_append(&pool->body, cal_blk.data, cal_blk.len);
        free(cal_blk.data);

        add_sgit_single(sgits, &n_sgits, mfc_sgid, MID_MFC, mfc_iid);
        add_sgit_single(sgits, &n_sgits, dolby_sgid, MID_DOLBY_DAP, dolby_iid);
        an.n_sgits = n_sgits;

        uint32_t mfc_tmde = append_tmde_tag(&tmde->body, MID_MFC, mfc_iid);
        tmlu_arr[n_tmlu++] = (TmluEntry){mfc_sgid, TAG_MFC, mfc_tmde};
        if (tmlu_has_tag(tmlu_arr, n_tmlu_orig, pp_sg, TAG_MFC_ALT)) {
            tmlu_arr[n_tmlu++] = (TmluEntry){mfc_sgid, TAG_MFC_ALT, mfc_tmde};
        }
        tmlu_arr[n_tmlu++] = (TmluEntry){dolby_sgid, TAG_DOLBY_DAP,
                                         append_tmde_tag(&tmde->body, MID_DOLBY_DAP, dolby_iid)};

        uint32_t sc0 = append_scdo_conn(&pool->body, &scdo->body, dev_iid, dev_port, dolby_iid, 2u);
        uint32_t sc1 = append_scdo_conn(&pool->body, &scdo->body, dolby_iid, 1u, mfc_iid, 2u);
        uint32_t sc2 = append_scdo_conn(&pool->body, &scdo->body, mfc_iid, 1u, spk_iid, spk_port);
        sclu_arr[n_sclu++] = (ScluEntry){dev_sg, dolby_sgid, 0u, sc0};
        sclu_arr[n_sclu++] = (ScluEntry){dolby_sgid, mfc_sgid, 0u, sc1};
        sclu_arr[n_sclu++] = (ScluEntry){mfc_sgid, src_sg, 0u, sc2};

        Gkvl3Entry *ne = &an.gkvl3_arr[an.n_gkvl3++];
        ne->keys[0] = VAL_ULL_STREAM;
        ne->keys[1] = VAL_SPEAKER_DEV;
        ne->keys[2] = (uint32_t)(g + 1) + FAST_INST_OFFSET;
        ne->graph_off = new_graph_off;
        ne->cal_off = new_cal_off;
        ull_added++;
    }

    if (ll_added == 0) {
        fprintf(stderr, "acdb_fast_patcher: no speaker LL graph could be patched\n");
        goto fail;
    }

    wr32(cslu->body.data, 0, cslu_cnt);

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

    rebuild_sgit(&sgit->body, sgits, n_sgits);

    {
        qsort(an.gkvl_arr, an.n_gkvl, sizeof(Gkvl4Entry), cmp_gkvl4);
        uint32_t new_gkvl_off = (uint32_t)gkvl->body.len;
        buf_append_u32(&gkvl->body, 4u);
        buf_append_u32(&gkvl->body, (uint32_t)an.n_gkvl);
        for (size_t i = 0; i < an.n_gkvl; i++) {
            buf_append_u32(&gkvl->body, an.gkvl_arr[i].keys[0]);
            buf_append_u32(&gkvl->body, an.gkvl_arr[i].keys[1]);
            buf_append_u32(&gkvl->body, an.gkvl_arr[i].keys[2]);
            buf_append_u32(&gkvl->body, an.gkvl_arr[i].keys[3]);
            buf_append_u32(&gkvl->body, an.gkvl_arr[i].graph_off);
            buf_append_u32(&gkvl->body, an.gkvl_arr[i].cal_off);
        }
        wr32(gkvt->body.data, an.gkvt_ptr_off, new_gkvl_off);
    }

    if (ull_added > 0) {
        qsort(an.gkvl3_arr, an.n_gkvl3, sizeof(Gkvl3Entry), cmp_gkvl3);
        uint32_t new_gkvl3_off = (uint32_t)gkvl->body.len;
        buf_append_u32(&gkvl->body, 3u);
        buf_append_u32(&gkvl->body, (uint32_t)an.n_gkvl3);
        for (size_t i = 0; i < an.n_gkvl3; i++) {
            buf_append_u32(&gkvl->body, an.gkvl3_arr[i].keys[0]);
            buf_append_u32(&gkvl->body, an.gkvl3_arr[i].keys[1]);
            buf_append_u32(&gkvl->body, an.gkvl3_arr[i].keys[2]);
            buf_append_u32(&gkvl->body, an.gkvl3_arr[i].graph_off);
            buf_append_u32(&gkvl->body, an.gkvl3_arr[i].cal_off);
        }
        wr32(gkvt->body.data, an.gkvt3_ptr_off, new_gkvl3_off);
    }

    fprintf(stderr, "acdb_fast_patcher: speaker=%dch post_mfc_in=%dch %uHz/%dbit devpp=0x%x ll=%d ull=%d matrix_2to4=%d\n",
            an.mfc.speaker_channels, an.mfc.post_mfc_in_ch, an.mfc.speaker_sr, an.mfc.speaker_bits,
            an.ll_devpp, ll_added, ull_added, an.mfc.post_mfc_in_ch == 4 ? 1 : 0);

    free_param_blobs(dolby, n_dolby);
    free(used_sgid.data);
    free(used_iid.data);
    free(tmlu_arr);
    free(sclu_arr);
    free_analysis(&an);
    return 0;

fail:
    free_param_blobs(dolby, n_dolby);
    free(used_sgid.data);
    free(used_iid.data);
    free(tmlu_arr);
    free(sclu_arr);
    an.n_sgits = n_sgits;
    free_analysis(&an);
    return -1;
}

static const char *state_of(const Analysis *an) {
    if (!an->ll_loaded) return "unsupported";
    if (an->ll_fast_mask == 0 && an->ull_fast_mask == 0) return "stock";
    if (an->ll_fast_mask == an->ll_stock_mask && an->ull_fast_mask == an->ull_stock_mask) return "patched";
    return "partial";
}

static int check_acdb(Acdb *a) {
    Analysis an;
    analyze_acdb(a, &an);
    if (!an.ll_loaded) {
        fprintf(stderr, "acdb_fast_patcher: %s\n", an.err[0] ? an.err : "unsupported");
        free_analysis(&an);
        return -1;
    }
    const char *st = state_of(&an);
    int rc = 0;
    if (strcmp(st, "partial") == 0) {
        printf("partial:ll=%d/%d,ull=%d/%d\n", an.ll_fast_mask, an.ll_stock_mask,
               an.ull_fast_mask, an.ull_stock_mask);
        rc = 1;
    } else {
        printf("%s\n", st);
    }
    free_analysis(&an);
    return rc;
}

static int inspect_acdb(Acdb *a) {
    Analysis an;
    int rc = analyze_acdb(a, &an);
    printf("acdb_valid=1\n");
    printf("dolby_found=%d\n", an.dt.found);
    printf("dolby_sg=0x%08x\n", an.dt.dolby_sgid);
    printf("dolby_iid=0x%x\n", an.dt.dolby_iid);
    printf("dolby_params=%zu\n", an.dolby_params);
    printf("post_mfc_found=%d\n", an.mfc.found);
    printf("post_mfc_iid=0x%x\n", an.mfc.mfc_iid);
    printf("post_mfc_in_ch=%d\n", an.mfc.post_mfc_in_ch);
    printf("speaker_channels=%d\n", an.mfc.speaker_channels);
    printf("speaker_sr=%u\n", an.mfc.speaker_sr);
    printf("speaker_bits=%d\n", an.mfc.speaker_bits);
    printf("matrix_2to4=%d\n", an.mfc.post_mfc_in_ch == 4 ? 1 : 0);
    printf("ll_devpp=0x%08x\n", an.ll_devpp);
    printf("ll_instances=%d\n", popcount_u32(an.ll_stock_mask));
    printf("ull_instances=%d\n", popcount_u32(an.ull_stock_mask));
    printf("state=%s\n", rc == 0 ? state_of(&an) : "unsupported");
    printf("error=%s\n", an.err[0] ? an.err : "none");
    free_analysis(&an);
    return rc == 0 ? 0 : 1;
}

static int load_acdb(const char *path, Acdb *a, uint8_t **out_raw, size_t *out_len) {
    size_t len = 0;
    uint8_t *raw = read_file(path, &len);
    if (!raw) return -1;
    if (acdb_parse(raw, len, a) != 0) {
        free(raw);
        return -1;
    }
    *out_raw = raw;
    *out_len = len;
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && (strcmp(argv[1], "check") == 0 || strcmp(argv[1], "inspect") == 0)) {
        Acdb a;
        uint8_t *raw = NULL;
        size_t len = 0;
        if (load_acdb(argv[2], &a, &raw, &len) != 0) {
            if (strcmp(argv[1], "inspect") == 0) printf("acdb_valid=0\nstate=invalid\nerror=invalid\n");
            return 2;
        }
        free(raw);
        int rc = (argv[1][0] == 'c') ? check_acdb(&a) : inspect_acdb(&a);
        acdb_free(&a);
        return rc;
    }
    if (argc == 4 && strcmp(argv[1], "patch") == 0) {
        Acdb a;
        uint8_t *raw = NULL;
        size_t len = 0;
        if (load_acdb(argv[2], &a, &raw, &len) != 0) return 2;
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
    fprintf(stderr, "Usage:\n  %s inspect <input.acdb>\n  %s patch <input.acdb> <output.acdb>\n  %s check <input.acdb>\n",
            argv[0], argv[0], argv[0]);
    return 2;
}
