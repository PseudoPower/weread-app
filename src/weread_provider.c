#include "weread_app/weread_provider.h"
#include "weread_app/rd_source_weread.h"

#include "ikb/ikb_codec.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#else
#include <pthread.h>
#endif

#define WRA_PATH_CAP          620u
#define WRA_KV_MAX_ENTRIES    16u
#define WRA_KV_KEY_CAP        48u
#define WRA_KV_VAL_CAP        320u
#define WRA_MAX_JOBS          16u
#define WRA_COMP_RING_CAP     32u
#define WRA_COVER_MAX_W       96u
#define WRA_COVER_MAX_H       136u
#define WRA_QR_MAX_DIM        280u

/* -------------------------------------------------------------------------
 * Portable Mutex (`pthread_mutex_t` on POSIX, FreeRTOS mutex on ESP-IDF)
 * ------------------------------------------------------------------------- */
typedef struct {
#if defined(ESP_PLATFORM)
    SemaphoreHandle_t sem;
#else
    pthread_mutex_t   mu;
    bool              inited;
#endif
} wra_mutex_t;

static bool wra_mutex_init(wra_mutex_t *m) {
#if defined(ESP_PLATFORM)
    m->sem = xSemaphoreCreateMutex();
    return m->sem != NULL;
#else
    if (pthread_mutex_init(&m->mu, NULL) != 0) {
        m->inited = false;
        return false;
    }
    m->inited = true;
    return true;
#endif
}

static void wra_mutex_destroy(wra_mutex_t *m) {
#if defined(ESP_PLATFORM)
    if (m->sem != NULL) {
        vSemaphoreDelete(m->sem);
        m->sem = NULL;
    }
#else
    if (m->inited) {
        (void)pthread_mutex_destroy(&m->mu);
        m->inited = false;
    }
#endif
}

static void wra_mutex_lock(wra_mutex_t *m) {
#if defined(ESP_PLATFORM)
    if (m->sem != NULL) {
        (void)xSemaphoreTake(m->sem, portMAX_DELAY);
    }
#else
    if (m->inited) {
        (void)pthread_mutex_lock(&m->mu);
    }
#endif
}

static void wra_mutex_unlock(wra_mutex_t *m) {
#if defined(ESP_PLATFORM)
    if (m->sem != NULL) {
        (void)xSemaphoreGive(m->sem);
    }
#else
    if (m->inited) {
        (void)pthread_mutex_unlock(&m->mu);
    }
#endif
}

/* -------------------------------------------------------------------------
 * Optional Global HTTP Transport Backend (registered by plugin_entry / main)
 * ------------------------------------------------------------------------- */
static const wra_http_backend_t *g_http_backend = NULL;

void weread_provider_set_http_backend(const wra_http_backend_t *backend) {
    g_http_backend = backend;
}

/* -------------------------------------------------------------------------
 * Provider Internal State Types
 * ------------------------------------------------------------------------- */
typedef enum {
    WRA_SCREEN_AUTH_MODAL  = 0,
    WRA_SCREEN_SHELF       = 1,
    WRA_SCREEN_CACHE_BOOKS = 2,
    WRA_SCREEN_CATALOG     = 3,
    WRA_SCREEN_READER      = 4
} wra_screen_t;

typedef enum {
    WRA_JOB_NONE          = 0,
    WRA_JOB_MATERIALIZE   = 1,
    WRA_JOB_PREFETCH      = 2,
    WRA_JOB_REPAIR_IMAGES = 3,
    WRA_JOB_PUSH_SYNC     = 4
} wra_job_kind_t;

typedef enum {
    WRA_COMP_CHAPTER_READY   = 1,
    WRA_COMP_CHAPTER_UPDATED = 2,
    WRA_COMP_SYNC_DONE       = 3,
    WRA_COMP_CHAPTER_FAILED  = 4
} wra_comp_kind_t;

typedef struct {
    char key[WRA_KV_KEY_CAP];
    char val[WRA_KV_VAL_CAP];
} wra_kv_pair_t;

typedef struct {
    wr_book_t             book;
    char                  cover_key[WR_IMAGE_KEY_LEN];
    bool                  cover_tried;
    rd_bitmap_t           cover;
    wr_position_t         local_pos;
    bool                  has_local_pos;
    wr_store_book_stats_t stats;
    int64_t               recency_ts;
    uint32_t              shelf_order;
    char                  subtitle_buf[192];
    char                  meta_buf[48];
    const char           *badge_str;
} wra_shelf_item_t;

typedef struct {
    wr_chapter_t    ch;
    uint8_t         indent;
    wr_ikc_source_t src_state;
    uint32_t        text_raw_size;
    uint16_t        ikc_flags;
    bool            corrupt;
    ikb_err_t       init_err;
    char            meta_buf[24];
    const char     *badge_str;
} wra_cat_item_t;

struct wra_ctx_s;

typedef struct {
    struct wra_ctx_s *owner;
    bool              in_use;
    wra_job_kind_t    kind;
    uint64_t          host_doc_gen;
    uint64_t          suspend_epoch;
    char              account_vid[WR_MAX_VID_LEN];
    wr_book_t         book;
    wr_chapter_t      chapter;
    uint32_t          chapter_uid;
} wra_job_slot_t;

typedef struct {
    wra_comp_kind_t kind;
    uint64_t        host_doc_gen;
    uint64_t        suspend_epoch;
    char            account_vid[WR_MAX_VID_LEN];
    char            book_id[WR_MAX_BOOK_ID_LEN];
    int32_t         version;
    uint32_t        chapter_uid;
    wr_err_t        status;
} wra_completion_t;

typedef struct wra_doc_s {
    struct wra_ctx_s   *owner;
    struct wra_doc_s   *next_retired;
    bool                shell_opened;
    bool                shell_closed;
    bool                detached;
    uint32_t            shelf_idx;
    char                account_vid[WR_MAX_VID_LEN];
    wr_book_t           book;
    rd_source_weread_t *src;
    rd_source_t         rd_src;
    rd_position_t       initial_pos;
    rd_position_t       last_pos;
    uint64_t            prov_doc_token;
    uint64_t            host_doc_gen;
    uint32_t            cur_uid;
    uint32_t            last_notify_uid;
    bool                last_notify_updated;
    uint32_t            repaired_uid;
    uint32_t            pending_utf16_uid;
    int32_t             pending_utf16_units;
} wra_doc_t;

typedef struct wra_ctx_s {
    ibr_host_t                host;
    wra_mutex_t               client_lock;
    wra_mutex_t               job_lock;

    /* Built-in or attached wr_client_t */
    const wra_http_backend_t *http_backend;
    void                     *http_backend_ctx;
    wr_hal_t                  builtin_hal;
    uint64_t                  prng_state;
    wra_kv_pair_t             mem_kv[WRA_KV_MAX_ENTRIES];
    size_t                    mem_kv_count;

    wr_client_t              *client;
    bool                      owns_client;

    char                      cache_dir[WRA_PATH_CAP];
    char                      books_dir[WRA_PATH_CAP];
    char                      kv_path[WRA_PATH_CAP];

    bool                      suspended;
    bool                      shutting_down;
    uint64_t                  suspend_epoch;

    wra_screen_t              screen;
    char                      status_buf[128];
    char                      modal_body[160];
    rd_bitmap_t               qr_bmp;

    /* Shelf state */
    wra_shelf_item_t         *shelf;
    uint32_t                  shelf_count;
    uint32_t                  shelf_cap;
    uint32_t                  selected_shelf_idx;

    /* Catalog / Offline cache manager state */
    uint32_t                  cat_shelf_idx;
    wr_book_t                 cat_book;
    wra_cat_item_t           *cat_items;
    uint32_t                  cat_count;
    uint32_t                  cat_cap;
    bool                      cat_from_reader;
    rd_position_t             cat_return_pos;
    char                      cat_heading[224];

    /* Active & retired reader document instances */
    uint64_t                  next_prov_token;
    wra_doc_t                *active_doc;
    wra_doc_t                *retired_docs;

    /* Background IO jobs & UI completion ring */
    wra_job_slot_t            jobs[WRA_MAX_JOBS];
    uint32_t                  inflight_jobs;
    wra_completion_t          comp_ring[WRA_COMP_RING_CAP];
    uint32_t                  comp_head;
    uint32_t                  comp_count;
    wra_provider_stats_t      stats;

    /* UI-thread-only scratch buffers (keeps every function stack frame < 512 B) */
    wr_session_t              ui_sess;
    wr_book_t                 ui_book;
    wr_ikc_resolved_t         ui_res;
    wr_sync_record_t          ui_sync_rec;
    wr_position_t             ui_lpos;
    wr_progress_t             ui_cprog;
    char                      ui_path_a[WRA_PATH_CAP];
    char                      ui_path_b[WRA_PATH_CAP];
} wra_ctx_t;

/* -------------------------------------------------------------------------
 * Static Action Tables
 * ------------------------------------------------------------------------- */
static const ibr_action_item_t k_auth_buttons[] = {
    { WRA_ACT_LOGIN_START, "扫码登录", true  },
    { WRA_ACT_NET_SETUP,   "网络设置", false },
    { WRA_ACT_REFRESH,     "离线书架", false }
};

static const ibr_action_item_t k_shelf_toolbar[] = {
    { WRA_ACT_REFRESH,    "刷新",     false },
    { WRA_ACT_CACHE_MGR,  "目录/离线", false },
    { WRA_ACT_SYNC_CLOUD, "同步进度", false },
    { WRA_ACT_LOGOUT,     "账号",     false }
};

static const ibr_action_item_t k_catalog_toolbar[] = {
    { WRA_ACT_MERGE_IKB,    "合并 book.ikb", false },
    { WRA_ACT_EXPORT_IKB,   "导出 .ikb",     false },
    { WRA_ACT_DELETE_CACHE, "删除缓存",      false }
};

static const ibr_action_item_t k_reader_menu[] = {
    { WRA_ACT_TOC,          "目录与离线管理", false },
    { WRA_ACT_MERGE_IKB,    "合并为 book.ikb", false },
    { WRA_ACT_EXPORT_IKB,   "导出 .ikb",       false },
    { WRA_ACT_SYNC_CLOUD,   "同步云端进度",   false },
    { WRA_ACT_RETRY_RELOAD, "重试加载章节",   false },
    { WRA_ACT_BACK_SHELF,   "返回微信书架",   false }
};

/* -------------------------------------------------------------------------
 * PAL Allocator & Clock / Network Helpers
 * ------------------------------------------------------------------------- */
static void *wra_fast_alloc(const ibr_host_t *host, size_t size) {
    if (host != NULL && host->pal != NULL && host->pal->fast_alloc.alloc != NULL) {
        return host->pal->fast_alloc.alloc(host->pal->fast_alloc.ctx, size);
    }
    return NULL;
}

static void wra_fast_free(const ibr_host_t *host, void *ptr) {
    if (ptr != NULL && host != NULL && host->pal != NULL && host->pal->fast_alloc.free != NULL) {
        host->pal->fast_alloc.free(host->pal->fast_alloc.ctx, ptr);
    }
}

static void *wra_large_alloc(const ibr_host_t *host, size_t size) {
    if (host != NULL && host->pal != NULL && host->pal->large_alloc.alloc != NULL) {
        return host->pal->large_alloc.alloc(host->pal->large_alloc.ctx, size);
    }
    return wra_fast_alloc(host, size);
}

static void wra_large_free(const ibr_host_t *host, void *ptr) {
    if (ptr == NULL || host == NULL || host->pal == NULL) {
        return;
    }
    if (host->pal->large_alloc.free != NULL) {
        host->pal->large_alloc.free(host->pal->large_alloc.ctx, ptr);
    } else {
        wra_fast_free(host, ptr);
    }
}

static bool wra_is_online(const wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->host.pal == NULL) {
        return false;
    }
    if (ctx->host.pal->sys.network_online != NULL) {
        return ctx->host.pal->sys.network_online(ctx->host.pal->sys.ctx);
    }
    return true;
}

static void wra_lock_client_cb(void *raw) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx != NULL) {
        wra_mutex_lock(&ctx->client_lock);
    }
}

static void wra_unlock_client_cb(void *raw) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx != NULL) {
        wra_mutex_unlock(&ctx->client_lock);
    }
}

static void wra_wait_pal_idle(wra_ctx_t *ctx) {
    if (ctx != NULL && ctx->host.pal != NULL && ctx->host.pal->task.wait_idle != NULL) {
        ctx->host.pal->task.wait_idle(ctx->host.pal->task.ctx);
    }
}

static void wra_set_backend_cancelled(wra_ctx_t *ctx, bool cancelled) {
    if (ctx != NULL && ctx->http_backend != NULL
        && ctx->http_backend->set_cancelled != NULL
        && ctx->http_backend_ctx != NULL) {
        ctx->http_backend->set_cancelled(ctx->http_backend_ctx, cancelled);
    }
}

static void wra_copy_str(char *dst, size_t dst_cap, const char *src) {
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_cap) {
        len = dst_cap - 1u;
    }
    if (len > 0u) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

/* -------------------------------------------------------------------------
 * Built-in Hermetic `wr_hal_t` (Scoped KV + Online Gate + Pure-C11 Entropy)
 * ------------------------------------------------------------------------- */
typedef struct {
    wra_kv_pair_t entries[WRA_KV_MAX_ENTRIES];
    char          line[WRA_KV_KEY_CAP + WRA_KV_VAL_CAP + 8u];
    char          tmp_path[WRA_PATH_CAP + 8u];
} wra_kv_disk_work_t;

static size_t kv_disk_load(wra_ctx_t *ctx, wra_kv_disk_work_t *wk) {
    if (ctx->kv_path[0] == '\0') {
        return 0u;
    }
    FILE *fp = fopen(ctx->kv_path, "rb");
    if (fp == NULL) {
        return 0u;
    }
    size_t cnt = 0u;
    while (cnt < WRA_KV_MAX_ENTRIES && fgets(wk->line, (int)sizeof(wk->line), fp) != NULL) {
        size_t n = strlen(wk->line);
        while (n > 0u && (wk->line[n - 1u] == '\n' || wk->line[n - 1u] == '\r')) {
            wk->line[--n] = '\0';
        }
        char *eq = strchr(wk->line, '=');
        if (eq == NULL || eq == wk->line) {
            continue;
        }
        *eq = '\0';
        wra_copy_str(wk->entries[cnt].key, WRA_KV_KEY_CAP, wk->line);
        wra_copy_str(wk->entries[cnt].val, WRA_KV_VAL_CAP, eq + 1);
        cnt++;
    }
    (void)fclose(fp);
    return cnt;
}

