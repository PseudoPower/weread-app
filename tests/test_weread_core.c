#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_codec.h"
#include "ikb_stdio.h"
#include "weread_app/rd_source_weread.h"
#include "weread_app/wra_core.h"

/* Ensure no UI or PAL headers leak into core tests */
#ifdef IBR_PAL_H
#error "test_weread_core must not include ibr_pal.h"
#endif
#ifdef IBR_PROVIDER_H
#error "test_weread_core must not include ibr_provider.h"
#endif

static int g_tests_run    = 0;
static int g_tests_failed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int _before = g_tests_failed; \
    g_tests_run++; \
    fn(); \
    if (g_tests_failed == _before) { \
        printf("  [PASS] %s\n", #fn); \
    } else { \
        printf("  [FAIL] %s\n", #fn); \
    } \
} while (0)

/* -------------------------------------------------------------------------
 * Temp Directory & Byte Vector Helpers
 * ------------------------------------------------------------------------- */
typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} core_byte_vec_t;

static void bv_append(core_byte_vec_t *v, const void *src, size_t n) {
    if (n == 0u) {
        return;
    }
    if (v->len + n > v->cap) {
        size_t ncap = (v->cap == 0u) ? 512u : (v->cap * 2u);
        while (ncap < v->len + n) {
            ncap *= 2u;
        }
        uint8_t *nb = (uint8_t *)realloc(v->data, ncap);
        if (nb == NULL) {
            abort();
        }
        v->data = nb;
        v->cap  = ncap;
    }
    memcpy(v->data + v->len, src, n);
    v->len += n;
}

static void rm_rf(const char *path) {
    struct stat sb;
    if (lstat(path, &sb) != 0) {
        return;
    }
    if (!S_ISDIR(sb.st_mode) || S_ISLNK(sb.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (dir != NULL) {
        struct dirent *de = NULL;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            rm_rf(child);
        }
        (void)closedir(dir);
    }
    (void)rmdir(path);
}

static void make_temp_dir(const char *tag, char *out, size_t cap) {
    snprintf(out, cap, "/tmp/wra_core_test_%s_%ld", tag, (long)getpid());
    rm_rf(out);
    (void)mkdir(out, 0755);
}

static bool write_raw_file(const char *path, const void *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return false;
    }
    bool ok = (len == 0u) || (fwrite(data, 1u, len, fp) == len);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok;
}

/* Valid 1x1 JPEG image for chapter image repair test */
static const uint8_t k_valid_jpg[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01,
    0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43,
    0x00, 0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09,
    0x09, 0x08, 0x0A, 0x0C, 0x14, 0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12,
    0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A, 0x1C, 0x1C, 0x20,
    0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29,
    0x2C, 0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32,
    0x3C, 0x2E, 0x33, 0x34, 0x32, 0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x01,
    0x00, 0x01, 0x01, 0x01, 0x11, 0x00, 0xFF, 0xC4, 0x00, 0x14, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x09, 0xFF, 0xC4, 0x00, 0x14, 0x10, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F, 0x00,
    0xD2, 0xCF, 0x20, 0xFF, 0xD9
};

static void append_tar_entry(core_byte_vec_t *tar, const char *name,
                             const uint8_t *data, size_t len) {
    uint8_t hdr[512];
    memset(hdr, 0, sizeof(hdr));
    snprintf((char *)hdr, 100u, "%s", name);
    snprintf((char *)hdr + 100u, 8u, "%07o", 0644u);
    snprintf((char *)hdr + 108u, 8u, "%07o", 0u);
    snprintf((char *)hdr + 116u, 8u, "%07o", 0u);
    snprintf((char *)hdr + 124u, 12u, "%011lo", (unsigned long)len);
    snprintf((char *)hdr + 136u, 12u, "%011lo", 0ul);
    memset(hdr + 148u, ' ', 8u);
    hdr[156u] = '0';
    memcpy(hdr + 257u, "ustar", 5u);
    memcpy(hdr + 263u, "00", 2u);
    uint32_t sum = 0u;
    for (size_t i = 0u; i < 512u; i++) {
        sum += hdr[i];
    }
    snprintf((char *)hdr + 148u, 7u, "%06o", (unsigned)sum);
    hdr[155u] = ' ';
    bv_append(tar, hdr, 512u);
    bv_append(tar, data, len);
    uint8_t pad[512];
    size_t rem = len % 512u;
    if (rem != 0u) {
        memset(pad, 0, sizeof(pad));
        bv_append(tar, pad, 512u - rem);
    }
}