static bool kv_disk_save(wra_ctx_t *ctx, wra_kv_disk_work_t *wk, size_t cnt) {
    if (ctx->kv_path[0] == '\0') {
        return false;
    }
    int tn = snprintf(wk->tmp_path, sizeof(wk->tmp_path), "%s.tmp", ctx->kv_path);
    if (tn <= 0 || (size_t)tn >= sizeof(wk->tmp_path)) {
        return false;
    }
    FILE *fp = fopen(wk->tmp_path, "wb");
    if (fp == NULL) {
        return false;
    }
    bool ok = true;
    for (size_t i = 0u; i < cnt; i++) {
        if (fprintf(fp, "%s=%s\n", wk->entries[i].key, wk->entries[i].val) < 0) {
            ok = false;
            break;
        }
    }
    if (fclose(fp) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)remove(wk->tmp_path);
        return false;
    }
    if (rename(wk->tmp_path, ctx->kv_path) == 0) {
        return true;
    }
    (void)remove(ctx->kv_path);
    if (rename(wk->tmp_path, ctx->kv_path) == 0) {
        return true;
    }
    (void)remove(wk->tmp_path);
    return false;
}

static bool wra_hal_kv_get(void *raw, const char *key, char *buf, size_t buf_size) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx == NULL || key == NULL || buf == NULL || buf_size == 0u) {
        return false;
    }
    if (ctx->kv_path[0] == '\0') {
        for (size_t i = 0u; i < ctx->mem_kv_count; i++) {
            if (strcmp(ctx->mem_kv[i].key, key) == 0) {
                snprintf(buf, buf_size, "%s", ctx->mem_kv[i].val);
                return true;
            }
        }
        return false;
    }

    wra_kv_disk_work_t *wk = (wra_kv_disk_work_t *)wra_fast_alloc(&ctx->host, sizeof(*wk));
    if (wk == NULL) {
        return false;
    }
    bool found = false;
    size_t cnt = kv_disk_load(ctx, wk);
    for (size_t i = 0u; i < cnt; i++) {
        if (strcmp(wk->entries[i].key, key) == 0) {
            snprintf(buf, buf_size, "%s", wk->entries[i].val);
            found = true;
            break;
        }
    }
    wra_fast_free(&ctx->host, wk);
    return found;
}

static bool wra_hal_kv_set(void *raw, const char *key, const char *value) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx == NULL || key == NULL || value == NULL) {
        return false;
    }
    if (ctx->kv_path[0] == '\0') {
        for (size_t i = 0u; i < ctx->mem_kv_count; i++) {
            if (strcmp(ctx->mem_kv[i].key, key) == 0) {
                snprintf(ctx->mem_kv[i].val, WRA_KV_VAL_CAP, "%s", value);
                return true;
            }
        }
        if (ctx->mem_kv_count >= WRA_KV_MAX_ENTRIES) {
            return false;
        }
        snprintf(ctx->mem_kv[ctx->mem_kv_count].key, WRA_KV_KEY_CAP, "%s", key);
        snprintf(ctx->mem_kv[ctx->mem_kv_count].val, WRA_KV_VAL_CAP, "%s", value);
        ctx->mem_kv_count++;
        return true;
    }

    wra_kv_disk_work_t *wk = (wra_kv_disk_work_t *)wra_fast_alloc(&ctx->host, sizeof(*wk));
    if (wk == NULL) {
        return false;
    }
    size_t cnt = kv_disk_load(ctx, wk);
    bool updated = false;
    for (size_t i = 0u; i < cnt; i++) {
        if (strcmp(wk->entries[i].key, key) == 0) {
            snprintf(wk->entries[i].val, WRA_KV_VAL_CAP, "%s", value);
            updated = true;
            break;
        }
    }
    if (!updated) {
        if (cnt >= WRA_KV_MAX_ENTRIES) {
            wra_fast_free(&ctx->host, wk);
            return false;
        }
        snprintf(wk->entries[cnt].key, WRA_KV_KEY_CAP, "%s", key);
        snprintf(wk->entries[cnt].val, WRA_KV_VAL_CAP, "%s", value);
        cnt++;
    }
    bool ok = kv_disk_save(ctx, wk, cnt);
    wra_fast_free(&ctx->host, wk);
    return ok;
}

static bool wra_hal_kv_del(void *raw, const char *key) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx == NULL || key == NULL) {
        return false;
    }
    if (ctx->kv_path[0] == '\0') {
        for (size_t i = 0u; i < ctx->mem_kv_count; i++) {
            if (strcmp(ctx->mem_kv[i].key, key) == 0) {
                for (size_t j = i + 1u; j < ctx->mem_kv_count; j++) {
                    ctx->mem_kv[j - 1u] = ctx->mem_kv[j];
                }
                ctx->mem_kv_count--;
                break;
            }
        }
        return true;
    }

    wra_kv_disk_work_t *wk = (wra_kv_disk_work_t *)wra_fast_alloc(&ctx->host, sizeof(*wk));
    if (wk == NULL) {
        return false;
    }
    size_t cnt = kv_disk_load(ctx, wk);
    bool removed = false;
    for (size_t i = 0u; i < cnt; i++) {
        if (strcmp(wk->entries[i].key, key) == 0) {
            for (size_t j = i + 1u; j < cnt; j++) {
                wk->entries[j - 1u] = wk->entries[j];
            }
            cnt--;
            removed = true;
            break;
        }
    }
    bool ok = removed ? kv_disk_save(ctx, wk, cnt) : true;
    wra_fast_free(&ctx->host, wk);
    return ok;
}

static int64_t wra_hal_now_ms(void *raw) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    time_t now_s = time(NULL);
    uint64_t mono_ms = 0ull;
    if (ctx != NULL && ctx->host.pal != NULL && ctx->host.pal->task.clock_us != NULL) {
        mono_ms = ctx->host.pal->task.clock_us(ctx->host.pal->task.ctx) / 1000ull;
    }
    if (now_s > (time_t)1700000000) {
        return (int64_t)now_s * 1000LL + (int64_t)(mono_ms % 1000ull);
    }
    return 1735600000000LL + (int64_t)mono_ms;
}

static void wra_hal_random_bytes(void *raw, uint8_t *out, size_t len) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (out == NULL || len == 0u) {
        return;
    }
    uint64_t st = (ctx != NULL) ? ctx->prng_state : 0x9E3779B97F4A7C15ULL;
    if (st == 0ull) {
        st = (uint64_t)wra_hal_now_ms(raw) ^ (uint64_t)(uintptr_t)out ^ 0xBF58476D1CE4E5B9ULL;
    }
    for (size_t i = 0u; i < len; i++) {
        st ^= st >> 12;
        st ^= st << 25;
        st ^= st >> 27;
        uint64_t v = st * 2685821657736338717ULL;
        out[i] = (uint8_t)((v >> 56) & 0xFFu);
    }
    if (ctx != NULL) {
        ctx->prng_state = st;
    }
}

static wr_err_t wra_hal_http_request(void *raw,
                                     const wr_http_req_t *req,
                                     wr_http_on_header_cb on_header,
                                     wr_http_on_body_cb on_body,
                                     void *cb_ctx,
                                     wr_http_resp_t *resp) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (resp != NULL) {
        resp->status_code = 0;
    }
    if (ctx == NULL || !wra_is_online(ctx)) {
        return WR_ERR_HTTP;
    }
    if (ctx->http_backend != NULL && ctx->http_backend->http_request != NULL) {
        return ctx->http_backend->http_request(ctx->http_backend_ctx,
                                               req, on_header, on_body, cb_ctx, resp);
    }
    return WR_ERR_HTTP;
}

/* -------------------------------------------------------------------------
 * Offline Session Discovery (`session.json`, `<subdir>/.vid`, `session.kv`)
 * ------------------------------------------------------------------------- */
typedef struct {
    char         buf[2048];
    char         path[WRA_PATH_CAP];
    char         sub_path[WRA_PATH_CAP];
    wr_session_t sess;
} wra_sess_probe_t;

static bool extract_json_str_field(const char *json, const char *key,
                                   char *out, size_t out_cap) {
    if (json == NULL || key == NULL || out == NULL || out_cap == 0u) {
        return false;
    }
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = json;
    while ((p = strstr(p, key)) != NULL) {
        if (p > json && p[-1] == '"' && p[klen] == '"') {
            const char *q = p + klen + 1u;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                if (*q == '"') {
                    q++;
                    size_t o = 0u;
                    while (*q != '\0' && *q != '"') {
                        if (*q == '\\' && q[1] != '\0') {
                            q++;
                        }
                        if (o + 1u < out_cap) {
                            out[o++] = *q;
                        }
                        q++;
                    }
                    if (*q == '"') {
                        out[o] = '\0';
                        return o > 0u;
                    }
                }
            }
        }
        p += klen;
    }
    return false;
}

static bool try_load_session_json(const char *json_path, wra_sess_probe_t *pr) {
    FILE *fp = fopen(json_path, "rb");
    if (fp == NULL) {
        return false;
    }
    size_t n = fread(pr->buf, 1u, sizeof(pr->buf) - 1u, fp);
    (void)fclose(fp);
    if (n == 0u) {
        return false;
    }
    pr->buf[n] = '\0';
    memset(&pr->sess, 0, sizeof(pr->sess));
    if (!extract_json_str_field(pr->buf, "vid", pr->sess.vid, sizeof(pr->sess.vid))) {
        return false;
    }
    if (!extract_json_str_field(pr->buf, "access_token",
                                pr->sess.access_token, sizeof(pr->sess.access_token))) {
        (void)extract_json_str_field(pr->buf, "accessToken",
                                     pr->sess.access_token, sizeof(pr->sess.access_token));
    }
    if (pr->sess.access_token[0] == '\0') {
        snprintf(pr->sess.access_token, sizeof(pr->sess.access_token), "%s", "offline");
    }
    if (!extract_json_str_field(pr->buf, "refresh_token",
                                pr->sess.refresh_token, sizeof(pr->sess.refresh_token))) {
        (void)extract_json_str_field(pr->buf, "refreshToken",
                                     pr->sess.refresh_token, sizeof(pr->sess.refresh_token));
    }
    if (!extract_json_str_field(pr->buf, "user_name",
                                pr->sess.user_name, sizeof(pr->sess.user_name))) {
        (void)extract_json_str_field(pr->buf, "userName",
                                     pr->sess.user_name, sizeof(pr->sess.user_name));
    }
    return true;
}

static bool try_load_vid_marker(const char *vid_path, wra_sess_probe_t *pr) {
    FILE *fp = fopen(vid_path, "rb");
    if (fp == NULL) {
        return false;
    }
    size_t n = fread(pr->buf, 1u, sizeof(pr->sess.vid) - 1u, fp);
    (void)fclose(fp);
    while (n > 0u && (pr->buf[n - 1u] == '\n' || pr->buf[n - 1u] == '\r' || pr->buf[n - 1u] == ' ')) {
        n--;
    }
    if (n == 0u) {
        return false;
    }
    pr->buf[n] = '\0';
    memset(&pr->sess, 0, sizeof(pr->sess));
    wra_copy_str(pr->sess.vid, sizeof(pr->sess.vid), pr->buf);
    wra_copy_str(pr->sess.access_token, sizeof(pr->sess.access_token), "offline");
    return true;
}

static void save_account_vid_marker(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->client == NULL || !wr_client_is_logged_in(ctx->client)
        || ctx->cache_dir[0] == '\0') {
        return;
    }
    if (wr_store_account_dir(ctx->client, ctx->ui_path_a, sizeof(ctx->ui_path_a)) != WR_OK) {
        return;
    }
    struct stat st;
    if (stat(ctx->ui_path_a, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return;
    }
    wr_client_get_session(ctx->client, &ctx->ui_sess);
    if (ctx->ui_sess.vid[0] == '\0') {
        return;
    }
    int n = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b), "%s/.vid", ctx->ui_path_a);
    if (n <= 0 || (size_t)n >= sizeof(ctx->ui_path_b)) {
        return;
    }
    FILE *fp = fopen(ctx->ui_path_b, "wb");
    if (fp != NULL) {
        (void)fprintf(fp, "%s\n", ctx->ui_sess.vid);
        (void)fclose(fp);
    }
}

/* Caller holds ctx->client_lock. Removes .vid / session.json markers so explicit
 * logout or a server-kicked session cannot zombie-relogin on subsequent attach. */
static void clear_account_vid_marker(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->cache_dir[0] == '\0') {
        return;
    }
    if (ctx->client != NULL
        && wr_store_account_dir(ctx->client, ctx->ui_path_a, sizeof(ctx->ui_path_a)) == WR_OK) {
        int n = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b), "%s/.vid", ctx->ui_path_a);
        if (n > 0 && (size_t)n < sizeof(ctx->ui_path_b)) {
            (void)remove(ctx->ui_path_b);
        }
        n = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b), "%s/session.json", ctx->ui_path_a);
        if (n > 0 && (size_t)n < sizeof(ctx->ui_path_b)) {
            (void)remove(ctx->ui_path_b);
        }
    }
    int rn = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b), "%s/session.json", ctx->cache_dir);
    if (rn > 0 && (size_t)rn < sizeof(ctx->ui_path_b)) {
        (void)remove(ctx->ui_path_b);
    }
    if (ctx->kv_path[0] != '\0') {
        (void)remove(ctx->kv_path);
        int kn = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b), "%s.tmp", ctx->kv_path);
        if (kn > 0 && (size_t)kn < sizeof(ctx->ui_path_b)) {
            (void)remove(ctx->ui_path_b);
        }
    }
    ctx->mem_kv_count = 0u;
    DIR *dir = opendir(ctx->cache_dir);
    if (dir != NULL) {
        struct dirent *de = NULL;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.') {
                continue;
            }
            int sn = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b),
                              "%s/%s/.vid", ctx->cache_dir, de->d_name);
            if (sn > 0 && (size_t)sn < sizeof(ctx->ui_path_b)) {
                (void)remove(ctx->ui_path_b);
            }
            sn = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b),
                          "%s/%s/session.json", ctx->cache_dir, de->d_name);
            if (sn > 0 && (size_t)sn < sizeof(ctx->ui_path_b)) {
                (void)remove(ctx->ui_path_b);
            }
        }
        (void)closedir(dir);
    }
}

static void auto_restore_offline_account(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->client == NULL || ctx->cache_dir[0] == '\0'
        || wr_client_is_logged_in(ctx->client)) {
        return;
    }
    wra_sess_probe_t *pr = (wra_sess_probe_t *)wra_fast_alloc(&ctx->host, sizeof(*pr));
    if (pr == NULL) {
        return;
    }
    memset(pr, 0, sizeof(*pr));

    bool found = false;
    int n = snprintf(pr->path, sizeof(pr->path), "%s/session.json", ctx->cache_dir);
    if (n > 0 && (size_t)n < sizeof(pr->path)) {
        found = try_load_session_json(pr->path, pr);
    }

    if (!found) {
        DIR *dir = opendir(ctx->cache_dir);
        if (dir != NULL) {
            struct dirent *de = NULL;
            while (!found && (de = readdir(dir)) != NULL) {
                if (de->d_name[0] == '.') {
                    continue;
                }
                int sn = snprintf(pr->sub_path, sizeof(pr->sub_path),
                                  "%s/%s/session.json", ctx->cache_dir, de->d_name);
                if (sn > 0 && (size_t)sn < sizeof(pr->sub_path)
                    && try_load_session_json(pr->sub_path, pr)) {
                    found = true;
                    break;
                }
                sn = snprintf(pr->sub_path, sizeof(pr->sub_path),
                              "%s/%s/.vid", ctx->cache_dir, de->d_name);
                if (sn > 0 && (size_t)sn < sizeof(pr->sub_path)
                    && try_load_vid_marker(pr->sub_path, pr)) {
                    found = true;
                    break;
                }
            }
            (void)closedir(dir);
        }
    }

    if (found && pr->sess.vid[0] != '\0') {
        (void)wr_client_set_session(ctx->client, &pr->sess);
    }
    wra_fast_free(&ctx->host, pr);
}

/* -------------------------------------------------------------------------
 * Image Blob Decode Helper (Covers & Login QR Code -> L8 `rd_bitmap_t`)
 * ------------------------------------------------------------------------- */
typedef struct {
    const ibr_host_t *host;
    uint8_t          *data;
    size_t            len;
    size_t            cap;
    bool              oom;
} wra_blob_buf_t;

static bool on_image_blob_chunk(const uint8_t *chunk, size_t len, void *raw) {
    wra_blob_buf_t *b = (wra_blob_buf_t *)raw;
    if (len == 0u) {
        return true;
    }
    if (b->len + len > (4u * 1024u * 1024u)) {
        b->oom = true;
        return false;
    }
    if (b->len + len > b->cap) {
        size_t ncap = (b->cap == 0u) ? 4096u : (b->cap * 2u);
        while (ncap < b->len + len) {
            ncap *= 2u;
        }
        uint8_t *nb = (uint8_t *)wra_large_alloc(b->host, ncap);
        if (nb == NULL) {
            b->oom = true;
            return false;
        }
        if (b->len > 0u && b->data != NULL) {
            memcpy(nb, b->data, b->len);
        }
        wra_large_free(b->host, b->data);
        b->data = nb;
        b->cap  = ncap;
    }
    memcpy(b->data + b->len, chunk, len);
    b->len += len;
    return true;
}

static void decode_blob_to_scaled_l8(wra_ctx_t *ctx, const uint8_t *blob, size_t blob_len,
                                     uint16_t max_w, uint16_t max_h, rd_bitmap_t *out_bmp) {
    memset(out_bmp, 0, sizeof(*out_bmp));
    if (ctx == NULL || blob == NULL || blob_len < 16u
        || ctx->host.pal == NULL || ctx->host.pal->image_decoder.decode == NULL) {
        return;
    }
    int pw = 0;
    int ph = 0;
    if (!wr_image_probe_size(blob, blob_len, &pw, &ph)
        || pw <= 0 || ph <= 0 || pw > 16384 || ph > 16384) {
        return;
    }

    static const uint8_t k_png_magic[8] = { 137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u };
    uint8_t fmt = (uint8_t)IKB_PIX_NONE;
    if (blob_len >= 24u && memcmp(blob, k_png_magic, 8u) == 0) {
        fmt = (uint8_t)IKB_PIX_PNG;
    } else if (blob[0] == 0xFFu && blob[1] == 0xD8u && blob[2] == 0xFFu) {
        fmt = (uint8_t)IKB_PIX_JPEG;
    } else {
        return;
    }

    ikb_image_info_t info;
    memset(&info, 0, sizeof(info));
    info.orig_w    = (uint16_t)pw;
    info.orig_h    = (uint16_t)ph;
    info.enc_w     = (uint16_t)pw;
    info.enc_h     = (uint16_t)ph;
    info.pixel_fmt = fmt;
    info.codec     = (uint8_t)IKB_CODEC_RAW;
    info.data_size = (uint32_t)blob_len;

    rd_bitmap_t dec;
    memset(&dec, 0, sizeof(dec));
    const rd_image_decoder_t *id = &ctx->host.pal->image_decoder;
    if (id->decode(id->ctx, &info, blob, blob_len, max_w, max_h, &dec) != IKB_OK
        || dec.pixels == NULL || dec.width == 0u || dec.height == 0u) {
        return;
    }

    uint32_t dw = dec.width;
    uint32_t dh = dec.height;
    if (dw > max_w) {
        dh = (dh * max_w + dw / 2u) / dw;
        dw = max_w;
    }
    if (dh > max_h) {
        dw = (dw * max_h + dh / 2u) / dh;
        dh = max_h;
    }
    if (dw == 0u) dw = 1u;
    if (dh == 0u) dh = 1u;

    size_t dst_bytes = (size_t)dw * (size_t)dh;
    uint8_t *dst_pix = (uint8_t *)wra_large_alloc(&ctx->host, dst_bytes);
    if (dst_pix != NULL) {
        uint16_t st = (dec.stride >= dec.width) ? dec.stride : dec.width;
        bool ok = false;
        if (dw == dec.width && dh == dec.height && st == dec.width) {
            memcpy(dst_pix, dec.pixels, dst_bytes);
            ok = true;
        } else if (ikb_pixel_scale_box_l8(dec.pixels, dec.width, dec.height, st,
                                          dst_pix, (uint16_t)dw, (uint16_t)dh,
                                          (uint16_t)dw) == IKB_OK) {
            ok = true;
        }
        if (ok) {
            out_bmp->pixels = dst_pix;
            out_bmp->width  = (uint16_t)dw;
            out_bmp->height = (uint16_t)dh;
            out_bmp->stride = (uint16_t)dw;
        } else {
            wra_large_free(&ctx->host, dst_pix);
        }
    }

    if (id->release != NULL) {
        id->release(id->ctx, &dec);
    }
}

/* -------------------------------------------------------------------------
 * Shelf & Catalog Loading, Formatting, and Recency Sorting
 * ------------------------------------------------------------------------- */
static bool is_hex32_cover(const char *s) {
    if (s == NULL || strlen(s) != WR_IMAGE_KEY_LEN - 1u) {
        return false;
    }
    return strspn(s, "0123456789abcdef") == WR_IMAGE_KEY_LEN - 1u;
}

static void free_shelf_items(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->shelf == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
        wra_large_free(&ctx->host, ctx->shelf[i].cover.pixels);
    }
    wra_fast_free(&ctx->host, ctx->shelf);
    ctx->shelf       = NULL;
    ctx->shelf_count = 0u;
    ctx->shelf_cap   = 0u;
}

static void free_catalog_items(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    wra_fast_free(&ctx->host, ctx->cat_items);
    ctx->cat_items = NULL;
    ctx->cat_count = 0u;
    ctx->cat_cap   = 0u;
}

static void refresh_shelf_item_Presentation(wra_ctx_t *ctx, wra_shelf_item_t *it) {
    if (ctx == NULL || it == NULL || ctx->client == NULL) {
        return;
    }
    if (it->book.format == WR_FORMAT_UNKNOWN) {
        it->book.format = (it->book.format_str[0] == 't' || it->book.format_str[0] == 'T')
                        ? WR_FORMAT_TXT
                        : WR_FORMAT_EPUB;
    }

    memset(&it->local_pos, 0, sizeof(it->local_pos));
    it->has_local_pos = (wr_sync_load_position(ctx->client, it->book.book_id,
                                               it->book.version, &it->local_pos) == WR_OK
                         && it->local_pos.uid >= 0);

    memset(&it->stats, 0, sizeof(it->stats));
    (void)wr_store_scan_book(ctx->client, &it->book, &it->stats, NULL, NULL);

    if (it->cover_key[0] == '\0') {
        if (is_hex32_cover(it->book.cover)) {
            memcpy(it->cover_key, it->book.cover, WR_IMAGE_KEY_LEN);
        } else if (it->book.cover[0] != '\0') {
            (void)wr_book_cover_key(&it->book, it->cover_key);
        } else {
            (void)wr_store_load_book_meta(ctx->client, it->book.book_id,
                                          &ctx->ui_book, it->cover_key);
        }
    }

    int64_t local_ts = it->has_local_pos ? wr_sync_normalize_ts_sec(it->local_pos.updated) : 0;
    int64_t cloud_ts = wr_sync_normalize_ts_sec(it->book.read_update_time);
    it->recency_ts   = (local_ts >= cloud_ts) ? local_ts : cloud_ts;

    const char *author = (it->book.author[0] != '\0') ? it->book.author : "微信读书";
    if (it->has_local_pos && it->local_pos.chapters > 0u) {
        snprintf(it->subtitle_buf, sizeof(it->subtitle_buf),
                 "%s · 第 %lu/%lu 章",
                 author,
                 (unsigned long)it->local_pos.chapter,
                 (unsigned long)it->local_pos.chapters);
    } else if (it->book.progress_percent > 0) {
        snprintf(it->subtitle_buf, sizeof(it->subtitle_buf),
                 "%s · 已读 %ld%%", author, (long)it->book.progress_percent);
    } else {
        snprintf(it->subtitle_buf, sizeof(it->subtitle_buf), "%s", author);
    }

    uint32_t cached_cnt = it->stats.ikc_count;
    if (it->stats.wrz_count > cached_cnt) {
        cached_cnt = it->stats.wrz_count;
    }
    if (it->stats.wrc_count > cached_cnt) {
        cached_cnt = it->stats.wrc_count;
    }

    if (it->stats.ikb_ready) {
        snprintf(it->meta_buf, sizeof(it->meta_buf), "整书已合并");
        it->badge_str = "IKB";
    } else if (cached_cnt > 0u) {
        if (it->book.chapter_size > 0) {
            snprintf(it->meta_buf, sizeof(it->meta_buf), "缓存 %lu/%ld",
                     (unsigned long)cached_cnt, (long)it->book.chapter_size);
        } else {
            snprintf(it->meta_buf, sizeof(it->meta_buf), "缓存 %lu 章",
                     (unsigned long)cached_cnt);
        }
        it->badge_str = (it->stats.ikc_count > 0u) ? "已就绪" : "待展开";
    } else if (it->book.chapter_size > 0) {
        snprintf(it->meta_buf, sizeof(it->meta_buf), "共 %ld 章",
                 (long)it->book.chapter_size);
        it->badge_str = NULL;
    } else {
        snprintf(it->meta_buf, sizeof(it->meta_buf), "在线");
        it->badge_str = NULL;
    }
}

static bool append_shelf_book_cb(const wr_book_t *book, void *raw) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx == NULL || book == NULL || book->book_id[0] == '\0') {
        return true;
    }
    for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
        if (strcmp(ctx->shelf[i].book.book_id, book->book_id) == 0) {
            return true;
        }
    }
    if (ctx->shelf_count >= ctx->shelf_cap) {
        uint32_t ncap = (ctx->shelf_cap == 0u) ? 8u : (ctx->shelf_cap * 2u);
        wra_shelf_item_t *nb = (wra_shelf_item_t *)wra_fast_alloc(&ctx->host,
                                                                  (size_t)ncap * sizeof(*nb));
        if (nb == NULL) {
            return false;
        }
        if (ctx->shelf_count > 0u) {
            memcpy(nb, ctx->shelf, (size_t)ctx->shelf_count * sizeof(*nb));
        }
        wra_fast_free(&ctx->host, ctx->shelf);
        ctx->shelf     = nb;
        ctx->shelf_cap = ncap;
    }

    uint32_t idx = ctx->shelf_count++;
    wra_shelf_item_t *dst = &ctx->shelf[idx];
    memset(dst, 0, sizeof(*dst));
    dst->book        = *book;
    dst->shelf_order = idx;
    return true;
}

static void sort_shelf_by_recency(wra_ctx_t *ctx) {
    for (uint32_t i = 1u; i < ctx->shelf_count; i++) {
        wra_shelf_item_t *key_ptr = (wra_shelf_item_t *)wra_fast_alloc(&ctx->host, sizeof(*key_ptr));
        if (key_ptr == NULL) {
            return;
        }
        *key_ptr = ctx->shelf[i];
        uint32_t j = i;
        while (j > 0u) {
            const wra_shelf_item_t *prev = &ctx->shelf[j - 1u];
            bool comes_before = (key_ptr->recency_ts > prev->recency_ts)
                             || (key_ptr->recency_ts == prev->recency_ts
                                 && key_ptr->shelf_order < prev->shelf_order);
            if (!comes_before) {
                break;
            }
            ctx->shelf[j] = ctx->shelf[j - 1u];
            j--;
        }
        ctx->shelf[j] = *key_ptr;
        wra_fast_free(&ctx->host, key_ptr);
    }
}

static bool wra_client_logged_in_locked(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->client == NULL) {
        return false;
    }
    wra_mutex_lock(&ctx->client_lock);
    bool logged = wr_client_is_logged_in(ctx->client);
    wra_mutex_unlock(&ctx->client_lock);
    return logged;
}