static void put_le16_core(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32_core(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void append_clear_store_zip_entry(core_byte_vec_t *zip, const char *name,
                                         const uint8_t *plain, size_t plain_len) {
    uint32_t crc = ikb_crc32(plain, plain_len);
    uint8_t lfh[30];
    memset(lfh, 0, sizeof(lfh));
    put_le32_core(lfh + 0u,  0x04034B50u);
    put_le16_core(lfh + 4u,  20u);
    put_le16_core(lfh + 8u,  0u); /* STORE */
    put_le32_core(lfh + 14u, crc);
    put_le32_core(lfh + 18u, (uint32_t)plain_len);
    put_le32_core(lfh + 22u, (uint32_t)plain_len);
    put_le16_core(lfh + 26u, (uint16_t)strlen(name));
    bv_append(zip, lfh, sizeof(lfh));
    bv_append(zip, name, strlen(name));
    bv_append(zip, plain, plain_len);
}

/* -------------------------------------------------------------------------
 * Tracked PAL-Free `wra_env_t` Test Harness
 * ------------------------------------------------------------------------- */
typedef struct {
    size_t live_blocks;
    size_t live_bytes;
} track_pool_t;

typedef struct {
    size_t       magic;
    size_t       size;
    track_pool_t *pool;
} track_hdr_t;

#define TRACK_FAST_MAGIC 0xF00DF00Du
#define TRACK_LARGE_MAGIC 0xBEEFBEEFu

typedef struct {
    track_pool_t fast;
    track_pool_t large;
    size_t       open_handles;
    bool         allow_storage;
    size_t       storage_begin_calls;
    size_t       storage_end_calls;
    int          storage_depth;
    int          storage_nested_violations;
    int          storage_end_violations;
} test_env_state_t;

static void *tracked_alloc(track_pool_t *pool, size_t magic, size_t size) {
    if (size == 0u) {
        size = 1u;
    }
    track_hdr_t *hdr = (track_hdr_t *)malloc(sizeof(track_hdr_t) + size);
    if (hdr == NULL) {
        return NULL;
    }
    hdr->magic = magic;
    hdr->size  = size;
    hdr->pool  = pool;
    pool->live_blocks++;
    pool->live_bytes += size;
    return (void *)(hdr + 1);
}

static void tracked_free(track_pool_t *pool, size_t magic, void *ptr) {
    if (ptr == NULL) {
        return;
    }
    track_hdr_t *hdr = ((track_hdr_t *)ptr) - 1;
    if (hdr->magic != magic || hdr->pool != pool) {
        fprintf(stderr, "FATAL: mismatched allocator pool on free!\n");
        abort();
    }
    pool->live_blocks--;
    pool->live_bytes -= hdr->size;
    hdr->magic = 0u;
    free(hdr);
}

static void *env_fast_alloc(void *ctx, size_t size) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    return tracked_alloc(&es->fast, TRACK_FAST_MAGIC, size);
}

static void env_fast_free(void *ctx, void *ptr) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    tracked_free(&es->fast, TRACK_FAST_MAGIC, ptr);
}

static void *env_large_alloc(void *ctx, size_t size) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    return tracked_alloc(&es->large, TRACK_LARGE_MAGIC, size);
}

static void env_large_free(void *ctx, void *ptr) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    tracked_free(&es->large, TRACK_LARGE_MAGIC, ptr);
}

typedef struct {
    ikb_stdio_file_t st;
    ikb_io_t         inner;
} tracked_fs_handle_t;

static ikb_err_t tracked_fs_read_at(void *ctx, uint64_t off, void *buf, size_t n) {
    tracked_fs_handle_t *fh = (tracked_fs_handle_t *)ctx;
    return fh->inner.read_at(fh->inner.ctx, off, buf, n);
}

static ikb_err_t tracked_fs_get_size(void *ctx, uint64_t *out_sz) {
    tracked_fs_handle_t *fh = (tracked_fs_handle_t *)ctx;
    return fh->inner.get_size(fh->inner.ctx, out_sz);
}

static ikb_err_t env_fs_open_read(void *ctx, const char *path, ikb_io_t *out_io) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    tracked_fs_handle_t *fh = (tracked_fs_handle_t *)calloc(1u, sizeof(*fh));
    if (fh == NULL) {
        return IKB_ERR_NOMEM;
    }
    ikb_err_t err = ikb_stdio_open_read(&fh->st, path, &fh->inner);
    if (err != IKB_OK) {
        free(fh);
        return err;
    }
    memset(out_io, 0, sizeof(*out_io));
    out_io->read_at  = tracked_fs_read_at;
    out_io->get_size = tracked_fs_get_size;
    out_io->ctx      = fh;
    es->open_handles++;
    return IKB_OK;
}

static void env_fs_close_io(void *ctx, ikb_io_t *io) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    if (io == NULL || io->ctx == NULL) {
        return;
    }
    tracked_fs_handle_t *fh = (tracked_fs_handle_t *)io->ctx;
    ikb_stdio_close(&fh->st);
    free(fh);
    memset(io, 0, sizeof(*io));
    if (es->open_handles > 0u) {
        es->open_handles--;
    }
}

static bool env_storage_begin(void *ctx, void **out_token) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    es->storage_begin_calls++;
    if (es->storage_depth != 0) {
        es->storage_nested_violations++;
    }
    if (!es->allow_storage) {
        *out_token = NULL;
        return false;
    }
    es->storage_depth++;
    *out_token = (void *)(uintptr_t)0xC05E0001u;
    return true;
}

static void env_storage_end(void *ctx, void *token) {
    test_env_state_t *es = (test_env_state_t *)ctx;
    es->storage_end_calls++;
    if (token != (void *)(uintptr_t)0xC05E0001u || es->storage_depth <= 0) {
        es->storage_end_violations++;
        return;
    }
    es->storage_depth--;
}

static void init_tracked_env(test_env_state_t *es, wra_env_t *out_env, bool with_fs) {
    memset(es, 0, sizeof(*es));
    es->allow_storage = true;
    memset(out_env, 0, sizeof(*out_env));
    out_env->fast_alloc.alloc  = env_fast_alloc;
    out_env->fast_alloc.free   = env_fast_free;
    out_env->fast_alloc.ctx    = es;
    out_env->large_alloc.alloc = env_large_alloc;
    out_env->large_alloc.free  = env_large_free;
    out_env->large_alloc.ctx   = es;
    if (with_fs) {
        out_env->fs.open_read = env_fs_open_read;
        out_env->fs.close_io  = env_fs_close_io;
        out_env->fs.ctx       = es;
    }
    out_env->storage.begin = env_storage_begin;
    out_env->storage.end   = env_storage_end;
    out_env->storage.ctx   = es;
}

/* -------------------------------------------------------------------------
 * Mock HTTP & Client Helpers
 * ------------------------------------------------------------------------- */
static int64_t mock_now_ms(void *ctx) {
    (void)ctx;
    return 1735689600000LL;
}