static void update_shelf_status_text(wra_ctx_t *ctx) {
    bool logged = wra_client_logged_in_locked(ctx);
    const char *net_str = wra_is_online(ctx)
                        ? (logged ? "已登录" : "未登录")
                        : "离线书架";
    snprintf(ctx->status_buf, sizeof(ctx->status_buf),
             "%s · 共 %lu 本", net_str, (unsigned long)ctx->shelf_count);
}

static void reload_shelf_from_disk(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    free_shelf_items(ctx);
    if (!wra_client_logged_in_locked(ctx)) {
        update_shelf_status_text(ctx);
        return;
    }

    wra_mutex_lock(&ctx->client_lock);
    save_account_vid_marker(ctx);
    (void)wr_store_migrate_v2(ctx->client);
    (void)wr_store_load_shelf(ctx->client, append_shelf_book_cb, ctx);
    (void)wr_store_list_books(ctx->client, append_shelf_book_cb, ctx);
    for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
        refresh_shelf_item_Presentation(ctx, &ctx->shelf[i]);
    }
    wra_mutex_unlock(&ctx->client_lock);

    sort_shelf_by_recency(ctx);
    if (ctx->selected_shelf_idx >= ctx->shelf_count) {
        ctx->selected_shelf_idx = 0u;
    }
    update_shelf_status_text(ctx);
}

static bool append_cat_chapter_cb(const wr_chapter_t *ch, void *raw) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx == NULL || ch == NULL) {
        return true;
    }
    if (ctx->cat_count >= ctx->cat_cap) {
        uint32_t ncap = (ctx->cat_cap == 0u) ? 16u : (ctx->cat_cap * 2u);
        wra_cat_item_t *ni = (wra_cat_item_t *)wra_fast_alloc(&ctx->host,
                                                              (size_t)ncap * sizeof(*ni));
        if (ni == NULL) {
            return false;
        }
        if (ctx->cat_count > 0u) {
            memcpy(ni, ctx->cat_items, (size_t)ctx->cat_count * sizeof(*ni));
        }
        wra_fast_free(&ctx->host, ctx->cat_items);
        ctx->cat_items = ni;
        ctx->cat_cap   = ncap;
    }
    wra_cat_item_t *dst = &ctx->cat_items[ctx->cat_count++];
    memset(dst, 0, sizeof(*dst));
    dst->ch = *ch;
    return true;
}

static void refresh_catalog_badges(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->client == NULL || ctx->cat_count == 0u) {
        return;
    }
    int32_t min_lv = 255;
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        int32_t lv = (ctx->cat_items[i].ch.level < 0) ? 0 : ctx->cat_items[i].ch.level;
        if (lv < min_lv) {
            min_lv = lv;
        }
    }
    if (min_lv > 6) {
        min_lv = 0;
    }

    uint32_t ready_cnt = 0u;
    wra_mutex_lock(&ctx->client_lock);
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        wra_cat_item_t *it = &ctx->cat_items[i];
        int32_t lv = (it->ch.level < min_lv) ? 0 : (it->ch.level - min_lv);
        if (lv > 6) lv = 6;
        it->indent = (uint8_t)lv;

        snprintf(it->meta_buf, sizeof(it->meta_buf), "#%lu", (unsigned long)(i + 1u));
        memset(&ctx->ui_res, 0, sizeof(ctx->ui_res));
        wr_err_t rc = wr_ikb_resolve_chapter(ctx->client, &ctx->cat_book,
                                             it->ch.chapter_uid, &ctx->ui_res);
        if (rc != WR_OK) {
            it->corrupt       = true;
            it->init_err      = rd_source_weread_map_wr_err(rc);
            it->src_state     = WR_IKC_MISSING;
            it->text_raw_size = 0u;
            it->badge_str     = "损坏";
        } else {
            it->corrupt       = false;
            it->init_err      = IKB_OK;
            it->src_state     = ctx->ui_res.source;
            it->text_raw_size = ctx->ui_res.text_raw_size;
            it->ikc_flags     = ctx->ui_res.ikc_flags;
            if (wr_ikc_resolved_is_ready(&ctx->ui_res)) {
                ready_cnt++;
                it->badge_str = ((it->ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u)
                              ? "缺图"
                              : "已就绪";
            } else if (it->src_state != WR_IKC_MISSING) {
                it->badge_str = "待展开";
            } else {
                it->badge_str = it->ch.paid ? "需购买" : "未缓存";
            }
        }
    }
    wra_mutex_unlock(&ctx->client_lock);

    snprintf(ctx->status_buf, sizeof(ctx->status_buf),
             "就绪 %lu/%lu 章", (unsigned long)ready_cnt, (unsigned long)ctx->cat_count);
}

static ikb_err_t load_catalog_for_shelf_book(wra_ctx_t *ctx, uint32_t shelf_idx) {
    if (ctx == NULL || ctx->client == NULL || shelf_idx >= ctx->shelf_count) {
        return IKB_ERR_NOT_FOUND;
    }
    free_catalog_items(ctx);
    ctx->cat_shelf_idx = shelf_idx;
    ctx->cat_book      = ctx->shelf[shelf_idx].book;
    if (ctx->cat_book.format == WR_FORMAT_UNKNOWN) {
        ctx->cat_book.format = (ctx->cat_book.format_str[0] == 't'
                                || ctx->cat_book.format_str[0] == 'T')
                             ? WR_FORMAT_TXT
                             : WR_FORMAT_EPUB;
    }

    wra_mutex_lock(&ctx->client_lock);
    wr_err_t rc = wr_store_load_catalog(ctx->client, &ctx->cat_book,
                                        append_cat_chapter_cb, ctx);
    if ((rc != WR_OK || ctx->cat_count == 0u) && wra_is_online(ctx)) {
        free_catalog_items(ctx);
        int64_t sk = 0;
        rc = wr_book_get_chapters(ctx->client, ctx->cat_book.book_id, 0,
                                  append_cat_chapter_cb, ctx, &sk);
        if (rc == WR_OK && ctx->cat_count > 0u) {
            size_t bsz = (size_t)ctx->cat_count * sizeof(wr_chapter_t);
            wr_chapter_t *flat = (wr_chapter_t *)wra_large_alloc(&ctx->host, bsz);
            if (flat != NULL) {
                for (uint32_t i = 0u; i < ctx->cat_count; i++) {
                    flat[i] = ctx->cat_items[i].ch;
                }
                (void)wr_store_save_catalog(ctx->client, &ctx->cat_book,
                                            flat, ctx->cat_count);
                wra_large_free(&ctx->host, flat);
            }
        }
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (ctx->cat_count == 0u) {
        return (rc == WR_ERR_NOMEM) ? IKB_ERR_NOMEM : IKB_ERR_NOT_FOUND;
    }

    const char *btitle = (ctx->cat_book.title[0] != '\0')
                       ? ctx->cat_book.title
                       : ctx->cat_book.book_id;
    snprintf(ctx->cat_heading, sizeof(ctx->cat_heading), "目录 · %s", btitle);
    refresh_catalog_badges(ctx);
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Background IO Worker & Request Coalescing Queue
 * ------------------------------------------------------------------------- */
static void push_completion_locked(wra_ctx_t *ctx, wra_comp_kind_t kind,
                                   const wra_job_slot_t *job, wr_err_t status) {
    if (ctx->comp_count >= WRA_COMP_RING_CAP) {
        /* Drop oldest completion if UI loop fell behind */
        ctx->comp_head = (ctx->comp_head + 1u) % WRA_COMP_RING_CAP;
        ctx->comp_count--;
    }
    uint32_t tail = (ctx->comp_head + ctx->comp_count) % WRA_COMP_RING_CAP;
    wra_completion_t *c = &ctx->comp_ring[tail];
    memset(c, 0, sizeof(*c));
    c->kind          = kind;
    c->host_doc_gen  = job->host_doc_gen;
    c->suspend_epoch = job->suspend_epoch;
    snprintf(c->account_vid, sizeof(c->account_vid), "%s", job->account_vid);
    snprintf(c->book_id, sizeof(c->book_id), "%s", job->book.book_id);
    c->version       = job->book.version;
    c->chapter_uid   = job->chapter_uid;
    c->status        = status;
    ctx->comp_count++;
}

typedef struct {
    wr_ikc_resolved_t res;
    wr_session_t      sess;
    wr_sync_record_t  disk_rec;
    wr_sync_record_t  sent_rec;
    wr_progress_t     observed;
} wra_worker_scratch_t;

static void wra_io_worker_fn(void *raw) {
    wra_job_slot_t *job = (wra_job_slot_t *)raw;
    if (job == NULL || job->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx = job->owner;

    wra_mutex_lock(&ctx->job_lock);
    bool abort_early = ctx->shutting_down || ctx->suspended
                    || (job->suspend_epoch != ctx->suspend_epoch);
    wra_job_kind_t kind = job->kind;
    uint32_t uid        = job->chapter_uid;
    wra_mutex_unlock(&ctx->job_lock);

    wr_err_t rc = WR_ERR_ABORTED;
    wra_comp_kind_t comp_kind = WRA_COMP_CHAPTER_READY;
    bool emit_comp = false;

    if (!abort_early) {
        wra_worker_scratch_t *ws = (wra_worker_scratch_t *)wra_fast_alloc(&ctx->host, sizeof(*ws));
        if (ws == NULL) {
            rc = WR_ERR_NOMEM;
        } else {
            memset(ws, 0, sizeof(*ws));
            wra_mutex_lock(&ctx->client_lock);

            bool account_ok = (ctx->client != NULL && wr_client_is_logged_in(ctx->client));
            if (account_ok && job->account_vid[0] != '\0') {
                wr_client_get_session(ctx->client, &ws->sess);
                account_ok = (strcmp(ws->sess.vid, job->account_vid) == 0);
            }

            if (!account_ok) {
                rc = WR_ERR_NOT_LOGGED_IN;
            } else if (kind == WRA_JOB_MATERIALIZE || kind == WRA_JOB_PREFETCH) {
                comp_kind = WRA_COMP_CHAPTER_READY;
                rc = wr_ikb_resolve_chapter(ctx->client, &job->book, (int32_t)uid, &ws->res);
                if (rc == WR_OK) {
                    if (wr_ikc_resolved_is_ready(&ws->res)) {
                        emit_comp = true;
                    } else if (ws->res.source != WR_IKC_MISSING) {
                        rc = wr_ikb_materialize_chapter(ctx->client, &job->book,
                                                        (int32_t)uid, &ws->res);
                        emit_comp = (rc == WR_OK && wr_ikc_resolved_is_ready(&ws->res));
                    } else if (wra_is_online(ctx)) {
                        rc = wr_raw_chapter_save(ctx->client, &job->book, &job->chapter);
                        if (rc == WR_OK) {
                            rc = wr_raw_chapter_unpack_to_ikc(ctx->client, &job->book,
                                                              (int32_t)uid);
                        }
                        if (rc == WR_OK) {
                            rc = wr_ikb_resolve_chapter(ctx->client, &job->book,
                                                        (int32_t)uid, &ws->res);
                            emit_comp = (rc == WR_OK && wr_ikc_resolved_is_ready(&ws->res));
                        }
                    } else {
                        rc = WR_ERR_HTTP;
                    }
                }
                if (!emit_comp
                    && (rc == WR_ERR_ARCHIVE || rc == WR_ERR_STORAGE
                        || rc == WR_ERR_CRYPTO || rc == WR_ERR_JSON)) {
                    comp_kind = WRA_COMP_CHAPTER_FAILED;
                    emit_comp = true;
                }
            } else if (kind == WRA_JOB_REPAIR_IMAGES) {
                comp_kind = WRA_COMP_CHAPTER_UPDATED;
                if (wra_is_online(ctx)) {
                    rc = wr_ikc_repair_missing_images(ctx->client, &job->book, &job->chapter);
                    emit_comp = (rc == WR_OK);
                } else {
                    rc = WR_ERR_HTTP;
                }
            } else if (kind == WRA_JOB_PUSH_SYNC) {
                comp_kind = WRA_COMP_SYNC_DONE;
                if (wra_is_online(ctx)
                    && wr_sync_load_record(ctx->client, job->book.book_id,
                                           job->book.version, &ws->sent_rec) == WR_OK
                    && ws->sent_rec.pending && !ws->sent_rec.blocked) {
                    wr_err_t sync_err = WR_OK;
                    wr_sync_outcome_t outc = wr_sync_once(ctx->client, &job->book,
                                                          &ws->sent_rec, NULL, NULL,
                                                          NULL, NULL,
                                                          &ws->observed, &sync_err);
                    rc = sync_err;
                    if (wr_sync_load_record(ctx->client, job->book.book_id,
                                            job->book.version, &ws->disk_rec) == WR_OK) {
                        if (wr_sync_reconcile(&ws->disk_rec, &ws->sent_rec,
                                              outc, &ws->observed)) {
                            (void)wr_sync_save_record(ctx->client, job->book.book_id,
                                                      job->book.version,
                                                      &ws->disk_rec, false);
                        }
                    }
                    emit_comp = (outc == WR_SYNC_CONFIRMED);
                } else {
                    rc = WR_OK;
                }
            }

            wra_mutex_unlock(&ctx->client_lock);
            wra_fast_free(&ctx->host, ws);
        }
    }

    bool should_wake = false;
    wra_mutex_lock(&ctx->job_lock);
    if (rc == WR_OK) {
        ctx->stats.jobs_completed++;
    } else if (!abort_early) {
        ctx->stats.jobs_failed++;
    }
    if (!ctx->shutting_down && !ctx->suspended
        && job->suspend_epoch == ctx->suspend_epoch && emit_comp) {
        push_completion_locked(ctx, comp_kind, job, rc);
        should_wake = true;
    }
    job->in_use = false;
    if (ctx->inflight_jobs > 0u) {
        ctx->inflight_jobs--;
    }
    ctx->stats.inflight_jobs = ctx->inflight_jobs;
    wra_mutex_unlock(&ctx->job_lock);

    if (should_wake && ctx->host.pal != NULL && ctx->host.pal->input.wake_ui != NULL) {
        ctx->host.pal->input.wake_ui(ctx->host.pal->input.ctx);
    }
}

static bool jobs_can_coalesce(wra_job_kind_t existing, wra_job_kind_t incoming) {
    if (existing == incoming) {
        return true;
    }
    if ((existing == WRA_JOB_MATERIALIZE || existing == WRA_JOB_PREFETCH)
        && (incoming == WRA_JOB_MATERIALIZE || incoming == WRA_JOB_PREFETCH)) {
        return true;
    }
    return false;
}

static void submit_provider_job(wra_ctx_t *ctx, wra_job_kind_t kind,
                                uint64_t host_doc_gen, const char *account_vid,
                                const wr_book_t *book, const wr_chapter_t *chapter,
                                uint32_t chapter_uid) {
    if (ctx == NULL || book == NULL || book->book_id[0] == '\0') {
        return;
    }

    wra_mutex_lock(&ctx->job_lock);
    if (ctx->suspended || ctx->shutting_down) {
        wra_mutex_unlock(&ctx->job_lock);
        return;
    }

    const char *vid = (account_vid != NULL) ? account_vid : "";
    for (uint32_t i = 0u; i < WRA_MAX_JOBS; i++) {
        wra_job_slot_t *sl = &ctx->jobs[i];
        if (!sl->in_use) {
            continue;
        }
        bool same_uid = (kind == WRA_JOB_PUSH_SYNC) || (sl->chapter_uid == chapter_uid);
        if (same_uid
            && jobs_can_coalesce(sl->kind, kind)
            && sl->book.version == book->version
            && strcmp(sl->account_vid, vid) == 0
            && strcmp(sl->book.book_id, book->book_id) == 0) {
            if (kind == WRA_JOB_MATERIALIZE && sl->kind == WRA_JOB_PREFETCH) {
                sl->kind = WRA_JOB_MATERIALIZE;
            }
            if (host_doc_gen != 0ull) {
                sl->host_doc_gen = host_doc_gen;
            }
            ctx->stats.jobs_coalesced++;
            wra_mutex_unlock(&ctx->job_lock);
            return;
        }
    }

    wra_job_slot_t *free_sl = NULL;
    for (uint32_t i = 0u; i < WRA_MAX_JOBS; i++) {
        if (!ctx->jobs[i].in_use) {
            free_sl = &ctx->jobs[i];
            break;
        }
    }
    if (free_sl == NULL) {
        wra_mutex_unlock(&ctx->job_lock);
        return;
    }

    memset(free_sl, 0, sizeof(*free_sl));
    free_sl->owner         = ctx;
    free_sl->in_use        = true;
    free_sl->kind          = kind;
    free_sl->host_doc_gen  = host_doc_gen;
    free_sl->suspend_epoch = ctx->suspend_epoch;
    snprintf(free_sl->account_vid, sizeof(free_sl->account_vid), "%s", vid);
    free_sl->book          = *book;
    if (chapter != NULL) {
        free_sl->chapter = *chapter;
    } else {
        free_sl->chapter.chapter_uid = (int32_t)chapter_uid;
        free_sl->chapter.chapter_idx = 1;
    }
    free_sl->chapter_uid = chapter_uid;

    ctx->inflight_jobs++;
    ctx->stats.inflight_jobs = ctx->inflight_jobs;
    ctx->stats.jobs_submitted++;
    wra_mutex_unlock(&ctx->job_lock);

    if (ctx->host.pal != NULL && ctx->host.pal->task.submit_io != NULL) {
        if (ctx->host.pal->task.submit_io(ctx->host.pal->task.ctx,
                                          wra_io_worker_fn, free_sl) != IKB_OK) {
            wra_mutex_lock(&ctx->job_lock);
            free_sl->in_use = false;
            if (ctx->inflight_jobs > 0u) {
                ctx->inflight_jobs--;
            }
            ctx->stats.inflight_jobs = ctx->inflight_jobs;
            wra_mutex_unlock(&ctx->job_lock);
        }
    } else {
        wra_io_worker_fn(free_sl);
    }
}

/* -------------------------------------------------------------------------
 * Active & Retired Reader Document Lifecycle & `ibr_doc_hooks_t` Callbacks
 *
 * Per `docs/reader-integration.md` §5: each open document gets its own
 * heap-allocated `wra_doc_t` (`reader.doc_ctx = doc`). When the provider
 * switches away from an open document before `ibr_shell` closes its
 * `rd_session_t`, the document is invalidated (`detached = true`,
 * `host_doc_gen = 0`) and moved to `ctx->retired_docs` so its
 * `rd_source_weread_t` stays valid until `doc_on_close(doc)` fires.
 * ------------------------------------------------------------------------- */
static void destroy_doc_instance(wra_ctx_t *ctx, wra_doc_t *doc) {
    if (ctx == NULL || doc == NULL) {
        return;
    }
    if (doc->src != NULL) {
        rd_source_weread_destroy(doc->src);
        doc->src = NULL;
    }
    memset(&doc->rd_src, 0, sizeof(doc->rd_src));
    wra_fast_free(&ctx->host, doc);
}

static bool unlink_retired_doc(wra_ctx_t *ctx, wra_doc_t *doc) {
    if (ctx == NULL || doc == NULL) {
        return false;
    }
    wra_doc_t **pp = &ctx->retired_docs;
    while (*pp != NULL) {
        if (*pp == doc) {
            *pp = doc->next_retired;
            doc->next_retired = NULL;
            return true;
        }
        pp = &(*pp)->next_retired;
    }
    return false;
}

static void detach_active_doc(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->active_doc == NULL) {
        return;
    }
    wra_doc_t *old    = ctx->active_doc;
    ctx->active_doc   = NULL;
    old->detached     = true;
    old->host_doc_gen = 0ull;

    if (!old->shell_opened || old->shell_closed) {
        destroy_doc_instance(ctx, old);
    } else {
        old->next_retired = ctx->retired_docs;
        ctx->retired_docs = old;
    }
}

static void detach_client_from_all_docs(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (ctx->active_doc != NULL && ctx->active_doc->src != NULL) {
        rd_source_weread_detach_client(ctx->active_doc->src);
    }
    for (wra_doc_t *d = ctx->retired_docs; d != NULL; d = d->next_retired) {
        if (d->src != NULL) {
            rd_source_weread_detach_client(d->src);
        }
    }
}

static void destroy_all_docs_for_shutdown(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (ctx->active_doc != NULL) {
        wra_doc_t *act    = ctx->active_doc;
        ctx->active_doc   = NULL;
        act->detached     = true;
        act->host_doc_gen = 0ull;
        destroy_doc_instance(ctx, act);
    }
    while (ctx->retired_docs != NULL) {
        wra_doc_t *ret    = ctx->retired_docs;
        ctx->retired_docs = ret->next_retired;
        ret->next_retired = NULL;
        destroy_doc_instance(ctx, ret);
    }
}

static void doc_on_opened(void *doc_ctx, uint64_t doc_generation) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->detached || doc->owner == NULL) {
        return;
    }
    doc->shell_opened = true;
    doc->host_doc_gen = doc_generation;
    doc->cur_uid      = doc->initial_pos.chapter_uid;
}

static void doc_on_position_changed(void *doc_ctx, uint32_t chapter_index,
                                    rd_position_t pos, uint32_t page_index,
                                    uint32_t page_count, uint32_t reading_delta_sec) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->detached || doc->host_doc_gen == 0ull || doc->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx = doc->owner;
    if (ctx->active_doc != doc || ctx->client == NULL) {
        return;
    }
    if (ctx->host.active_doc_generation != NULL) {
        uint64_t live_gen = ctx->host.active_doc_generation(ctx->host.host_ctx);
        if (live_gen == 0ull || live_gen != doc->host_doc_gen) {
            return;
        }
    }

    if (doc->cur_uid != pos.chapter_uid) {
        doc->repaired_uid = UINT32_MAX;
    }
    doc->cur_uid  = pos.chapter_uid;
    doc->last_pos = pos;

    uint32_t ch_total = rd_source_weread_count(doc->src);
    if (ch_total == 0u) {
        return;
    }
    uint32_t safe_ch   = (chapter_index < ch_total) ? (chapter_index + 1u) : ch_total;
    uint32_t safe_pcnt = (page_count > 0u) ? page_count : 1u;
    uint32_t safe_page = (page_index < safe_pcnt) ? (page_index + 1u) : safe_pcnt;

    const wr_chapter_t *ch_meta = rd_source_weread_chapter_at(doc->src, chapter_index);
    int32_t ch_idx_1 = (ch_meta != NULL && ch_meta->chapter_idx > 0)
                     ? ch_meta->chapter_idx
                     : (int32_t)safe_ch;

    int64_t now_sec = wra_hal_now_ms(ctx) / 1000LL;
    if (now_sec <= 0) {
        now_sec = 1735600000LL;
    }

    int32_t units = -1;
    wra_mutex_lock(&ctx->client_lock);
    wr_client_get_session(ctx->client, &ctx->ui_sess);
    bool same_acc = (strcmp(ctx->ui_sess.vid, doc->account_vid) == 0);
    if (same_acc) {
        if (wr_ikb_chapter_utf8_to_utf16(ctx->client, &doc->book,
                                         (int32_t)pos.chapter_uid,
                                         pos.text_offset, &units) != WR_OK) {
            units = -1;
        }

        memset(&ctx->ui_sync_rec, 0, sizeof(ctx->ui_sync_rec));
        ctx->ui_sync_rec.local.uid      = (int32_t)pos.chapter_uid;
        ctx->ui_sync_rec.local.offset   = (pos.text_offset < WR_SYNC_MAX_TEXT_BYTES)
                                        ? pos.text_offset
                                        : (WR_SYNC_MAX_TEXT_BYTES - 1u);
        ctx->ui_sync_rec.local.chapter  = safe_ch;
        ctx->ui_sync_rec.local.chapters = ch_total;
        ctx->ui_sync_rec.local.page     = safe_page;
        ctx->ui_sync_rec.local.pages    = safe_pcnt;
        ctx->ui_sync_rec.local.sequence = 1u;
        ctx->ui_sync_rec.local.updated  = now_sec;

        int32_t ch_pct = (int32_t)((safe_page * 100u) / safe_pcnt);
        if (ch_pct < 0) ch_pct = 0;
        if (ch_pct > 100) ch_pct = 100;
        int32_t bk_pct = (int32_t)(((safe_ch - 1u) * 100u + (uint32_t)ch_pct) / ch_total);
        if (bk_pct < 0) bk_pct = 0;
        if (bk_pct > 100) bk_pct = 100;

        if (units >= 0 && (uint32_t)units <= ctx->ui_sync_rec.local.offset) {
            ctx->ui_sync_rec.units            = units;
            ctx->ui_sync_rec.chapter_idx      = ch_idx_1;
            ctx->ui_sync_rec.chapter_progress = ch_pct;
            ctx->ui_sync_rec.book_progress    = bk_pct;
            ctx->ui_sync_rec.reading_time     = (reading_delta_sec > (uint32_t)WR_SYNC_MAX_READING_TIME)
                                              ? WR_SYNC_MAX_READING_TIME
                                              : (int32_t)reading_delta_sec;
            ctx->ui_sync_rec.pending          = true;
            ctx->ui_sync_rec.blocked          = false;
            ctx->ui_sync_rec.known            = false;
            (void)wr_sync_queue_local(ctx->client, doc->book.book_id,
                                      doc->book.version,
                                      &ctx->ui_sync_rec, &ctx->ui_sync_rec);
        } else {
            (void)wr_sync_save_position(ctx->client, doc->book.book_id,
                                        doc->book.version,
                                        &ctx->ui_sync_rec.local);
        }
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (same_acc && doc->shelf_idx < ctx->shelf_count
        && strcmp(ctx->shelf[doc->shelf_idx].book.book_id, doc->book.book_id) == 0) {
        wra_shelf_item_t *sit = &ctx->shelf[doc->shelf_idx];
        sit->local_pos        = ctx->ui_sync_rec.local;
        sit->has_local_pos    = true;
        sit->recency_ts       = now_sec;
    }
}

static void doc_on_missing_chapter(void *doc_ctx, uint32_t chapter_index,
                                   uint32_t chapter_uid) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->detached || doc->host_doc_gen == 0ull
        || doc->src == NULL || doc->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx = doc->owner;
    if (ctx->active_doc != doc) {
        return;
    }
    doc->cur_uid = chapter_uid;
    /* Do not repeatedly re-download a chapter with a concrete corrupt/IO error */
    if (rd_source_weread_chapter_error(doc->src, chapter_uid) != IKB_OK) {
        return;
    }
    const wr_chapter_t *ch = rd_source_weread_chapter_at(doc->src, chapter_index);
    if (ch == NULL) {
        ch = rd_source_weread_find_uid(doc->src, chapter_uid, NULL);
    }
    submit_provider_job(ctx, WRA_JOB_MATERIALIZE, doc->host_doc_gen,
                        doc->account_vid, &doc->book, ch, chapter_uid);
}

static void doc_on_prefetch_next(void *doc_ctx, uint32_t next_chapter_index,
                                 uint32_t next_chapter_uid) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->detached || doc->host_doc_gen == 0ull
        || doc->src == NULL || doc->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx = doc->owner;
    if (ctx->active_doc != doc) {
        return;
    }
    if (rd_source_weread_chapter_error(doc->src, next_chapter_uid) != IKB_OK) {
        return;
    }
    if (doc->rd_src.chapter_meta != NULL) {
        rd_chapter_meta_t nmeta;
        if (doc->rd_src.chapter_meta(doc->rd_src.ctx, next_chapter_index, &nmeta) == IKB_OK
            && !nmeta.missing) {
            return; /* Already materialized locally -> zero background IO churn */
        }
    }
    const wr_chapter_t *ch = rd_source_weread_chapter_at(doc->src, next_chapter_index);
    if (ch == NULL) {
        ch = rd_source_weread_find_uid(doc->src, next_chapter_uid, NULL);
    }
    submit_provider_job(ctx, WRA_JOB_PREFETCH, doc->host_doc_gen,
                        doc->account_vid, &doc->book, ch, next_chapter_uid);
}