static void mock_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0u; i < len; i++) {
        out[i] = (uint8_t)((i * 37u + 17u) & 0xFFu);
    }
}

typedef struct {
    int  shelf_mode; /* 0: ok B01..B25, 1: empty[], 2: miss1, 3: dup_all, 4: wrong_id, 5: ooo+ok, 6: empty_ids */
    int  shelf_ids_calls;
    int  syncbook_calls;
    int  cover_calls;
    int  chapter_dl_calls;
    int  tar_dl_calls;
    bool online;
    bool aborted;
} core_mock_http_t;

static wr_err_t core_mock_http_req(void *ctx,
                                   const wr_http_req_t *req,
                                   wr_http_on_header_cb on_hdr,
                                   wr_http_on_body_cb on_body,
                                   void *cb_ctx,
                                   wr_http_resp_t *resp) {
    core_mock_http_t *m = (core_mock_http_t *)ctx;
    (void)on_hdr;
    if (resp != NULL) {
        resp->status_code = 200;
    }
    if (m == NULL || !m->online) {
        return WR_ERR_HTTP;
    }
    if (strstr(req->url, "/shelf/sync?") != NULL) {
        m->shelf_ids_calls++;
        if (m->shelf_mode == 6) {
            const char *b = "{\"synckey\":202,\"bookCount\":0,\"bookIds\":[]}";
            (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
            return WR_OK;
        }
        core_byte_vec_t body;
        memset(&body, 0, sizeof(body));
        const char *pre = "{\"synckey\":101,\"bookCount\":25,\"bookIds\":[";
        bv_append(&body, pre, strlen(pre));
        int b2_start = (m->shelf_mode == 5) ? 26 : 21;
        for (int i = 1; i <= 20; i++) {
            char tok[32];
            snprintf(tok, sizeof(tok), "%s\"B%02d\"", (i > 1) ? "," : "", i);
            bv_append(&body, tok, strlen(tok));
        }
        if (m->shelf_mode == 5) {
            /* Duplicate B03 in /shelf/sync bookIds must deduplicate cleanly */
            bv_append(&body, ",\"B03\"", 6u);
        }
        for (int i = 0; i < 5; i++) {
            char tok[32];
            snprintf(tok, sizeof(tok), ",\"B%02d\"", b2_start + i);
            bv_append(&body, tok, strlen(tok));
        }
        bv_append(&body, "]}", 2u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/syncbook") != NULL) {
        m->syncbook_calls++;
        const char *rb = (req->body != NULL) ? (const char *)req->body : "";
        bool is_b2 = (strstr(rb, "\"B21\"") != NULL || strstr(rb, "\"B26\"") != NULL);
        if (is_b2 && m->shelf_mode == 1) {
            const char *b = "{\"books\":[],\"bookProgress\":[]}";
            (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
            return WR_OK;
        }

        core_byte_vec_t body;
        memset(&body, 0, sizeof(body));
        bv_append(&body, "{\"books\":[", 10u);
        int ids[24];
        int n = 0;
        if (!is_b2) {
            if (m->shelf_mode == 5) {
                for (int id = 20; id >= 1; id--) ids[n++] = id;
            } else {
                for (int id = 1; id <= 20; id++) ids[n++] = id;
            }
        } else if (m->shelf_mode == 0) {
            for (int id = 21; id <= 25; id++) ids[n++] = id;
        } else if (m->shelf_mode == 2) {
            ids[0] = 21; ids[1] = 22; ids[2] = 23; ids[3] = 24; n = 4; /* missing B25 */
        } else if (m->shelf_mode == 3) {
            /* Duplicate B21 even when B21..B25 are all present */
            ids[0] = 21; ids[1] = 21; ids[2] = 22; ids[3] = 23; ids[4] = 24; ids[5] = 25; n = 6;
        } else if (m->shelf_mode == 4) {
            ids[0] = 21; ids[1] = 22; ids[2] = 23; ids[3] = 24; ids[4] = 99; n = 5;
        } else {
            for (int id = 26; id <= 30; id++) ids[n++] = id;
        }

        for (int k = 0; k < n; k++) {
            int id = ids[k];
            char item[384];
            const char *cov = (id <= 12) ? "https://static.reader.qq.com/core_cov.jpg" : "";
            snprintf(item, sizeof(item),
                     "%s{\"bookId\":\"B%02d\",\"title\":\"核心书%02d\",\"author\":\"作者\","
                     "\"format\":\"epub\",\"version\":1,\"chapterSize\":2,"
                     "\"readUpdateTime\":%d,\"cover\":\"%s\"}",
                     (k > 0) ? "," : "", id, id, 1735600000 + id, cov);
            bv_append(&body, item, strlen(item));
        }
        bv_append(&body, "],\"bookProgress\":[]}", 20u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "core_cov.jpg") != NULL) {
        m->cover_calls++;
        (void)on_body(k_valid_jpg, sizeof(k_valid_jpg), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "core_tar.tar") != NULL) {
        m->tar_dl_calls++;
        core_byte_vec_t tar;
        memset(&tar, 0, sizeof(tar));
        append_tar_entry(&tar, "tar_fig.jpg", k_valid_jpg, sizeof(k_valid_jpg));
        uint8_t eof[1024];
        memset(eof, 0, sizeof(eof));
        bv_append(&tar, eof, sizeof(eof));
        (void)on_body(tar.data, tar.len, cb_ctx);
        free(tar.data);
        return WR_OK;
    }

    if (strstr(req->url, "/book/chapterdownload") != NULL) {
        m->chapter_dl_calls++;
        if (strstr(req->url, "bookType=txt") != NULL) {
            const char *txt = "Core TXT Chapter Line 1\nLine 2\n";
            core_byte_vec_t tar;
            memset(&tar, 0, sizeof(tar));
            append_tar_entry(&tar, "1.txt", (const uint8_t *)txt, strlen(txt));
            uint8_t eof[1024];
            memset(eof, 0, sizeof(eof));
            bv_append(&tar, eof, sizeof(eof));
            (void)on_body(tar.data, tar.len, cb_ctx);
            free(tar.data);
            return WR_OK;
        }
        const char *xhtml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<html><body><p>Chapter text before image</p>"
            "<img src=\"https://res.weread.qq.com/wrepub/tar_fig.jpg\" alt=\"fig\"/>"
            "</body></html>";
        core_byte_vec_t zip;
        memset(&zip, 0, sizeof(zip));
        append_clear_store_zip_entry(&zip, "OEBPS/Text/ch1.xhtml",
                                     (const uint8_t *)xhtml, strlen(xhtml));
        (void)on_body(zip.data, zip.len, cb_ctx);
        free(zip.data);
        return WR_OK;
    }

    resp->status_code = 404;
    return WR_ERR_HTTP;
}

static wr_client_t *create_mock_client(const char *cache_dir, const char *vid,
                                       core_mock_http_t *m, wr_hal_t *hal) {
    memset(hal, 0, sizeof(*hal));
    hal->ctx          = m;
    hal->http_request = core_mock_http_req;
    hal->now_ms       = mock_now_ms;
    hal->random_bytes = mock_random;

    wr_client_t *wc = wr_client_create(hal, NULL);
    if (wc == NULL) {
        return NULL;
    }
    if (cache_dir != NULL && wr_client_set_cache_dir(wc, cache_dir) != WR_OK) {
        wr_client_destroy(wc);
        return NULL;
    }
    wr_client_set_metadata_max_age(wc, 0u);
    wr_session_t sess;
    memset(&sess, 0, sizeof(sess));
    snprintf(sess.vid, sizeof(sess.vid), "%s", vid);
    snprintf(sess.access_token, sizeof(sess.access_token), "%s", "tok_core_test");
    if (wr_client_set_session(wc, &sess) != WR_OK) {
        wr_client_destroy(wc);
        return NULL;
    }
    return wc;
}

/* -------------------------------------------------------------------------
 * Test 1: Cross-Book Deferred Conflict Table (P1-1)
 * ------------------------------------------------------------------------- */
typedef struct {
    const char *book_id;
    int32_t     version;
} mock_shelf_ver_t;

static bool mock_get_shelf_ver(void *ctx, const char *book_id, int32_t *out_ver) {
    const mock_shelf_ver_t *list = (const mock_shelf_ver_t *)ctx;
    for (size_t i = 0u; list[i].book_id != NULL; i++) {
        if (strcmp(list[i].book_id, book_id) == 0) {
            *out_ver = list[i].version;
            return true;
        }
    }
    return false;
}

static void test_conflicts_table(void) {
    wra_conflict_table_t tbl;
    wra_conflicts_clear(&tbl);

    wr_book_t ba, bb;
    memset(&ba, 0, sizeof(ba));
    memset(&bb, 0, sizeof(bb));
    snprintf(ba.book_id, sizeof(ba.book_id), "%s", "BOOK_A");
    ba.version = 1;
    snprintf(bb.book_id, sizeof(bb.book_id), "%s", "BOOK_B");
    bb.version = 2;

    wr_sync_record_t lrec;
    memset(&lrec, 0, sizeof(lrec));
    lrec.local.uid = 101;
    lrec.pending   = true;
    lrec.blocked   = true;

    wr_progress_t obs;
    memset(&obs, 0, sizeof(obs));
    obs.present     = true;
    obs.chapter_uid = 105;

    /* Cross-book & cross-account isolation */
    wra_conflicts_upsert(&tbl, "acc1", &ba, &lrec, &obs, true, false);
    wra_conflicts_upsert(&tbl, "acc1", &bb, &lrec, &obs, true, true);
    wra_conflicts_upsert(&tbl, "acc2", &ba, &lrec, &obs, true, false);

    wra_deferred_conflict_t *fa = wra_conflicts_find(&tbl, "acc1", "BOOK_A", 1);
    wra_deferred_conflict_t *fb = wra_conflicts_find(&tbl, "acc1", "BOOK_B", 2);
    wra_deferred_conflict_t *fa2 = wra_conflicts_find(&tbl, "acc2", "BOOK_A", 1);
    CHECK(fa != NULL && !fa->dismissed_once);
    CHECK(fb != NULL && fb->dismissed_once);
    CHECK(fa2 != NULL && !fa2->dismissed_once);
    CHECK(wra_conflicts_find(&tbl, "acc1", "BOOK_A", 99) == NULL);

    /* Preserving dismissed_once when set_dismissed=false */
    obs.chapter_uid = 106;
    wra_conflicts_upsert(&tbl, "acc1", &bb, &lrec, &obs, false, false);
    fb = wra_conflicts_find(&tbl, "acc1", "BOOK_B", 2);
    CHECK(fb != NULL && fb->dismissed_once && fb->observed_cloud.chapter_uid == 106);

    /* Fill remaining slots and ensure dismissed_once is evicted before active non-dismissed */
    for (int k = 0; k < 6; k++) {
        wr_book_t bk;
        memset(&bk, 0, sizeof(bk));
        snprintf(bk.book_id, sizeof(bk.book_id), "EXTRA_%d", k);
        bk.version = 1;
        wra_conflicts_upsert(&tbl, "acc1", &bk, &lrec, &obs, true, false);
    }
    CHECK(wra_conflicts_find(&tbl, "acc1", "BOOK_B", 2) == NULL);
    CHECK(wra_conflicts_find(&tbl, "acc1", "BOOK_A", 1) != NULL);

    /* Prune stale: acc1 logged in, BOOK_A version updated to 3 on shelf -> pruned; EXTRA_0 kept */
    mock_shelf_ver_t shelf[] = {
        { "BOOK_A", 3 },
        { "EXTRA_0", 1 },
        { NULL, 0 }
    };
    wra_conflicts_prune_stale(&tbl, true, "acc1", mock_get_shelf_ver, shelf);
    CHECK(wra_conflicts_find(&tbl, "acc1", "BOOK_A", 1) == NULL);
    CHECK(wra_conflicts_find(&tbl, "acc2", "BOOK_A", 1) == NULL);
    CHECK(wra_conflicts_find(&tbl, "acc1", "EXTRA_0", 1) != NULL);

    /* Remove specific entry, then prune on logout */
    wra_conflicts_remove(&tbl, "acc1", "EXTRA_0", 1);
    CHECK(wra_conflicts_find(&tbl, "acc1", "EXTRA_0", 1) == NULL);
    wra_conflicts_prune_stale(&tbl, false, "", NULL, NULL);
    CHECK(wra_conflicts_find(&tbl, "acc1", "EXTRA_1", 1) == NULL);
}

/* -------------------------------------------------------------------------
 * Test 2: Session JSON & VID Marker Helpers
 * ------------------------------------------------------------------------- */
static void test_session_and_vid_markers(void) {
    char root[512];
    make_temp_dir("sess", root, sizeof(root));

    char out[128];
    const char *json = " { \"vid\" : \"88001\", \"accessToken\": \"tok\\\"A\", \"userName\": \"读者\" } ";
    CHECK(wra_extract_json_str_field(json, "vid", out, sizeof(out)) && strcmp(out, "88001") == 0);
    CHECK(wra_extract_json_str_field(json, "accessToken", out, sizeof(out)) && strcmp(out, "tok\"A") == 0);
    CHECK(wra_extract_json_str_field(json, "userName", out, sizeof(out)) && strcmp(out, "读者") == 0);
    CHECK(!wra_extract_json_str_field(json, "", out, sizeof(out)));
    CHECK(!wra_extract_json_str_field(json, "missing", out, sizeof(out)));

    wra_sess_probe_t *pr = (wra_sess_probe_t *)calloc(1u, sizeof(*pr));
    CHECK(pr != NULL);

    core_mock_http_t mh;
    memset(&mh, 0, sizeof(mh));
    wr_hal_t hal;
    wr_client_t *wc = create_mock_client(root, "88001", &mh, &hal);
    CHECK(wc != NULL);

    /* Write and load .vid marker */
    CHECK(wra_write_vid_marker(wc, root, pr));
    char acct_dir[640], vid_path[660];
    CHECK(wr_store_account_dir(wc, acct_dir, sizeof(acct_dir)) == WR_OK);
    snprintf(vid_path, sizeof(vid_path), "%s/.vid", acct_dir);
    CHECK(wra_try_load_vid_marker(vid_path, pr));
    CHECK(strcmp(pr->sess.vid, "88001") == 0);
    CHECK(strcmp(pr->sess.access_token, "offline") == 0);

    /* Discover offline session from subdir .vid, then session.json precedence */
    CHECK(wra_discover_offline_session(root, pr) && strcmp(pr->sess.vid, "88001") == 0);

    char sjson[640];
    snprintf(sjson, sizeof(sjson), "%s/session.json", root);
    const char *sjson_data = "{\"vid\":\"88002\",\"refresh_token\":\"rtok\"}";
    CHECK(write_raw_file(sjson, sjson_data, strlen(sjson_data)));
    CHECK(wra_try_load_session_json(sjson, pr));
    CHECK(strcmp(pr->sess.vid, "88002") == 0);
    CHECK(strcmp(pr->sess.access_token, "offline") == 0);
    CHECK(strcmp(pr->sess.refresh_token, "rtok") == 0);
    CHECK(wra_discover_offline_session(root, pr) && strcmp(pr->sess.vid, "88002") == 0);

    /* Remove markers cleans both root session.json and account .vid */
    wra_remove_vid_marker(wc, root, pr);
    CHECK(!wra_discover_offline_session(root, pr));

    wr_client_destroy(wc);
    free(pr);
    rm_rf(root);
}

/* -------------------------------------------------------------------------
 * Test 3: `rd_source_weread_create_env` (PAL-Free + FS + Storage Guard)
 * ------------------------------------------------------------------------- */
typedef struct {
    const wr_chapter_t *chapters;
} test_iter_ctx_t;

static bool test_chapter_iter_cb(uint32_t index, wr_chapter_t *out_ch,
                                 rd_chapter_meta_t *out_meta,
                                 bool *out_has_meta, void *ctx) {
    const test_iter_ctx_t *ic = (const test_iter_ctx_t *)ctx;
    *out_ch = ic->chapters[index];
    memset(out_meta, 0, sizeof(*out_meta));
    out_meta->chapter_uid = (uint32_t)out_ch->chapter_uid;
    out_meta->missing     = (index == 1u);
    *out_has_meta         = true;
    return true;
}

static void test_rd_source_weread_create_env(void) {
    char root[512];
    make_temp_dir("src_env", root, sizeof(root));

    test_env_state_t es;
    wra_env_t env;
    init_tracked_env(&es, &env, true);

    core_mock_http_t mh;
    memset(&mh, 0, sizeof(mh));
    wr_hal_t hal;
    wr_client_t *wc = create_mock_client(root, "77001", &mh, &hal);
    CHECK(wc != NULL);

    wr_book_t book;
    memset(&book, 0, sizeof(book));
    snprintf(book.book_id, sizeof(book.book_id), "%s", "CORE_BK_1");
    book.version = 1;
    book.format  = WR_FORMAT_EPUB;

    char ikc_path[640];
    CHECK(wr_ikc_chapter_path(wc, &book, 101, ikc_path, sizeof(ikc_path)) == WR_OK);
    /* Ensure parent directory exists via wr_store_ensure_dir */
    char vdir[640];
    CHECK(wr_store_version_dir(wc, &book, vdir, sizeof(vdir)) == WR_OK);
    char chdir[660];
    snprintf(chdir, sizeof(chdir), "%s/chapters/0", vdir);
    CHECK(wr_store_ensure_dir(chdir) == WR_OK);

    const char *txt101 = "Hello PAL-free rd_source_weread!";
    ikb_atomic_file_t af;
    ikb_io_t aio;
    CHECK(ikb_atomic_begin(&af, ikc_path, &aio) == IKB_OK);
    ikc_build_meta_t bm;
    memset(&bm, 0, sizeof(bm));
    bm.chapter_uid   = 101u;
    bm.flags         = IKC_FLAG_TEXT_VERBATIM;
    bm.text_codec    = IKB_CODEC_RAW;
    bm.compute_utf16 = true;
    bm.text          = txt101;
    bm.text_size     = (uint32_t)strlen(txt101);
    ikc_header_t hdr;
    CHECK(ikc_write(&aio, &bm, NULL, NULL, ikb_stdio_alloc_ptr(), &hdr) == IKB_OK);
    CHECK(ikb_atomic_commit(&af) == IKB_OK);

    wr_chapter_t chs[2];
    memset(chs, 0, sizeof(chs));
    chs[0].chapter_uid = 101;
    chs[0].chapter_idx = 1;
    chs[0].word_count  = 10;
    snprintf(chs[0].title, sizeof(chs[0].title), "%s", "第一章");
    chs[1].chapter_uid = 102;
    chs[1].chapter_idx = 2;
    chs[1].word_count  = 20;
    snprintf(chs[1].title, sizeof(chs[1].title), "%s", "第二章");

    test_iter_ctx_t ictx = { chs };
    rd_source_weread_env_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.env              = env;
    scfg.client           = wc;
    scfg.account_vid      = "77001";
    scfg.book             = &book;
    scfg.chapter_iter     = test_chapter_iter_cb;
    scfg.chapter_iter_ctx = &ictx;
    scfg.chapter_count    = 2u;

    rd_source_weread_t *wsrc = NULL;
    rd_source_t rsrc;
    CHECK(rd_source_weread_create_env(&wsrc, &scfg, &rsrc) == IKB_OK);
    CHECK(rd_source_weread_count(wsrc) == 2u);
    CHECK(strcmp(rd_source_weread_account_vid(wsrc), "77001") == 0);
    CHECK(rd_source_weread_find_uid(wsrc, 102u, NULL) != NULL);

    /* Open ready chapter 101 via env.fs + env.storage */
    ikc_reader_t cr;
    CHECK(rsrc.open_chapter(rsrc.ctx, 0u, &cr) == IKB_OK);
    CHECK(rd_source_weread_open_handle_count(wsrc) == 1u);
    CHECK(es.open_handles == 1u);
    CHECK(es.storage_begin_calls == 1u && es.storage_end_calls == 1u);
    CHECK(es.storage_depth == 0);

    void *owner = NULL;
    ikc_chapter_view_t view;
    CHECK(ikc_load_meta_and_text(&cr, ikb_stdio_alloc_ptr(), ikb_stdio_alloc_ptr(),
                                 &owner, &view) == IKB_OK);
    CHECK(view.text_size == strlen(txt101));
    CHECK(memcmp(view.text, txt101, view.text_size) == 0);
    free(owner);

    rsrc.close_chapter(rsrc.ctx, 0u, &cr);
    CHECK(rd_source_weread_open_handle_count(wsrc) == 0u);
    CHECK(es.open_handles == 0u);

    /* Uncached chapter 102 returns IKB_ERR_NOT_FOUND */
    CHECK(rsrc.open_chapter(rsrc.ctx, 1u, &cr) == IKB_ERR_NOT_FOUND);

    /* Storage guard denied fails closed without touching disk */
    es.allow_storage = false;
    CHECK(rsrc.open_chapter(rsrc.ctx, 0u, &cr) == IKB_ERR_IO);
    CHECK(rd_source_weread_chapter_error(wsrc, 101u) == IKB_ERR_IO);
    rd_source_weread_clear_chapter_error(wsrc, 101u);
    CHECK(rd_source_weread_chapter_error(wsrc, 101u) == IKB_OK);

    rd_source_weread_destroy(wsrc);
    CHECK(es.fast.live_blocks == 0u && es.fast.live_bytes == 0u);
    CHECK(es.large.live_blocks == 0u && es.large.live_bytes == 0u);
    CHECK(es.open_handles == 0u);
    CHECK(es.storage_nested_violations == 0 && es.storage_end_violations == 0);

    /* Also verify stdio fallback when env.fs.open_read == NULL */
    init_tracked_env(&es, &env, false);
    memset(&scfg, 0, sizeof(scfg));
    scfg.env           = env;
    scfg.client        = wc;
    scfg.account_vid   = "77001";
    scfg.book          = &book;
    scfg.chapters      = chs;
    scfg.chapter_count = 2u;
    CHECK(rd_source_weread_create_env(&wsrc, &scfg, &rsrc) == IKB_OK);
    CHECK(rsrc.open_chapter(rsrc.ctx, 0u, &cr) == IKB_OK);
    rsrc.close_chapter(rsrc.ctx, 0u, &cr);
    rd_source_weread_destroy(wsrc);
    CHECK(es.fast.live_bytes == 0u && es.large.live_bytes == 0u);

    wr_client_destroy(wc);
    rm_rf(root);
}

/* -------------------------------------------------------------------------
 * Test 4: `wra_shelf_sync_run` (P0-2 Incomplete HTTP 200 Reject & Atomic Commit)
 * ------------------------------------------------------------------------- */
typedef struct {
    size_t count;
    bool   saw_b25;
    bool   saw_b30;
    bool   saw_b99;
} shelf_probe_t;

static bool count_shelf_books_cb(const wr_book_t *book, void *ctx) {
    shelf_probe_t *sp = (shelf_probe_t *)ctx;
    sp->count++;
    if (strcmp(book->book_id, "B25") == 0) sp->saw_b25 = true;
    if (strcmp(book->book_id, "B30") == 0) sp->saw_b30 = true;
    if (strcmp(book->book_id, "B99") == 0) sp->saw_b99 = true;
    return true;
}

static bool mock_abort_flag_cb(void *ctx) {
    return *(const bool *)ctx;
}

static void test_shelf_sync_run_p0_2(void) {
    char root[512];
    make_temp_dir("shelf_sync", root, sizeof(root));

    test_env_state_t es;
    wra_env_t env;
    init_tracked_env(&es, &env, true);

    core_mock_http_t mh;
    memset(&mh, 0, sizeof(mh));
    mh.online     = true;
    mh.shelf_mode = 0;

    wr_hal_t hal;
    wr_client_t *wc = create_mock_client(root, "99001", &mh, &hal);
    CHECK(wc != NULL);

    int64_t synckey = 0;
    size_t book_count = 0u;
    wra_shelf_sync_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.env            = env;
    cfg.cover_warm_max = 5u;
    cfg.is_aborted     = mock_abort_flag_cb;
    cfg.abort_ctx      = &mh.aborted;
    cfg.out_synckey    = &synckey;
    cfg.out_book_count = &book_count;

    /* 1) Initial 25-book atomic commit (2 batches: 20 + 5, warms up to 5 covers) */
    CHECK(wra_shelf_sync_run(wc, &cfg) == WR_OK);
    CHECK(mh.syncbook_calls == 2);
    CHECK(mh.cover_calls == 5);
    CHECK(synckey == 101 && book_count == 25u);

    shelf_probe_t sp;
    memset(&sp, 0, sizeof(sp));
    CHECK(wr_store_load_shelf(wc, count_shelf_books_cb, &sp) == WR_OK);
    CHECK(sp.count == 25u && sp.saw_b25);

    /* 2) P0-2: HTTP 200 incomplete/duplicate/wrong batches MUST reject with WR_ERR_SERVER
     *    and perform ZERO partial disk writes! */
    const int bad_modes[4] = { 1, 2, 3, 4 };
    for (int i = 0; i < 4; i++) {
        mh.shelf_mode = bad_modes[i];
        size_t begins_before = es.storage_begin_calls;
        CHECK(wra_shelf_sync_run(wc, &cfg) == WR_ERR_SERVER);
        CHECK(es.storage_begin_calls == begins_before); /* aborted BEFORE any storage write */

        wr_book_t probe;
        CHECK(wr_store_load_book_meta(wc, "B99", &probe, NULL) != WR_OK);

        memset(&sp, 0, sizeof(sp));
        CHECK(wr_store_load_shelf(wc, count_shelf_books_cb, &sp) == WR_OK);
        CHECK(sp.count == 25u && sp.saw_b25 && !sp.saw_b99);
    }

    /* 3) Storage guard denied fails closed with WR_ERR_STORAGE and preserves B01..B25 */
    mh.shelf_mode    = 5;
    es.allow_storage = false;
    CHECK(wra_shelf_sync_run(wc, &cfg) == WR_ERR_STORAGE);
    es.allow_storage = true;
    memset(&sp, 0, sizeof(sp));
    CHECK(wr_store_load_shelf(wc, count_shelf_books_cb, &sp) == WR_OK);
    CHECK(sp.count == 25u && sp.saw_b25 && !sp.saw_b30);

    /* 4) Out-of-order Batch 1 + duplicate bookId in /shelf/sync + B26..B30 commits atomically */
    mh.shelf_mode = 5;
    CHECK(wra_shelf_sync_run(wc, &cfg) == WR_OK);
    CHECK(book_count == 25u);
    memset(&sp, 0, sizeof(sp));
    CHECK(wr_store_load_shelf(wc, count_shelf_books_cb, &sp) == WR_OK);
    CHECK(sp.count == 25u && sp.saw_b30);

    /* 5) Confirmed empty bookIds:[] commits 0-book shelf cleanly */
    mh.shelf_mode = 6;
    CHECK(wra_shelf_sync_run(wc, &cfg) == WR_OK);
    CHECK(synckey == 202 && book_count == 0u);
    memset(&sp, 0, sizeof(sp));
    CHECK(wr_store_load_shelf(wc, count_shelf_books_cb, &sp) == WR_OK);
    CHECK(sp.count == 0u);

    wr_client_destroy(wc);
    CHECK(es.fast.live_blocks == 0u && es.fast.live_bytes == 0u);
    CHECK(es.large.live_blocks == 0u && es.large.live_bytes == 0u);
    CHECK(es.storage_depth == 0);
    CHECK(es.storage_nested_violations == 0 && es.storage_end_violations == 0);
    rm_rf(root);
}

/* -------------------------------------------------------------------------
 * Test 5: `wra_chapter_materialize_run` & `wra_chapter_repair_images_run`
 * ------------------------------------------------------------------------- */
static bool mock_online_flag_cb(void *ctx) {
    return *(const bool *)ctx;
}

static void test_chapter_materialize_and_repair(void) {
    char root[512];
    make_temp_dir("mat_rep", root, sizeof(root));

    test_env_state_t es;
    wra_env_t env;
    init_tracked_env(&es, &env, true);

    core_mock_http_t mh;
    memset(&mh, 0, sizeof(mh));
    mh.online = true;

    wr_hal_t hal;
    wr_client_t *wc = create_mock_client(root, "66001", &mh, &hal);
    CHECK(wc != NULL);

    /* Book 1: TXT book tested for offline missing -> WR_ERR_HTTP, then online materialize */
    wr_book_t txt_book;
    memset(&txt_book, 0, sizeof(txt_book));
    snprintf(txt_book.book_id, sizeof(txt_book.book_id), "%s", "CB_TXT_1");
    snprintf(txt_book.format_str, sizeof(txt_book.format_str), "%s", "txt");
    txt_book.format  = WR_FORMAT_TXT;
    txt_book.version = 1;

    wr_chapter_t ch1;
    memset(&ch1, 0, sizeof(ch1));
    ch1.chapter_uid = 1;
    ch1.chapter_idx = 1;
    snprintf(ch1.title, sizeof(ch1.title), "%s", "TxtCh1");

    wr_ikc_resolved_t res;
    wra_chapter_op_cfg_t op;
    memset(&op, 0, sizeof(op));
    op.env         = env;
    op.book        = &txt_book;
    op.chapter     = &ch1;
    op.chapter_uid = 1u;
    op.is_online   = mock_online_flag_cb;
    op.online_ctx  = &mh.online;
    op.is_aborted  = mock_abort_flag_cb;
    op.abort_ctx   = &mh.aborted;

    /* Missing + offline -> WR_ERR_HTTP */
    mh.online = false;
    CHECK(wra_chapter_materialize_run(wc, &op, &res) == WR_ERR_HTTP);
    CHECK(!wr_ikc_resolved_is_ready(&res));

    /* Aborted -> WR_ERR_ABORTED */
    mh.aborted = true;
    CHECK(wra_chapter_materialize_run(wc, &op, &res) == WR_ERR_ABORTED);
    mh.aborted = false;

    /* Online materialize -> wr_raw_chapter_save + unpack + resolve ready */
    mh.online = true;
    CHECK(wra_chapter_materialize_run(wc, &op, &res) == WR_OK);
    CHECK(wr_ikc_resolved_is_ready(&res));
    CHECK(res.source == WR_IKC_SRC_IKC);
    CHECK(mh.chapter_dl_calls == 1);

    /* Subsequent offline materialize hits local .ikc with 0 HTTP calls */
    mh.online = false;
    CHECK(wra_chapter_materialize_run(wc, &op, NULL) == WR_OK);
    CHECK(mh.chapter_dl_calls == 1);

    /* Book 2: EPUB chapter with missing tar image -> offline .wrz materialize, then online repair */
    wr_book_t epub_book;
    memset(&epub_book, 0, sizeof(epub_book));
    snprintf(epub_book.book_id, sizeof(epub_book.book_id), "%s", "EPUB_IMG_1");
    snprintf(epub_book.format_str, sizeof(epub_book.format_str), "%s", "epub");
    epub_book.format  = WR_FORMAT_EPUB;
    epub_book.version = 1;

    wr_chapter_t ch2;
    memset(&ch2, 0, sizeof(ch2));
    ch2.chapter_uid = 22;
    ch2.chapter_idx = 1;
    snprintf(ch2.title, sizeof(ch2.title), "%s", "ImgCh");
    snprintf(ch2.tar, sizeof(ch2.tar), "%s", "https://res.weread.qq.com/core_tar.tar");

    /* Save .wrz while tar download is unavailable (404 on tar URL if queried; wait: block tar via ch.tar empty first) */
    wr_chapter_t ch2_notar = ch2;
    ch2_notar.tar[0] = '\0';
    mh.online = true;
    CHECK(wr_raw_chapter_save(wc, &epub_book, &ch2_notar) == WR_OK);
    CHECK(mh.chapter_dl_calls == 2);

    /* Offline pending .wrz -> materialize unpacks .wrz -> .ikc with missing image flag */
    mh.online      = false;
    op.book        = &epub_book;
    op.chapter     = &ch2;
    op.chapter_uid = 22u;
    CHECK(wra_chapter_materialize_run(wc, &op, &res) == WR_OK);
    CHECK(wr_ikc_resolved_is_ready(&res));
    CHECK((res.ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
    CHECK(mh.chapter_dl_calls == 2); /* zero extra downloads */

    /* Offline repair -> WR_ERR_HTTP */
    CHECK(wra_chapter_repair_images_run(wc, &op) == WR_ERR_HTTP);

    /* Online repair downloads tar and clears IKC_FLAG_HAS_MISSING_IMAGES */
    mh.online = true;
    CHECK(wra_chapter_repair_images_run(wc, &op) == WR_OK);
    CHECK(mh.tar_dl_calls == 1);
    CHECK(wr_ikb_resolve_chapter(wc, &epub_book, 22, &res) == WR_OK);
    CHECK((res.ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);

    wr_client_destroy(wc);
    CHECK(es.fast.live_blocks == 0u && es.fast.live_bytes == 0u);
    CHECK(es.large.live_blocks == 0u && es.large.live_bytes == 0u);
    CHECK(es.storage_depth == 0);
    CHECK(es.storage_nested_violations == 0 && es.storage_end_violations == 0);
    rm_rf(root);
}

int main(void) {
    printf("Running weread_core PAL-Free Unit Suite...\n");
    RUN_TEST(test_conflicts_table);
    RUN_TEST(test_session_and_vid_markers);
    RUN_TEST(test_rd_source_weread_create_env);
    RUN_TEST(test_shelf_sync_run_p0_2);
    RUN_TEST(test_chapter_materialize_and_repair);
    printf("Summary: %d/%d tests passed.\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