static void doc_on_chapter_opened(void *doc_ctx, uint32_t chapter_uid,
                                  uint16_t ikc_flags) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->detached || doc->host_doc_gen == 0ull
        || doc->src == NULL || doc->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx = doc->owner;
    if (ctx->active_doc != doc) {
        return;
    }
    if (doc->cur_uid != chapter_uid) {
        doc->repaired_uid = UINT32_MAX;
    }
    doc->cur_uid = chapter_uid;

    if ((ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u
        && wra_is_online(ctx)
        && doc->repaired_uid != chapter_uid) {
        doc->repaired_uid = chapter_uid;
        const wr_chapter_t *ch = rd_source_weread_find_uid(doc->src, chapter_uid, NULL);
        submit_provider_job(ctx, WRA_JOB_REPAIR_IMAGES, doc->host_doc_gen,
                            doc->account_vid, &doc->book, ch, chapter_uid);
    }
}

static void doc_on_close(void *doc_ctx) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx    = doc->owner;
    doc->shell_closed = true;
    doc->host_doc_gen = 0ull;

    if (ctx->active_doc == doc) {
        ctx->active_doc = NULL;
        doc->detached   = true;

        bool push_sync = (ctx->screen == WRA_SCREEN_READER)
                      && wra_is_online(ctx)
                      && (ctx->http_backend != NULL);
        if (push_sync) {
            submit_provider_job(ctx, WRA_JOB_PUSH_SYNC, 0ull,
                                doc->account_vid, &doc->book, NULL, 0u);
        }
        if (ctx->screen == WRA_SCREEN_READER) {
            if (doc->shelf_idx < ctx->shelf_count && ctx->client != NULL) {
                wra_mutex_lock(&ctx->client_lock);
                refresh_shelf_item_Presentation(ctx, &ctx->shelf[doc->shelf_idx]);
                wra_mutex_unlock(&ctx->client_lock);
            }
            ctx->screen = WRA_SCREEN_SHELF;
            update_shelf_status_text(ctx);
        }
    } else {
        (void)unlink_retired_doc(ctx, doc);
    }

    destroy_doc_instance(ctx, doc);
}

static const ibr_doc_hooks_t k_wra_doc_hooks = {
    doc_on_opened,
    doc_on_position_changed,
    doc_on_missing_chapter,
    doc_on_prefetch_next,
    doc_on_chapter_opened,
    doc_on_close
};

static ikb_err_t open_shelf_book(wra_ctx_t *ctx, uint32_t shelf_idx,
                                 bool explicit_pos, rd_position_t target_pos) {
    if (ctx == NULL || ctx->client == NULL || shelf_idx >= ctx->shelf_count) {
        return IKB_ERR_NOT_FOUND;
    }

    detach_active_doc(ctx);

    ikb_err_t err = load_catalog_for_shelf_book(ctx, shelf_idx);
    if (err != IKB_OK) {
        return err;
    }

    wra_doc_t *doc = (wra_doc_t *)wra_fast_alloc(&ctx->host, sizeof(*doc));
    if (doc == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(doc, 0, sizeof(*doc));

    size_t cat_bytes  = (size_t)ctx->cat_count * sizeof(wr_chapter_t);
    size_t meta_bytes = (size_t)ctx->cat_count * sizeof(rd_chapter_meta_t);
    wr_chapter_t *snap = (wr_chapter_t *)wra_large_alloc(&ctx->host, cat_bytes);
    rd_chapter_meta_t *init_metas = (rd_chapter_meta_t *)wra_large_alloc(&ctx->host, meta_bytes);
    if (snap == NULL || init_metas == NULL) {
        wra_large_free(&ctx->host, snap);
        wra_large_free(&ctx->host, init_metas);
        wra_fast_free(&ctx->host, doc);
        return IKB_ERR_NOMEM;
    }
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        const wra_cat_item_t *cit = &ctx->cat_items[i];
        snap[i] = cit->ch;
        memset(&init_metas[i], 0, sizeof(init_metas[i]));
        init_metas[i].chapter_uid   = (uint32_t)cit->ch.chapter_uid;
        init_metas[i].text_raw_size = cit->text_raw_size;
        init_metas[i].flags         = cit->ikc_flags;
        init_metas[i].missing       = !(cit->src_state == WR_IKC_SRC_IKC
                                        || cit->src_state == WR_IKC_SRC_BOOK_IKB);
    }

    wra_mutex_lock(&ctx->client_lock);
    wr_client_get_session(ctx->client, &ctx->ui_sess);
    wra_mutex_unlock(&ctx->client_lock);

    rd_source_weread_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.pal           = ctx->host.pal;
    scfg.client        = ctx->client;
    scfg.account_vid   = ctx->ui_sess.vid;
    scfg.book          = &ctx->cat_book;
    scfg.chapters      = snap;
    scfg.initial_metas = init_metas;
    scfg.chapter_count = ctx->cat_count;
    scfg.lock_client   = wra_lock_client_cb;
    scfg.unlock_client = wra_unlock_client_cb;
    scfg.lock_ctx      = ctx;

    err = rd_source_weread_create(&doc->src, &scfg, &doc->rd_src);
    wra_large_free(&ctx->host, init_metas);
    wra_large_free(&ctx->host, snap);
    if (err != IKB_OK) {
        wra_fast_free(&ctx->host, doc);
        return err;
    }

    /* Seed known corrupt/unreadable chapter errors so prefetch/missing hooks
     * never queue doomed background jobs against damaged archives on disk. */
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        if (ctx->cat_items[i].corrupt && ctx->cat_items[i].init_err != IKB_OK) {
            rd_source_weread_set_chapter_error(doc->src,
                                               (uint32_t)ctx->cat_items[i].ch.chapter_uid,
                                               ctx->cat_items[i].init_err);
        }
    }

    rd_position_t init_pos;
    init_pos.chapter_uid = (uint32_t)ctx->cat_items[0].ch.chapter_uid;
    init_pos.text_offset = 0u;
    uint32_t pend_u16_uid = 0u;
    int32_t  pend_u16     = -1;

    if (explicit_pos) {
        init_pos = target_pos;
    } else {
        memset(&ctx->ui_lpos, 0, sizeof(ctx->ui_lpos));
        memset(&ctx->ui_cprog, 0, sizeof(ctx->ui_cprog));
        bool has_cloud = wr_sync_shelf_cloud_hint(&ctx->cat_book, &ctx->ui_cprog);

        wra_mutex_lock(&ctx->client_lock);
        bool has_local = (wr_sync_load_position(ctx->client, ctx->cat_book.book_id,
                                                ctx->cat_book.version, &ctx->ui_lpos) == WR_OK
                          && ctx->ui_lpos.uid >= 0);
        int32_t local_units = -1;
        if (has_local) {
            if (wr_sync_load_record(ctx->client, ctx->cat_book.book_id,
                                    ctx->cat_book.version, &ctx->ui_sync_rec) == WR_OK
                && wr_sync_same_anchor(&ctx->ui_sync_rec.local, &ctx->ui_lpos)) {
                local_units = ctx->ui_sync_rec.units;
            } else if (wr_ikb_chapter_utf8_to_utf16(ctx->client, &ctx->cat_book,
                                                    ctx->ui_lpos.uid, ctx->ui_lpos.offset,
                                                    &local_units) != WR_OK) {
                local_units = -1;
            }
        }

        if (has_cloud && wr_sync_cloud_is_newer(&ctx->ui_cprog,
                                                has_local ? &ctx->ui_lpos : NULL,
                                                local_units)) {
            init_pos.chapter_uid = (uint32_t)ctx->ui_cprog.chapter_uid;
            init_pos.text_offset = 0u;
            if (ctx->ui_cprog.chapter_offset > 0) {
                uint32_t u8 = 0u;
                if (wr_ikb_chapter_utf16_to_utf8(ctx->client, &ctx->cat_book,
                                                 ctx->ui_cprog.chapter_uid,
                                                 ctx->ui_cprog.chapter_offset,
                                                 &u8) == WR_OK) {
                    init_pos.text_offset = u8;
                } else {
                    pend_u16_uid = (uint32_t)ctx->ui_cprog.chapter_uid;
                    pend_u16     = ctx->ui_cprog.chapter_offset;
                }
            }
        } else if (has_local) {
            init_pos.chapter_uid = (uint32_t)ctx->ui_lpos.uid;
            init_pos.text_offset = ctx->ui_lpos.offset;
        }
        wra_mutex_unlock(&ctx->client_lock);
    }

    doc->owner               = ctx;
    doc->shelf_idx           = shelf_idx;
    snprintf(doc->account_vid, sizeof(doc->account_vid), "%s", ctx->ui_sess.vid);
    doc->book                = ctx->cat_book;
    doc->initial_pos         = init_pos;
    doc->last_pos            = init_pos;
    doc->prov_doc_token      = ++ctx->next_prov_token;
    doc->cur_uid             = init_pos.chapter_uid;
    doc->repaired_uid        = UINT32_MAX;
    doc->pending_utf16_uid   = pend_u16_uid;
    doc->pending_utf16_units = pend_u16;

    ctx->selected_shelf_idx = shelf_idx;
    ctx->active_doc         = doc;
    ctx->screen             = WRA_SCREEN_READER;
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * `ibr_provider_t` VTable Methods
 * ------------------------------------------------------------------------- */
static bool wra_get_shelf_item(void *raw_ctx, uint32_t item_idx, ibr_list_item_t *out_item) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL || out_item == NULL || item_idx >= ctx->shelf_count) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));
    wra_shelf_item_t *it = &ctx->shelf[item_idx];

    if (!it->cover_tried && !ctx->suspended && it->cover_key[0] != '\0'
        && ctx->client != NULL && ctx->host.pal != NULL
        && ctx->host.pal->image_decoder.decode != NULL) {
        it->cover_tried = true;
        wra_blob_buf_t blob;
        memset(&blob, 0, sizeof(blob));
        blob.host = &ctx->host;
        wra_mutex_lock(&ctx->client_lock);
        wr_err_t rc = wr_image_read(ctx->client, it->cover_key, on_image_blob_chunk, &blob);
        wra_mutex_unlock(&ctx->client_lock);
        if (rc == WR_OK && !blob.oom && blob.data != NULL && blob.len >= 16u) {
            decode_blob_to_scaled_l8(ctx, blob.data, blob.len,
                                     WRA_COVER_MAX_W, WRA_COVER_MAX_H, &it->cover);
        }
        wra_large_free(&ctx->host, blob.data);
    }

    out_item->title        = (it->book.title[0] != '\0') ? it->book.title : it->book.book_id;
    out_item->subtitle     = it->subtitle_buf;
    out_item->meta_right   = it->meta_buf;
    out_item->badge        = it->badge_str;
    out_item->indent_level = 0u;
    out_item->cover        = (it->cover.pixels != NULL) ? &it->cover : NULL;
    return true;
}

static bool wra_get_catalog_item(void *raw_ctx, uint32_t item_idx, ibr_list_item_t *out_item) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL || out_item == NULL || item_idx >= ctx->cat_count) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));
    const wra_cat_item_t *it = &ctx->cat_items[item_idx];
    out_item->title        = (it->ch.title[0] != '\0') ? it->ch.title : it->meta_buf;
    out_item->meta_right   = it->meta_buf;
    out_item->badge        = it->badge_str;
    out_item->indent_level = it->indent;
    return true;
}

static ikb_err_t wra_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL || host == NULL || host->pal == NULL
        || host->pal->fast_alloc.alloc == NULL || host->pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_ctx = NULL;

    wra_ctx_t *ctx = (wra_ctx_t *)wra_fast_alloc(host, sizeof(*ctx));
    if (ctx == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->host          = *host;
    ctx->suspend_epoch = 1ull;
    ctx->screen        = WRA_SCREEN_AUTH_MODAL;
    snprintf(ctx->modal_body, sizeof(ctx->modal_body),
             "%s", "使用手机微信扫码同步书架与阅读进度");

    if (!wra_mutex_init(&ctx->client_lock)) {
        wra_fast_free(host, ctx);
        return IKB_ERR_NOMEM;
    }
    if (!wra_mutex_init(&ctx->job_lock)) {
        wra_mutex_destroy(&ctx->client_lock);
        wra_fast_free(host, ctx);
        return IKB_ERR_NOMEM;
    }

    if (host->books_dir != NULL && host->books_dir[0] != '\0') {
        snprintf(ctx->books_dir, sizeof(ctx->books_dir), "%s", host->books_dir);
    }
    if (host->cache_dir != NULL && host->cache_dir[0] != '\0') {
        snprintf(ctx->cache_dir, sizeof(ctx->cache_dir), "%s", host->cache_dir);
        (void)wr_store_ensure_dir(ctx->cache_dir);
        if (host->pal->fs.recover_dir != NULL) {
            (void)host->pal->fs.recover_dir(host->pal->fs.ctx, ctx->cache_dir);
        } else {
            (void)wr_ikb_recover_atomic_files(ctx->cache_dir);
        }
        int kn = snprintf(ctx->kv_path, sizeof(ctx->kv_path), "%s/session.kv", ctx->cache_dir);
        if (kn <= 0 || (size_t)kn >= sizeof(ctx->kv_path)) {
            ctx->kv_path[0] = '\0';
        }
    }

    ctx->http_backend = g_http_backend;
    if (ctx->http_backend != NULL && ctx->http_backend->create_ctx != NULL) {
        ctx->http_backend_ctx = ctx->http_backend->create_ctx();
    }

    ctx->builtin_hal.ctx          = ctx;
    ctx->builtin_hal.http_request = wra_hal_http_request;
    ctx->builtin_hal.kv_get       = wra_hal_kv_get;
    ctx->builtin_hal.kv_set       = wra_hal_kv_set;
    ctx->builtin_hal.kv_del       = wra_hal_kv_del;
    ctx->builtin_hal.now_ms       = wra_hal_now_ms;
    ctx->builtin_hal.random_bytes = wra_hal_random_bytes;

    ctx->client = wr_client_create(&ctx->builtin_hal, NULL);
    if (ctx->client == NULL) {
        if (ctx->http_backend != NULL && ctx->http_backend->destroy_ctx != NULL
            && ctx->http_backend_ctx != NULL) {
            ctx->http_backend->destroy_ctx(ctx->http_backend_ctx);
        }
        wra_mutex_destroy(&ctx->job_lock);
        wra_mutex_destroy(&ctx->client_lock);
        wra_fast_free(host, ctx);
        return IKB_ERR_NOMEM;
    }
    ctx->owns_client = true;

    if (ctx->cache_dir[0] != '\0') {
        (void)wr_client_set_cache_dir(ctx->client, ctx->cache_dir);
        auto_restore_offline_account(ctx);
        if (wr_client_is_logged_in(ctx->client)) {
            wr_client_set_metadata_max_age(ctx->client,
                                           wra_is_online(ctx) ? 300000u : UINT32_MAX);
            reload_shelf_from_disk(ctx);
            ctx->screen = WRA_SCREEN_SHELF;
        }
    }

    *out_ctx = ctx;
    return IKB_OK;
}

static void wra_suspend(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    wra_mutex_lock(&ctx->job_lock);
    ctx->suspended = true;
    ctx->suspend_epoch++;
    ctx->comp_head  = 0u;
    ctx->comp_count = 0u;
    wra_mutex_unlock(&ctx->job_lock);

    wra_set_backend_cancelled(ctx, true);
    wra_wait_pal_idle(ctx);
}

static void wra_resume(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    wra_set_backend_cancelled(ctx, false);

    wra_mutex_lock(&ctx->job_lock);
    ctx->suspended = false;
    wra_mutex_unlock(&ctx->job_lock);
}

static void wra_shutdown(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }

    wra_mutex_lock(&ctx->job_lock);
    ctx->shutting_down = true;
    ctx->suspended     = true;
    ctx->suspend_epoch++;
    ctx->comp_head     = 0u;
    ctx->comp_count    = 0u;
    wra_mutex_unlock(&ctx->job_lock);

    wra_set_backend_cancelled(ctx, true);
    wra_wait_pal_idle(ctx);
    destroy_all_docs_for_shutdown(ctx);

    free_catalog_items(ctx);
    free_shelf_items(ctx);
    wra_large_free(&ctx->host, ctx->qr_bmp.pixels);

    if (ctx->client != NULL && ctx->owns_client) {
        wr_client_destroy(ctx->client);
        ctx->client = NULL;
    }
    if (ctx->http_backend != NULL && ctx->http_backend->destroy_ctx != NULL
        && ctx->http_backend_ctx != NULL) {
        ctx->http_backend->destroy_ctx(ctx->http_backend_ctx);
        ctx->http_backend_ctx = NULL;
    }

    wra_mutex_destroy(&ctx->job_lock);
    wra_mutex_destroy(&ctx->client_lock);

    ibr_host_t host = ctx->host;
    wra_fast_free(&host, ctx);
}

static ikb_err_t wra_describe_view(void *raw_ctx, ibr_view_desc_t *out_view) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL || out_view == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    memset(out_view, 0, sizeof(*out_view));

    bool logged_in = wra_client_logged_in_locked(ctx);
    if (!logged_in && ctx->screen == WRA_SCREEN_AUTH_MODAL) {
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = "微信读书";
        out_view->modal.body              = ctx->modal_body;
        out_view->modal.center_image      = (ctx->qr_bmp.pixels != NULL) ? &ctx->qr_bmp : NULL;
        out_view->modal.progress_permille = -1;
        out_view->modal.buttons           = k_auth_buttons;
        out_view->modal.button_count      = (uint8_t)(sizeof(k_auth_buttons) / sizeof(k_auth_buttons[0]));
        return IKB_OK;
    }

    if (ctx->screen == WRA_SCREEN_READER && ctx->active_doc != NULL && ctx->active_doc->src != NULL) {
        wra_doc_t *doc = ctx->active_doc;
        out_view->kind                     = IBR_VIEW_READER;
        out_view->reader.source            = doc->rd_src;
        out_view->reader.initial_pos       = doc->initial_pos;
        out_view->reader.book_title        = (doc->book.title[0] != '\0')
                                           ? doc->book.title
                                           : doc->book.book_id;
        out_view->reader.hooks             = &k_wra_doc_hooks;
        out_view->reader.doc_ctx           = doc;
        out_view->reader.doc_generation    = doc->prov_doc_token;
        out_view->reader.menu_actions      = k_reader_menu;
        out_view->reader.menu_action_count = (uint8_t)(sizeof(k_reader_menu) / sizeof(k_reader_menu[0]));
        return IKB_OK;
    }

    if (ctx->screen == WRA_SCREEN_CATALOG) {
        out_view->kind                 = IBR_VIEW_LIST;
        out_view->list.heading         = (ctx->cat_heading[0] != '\0') ? ctx->cat_heading : "书籍目录";
        out_view->list.status_text     = ctx->status_buf;
        out_view->list.item_count      = ctx->cat_count;
        out_view->list.with_covers     = false;
        out_view->list.get_item        = wra_get_catalog_item;
        out_view->list.toolbar_actions = k_catalog_toolbar;
        out_view->list.toolbar_count   = (uint8_t)(sizeof(k_catalog_toolbar) / sizeof(k_catalog_toolbar[0]));
        return IKB_OK;
    }

    if (ctx->screen == WRA_SCREEN_CACHE_BOOKS) {
        out_view->kind                 = IBR_VIEW_LIST;
        out_view->list.heading         = "离线缓存管理 · 选择书籍";
        out_view->list.status_text     = ctx->status_buf;
        out_view->list.item_count      = ctx->shelf_count;
        out_view->list.with_covers     = true;
        out_view->list.get_item        = wra_get_shelf_item;
        out_view->list.toolbar_actions = NULL;
        out_view->list.toolbar_count   = 0u;
        return IKB_OK;
    }

    if (ctx->status_buf[0] == '\0') {
        update_shelf_status_text(ctx);
    }
    out_view->kind                 = IBR_VIEW_LIST;
    out_view->list.heading         = "微信读书 · 书架";
    out_view->list.status_text     = ctx->status_buf;
    out_view->list.item_count      = ctx->shelf_count;
    out_view->list.with_covers     = true;
    out_view->list.get_item        = wra_get_shelf_item;
    out_view->list.toolbar_actions = k_shelf_toolbar;
    out_view->list.toolbar_count   = (uint8_t)(sizeof(k_shelf_toolbar) / sizeof(k_shelf_toolbar[0]));
    return IKB_OK;
}

static ikb_err_t wra_on_select_item(void *raw_ctx, uint32_t item_idx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    if (ctx->screen == WRA_SCREEN_CACHE_BOOKS) {
        if (item_idx >= ctx->shelf_count) {
            return IKB_ERR_NOT_FOUND;
        }
        ctx->selected_shelf_idx = item_idx;
        ctx->cat_from_reader    = false;
        ikb_err_t err = load_catalog_for_shelf_book(ctx, item_idx);
        if (err == IKB_OK) {
            ctx->screen = WRA_SCREEN_CATALOG;
        }
        return err;
    }

    if (ctx->screen == WRA_SCREEN_CATALOG) {
        if (item_idx >= ctx->cat_count) {
            return IKB_ERR_NOT_FOUND;
        }
        rd_position_t pos;
        pos.chapter_uid = (uint32_t)ctx->cat_items[item_idx].ch.chapter_uid;
        pos.text_offset = 0u;
        return open_shelf_book(ctx, ctx->cat_shelf_idx, true, pos);
    }

    if (item_idx >= ctx->shelf_count) {
        return IKB_ERR_NOT_FOUND;
    }
    rd_position_t dummy = { 0u, 0u };
    return open_shelf_book(ctx, item_idx, false, dummy);
}

static bool resolve_action_target_book(wra_ctx_t *ctx, uint32_t *out_shelf_idx) {
    if (ctx->screen == WRA_SCREEN_CATALOG && ctx->cat_book.book_id[0] != '\0') {
        ctx->ui_book   = ctx->cat_book;
        *out_shelf_idx = ctx->cat_shelf_idx;
        return true;
    }
    if (ctx->active_doc != NULL && ctx->active_doc->book.book_id[0] != '\0') {
        ctx->ui_book   = ctx->active_doc->book;
        *out_shelf_idx = ctx->active_doc->shelf_idx;
        return true;
    }
    if (ctx->shelf_count > 0u) {
        uint32_t idx = (ctx->selected_shelf_idx < ctx->shelf_count)
                     ? ctx->selected_shelf_idx
                     : 0u;
        ctx->ui_book   = ctx->shelf[idx].book;
        *out_shelf_idx = idx;
        return true;
    }
    return false;
}

static ikb_err_t handle_merge_or_export_ikb(wra_ctx_t *ctx, bool is_export) {
    uint32_t sidx = 0u;
    if (ctx->client == NULL || !resolve_action_target_book(ctx, &sidx)) {
        ctx->stats.last_action_err = IKB_ERR_NOT_FOUND;
        return IKB_ERR_NOT_FOUND;
    }

    char target_book_id[WR_MAX_BOOK_ID_LEN];
    wra_copy_str(target_book_id, sizeof(target_book_id), ctx->ui_book.book_id);
    int32_t target_ver = ctx->ui_book.version;

    wr_err_t rc = WR_OK;
    wra_mutex_lock(&ctx->client_lock);
    if (!is_export) {
        rc = wr_book_merge_to_ikb(ctx->client, &ctx->ui_book, NULL);
    } else {
        char safe_dir[72];
        if (!wr_store_book_dir_name(ctx->ui_book.book_id, safe_dir, sizeof(safe_dir))) {
            rc = WR_ERR_INVALID_ARG;
        } else {
            if (ctx->books_dir[0] != '\0') {
                wra_copy_str(ctx->ui_path_a, sizeof(ctx->ui_path_a), ctx->books_dir);
            } else if (ctx->cache_dir[0] != '\0') {
                int en = snprintf(ctx->ui_path_a, sizeof(ctx->ui_path_a),
                                  "%s/exports", ctx->cache_dir);
                if (en <= 0 || (size_t)en >= sizeof(ctx->ui_path_a)) {
                    ctx->ui_path_a[0] = '\0';
                }
            } else {
                ctx->ui_path_a[0] = '\0';
            }
            if (ctx->ui_path_a[0] == '\0' || wr_store_ensure_dir(ctx->ui_path_a) != WR_OK) {
                rc = WR_ERR_STORAGE;
            } else {
                int pn = snprintf(ctx->ui_path_b, sizeof(ctx->ui_path_b),
                                  "%s/%s.ikb", ctx->ui_path_a, safe_dir);
                if (pn <= 0 || (size_t)pn >= sizeof(ctx->ui_path_b)) {
                    rc = WR_ERR_INVALID_ARG;
                } else {
                    rc = wr_book_export_ikb(ctx->client, &ctx->ui_book, ctx->ui_path_b, NULL);
                }
            }
        }
    }

    if (sidx < ctx->shelf_count) {
        refresh_shelf_item_Presentation(ctx, &ctx->shelf[sidx]);
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (ctx->screen == WRA_SCREEN_CATALOG) {
        refresh_catalog_badges(ctx);
    }

    /* If merging rewrote `<vdir>/book.ikb` while an active reader session is
     * open on this exact book & version, drop stale adjacent cached slices and
     * reload the active chapter so `base_offset` tracks the new `book.ikb`! */
    if (!is_export && rc == WR_OK
        && ctx->active_doc != NULL && !ctx->active_doc->detached
        && ctx->active_doc->host_doc_gen != 0ull
        && ctx->active_doc->src != NULL
        && ctx->active_doc->book.version == target_ver
        && strcmp(ctx->active_doc->book.book_id, target_book_id) == 0
        && ctx->host.notify_chapter_updated != NULL) {
        wra_doc_t *adoc = ctx->active_doc;
        uint32_t ch_cnt = rd_source_weread_count(adoc->src);
        for (uint32_t i = 0u; i < ch_cnt; i++) {
            const wr_chapter_t *ch = rd_source_weread_chapter_at(adoc->src, i);
            if (ch != NULL && ch->chapter_uid >= 0
                && (uint32_t)ch->chapter_uid != adoc->cur_uid) {
                ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                                 adoc->host_doc_gen,
                                                 (uint32_t)ch->chapter_uid);
            }
        }
        ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                         adoc->host_doc_gen,
                                         adoc->cur_uid);
    }

    ikb_err_t ierr = (rc == WR_OK) ? IKB_OK : rd_source_weread_map_wr_err(rc);
    ctx->stats.last_action_err = ierr;

    if (rc == WR_OK) {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "%s", is_export ? "已导出 .ikb 至本地目录" : "已合并生成 book.ikb");
    } else if (rc == WR_ERR_CRYPTO) {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "%s", "加密书籍禁止导出 .ikb (D3)");
    } else {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "%s: %s", is_export ? "导出失败" : "合并失败", wr_err_str(rc));
    }
    return ierr;
}

static ikb_err_t handle_delete_book_cache(wra_ctx_t *ctx) {
    uint32_t sidx = 0u;
    if (ctx->client == NULL || !resolve_action_target_book(ctx, &sidx)) {
        ctx->stats.last_action_err = IKB_ERR_NOT_FOUND;
        return IKB_ERR_NOT_FOUND;
    }

    if (ctx->active_doc != NULL
        && strcmp(ctx->active_doc->book.book_id, ctx->ui_book.book_id) == 0) {
        detach_active_doc(ctx);
        if (ctx->screen == WRA_SCREEN_READER) {
            ctx->screen = WRA_SCREEN_SHELF;
        }
    }
    ctx->cat_from_reader = false;
    wra_wait_pal_idle(ctx);

    wra_mutex_lock(&ctx->client_lock);
    wr_err_t rc = wr_store_delete_book_cache(ctx->client, &ctx->ui_book);
    if (sidx < ctx->shelf_count) {
        refresh_shelf_item_Presentation(ctx, &ctx->shelf[sidx]);
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (ctx->screen == WRA_SCREEN_CATALOG) {
        refresh_catalog_badges(ctx);
    }

    ikb_err_t ierr = (rc == WR_OK) ? IKB_OK : rd_source_weread_map_wr_err(rc);
    ctx->stats.last_action_err = ierr;
    snprintf(ctx->status_buf, sizeof(ctx->status_buf),
             "%s", (rc == WR_OK) ? "已清理离线章节与 book.ikb" : "清理缓存失败");
    return ierr;
}

static ikb_err_t wra_on_action(void *raw_ctx, uint32_t action_id) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    if (action_id == WRA_ACT_NET_SETUP) {
        if (ctx->host.pal != NULL && ctx->host.pal->sys.open_network_settings != NULL) {
            ctx->host.pal->sys.open_network_settings(ctx->host.pal->sys.ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_LOGIN_START) {
        if (!wra_is_online(ctx) || ctx->http_backend == NULL) {
            snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                     "%s", "当前处于离线模式，请连接网络后重试或打开离线书架");
            ctx->screen = WRA_SCREEN_AUTH_MODAL;
            if (ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
            return IKB_OK;
        }
        wr_qr_session_t *qr = (wr_qr_session_t *)wra_fast_alloc(&ctx->host, sizeof(*qr));
        if (qr == NULL) {
            return IKB_ERR_NOMEM;
        }
        memset(qr, 0, sizeof(*qr));
        wra_mutex_lock(&ctx->client_lock);
        wr_err_t rc = wr_auth_start_qr(ctx->client, qr);
        if (rc == WR_OK && qr->qr_image != NULL && qr->qr_image_len > 0u) {
            wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
            decode_blob_to_scaled_l8(ctx, qr->qr_image, qr->qr_image_len,
                                     WRA_QR_MAX_DIM, WRA_QR_MAX_DIM, &ctx->qr_bmp);
            snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                     "%s", "请使用手机微信扫描二维码确认登录");
        } else {
            snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                     "获取二维码失败: %s", wr_err_str(rc));
        }
        wr_qr_session_free(ctx->client, qr);
        wra_mutex_unlock(&ctx->client_lock);
        wra_fast_free(&ctx->host, qr);
        ctx->screen = WRA_SCREEN_AUTH_MODAL;
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_LOGIN_CANCEL) {
        wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
        memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
        if (ctx->shelf_count > 0u || wra_client_logged_in_locked(ctx)) {
            ctx->screen = WRA_SCREEN_SHELF;
        }
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_LOGOUT) {
        detach_active_doc(ctx);
        wra_wait_pal_idle(ctx);
        detach_client_from_all_docs(ctx);
        if (ctx->client != NULL) {
            wra_mutex_lock(&ctx->client_lock);
            clear_account_vid_marker(ctx);
            wr_client_logout_local(ctx->client);
            wra_mutex_unlock(&ctx->client_lock);
        }
        free_catalog_items(ctx);
        free_shelf_items(ctx);
        ctx->screen = WRA_SCREEN_AUTH_MODAL;
        snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                 "%s", "已退出当前账号，使用手机微信扫码重新登录");
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_BACK_SHELF) {
        detach_active_doc(ctx);
        ctx->cat_from_reader = false;
        ctx->screen          = WRA_SCREEN_SHELF;
        update_shelf_status_text(ctx);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_TOC) {
        if (ctx->active_doc != NULL) {
            uint32_t sidx        = ctx->active_doc->shelf_idx;
            ctx->cat_return_pos  = ctx->active_doc->last_pos;
            ctx->cat_from_reader = true;
            detach_active_doc(ctx);
            ikb_err_t err = load_catalog_for_shelf_book(ctx, sidx);
            if (err == IKB_OK) {
                ctx->screen = WRA_SCREEN_CATALOG;
                if (ctx->host.request_redraw != NULL) {
                    ctx->host.request_redraw(ctx->host.host_ctx);
                }
            }
            return err;
        }
        action_id = WRA_ACT_CACHE_MGR;
    }

    if (action_id == WRA_ACT_CACHE_MGR) {
        if (ctx->shelf_count == 0u) {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "暂无离线缓存书籍");
            return IKB_OK;
        }
        if (ctx->shelf_count == 1u) {
            ctx->cat_from_reader = false;
            ikb_err_t err = load_catalog_for_shelf_book(ctx, 0u);
            if (err == IKB_OK) {
                ctx->screen = WRA_SCREEN_CATALOG;
            }
            return err;
        }
        ctx->screen = WRA_SCREEN_CACHE_BOOKS;
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "选择书籍管理目录与 book.ikb (%lu 本)",
                 (unsigned long)ctx->shelf_count);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_MERGE_IKB) {
        ikb_err_t err = handle_merge_or_export_ikb(ctx, false);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (action_id == WRA_ACT_EXPORT_IKB) {
        ikb_err_t err = handle_merge_or_export_ikb(ctx, true);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (action_id == WRA_ACT_DELETE_CACHE) {
        ikb_err_t err = handle_delete_book_cache(ctx);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (action_id == WRA_ACT_RETRY_RELOAD
        || (action_id == WRA_ACT_REFRESH && ctx->screen == WRA_SCREEN_READER)) {
        wra_doc_t *doc = ctx->active_doc;
        if (doc != NULL && !doc->detached && doc->host_doc_gen != 0ull) {
            uint32_t target_uid = (doc->last_notify_uid != 0u)
                                ? doc->last_notify_uid
                                : doc->cur_uid;
            if (doc->src != NULL) {
                rd_source_weread_clear_chapter_error(doc->src, target_uid);
            }
            if (doc->last_notify_updated && ctx->host.notify_chapter_updated != NULL) {
                ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                                 doc->host_doc_gen, target_uid);
            } else if (ctx->host.notify_chapter_ready != NULL) {
                ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                               doc->host_doc_gen, target_uid);
            }
            if (ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_SYNC_CLOUD) {
        if (!wra_is_online(ctx)) {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "离线状态：进度已保存在本地队列");
            return IKB_OK;
        }
        if (ctx->active_doc != NULL && !ctx->active_doc->detached) {
            wra_doc_t *doc = ctx->active_doc;
            submit_provider_job(ctx, WRA_JOB_PUSH_SYNC, doc->host_doc_gen,
                                doc->account_vid, &doc->book, NULL, doc->cur_uid);
        } else {
            for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
                wra_mutex_lock(&ctx->client_lock);
                wr_client_get_session(ctx->client, &ctx->ui_sess);
                bool has_pending = (wr_sync_load_record(ctx->client,
                                                        ctx->shelf[i].book.book_id,
                                                        ctx->shelf[i].book.version,
                                                        &ctx->ui_sync_rec) == WR_OK
                                    && ctx->ui_sync_rec.pending);
                wra_mutex_unlock(&ctx->client_lock);
                if (has_pending) {
                    submit_provider_job(ctx, WRA_JOB_PUSH_SYNC, 0ull, ctx->ui_sess.vid,
                                        &ctx->shelf[i].book, NULL, 0u);
                }
            }
        }
        snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "正在后台同步阅读进度...");
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_REFRESH) {
        bool logged = false;
        if (ctx->client != NULL) {
            wra_mutex_lock(&ctx->client_lock);
            logged = wr_client_is_logged_in(ctx->client);
            if (logged) {
                wr_client_set_metadata_max_age(ctx->client,
                                               wra_is_online(ctx) ? 0u : UINT32_MAX);
            }
            wra_mutex_unlock(&ctx->client_lock);
        }
        if (logged) {
            reload_shelf_from_disk(ctx);
        }
        ctx->screen = WRA_SCREEN_SHELF;
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    return IKB_OK;
}

static bool wra_on_back(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return false;
    }
    if (ctx->screen == WRA_SCREEN_READER) {
        detach_active_doc(ctx);
        ctx->screen = WRA_SCREEN_SHELF;
        update_shelf_status_text(ctx);
        return true;
    }
    if (ctx->screen == WRA_SCREEN_CATALOG) {
        if (ctx->cat_from_reader && ctx->cat_shelf_idx < ctx->shelf_count) {
            ctx->cat_from_reader = false;
            if (open_shelf_book(ctx, ctx->cat_shelf_idx, true, ctx->cat_return_pos) == IKB_OK) {
                return true;
            }
        }
        ctx->cat_from_reader = false;
        ctx->screen          = WRA_SCREEN_SHELF;
        update_shelf_status_text(ctx);
        return true;
    }
    if (ctx->screen == WRA_SCREEN_CACHE_BOOKS) {
        ctx->screen = WRA_SCREEN_SHELF;
        update_shelf_status_text(ctx);
        return true;
    }
    return false;
}

static void wra_on_poll(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL || ctx->suspended || ctx->shutting_down) {
        return;
    }

    wra_completion_t *rec = (wra_completion_t *)wra_fast_alloc(&ctx->host, sizeof(*rec));
    if (rec == NULL) {
        return;
    }

    for (;;) {
        wra_mutex_lock(&ctx->job_lock);
        if (ctx->comp_count == 0u || ctx->suspended || ctx->shutting_down) {
            wra_mutex_unlock(&ctx->job_lock);
            break;
        }
        *rec           = ctx->comp_ring[ctx->comp_head];
        ctx->comp_head = (ctx->comp_head + 1u) % WRA_COMP_RING_CAP;
        ctx->comp_count--;
        uint64_t cur_epoch = ctx->suspend_epoch;
        wra_mutex_unlock(&ctx->job_lock);

        if (rec->kind == WRA_COMP_SYNC_DONE) {
            continue;
        }

        wra_doc_t *doc = ctx->active_doc;
        uint64_t host_live_gen = (doc != NULL) ? doc->host_doc_gen : 0ull;
        if (ctx->host.active_doc_generation != NULL) {
            host_live_gen = ctx->host.active_doc_generation(ctx->host.host_ctx);
        }

        bool valid_active = (doc != NULL)
                         && !doc->detached
                         && rec->suspend_epoch == cur_epoch
                         && rec->host_doc_gen != 0ull
                         && rec->host_doc_gen == doc->host_doc_gen
                         && rec->host_doc_gen == host_live_gen
                         && rec->version == doc->book.version
                         && strcmp(rec->account_vid, doc->account_vid) == 0
                         && strcmp(rec->book_id, doc->book.book_id) == 0;

        if (!valid_active) {
            /* Stale notification from prior book (even with identical chapter_uid!),
             * closed/reopened instance, or pre-suspend epoch -> discard cleanly! */
            ctx->stats.stale_notifications_dropped++;
            continue;
        }

        if (rec->kind == WRA_COMP_CHAPTER_FAILED) {
            if (doc->src != NULL) {
                rd_source_weread_set_chapter_error(doc->src,
                                                   rec->chapter_uid,
                                                   rd_source_weread_map_wr_err(rec->status));
            }
            continue;
        }

        /* If an unmaterialized cloud UTF-16 offset was waiting on this chapter,
         * convert it to exact UTF-8 anchor now that `.ikc` is ready on disk,
         * retiring the placeholder doc cleanly onto `retired_docs`! */
        if (rec->kind == WRA_COMP_CHAPTER_READY
            && doc->pending_utf16_units > 0
            && doc->pending_utf16_uid == rec->chapter_uid) {
            uint32_t resolved_u8 = 0u;
            wra_mutex_lock(&ctx->client_lock);
            wr_err_t crc = wr_ikb_chapter_utf16_to_utf8(ctx->client, &doc->book,
                                                        (int32_t)rec->chapter_uid,
                                                        doc->pending_utf16_units,
                                                        &resolved_u8);
            wra_mutex_unlock(&ctx->client_lock);
            doc->pending_utf16_units = -1;
            if (crc == WR_OK && resolved_u8 > 0u) {
                uint32_t sidx = doc->shelf_idx;
                rd_position_t resolved_pos;
                resolved_pos.chapter_uid = rec->chapter_uid;
                resolved_pos.text_offset = resolved_u8;
                if (open_shelf_book(ctx, sidx, true, resolved_pos) == IKB_OK
                    && ctx->host.request_redraw != NULL) {
                    ctx->host.request_redraw(ctx->host.host_ctx);
                }
                continue;
            }
        }

        doc->last_notify_uid     = rec->chapter_uid;
        doc->last_notify_updated = (rec->kind == WRA_COMP_CHAPTER_UPDATED);

        if (rec->kind == WRA_COMP_CHAPTER_UPDATED) {
            if (ctx->host.notify_chapter_updated != NULL) {
                ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                                 rec->host_doc_gen,
                                                 rec->chapter_uid);
            }
        } else if (ctx->host.notify_chapter_ready != NULL) {
            ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                           rec->host_doc_gen,
                                           rec->chapter_uid);
        }
    }

    wra_fast_free(&ctx->host, rec);
}

static const ibr_provider_t k_weread_provider = {
    "weread",
    "微信读书",
    IBR_PROVIDER_API_V1,
    wra_init,
    wra_suspend,
    wra_resume,
    wra_shutdown,
    wra_describe_view,
    wra_on_select_item,
    wra_on_action,
    wra_on_back,
    wra_on_poll
};

const ibr_provider_t *weread_provider_get(void) {
    return &k_weread_provider;
}

ikb_err_t weread_provider_attach_client(void *provider_ctx, wr_client_t *client,
                                        bool take_ownership) {
    wra_ctx_t *ctx = (wra_ctx_t *)provider_ctx;
    if (ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    detach_active_doc(ctx);
    wra_wait_pal_idle(ctx);
    detach_client_from_all_docs(ctx);

    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && ctx->owns_client && ctx->client != client) {
        wr_client_destroy(ctx->client);
    }
    ctx->client      = client;
    ctx->owns_client = (client != NULL) ? take_ownership : false;
    if (ctx->client != NULL && ctx->cache_dir[0] != '\0') {
        (void)wr_client_set_cache_dir(ctx->client, ctx->cache_dir);
        auto_restore_offline_account(ctx);
    }
    bool logged = (ctx->client != NULL && wr_client_is_logged_in(ctx->client));
    wra_mutex_unlock(&ctx->client_lock);

    if (logged) {
        reload_shelf_from_disk(ctx);
        ctx->screen = WRA_SCREEN_SHELF;
    } else {
        free_catalog_items(ctx);
        free_shelf_items(ctx);
        ctx->screen = WRA_SCREEN_AUTH_MODAL;
    }
    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
    return IKB_OK;
}

void weread_provider_get_stats(const void *provider_ctx,
                               wra_provider_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    const wra_ctx_t *ctx = (const wra_ctx_t *)provider_ctx;
    if (ctx == NULL) {
        return;
    }
    wra_ctx_t *mctx = (wra_ctx_t *)(uintptr_t)ctx;
    wra_mutex_lock(&mctx->job_lock);
    *out_stats = mctx->stats;
    wra_mutex_unlock(&mctx->job_lock);
}
