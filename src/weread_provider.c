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

#if defined(_WIN32)
#define WRA_API_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define WRA_API_EXPORT __attribute__((visibility("default")))
#else
#define WRA_API_EXPORT
#endif

#define WRA_PATH_CAP             620u
#define WRA_KV_MAX_ENTRIES       16u
#define WRA_KV_KEY_CAP           48u
#define WRA_KV_VAL_CAP           320u
#define WRA_MAX_JOBS             16u
#define WRA_COMP_RING_CAP        32u
#define WRA_COVER_MAX_W          96u
#define WRA_COVER_MAX_H          136u
#define WRA_QR_MAX_DIM           280u
#define WRA_QR_MAX_POLL_ROUNDS   20u
#define WRA_SHELF_BATCH_SIZE     20u
#define WRA_SHELF_COVER_WARM_MAX 10u
#define WRA_SHELF_MAX_BOOKS      4096u
#define WRA_MAX_DEFERRED_CONFLICTS 8u

_Static_assert(WRA_SHELF_BATCH_SIZE <= 32u, "WRA_SHELF_BATCH_SIZE must fit in uint32_t mask");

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
 * Optional Global HTTP Transport Backend & Platform Storage Hooks
 * ------------------------------------------------------------------------- */
static const wra_http_backend_t *g_http_backend = NULL;
static wra_platform_hooks_t      g_platform_hooks = { NULL, NULL, NULL };
static wr_client_t              *g_initial_client = NULL;
static bool                      g_initial_client_owned = false;

WRA_API_EXPORT void weread_provider_set_http_backend(const wra_http_backend_t *backend) {
    g_http_backend = backend;
}

WRA_API_EXPORT void weread_provider_set_platform_hooks(const wra_platform_hooks_t *hooks) {
    if (hooks != NULL) {
        g_platform_hooks = *hooks;
    } else {
        memset(&g_platform_hooks, 0, sizeof(g_platform_hooks));
    }
}

WRA_API_EXPORT void weread_provider_set_initial_client(wr_client_t *client,
                                                       bool take_ownership) {
    g_initial_client       = client;
    g_initial_client_owned = (client != NULL) ? take_ownership : false;
}

/* -------------------------------------------------------------------------
 * Provider Internal State Types
 * ------------------------------------------------------------------------- */
typedef enum {
    WRA_SCREEN_AUTH_MODAL     = 0,
    WRA_SCREEN_SHELF          = 1,
    WRA_SCREEN_CACHE_BOOKS    = 2,
    WRA_SCREEN_CATALOG        = 3,
    WRA_SCREEN_READER         = 4,
    WRA_SCREEN_CONFLICT_MODAL = 5,
    WRA_SCREEN_BATCH_CACHE    = 6
} wra_screen_t;

typedef enum {
    WRA_JOB_NONE                 = 0,
    WRA_JOB_MATERIALIZE          = 1,
    WRA_JOB_PREFETCH             = 2,
    WRA_JOB_REPAIR_IMAGES        = 3,
    WRA_JOB_PUSH_SYNC            = 4,
    WRA_JOB_FETCH_CLOUD_PROGRESS = 5,
    WRA_JOB_QR_START             = 6,
    WRA_JOB_QR_POLL              = 7,
    WRA_JOB_SHELF_SYNC           = 8,
    WRA_JOB_BATCH_CACHE          = 9
} wra_job_kind_t;

typedef enum {
    WRA_COMP_CHAPTER_READY   = 1,
    WRA_COMP_CHAPTER_UPDATED = 2,
    WRA_COMP_SYNC_DONE       = 3,
    WRA_COMP_CHAPTER_FAILED  = 4,
    WRA_COMP_QR_READY        = 5,
    WRA_COMP_QR_STATUS       = 6,
    WRA_COMP_QR_FAILED       = 7,
    WRA_COMP_LOGIN_OK        = 8,
    WRA_COMP_SHELF_SYNCED    = 9,
    WRA_COMP_SESSION_REVOKED = 10,
    WRA_COMP_CLOUD_PROGRESS  = 11,
    WRA_COMP_SYNC_CONFLICT   = 12,
    WRA_COMP_BATCH_DONE      = 13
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

#define WRA_CAT_STR_EMPTY UINT32_MAX

typedef struct {
    int32_t         chapter_uid;
    int32_t         chapter_idx;
    int32_t         level;
    int32_t         word_count;
    uint32_t        title_off;   /* offset in ctx->cat_str_pool, WRA_CAT_STR_EMPTY if empty */
    uint32_t        tar_off;     /* offset in ctx->cat_str_pool, WRA_CAT_STR_EMPTY if empty */
    uint8_t         indent;
    bool            paid;
    wr_ikc_source_t src_state;
    uint32_t        text_raw_size;
    uint16_t        ikc_flags;
    bool            corrupt;
    ikb_err_t       init_err;
    char            meta_buf[16];
    const char     *badge_str;
} wra_cat_item_t;

typedef struct {
    int32_t  chapter_uid;
    int32_t  chapter_idx;
    int32_t  level;
    int32_t  word_count;
    uint32_t title_off;
    uint32_t tar_off;
    bool     paid;
} wra_batch_entry_t;

typedef struct {
    wra_batch_entry_t *items;
    uint32_t           count;
    char              *str_pool;
    size_t             str_len;
    size_t             str_cap;
} wra_batch_list_t;

struct wra_ctx_s;

typedef struct {
    struct wra_ctx_s *owner;
    bool              in_use;
    wra_job_kind_t    kind;
    uint64_t          host_doc_gen;
    uint64_t          suspend_epoch;
    uint64_t          online_epoch;
    char              account_vid[WR_MAX_VID_LEN];
    union {
        struct {
            wr_book_t    book;
            wr_chapter_t chapter;
            uint32_t     chapter_uid;
        } reader;
        struct {
            char    uuid[WR_MAX_UUID_LEN];
            int     last_errcode;
            uint8_t poll_round;
            bool    scanned_notified;
        } qr;
        struct {
            bool         has_seed_sess;
            wr_session_t seed_sess;
        } shelf;
        struct {
            wr_book_t         book;
            wra_batch_list_t *list;
            uint64_t          batch_epoch;
        } batch;
    } u;
} wra_job_slot_t;

typedef struct {
    wra_comp_kind_t kind;
    uint64_t        host_doc_gen;
    uint64_t        suspend_epoch;
    uint64_t        online_epoch;
    char            account_vid[WR_MAX_VID_LEN];
    wr_err_t        status;
    union {
        struct {
            char     book_id[WR_MAX_BOOK_ID_LEN];
            int32_t  version;
            uint32_t chapter_uid;
        } reader;
        struct {
            uint8_t *png_data;
            size_t   png_len;
        } qr_ready;
        struct {
            wr_qr_status_t qr_status;
            char           msg[160];
        } qr_msg;
        struct {
            char          book_id[WR_MAX_BOOK_ID_LEN];
            int32_t       version;
            wr_progress_t progress;
        } cloud;
        struct {
            char             book_id[WR_MAX_BOOK_ID_LEN];
            int32_t          version;
            wr_progress_t    observed;
            wr_sync_record_t local_rec;
        } conflict;
        struct {
            uint64_t batch_epoch;
            uint32_t done;
            uint32_t total;
            uint32_t saved;
            uint32_t skipped;
            uint32_t restricted;
            uint32_t failed;
            wr_err_t last_err;
        } batch;
    } u;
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

    /* Pending cloud/hint UTF-16 restore & navigation guards */
    bool                pending_restore_active;
    uint32_t            pending_utf16_uid;
    int32_t             pending_utf16_units;
    bool                pending_cloud_verified;
    wr_progress_t       pending_cloud_prog;
    bool                user_navigated;
    bool                cur_chapter_missing;
    bool                initial_pos_cb_pending;
    bool                opened_explicit_pos;
    bool                suppress_reload_nav;
    bool                needs_cloud_fetch;

    /* Cached in-memory chapter view for zero-disk UTF-8 -> UTF-16 on page turns */
    void               *cached_view_owner;
    ikc_chapter_view_t  cached_view;
    uint32_t            cached_view_uid;
} wra_doc_t;

typedef struct {
    bool             active;
    bool             dismissed_once;
    char             account_vid[WR_MAX_VID_LEN];
    wr_book_t        book;
    wr_sync_record_t local_rec;
    wr_progress_t    observed_cloud;
} wra_deferred_conflict_t;

typedef struct wra_ctx_s {
    ibr_host_t                host;
    wra_platform_hooks_t      platform_hooks;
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

    /* Protected by job_lock */
    bool                      suspended;
    bool                      shutting_down;
    uint64_t                  suspend_epoch;
    uint64_t                  online_epoch;
    bool                      qr_polling;
    uint64_t                  qr_online_epoch;
    bool                      shelf_sync_inflight;
    uint64_t                  shelf_sync_epoch;
    wr_session_t              pending_login_sess;
    uint64_t                  pending_login_epoch;
    uint64_t                  active_host_doc_gen;
    uint64_t                  worker_prng_seq;

    wra_screen_t              screen;
    char                      shelf_heading[160];
    char                      status_buf[160];
    char                      modal_body[192];
    rd_bitmap_t               qr_bmp;

    /* Sync conflict modal state & isolated return context (UI thread only) */
    bool                      conflict_active;
    wra_screen_t              conflict_return_screen;
    bool                      conflict_return_has_book;
    uint32_t                  conflict_return_shelf_idx;
    char                      conflict_return_book_id[WR_MAX_BOOK_ID_LEN];
    int32_t                   conflict_return_book_version;
    rd_position_t             conflict_return_pos;
    uint32_t                  conflict_shelf_idx;
    char                      conflict_account_vid[WR_MAX_VID_LEN];
    wr_book_t                 conflict_book;
    wr_sync_record_t          conflict_local_rec;
    wr_progress_t             conflict_observed_cloud;
    char                      conflict_body[400];
    wra_deferred_conflict_t   deferred_conflicts[WRA_MAX_DEFERRED_CONFLICTS];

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
    char                     *cat_str_pool;
    size_t                    cat_str_len;
    size_t                    cat_str_cap;
    bool                      cat_oom;
    bool                      cat_toc_stat_valid;
    int64_t                   cat_toc_size;
    int64_t                   cat_toc_mtime;
    bool                      cat_from_reader;
    rd_position_t             cat_return_pos;
    char                      cat_heading[224];

    /* Batch full-book offline cache state (live fields protected by job_lock) */
    bool                      batch_inflight;
    uint64_t                  batch_epoch;
    bool                      batch_progress_dirty;
    uint32_t                  batch_live_done;
    uint32_t                  batch_live_total;
    uint32_t                  batch_live_saved;
    uint32_t                  batch_live_skipped;
    uint32_t                  batch_live_restricted;
    uint32_t                  batch_live_failed;
    char                      batch_live_ch_title[96];

    /* UI-thread-only batch cache modal view state */
    uint32_t                  batch_shelf_idx;
    wr_book_t                 batch_book;
    bool                      batch_from_reader;
    rd_position_t             batch_return_pos;
    bool                      batch_limit_20;
    bool                      batch_running;
    uint32_t                  batch_ready_base;
    uint32_t                  batch_book_total;
    uint32_t                  batch_total;
    uint32_t                  batch_done;
    uint32_t                  batch_saved;
    uint32_t                  batch_skipped;
    uint32_t                  batch_restricted;
    uint32_t                  batch_failed;
    int32_t                   batch_progress_permille;
    char                      batch_title[192];
    char                      batch_body[384];

    /* Active & retired reader document instances */
    uint64_t                  next_prov_token;
    wra_doc_t                *active_doc;
    wra_doc_t                *retired_docs;

    /* Background IO jobs & UI completion ring (protected by job_lock) */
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

static const ibr_action_item_t k_auth_polling_buttons[] = {
    { WRA_ACT_LOGIN_CANCEL, "取消登录",   true  },
    { WRA_ACT_LOGIN_START,  "刷新二维码", false }
};

static const ibr_action_item_t k_conflict_buttons[] = {
    { WRA_ACT_CONFLICT_USE_CLOUD,  "采用云端", true  },
    { WRA_ACT_CONFLICT_KEEP_LOCAL, "保留本地", false },
    { WRA_ACT_CONFLICT_DISMISS,    "稍后处理", false }
};

static const ibr_action_item_t k_shelf_toolbar[] = {
    { WRA_ACT_REFRESH,    "刷新", false },
    { WRA_ACT_CACHE_MGR,  "缓存", false },
    { WRA_ACT_SYNC_CLOUD, "同步", false },
    { WRA_ACT_LOGOUT,     "账号", false }
};

static const ibr_action_item_t k_catalog_toolbar[] = {
    { WRA_ACT_CACHE_ALL,    "全书缓存", false },
    { WRA_ACT_CACHE_NEXT20, "后续20章", false },
    { WRA_ACT_MERGE_IKB,    "合并IKB",  false },
    { WRA_ACT_EXPORT_IKB,   "导出",     false },
    { WRA_ACT_DELETE_CACHE, "清除",     false }
};

static const ibr_action_item_t k_batch_running_buttons[] = {
    { WRA_ACT_CACHE_CANCEL, "停止缓存", true }
};

static const ibr_action_item_t k_batch_partial_buttons[] = {
    { WRA_ACT_CACHE_ALL,  "继续全书缓存",   true  },
    { WRA_ACT_MERGE_IKB,  "合并为 book.ikb", false },
    { WRA_ACT_BATCH_DONE, "返回目录",       false }
};

static const ibr_action_item_t k_batch_complete_buttons[] = {
    { WRA_ACT_MERGE_IKB,  "合并为 book.ikb", true  },
    { WRA_ACT_EXPORT_IKB, "导出到本机书库",  false },
    { WRA_ACT_BATCH_DONE, "返回目录",       false }
};

static const ibr_action_item_t k_reader_menu[] = {
    { WRA_ACT_TOC,          "目录与离线管理",  false },
    { WRA_ACT_CACHE_ALL,    "全书缓存",       false },
    { WRA_ACT_CACHE_NEXT20, "缓存后续 20 章",  false },
    { WRA_ACT_MERGE_IKB,    "合并为 book.ikb", false },
    { WRA_ACT_EXPORT_IKB,   "导出 .ikb",       false },
    { WRA_ACT_SYNC_CLOUD,   "同步云端进度",    false },
    { WRA_ACT_RETRY_RELOAD, "重试加载章节",    false },
    { WRA_ACT_BACK_SHELF,   "返回微信书架",    false }
};

/* -------------------------------------------------------------------------
 * PAL Allocator, Storage Transaction & Network Helpers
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

static bool wra_storage_begin(const wra_ctx_t *ctx, void **out_token) {
    *out_token = NULL;
    if (ctx != NULL && ctx->platform_hooks.storage_begin != NULL) {
        return ctx->platform_hooks.storage_begin(ctx->platform_hooks.ctx, out_token);
    }
    return true;
}

static void wra_storage_end(const wra_ctx_t *ctx, void *token) {
    if (ctx != NULL && ctx->platform_hooks.storage_end != NULL) {
        ctx->platform_hooks.storage_end(ctx->platform_hooks.ctx, token);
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

static bool wra_is_qr_polling_locked(wra_ctx_t *ctx) {
    wra_mutex_lock(&ctx->job_lock);
    bool p = ctx->qr_polling;
    wra_mutex_unlock(&ctx->job_lock);
    return p;
}

/* Drain comp_ring safely without calling PAL allocator while holding job_lock. */
static void wra_clear_comp_ring(wra_ctx_t *ctx) {
    uint8_t **pngs = (uint8_t **)wra_fast_alloc(&ctx->host,
                                                WRA_COMP_RING_CAP * sizeof(uint8_t *));
    uint32_t png_cnt = 0u;

    wra_mutex_lock(&ctx->job_lock);
    for (uint32_t i = 0u; i < ctx->comp_count; i++) {
        uint32_t idx = (ctx->comp_head + i) % WRA_COMP_RING_CAP;
        wra_completion_t *c = &ctx->comp_ring[idx];
        if (c->kind == WRA_COMP_QR_READY && c->u.qr_ready.png_data != NULL) {
            if (pngs != NULL && png_cnt < WRA_COMP_RING_CAP) {
                pngs[png_cnt++] = c->u.qr_ready.png_data;
            }
            c->u.qr_ready.png_data = NULL;
        }
    }
    ctx->comp_head  = 0u;
    ctx->comp_count = 0u;
    wra_mutex_unlock(&ctx->job_lock);

    if (pngs != NULL) {
        for (uint32_t i = 0u; i < png_cnt; i++) {
            wra_large_free(&ctx->host, pngs[i]);
        }
        wra_fast_free(&ctx->host, pngs);
    }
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

    void *stok = NULL;
    if (!wra_storage_begin(ctx, &stok)) {
        return false;
    }
    wra_kv_disk_work_t *wk = (wra_kv_disk_work_t *)wra_fast_alloc(&ctx->host, sizeof(*wk));
    if (wk == NULL) {
        wra_storage_end(ctx, stok);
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
    wra_storage_end(ctx, stok);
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

    void *stok = NULL;
    if (!wra_storage_begin(ctx, &stok)) {
        return false;
    }
    wra_kv_disk_work_t *wk = (wra_kv_disk_work_t *)wra_fast_alloc(&ctx->host, sizeof(*wk));
    if (wk == NULL) {
        wra_storage_end(ctx, stok);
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
            wra_storage_end(ctx, stok);
            wra_fast_free(&ctx->host, wk);
            return false;
        }
        snprintf(wk->entries[cnt].key, WRA_KV_KEY_CAP, "%s", key);
        snprintf(wk->entries[cnt].val, WRA_KV_VAL_CAP, "%s", value);
        cnt++;
    }
    bool ok = kv_disk_save(ctx, wk, cnt);
    wra_storage_end(ctx, stok);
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

    void *stok = NULL;
    if (!wra_storage_begin(ctx, &stok)) {
        return false;
    }
    wra_kv_disk_work_t *wk = (wra_kv_disk_work_t *)wra_fast_alloc(&ctx->host, sizeof(*wk));
    if (wk == NULL) {
        wra_storage_end(ctx, stok);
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
    wra_storage_end(ctx, stok);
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

static void wra_prng_fill(uint64_t *state, int64_t seed_ms, uint8_t *out, size_t len) {
    if (out == NULL || len == 0u) {
        return;
    }
    uint64_t st = (state != NULL) ? *state : 0x9E3779B97F4A7C15ULL;
    if (st == 0ull) {
        st = (uint64_t)seed_ms ^ (uint64_t)(uintptr_t)out ^ 0xBF58476D1CE4E5B9ULL;
    }
    for (size_t i = 0u; i < len; i++) {
        st ^= st >> 12;
        st ^= st << 25;
        st ^= st >> 27;
        uint64_t v = st * 2685821657736338717ULL;
        out[i] = (uint8_t)((v >> 56) & 0xFFu);
    }
    if (state != NULL) {
        *state = st;
    }
}

static void wra_hal_random_bytes(void *raw, uint8_t *out, size_t len) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    wra_prng_fill((ctx != NULL) ? &ctx->prng_state : NULL, wra_hal_now_ms(raw), out, len);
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
 * Worker-Local Lock-Free `wr_client_t` Builder (Zero `client_lock` on HTTP!)
 * ------------------------------------------------------------------------- */
typedef struct {
    wra_ctx_t            *ctx;
    const wra_job_slot_t *job;
    bool                  check_online_epoch;
    uint64_t              prng_state;
    wra_kv_pair_t         kv[WRA_KV_MAX_ENTRIES];
    size_t                kv_count;
    wr_hal_t              hal;
} wra_worker_hal_t;

static bool wra_job_is_aborted(wra_ctx_t *ctx, const wra_job_slot_t *job,
                               bool check_online_epoch) {
    if (ctx == NULL) {
        return true;
    }
    wra_mutex_lock(&ctx->job_lock);
    bool ab = ctx->shutting_down || ctx->suspended;
    if (!ab && job != NULL) {
        if (job->suspend_epoch != ctx->suspend_epoch) {
            ab = true;
        } else if (check_online_epoch && job->online_epoch != ctx->online_epoch) {
            ab = true;
        }
    }
    wra_mutex_unlock(&ctx->job_lock);
    return ab;
}

static bool worker_kv_get(void *raw, const char *key, char *buf, size_t buf_size) {
    wra_worker_hal_t *wh = (wra_worker_hal_t *)raw;
    if (wh == NULL || key == NULL || buf == NULL || buf_size == 0u) {
        return false;
    }
    for (size_t i = 0u; i < wh->kv_count; i++) {
        if (strcmp(wh->kv[i].key, key) == 0) {
            snprintf(buf, buf_size, "%s", wh->kv[i].val);
            return true;
        }
    }
    return false;
}

static bool worker_kv_set(void *raw, const char *key, const char *value) {
    wra_worker_hal_t *wh = (wra_worker_hal_t *)raw;
    if (wh == NULL || key == NULL || value == NULL) {
        return false;
    }
    for (size_t i = 0u; i < wh->kv_count; i++) {
        if (strcmp(wh->kv[i].key, key) == 0) {
            snprintf(wh->kv[i].val, WRA_KV_VAL_CAP, "%s", value);
            return true;
        }
    }
    if (wh->kv_count >= WRA_KV_MAX_ENTRIES) {
        return false;
    }
    snprintf(wh->kv[wh->kv_count].key, WRA_KV_KEY_CAP, "%s", key);
    snprintf(wh->kv[wh->kv_count].val, WRA_KV_VAL_CAP, "%s", value);
    wh->kv_count++;
    return true;
}

static bool worker_kv_del(void *raw, const char *key) {
    wra_worker_hal_t *wh = (wra_worker_hal_t *)raw;
    if (wh == NULL || key == NULL) {
        return false;
    }
    for (size_t i = 0u; i < wh->kv_count; i++) {
        if (strcmp(wh->kv[i].key, key) == 0) {
            for (size_t j = i + 1u; j < wh->kv_count; j++) {
                wh->kv[j - 1u] = wh->kv[j];
            }
            wh->kv_count--;
            break;
        }
    }
    return true;
}

static int64_t worker_now_ms(void *raw) {
    wra_worker_hal_t *wh = (wra_worker_hal_t *)raw;
    return wra_hal_now_ms((wh != NULL) ? wh->ctx : NULL);
}

static void worker_random_bytes(void *raw, uint8_t *out, size_t len) {
    wra_worker_hal_t *wh = (wra_worker_hal_t *)raw;
    wra_prng_fill((wh != NULL) ? &wh->prng_state : NULL, worker_now_ms(raw), out, len);
}

static wr_err_t worker_http_request(void *raw,
                                    const wr_http_req_t *req,
                                    wr_http_on_header_cb on_header,
                                    wr_http_on_body_cb on_body,
                                    void *cb_ctx,
                                    wr_http_resp_t *resp) {
    wra_worker_hal_t *wh = (wra_worker_hal_t *)raw;
    if (resp != NULL) {
        resp->status_code = 0;
    }
    if (wh == NULL || wh->ctx == NULL) {
        return WR_ERR_HTTP;
    }
    if (wra_job_is_aborted(wh->ctx, wh->job, wh->check_online_epoch)) {
        return WR_ERR_ABORTED;
    }
    if (!wra_is_online(wh->ctx)
        || wh->ctx->http_backend == NULL
        || wh->ctx->http_backend->http_request == NULL) {
        return WR_ERR_HTTP;
    }
    return wh->ctx->http_backend->http_request(wh->ctx->http_backend_ctx,
                                               req, on_header, on_body, cb_ctx, resp);
}

static wr_client_t *wra_create_worker_client(wra_ctx_t *ctx,
                                             const wra_job_slot_t *job,
                                             bool check_online_epoch,
                                             const char *device_id,
                                             const wr_session_t *seed_sess,
                                             bool has_seed_sess,
                                             wra_worker_hal_t *wh) {
    if (ctx == NULL || wh == NULL) {
        return NULL;
    }
    memset(wh, 0, sizeof(*wh));
    wh->ctx                = ctx;
    wh->job                = job;
    wh->check_online_epoch = check_online_epoch;

    wra_mutex_lock(&ctx->job_lock);
    uint64_t seq = ++ctx->worker_prng_seq;
    wra_mutex_unlock(&ctx->job_lock);
    wh->prng_state = (uint64_t)wra_hal_now_ms(ctx) ^ (seq * 0x9E3779B97F4A7C15ULL)
                   ^ (uint64_t)(uintptr_t)wh;

    if (device_id != NULL && device_id[0] != '\0') {
        (void)worker_kv_set(wh, "device_id", device_id);
    }

    wh->hal.ctx          = wh;
    wh->hal.http_request = worker_http_request;
    wh->hal.kv_get       = worker_kv_get;
    wh->hal.kv_set       = worker_kv_set;
    wh->hal.kv_del       = worker_kv_del;
    wh->hal.now_ms       = worker_now_ms;
    wh->hal.random_bytes = worker_random_bytes;

    wr_client_t *wc = wr_client_create(&wh->hal, NULL);
    if (wc == NULL) {
        return NULL;
    }
    if (ctx->cache_dir[0] != '\0') {
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            (void)wr_client_set_cache_dir(wc, ctx->cache_dir);
            wra_storage_end(ctx, stok);
        }
    }
    wr_client_set_metadata_max_age(wc, 0u);
    if (has_seed_sess && seed_sess != NULL && seed_sess->vid[0] != '\0'
        && seed_sess->access_token[0] != '\0') {
        (void)wr_client_set_session(wc, seed_sess);
    }
    return wc;
}

static void wra_snapshot_client_identity(wra_ctx_t *ctx,
                                         char dev_id[WR_MAX_DEVICE_ID_LEN],
                                         wr_session_t *out_sess,
                                         bool *out_logged_in) {
    dev_id[0] = '\0';
    if (out_sess != NULL) {
        memset(out_sess, 0, sizeof(*out_sess));
    }
    if (out_logged_in != NULL) {
        *out_logged_in = false;
    }
    if (ctx == NULL) {
        return;
    }
    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL) {
        const char *did = wr_client_device_id(ctx->client);
        if (did != NULL) {
            wra_copy_str(dev_id, WR_MAX_DEVICE_ID_LEN, did);
        }
        bool logged = wr_client_is_logged_in(ctx->client);
        if (logged && out_sess != NULL) {
            wr_client_get_session(ctx->client, out_sess);
        }
        if (out_logged_in != NULL) {
            *out_logged_in = logged;
        }
    }
    wra_mutex_unlock(&ctx->client_lock);
}

static void wra_persist_refreshed_session(wra_ctx_t *ctx,
                                          const wr_session_t *orig_sess,
                                          const wr_session_t *after_sess) {
    if (ctx == NULL || orig_sess == NULL || after_sess == NULL
        || after_sess->vid[0] == '\0' || after_sess->access_token[0] == '\0') {
        return;
    }
    if (strcmp(orig_sess->access_token, after_sess->access_token) == 0
        && strcmp(orig_sess->refresh_token, after_sess->refresh_token) == 0) {
        return;
    }
    wr_session_t *cur = (wr_session_t *)wra_fast_alloc(&ctx->host, sizeof(*cur));
    if (cur == NULL) {
        return;
    }
    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
        wr_client_get_session(ctx->client, cur);
        if (strcmp(cur->vid, orig_sess->vid) == 0) {
            (void)wr_client_set_session(ctx->client, after_sess);
        }
    }
    wra_mutex_unlock(&ctx->client_lock);
    wra_fast_free(&ctx->host, cur);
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

/* Caller holds ctx->client_lock and active storage transaction. */
static void save_account_vid_marker(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->client == NULL || !wr_client_is_logged_in(ctx->client)
        || ctx->cache_dir[0] == '\0') {
        return;
    }
    if (wr_store_account_dir(ctx->client, ctx->ui_path_a, sizeof(ctx->ui_path_a)) != WR_OK) {
        return;
    }
    (void)wr_store_ensure_dir(ctx->ui_path_a);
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

/* Caller holds ctx->client_lock and active storage transaction. Removes .vid /
 * session.json / session.kv markers so explicit logout or a server-kicked
 * session cannot zombie-relogin on subsequent attach or restart. */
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
    void *stok = NULL;
    if (!wra_storage_begin(ctx, &stok)) {
        return;
    }
    wra_sess_probe_t *pr = (wra_sess_probe_t *)wra_fast_alloc(&ctx->host, sizeof(*pr));
    if (pr == NULL) {
        wra_storage_end(ctx, stok);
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
    wra_storage_end(ctx, stok);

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
    wra_large_free(&ctx->host, ctx->shelf);
    ctx->shelf       = NULL;
    ctx->shelf_count = 0u;
    ctx->shelf_cap   = 0u;
}

static void free_catalog_items(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    wra_large_free(&ctx->host, ctx->cat_items);
    wra_large_free(&ctx->host, ctx->cat_str_pool);
    ctx->cat_items          = NULL;
    ctx->cat_count          = 0u;
    ctx->cat_cap            = 0u;
    ctx->cat_str_pool       = NULL;
    ctx->cat_str_len        = 0u;
    ctx->cat_str_cap        = 0u;
    ctx->cat_oom            = false;
    ctx->cat_toc_stat_valid = false;
    ctx->cat_toc_size       = 0;
    ctx->cat_toc_mtime      = 0;
}

/* Caller holds ctx->client_lock and active storage transaction. */
static void flatten_single_line_inplace(char *s) {
    if (s == NULL) {
        return;
    }
    const unsigned char *r = (const unsigned char *)s;
    unsigned char *w = (unsigned char *)s;
    bool prev_sp = true;
    while (*r != '\0') {
        bool is_ws = false;
        size_t adv = 1u;
        if (*r == '\r' || *r == '\n' || *r == '\t' || *r == ' ') {
            is_ws = true;
        } else if (r[0] == 0xC2u && r[1] == 0xA0u) {
            is_ws = true;
            adv   = 2u;
        } else if (r[0] == 0xE2u && r[1] == 0x80u && r[2] >= 0x80u && r[2] <= 0x8Bu) {
            is_ws = true;
            adv   = 3u;
        } else if (r[0] == 0xE3u && r[1] == 0x80u && r[2] == 0x80u) {
            is_ws = true;
            adv   = 3u;
        }
        if (is_ws) {
            if (!prev_sp) {
                *w++    = ' ';
                prev_sp = true;
            }
            r += adv;
        } else {
            *w++    = *r++;
            prev_sp = false;
        }
    }
    while (w > (unsigned char *)s && w[-1] == ' ') {
        w--;
    }
    *w = '\0';
}

#define WRA_DISK_BOOK_NAME_CAP 72u
#define WRA_DISK_PROG_NAME_CAP 96u

typedef struct {
    char name[WRA_DISK_BOOK_NAME_CAP];
} wra_disk_book_name_t;

typedef struct {
    char name[WRA_DISK_PROG_NAME_CAP];
} wra_disk_prog_name_t;

typedef struct {
    bool                  books_known;
    wra_disk_book_name_t *books;
    uint32_t              books_count;
    uint32_t              books_cap;

    bool                  progress_known;
    wra_disk_prog_name_t *progs;
    uint32_t              progs_count;
    uint32_t              progs_cap;
} wra_disk_index_t;

static void wra_disk_index_free(const ibr_host_t *host, wra_disk_index_t *idx) {
    if (idx == NULL) {
        return;
    }
    wra_large_free(host, idx->books);
    wra_large_free(host, idx->progs);
    memset(idx, 0, sizeof(*idx));
}

static void heapsort_book_names(wra_disk_book_name_t *a, uint32_t n) {
    if (n < 2u) return;
    wra_disk_book_name_t tmp;
    for (uint32_t start = n / 2u; start > 0u; ) {
        start--;
        uint32_t root = start;
        while (root * 2u + 1u < n) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < n && strcmp(a[child].name, a[child + 1u].name) < 0) {
                child++;
            }
            if (strcmp(a[root].name, a[child].name) < 0) {
                tmp      = a[root];
                a[root]  = a[child];
                a[child] = tmp;
                root     = child;
            } else {
                break;
            }
        }
    }
    for (uint32_t end = n - 1u; end > 0u; --end) {
        tmp    = a[end];
        a[end] = a[0];
        a[0]   = tmp;
        uint32_t root = 0u;
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < end && strcmp(a[child].name, a[child + 1u].name) < 0) {
                child++;
            }
            if (strcmp(a[root].name, a[child].name) < 0) {
                tmp      = a[root];
                a[root]  = a[child];
                a[child] = tmp;
                root     = child;
            } else {
                break;
            }
        }
    }
}

static void heapsort_prog_names(wra_disk_prog_name_t *a, uint32_t n) {
    if (n < 2u) return;
    wra_disk_prog_name_t tmp;
    for (uint32_t start = n / 2u; start > 0u; ) {
        start--;
        uint32_t root = start;
        while (root * 2u + 1u < n) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < n && strcmp(a[child].name, a[child + 1u].name) < 0) {
                child++;
            }
            if (strcmp(a[root].name, a[child].name) < 0) {
                tmp      = a[root];
                a[root]  = a[child];
                a[child] = tmp;
                root     = child;
            } else {
                break;
            }
        }
    }
    for (uint32_t end = n - 1u; end > 0u; --end) {
        tmp    = a[end];
        a[end] = a[0];
        a[0]   = tmp;
        uint32_t root = 0u;
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < end && strcmp(a[child].name, a[child + 1u].name) < 0) {
                child++;
            }
            if (strcmp(a[root].name, a[child].name) < 0) {
                tmp      = a[root];
                a[root]  = a[child];
                a[child] = tmp;
                root     = child;
            } else {
                break;
            }
        }
    }
}

static bool wra_disk_has_book(const wra_disk_index_t *idx, const char *dir_name) {
    uint32_t lo = 0u;
    uint32_t hi = idx->books_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        int cmp = strcmp(idx->books[mid].name, dir_name);
        if (cmp < 0) {
            lo = mid + 1u;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            return true;
        }
    }
    return false;
}

static bool wra_disk_has_prog_file(const wra_disk_index_t *idx, const char *fname) {
    uint32_t lo = 0u;
    uint32_t hi = idx->progs_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        int cmp = strcmp(idx->progs[mid].name, fname);
        if (cmp < 0) {
            lo = mid + 1u;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            return true;
        }
    }
    return false;
}

static bool wra_disk_has_progress(const wra_disk_index_t *idx,
                                  const char *dir_name, int32_t version) {
    char key[WRA_DISK_PROG_NAME_CAP];
    int n = snprintf(key, sizeof(key), "%s-v%ld.wrp", dir_name, (long)version);
    if (n <= 0 || (size_t)n >= sizeof(key)) {
        return true;
    }
    if (wra_disk_has_prog_file(idx, key)) {
        return true;
    }
    int nb = snprintf(key, sizeof(key), "%s-v%ld.wrp.bak", dir_name, (long)version);
    if (nb <= 0 || (size_t)nb >= sizeof(key)) {
        return true;
    }
    return wra_disk_has_prog_file(idx, key);
}

static bool str_ends_with(const char *s, size_t slen, const char *sfx, size_t sfx_len) {
    return slen >= sfx_len && memcmp(s + slen - sfx_len, sfx, sfx_len) == 0;
}

/* Scan <account>/books and <account>/progress once so reload_shelf_from_disk()
 * skips hundreds of ENOENT FATFS syscalls for uncached shelf entries. */
static void build_shelf_disk_index(wra_ctx_t *ctx, wra_disk_index_t *idx) {
    memset(idx, 0, sizeof(*idx));
    if (ctx == NULL || ctx->client == NULL) {
        return;
    }
    char *dir_path = (char *)wra_fast_alloc(&ctx->host, WRA_PATH_CAP);
    if (dir_path == NULL) {
        return;
    }
    if (wr_store_account_dir(ctx->client, dir_path, WRA_PATH_CAP) != WR_OK) {
        wra_fast_free(&ctx->host, dir_path);
        return;
    }
    size_t base_len = strlen(dir_path);

    /* 1. Index <account>/books/ */
    if (base_len + 7u < WRA_PATH_CAP) {
        memcpy(dir_path + base_len, "/books", 7u);
        DIR *d = opendir(dir_path);
        if (d == NULL) {
            if (errno == ENOENT) {
                idx->books_known = true;
            }
        } else {
            bool ok = true;
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (de->d_name[0] == '.') continue;
                size_t nlen = strlen(de->d_name);
                if (nlen == 0u || nlen >= WRA_DISK_BOOK_NAME_CAP) {
                    ok = false;
                    break;
                }
                if (idx->books_count >= idx->books_cap) {
                    uint32_t ncap = (idx->books_cap == 0u) ? 16u : (idx->books_cap * 2u);
                    wra_disk_book_name_t *nb = (wra_disk_book_name_t *)wra_large_alloc(
                        &ctx->host, (size_t)ncap * sizeof(*nb));
                    if (nb == NULL) {
                        ok = false;
                        break;
                    }
                    if (idx->books_count > 0u) {
                        memcpy(nb, idx->books, (size_t)idx->books_count * sizeof(*nb));
                    }
                    wra_large_free(&ctx->host, idx->books);
                    idx->books     = nb;
                    idx->books_cap = ncap;
                }
                memcpy(idx->books[idx->books_count].name, de->d_name, nlen + 1u);
                idx->books_count++;
            }
            closedir(d);
            if (ok) {
                heapsort_book_names(idx->books, idx->books_count);
                idx->books_known = true;
            }
        }
    }

    /* 2. Index <account>/progress/ (.wrp and .wrp.bak entries) */
    if (base_len + 10u < WRA_PATH_CAP) {
        memcpy(dir_path + base_len, "/progress", 10u);
        DIR *d = opendir(dir_path);
        if (d == NULL) {
            if (errno == ENOENT) {
                idx->progress_known = true;
            }
        } else {
            bool ok = true;
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (de->d_name[0] == '.') continue;
                size_t nlen = strlen(de->d_name);
                if (!str_ends_with(de->d_name, nlen, ".wrp", 4u)
                    && !str_ends_with(de->d_name, nlen, ".wrp.bak", 8u)) {
                    continue;
                }
                if (nlen >= WRA_DISK_PROG_NAME_CAP) {
                    ok = false;
                    break;
                }
                if (idx->progs_count >= idx->progs_cap) {
                    uint32_t ncap = (idx->progs_cap == 0u) ? 16u : (idx->progs_cap * 2u);
                    wra_disk_prog_name_t *np = (wra_disk_prog_name_t *)wra_large_alloc(
                        &ctx->host, (size_t)ncap * sizeof(*np));
                    if (np == NULL) {
                        ok = false;
                        break;
                    }
                    if (idx->progs_count > 0u) {
                        memcpy(np, idx->progs, (size_t)idx->progs_count * sizeof(*np));
                    }
                    wra_large_free(&ctx->host, idx->progs);
                    idx->progs     = np;
                    idx->progs_cap = ncap;
                }
                memcpy(idx->progs[idx->progs_count].name, de->d_name, nlen + 1u);
                idx->progs_count++;
            }
            closedir(d);
            if (ok) {
                heapsort_prog_names(idx->progs, idx->progs_count);
                idx->progress_known = true;
            }
        }
    }

    wra_fast_free(&ctx->host, dir_path);
}

static void refresh_shelf_item_presentation_ex(wra_ctx_t *ctx, wra_shelf_item_t *it,
                                               const wra_disk_index_t *disk_idx) {
    if (ctx == NULL || it == NULL || ctx->client == NULL) {
        return;
    }
    if (it->book.format == WR_FORMAT_UNKNOWN) {
        it->book.format = (it->book.format_str[0] == 't' || it->book.format_str[0] == 'T')
                        ? WR_FORMAT_TXT
                        : WR_FORMAT_EPUB;
    }

    bool check_pos  = true;
    bool check_book = true;
    if (disk_idx != NULL && (disk_idx->progress_known || disk_idx->books_known)) {
        char dir_name[WRA_DISK_BOOK_NAME_CAP];
        if (wr_store_book_dir_name(it->book.book_id, dir_name, sizeof(dir_name))) {
            if (disk_idx->progress_known) {
                check_pos = wra_disk_has_progress(disk_idx, dir_name, it->book.version);
            }
            if (disk_idx->books_known) {
                check_book = wra_disk_has_book(disk_idx, dir_name);
            }
        }
    }

    memset(&it->local_pos, 0, sizeof(it->local_pos));
    it->has_local_pos = check_pos
                     && (wr_sync_load_position(ctx->client, it->book.book_id,
                                               it->book.version, &it->local_pos) == WR_OK
                         && it->local_pos.uid >= 0);

    memset(&it->stats, 0, sizeof(it->stats));
    if (check_book) {
        (void)wr_store_scan_book(ctx->client, &it->book, &it->stats, NULL, NULL);
    }

    if (it->cover_key[0] == '\0') {
        if (is_hex32_cover(it->book.cover)) {
            memcpy(it->cover_key, it->book.cover, WR_IMAGE_KEY_LEN);
        } else if (it->book.cover[0] != '\0') {
            (void)wr_book_cover_key(&it->book, it->cover_key);
        } else if (check_book) {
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
    flatten_single_line_inplace(it->subtitle_buf);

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

static void refresh_shelf_item_presentation(wra_ctx_t *ctx, wra_shelf_item_t *it) {
    refresh_shelf_item_presentation_ex(ctx, it, NULL);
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
    if (ctx->shelf_count >= WRA_SHELF_MAX_BOOKS) {
        return false;
    }
    if (ctx->shelf_count >= ctx->shelf_cap) {
        uint32_t ncap = (ctx->shelf_cap == 0u) ? 8u : (ctx->shelf_cap * 2u);
        if (ncap > WRA_SHELF_MAX_BOOKS) {
            ncap = WRA_SHELF_MAX_BOOKS;
        }
        wra_shelf_item_t *nb = (wra_shelf_item_t *)wra_large_alloc(&ctx->host,
                                                                   (size_t)ncap * sizeof(*nb));
        if (nb == NULL) {
            return false;
        }
        if (ctx->shelf_count > 0u) {
            memcpy(nb, ctx->shelf, (size_t)ctx->shelf_count * sizeof(*nb));
        }
        wra_large_free(&ctx->host, ctx->shelf);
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
    if (ctx->shelf_count < 2u) {
        return;
    }
    wra_shelf_item_t *key_ptr = (wra_shelf_item_t *)wra_fast_alloc(&ctx->host, sizeof(*key_ptr));
    if (key_ptr == NULL) {
        return;
    }
    for (uint32_t i = 1u; i < ctx->shelf_count; i++) {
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
    }
    wra_fast_free(&ctx->host, key_ptr);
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
    bool logged = false;
    ctx->ui_sess.user_name[0] = '\0';
    if (ctx->client != NULL) {
        wra_mutex_lock(&ctx->client_lock);
        logged = wr_client_is_logged_in(ctx->client);
        wr_client_get_session(ctx->client, &ctx->ui_sess);
        wra_mutex_unlock(&ctx->client_lock);
    }
    if (ctx->ui_sess.user_name[0] != '\0') {
        snprintf(ctx->shelf_heading, sizeof(ctx->shelf_heading),
                 "%s 的书架", ctx->ui_sess.user_name);
    } else {
        snprintf(ctx->shelf_heading, sizeof(ctx->shelf_heading), "我的书架");
    }
    const char *net_str = wra_is_online(ctx)
                        ? (logged ? "已登录" : "未登录")
                        : "离线书架";
    snprintf(ctx->status_buf, sizeof(ctx->status_buf),
             "%s · 共 %lu 本", net_str, (unsigned long)ctx->shelf_count);
}

static uint32_t find_shelf_idx_by_book_id(const wra_ctx_t *ctx, const char *book_id) {
    if (ctx == NULL || book_id == NULL) {
        return UINT32_MAX;
    }
    for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
        if (strcmp(ctx->shelf[i].book.book_id, book_id) == 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

typedef struct {
    wra_screen_t  return_screen;
    bool          return_has_book;
    uint32_t      return_shelf_idx;
    const char   *return_book_id;
    int32_t       return_book_version;
    rd_position_t return_pos;
} wra_conflict_return_t;

static void clear_all_deferred_conflicts(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    ctx->conflict_active              = false;
    ctx->conflict_return_has_book     = false;
    ctx->conflict_return_book_id[0]   = '\0';
    ctx->conflict_return_book_version = 0;
    memset(&ctx->conflict_return_pos, 0, sizeof(ctx->conflict_return_pos));
    memset(ctx->deferred_conflicts, 0, sizeof(ctx->deferred_conflicts));
}

static wra_deferred_conflict_t *find_deferred_conflict(wra_ctx_t *ctx,
                                                       const char *account_vid,
                                                       const char *book_id,
                                                       int32_t version) {
    if (ctx == NULL || book_id == NULL || book_id[0] == '\0') {
        return NULL;
    }
    const char *vid = (account_vid != NULL) ? account_vid : "";
    for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
        wra_deferred_conflict_t *d = &ctx->deferred_conflicts[i];
        if (d->active
            && d->book.version == version
            && strcmp(d->book.book_id, book_id) == 0
            && strcmp(d->account_vid, vid) == 0) {
            return d;
        }
    }
    return NULL;
}

static void upsert_deferred_conflict(wra_ctx_t *ctx,
                                     const char *account_vid,
                                     const wr_book_t *book,
                                     const wr_sync_record_t *local_rec,
                                     const wr_progress_t *observed,
                                     bool set_dismissed,
                                     bool dismissed_val) {
    if (ctx == NULL || book == NULL || book->book_id[0] == '\0'
        || local_rec == NULL || observed == NULL) {
        return;
    }
    const char *vid = (account_vid != NULL) ? account_vid : "";
    wra_deferred_conflict_t *slot = find_deferred_conflict(ctx, vid, book->book_id, book->version);
    if (slot == NULL) {
        for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
            if (!ctx->deferred_conflicts[i].active) {
                slot = &ctx->deferred_conflicts[i];
                break;
            }
        }
    }
    if (slot == NULL) {
        for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
            if (ctx->deferred_conflicts[i].dismissed_once) {
                slot = &ctx->deferred_conflicts[i];
                break;
            }
        }
    }
    if (slot == NULL) {
        slot = &ctx->deferred_conflicts[0];
    }
    bool prev_dismissed = slot->active ? slot->dismissed_once : false;
    slot->active         = true;
    slot->dismissed_once = set_dismissed ? dismissed_val : prev_dismissed;
    wra_copy_str(slot->account_vid, sizeof(slot->account_vid), vid);
    slot->book           = *book;
    slot->local_rec      = *local_rec;
    slot->observed_cloud = *observed;
}

static void remove_deferred_conflict(wra_ctx_t *ctx,
                                     const char *account_vid,
                                     const char *book_id,
                                     int32_t version) {
    wra_deferred_conflict_t *d = find_deferred_conflict(ctx, account_vid, book_id, version);
    if (d != NULL) {
        memset(d, 0, sizeof(*d));
    }
}

static void prune_stale_deferred_conflicts(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    bool logged = false;
    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
        wr_client_get_session(ctx->client, &ctx->ui_sess);
        logged = true;
    }
    wra_mutex_unlock(&ctx->client_lock);

    for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
        wra_deferred_conflict_t *d = &ctx->deferred_conflicts[i];
        if (!d->active) {
            continue;
        }
        bool stale = !logged
                  || (d->account_vid[0] != '\0'
                      && strcmp(d->account_vid, ctx->ui_sess.vid) != 0);
        if (!stale) {
            uint32_t sidx = find_shelf_idx_by_book_id(ctx, d->book.book_id);
            if (sidx < ctx->shelf_count
                && ctx->shelf[sidx].book.version != d->book.version) {
                stale = true;
            }
        }
        if (stale) {
            memset(d, 0, sizeof(*d));
        }
    }
}

static void present_conflict_modal(wra_ctx_t *ctx,
                                   uint32_t shelf_idx,
                                   const char *account_vid,
                                   const wr_book_t *book,
                                   const wr_sync_record_t *local_rec,
                                   const wr_progress_t *observed,
                                   const wra_conflict_return_t *ret) {
    if (ctx == NULL || book == NULL || local_rec == NULL || observed == NULL) {
        return;
    }
    if (ctx->screen != WRA_SCREEN_CONFLICT_MODAL && ret != NULL) {
        ctx->conflict_return_screen = (ret->return_screen == WRA_SCREEN_CONFLICT_MODAL)
                                    ? WRA_SCREEN_SHELF
                                    : ret->return_screen;
        ctx->conflict_return_has_book     = ret->return_has_book;
        ctx->conflict_return_shelf_idx    = ret->return_shelf_idx;
        wra_copy_str(ctx->conflict_return_book_id, sizeof(ctx->conflict_return_book_id),
                     ret->return_book_id);
        ctx->conflict_return_book_version = ret->return_book_version;
        ctx->conflict_return_pos          = ret->return_pos;
    } else if (ctx->screen != WRA_SCREEN_CONFLICT_MODAL) {
        ctx->conflict_return_screen       = ctx->screen;
        ctx->conflict_return_has_book     = false;
        ctx->conflict_return_shelf_idx    = UINT32_MAX;
        ctx->conflict_return_book_id[0]   = '\0';
        ctx->conflict_return_book_version = 0;
        memset(&ctx->conflict_return_pos, 0, sizeof(ctx->conflict_return_pos));
    }

    ctx->conflict_shelf_idx      = shelf_idx;
    wra_copy_str(ctx->conflict_account_vid, sizeof(ctx->conflict_account_vid), account_vid);
    ctx->conflict_book           = *book;
    ctx->conflict_local_rec      = *local_rec;
    ctx->conflict_observed_cloud = *observed;
    ctx->conflict_active         = true;

    const char *bname = (ctx->conflict_book.title[0] != '\0')
                      ? ctx->conflict_book.title
                      : ctx->conflict_book.book_id;
    if (ctx->conflict_observed_cloud.present) {
        snprintf(ctx->conflict_body, sizeof(ctx->conflict_body),
                 "《%s》检测到多端阅读进度冲突：本地第 %ld 章(偏移 %ld)，"
                 "云端第 %ld 章(偏移 %ld)。请选择处理方式：",
                 bname,
                 (long)ctx->conflict_local_rec.chapter_idx,
                 (long)ctx->conflict_local_rec.units,
                 (long)ctx->conflict_observed_cloud.chapter_idx,
                 (long)ctx->conflict_observed_cloud.chapter_offset);
    } else {
        snprintf(ctx->conflict_body, sizeof(ctx->conflict_body),
                 "《%s》云端进度与本地基线不一致：本地第 %ld 章(偏移 %ld)，"
                 "云端暂无记录。请选择处理方式：",
                 bname,
                 (long)ctx->conflict_local_rec.chapter_idx,
                 (long)ctx->conflict_local_rec.units);
    }

    ctx->screen = WRA_SCREEN_CONFLICT_MODAL;
    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
}

static void reload_shelf_from_disk(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    free_shelf_items(ctx);
    if (!wra_client_logged_in_locked(ctx)) {
        prune_stale_deferred_conflicts(ctx);
        update_shelf_status_text(ctx);
        return;
    }

    wra_mutex_lock(&ctx->client_lock);
    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
        save_account_vid_marker(ctx);
        (void)wr_store_migrate_v2(ctx->client);
        /* Use authoritative shelf.jsonl snapshot when present; fall back to
         * books/<dir>/meta.json discovery only if shelf.jsonl is absent/corrupt. */
        if (wr_store_load_shelf(ctx->client, append_shelf_book_cb, ctx) != WR_OK) {
            (void)wr_store_list_books(ctx->client, append_shelf_book_cb, ctx);
        }
        wra_disk_index_t disk_idx;
        memset(&disk_idx, 0, sizeof(disk_idx));
        if (ctx->shelf_count >= 4u) {
            build_shelf_disk_index(ctx, &disk_idx);
        }
        for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
            refresh_shelf_item_presentation_ex(ctx, &ctx->shelf[i],
                                               (ctx->shelf_count >= 4u) ? &disk_idx : NULL);
        }
        wra_disk_index_free(&ctx->host, &disk_idx);
        wra_storage_end(ctx, stok);
    }
    wra_mutex_unlock(&ctx->client_lock);

    sort_shelf_by_recency(ctx);
    if (ctx->selected_shelf_idx >= ctx->shelf_count) {
        ctx->selected_shelf_idx = 0u;
    }
    prune_stale_deferred_conflicts(ctx);
    update_shelf_status_text(ctx);
}

static const char *wra_cat_str(const wra_ctx_t *ctx, uint32_t off) {
    if (ctx == NULL || ctx->cat_str_pool == NULL || off == WRA_CAT_STR_EMPTY
        || (size_t)off >= ctx->cat_str_len) {
        return "";
    }
    return ctx->cat_str_pool + off;
}

static bool wra_pool_append_str(const ibr_host_t *host,
                                char **pool, size_t *len, size_t *cap,
                                const char *s, size_t max_len, uint32_t *out_off) {
    *out_off = WRA_CAT_STR_EMPTY;
    if (s == NULL || s[0] == '\0') {
        return true;
    }
    size_t slen = 0u;
    while (slen + 1u < max_len && s[slen] != '\0') {
        slen++;
    }
    if (slen == 0u) {
        return true;
    }
    size_t need = slen + 1u;
    if (need > SIZE_MAX - *len) {
        return false;
    }
    if (*len + need > *cap) {
        size_t ncap = (*cap == 0u) ? 4096u : *cap;
        while (ncap < *len + need) {
            if (ncap > SIZE_MAX / 2u) {
                ncap = *len + need;
                break;
            }
            ncap *= 2u;
        }
        char *np = (char *)wra_large_alloc(host, ncap);
        if (np == NULL) {
            return false;
        }
        if (*len > 0u && *pool != NULL) {
            memcpy(np, *pool, *len);
        }
        wra_large_free(host, *pool);
        *pool = np;
        *cap  = ncap;
    }
    if (*len >= (size_t)WRA_CAT_STR_EMPTY) {
        return false;
    }
    *out_off = (uint32_t)(*len);
    memcpy(*pool + *len, s, slen);
    (*pool)[*len + slen] = '\0';
    *len += need;
    return true;
}

static void wra_cat_reserve(wra_ctx_t *ctx, int32_t hint_count) {
    if (ctx == NULL || hint_count <= 0 || ctx->cat_cap > 0u) {
        return;
    }
    uint32_t want = (uint32_t)hint_count;
    if (want > (uint32_t)WR_SYNC_MAX_CHAPTERS) {
        want = (uint32_t)WR_SYNC_MAX_CHAPTERS;
    }
    wra_cat_item_t *ni = (wra_cat_item_t *)wra_large_alloc(&ctx->host,
                                                           (size_t)want * sizeof(*ni));
    if (ni != NULL) {
        ctx->cat_items = ni;
        ctx->cat_cap   = want;
    }
    size_t str_hint = (size_t)want * 36u;
    if (str_hint < 4096u) {
        str_hint = 4096u;
    }
    if (str_hint > 256u * 1024u) {
        str_hint = 256u * 1024u;
    }
    char *sp = (char *)wra_large_alloc(&ctx->host, str_hint);
    if (sp != NULL) {
        ctx->cat_str_pool = sp;
        ctx->cat_str_cap  = str_hint;
    }
}

static void wra_cat_item_to_chapter(const wra_ctx_t *ctx, const wra_cat_item_t *it,
                                    wr_chapter_t *out) {
    memset(out, 0, sizeof(*out));
    if (it == NULL) {
        return;
    }
    out->chapter_uid = it->chapter_uid;
    out->chapter_idx = it->chapter_idx;
    out->level       = it->level;
    out->word_count  = it->word_count;
    out->paid        = it->paid;
    wra_copy_str(out->title, sizeof(out->title), wra_cat_str(ctx, it->title_off));
    wra_copy_str(out->tar, sizeof(out->tar), wra_cat_str(ctx, it->tar_off));
}

static bool wra_cat_stream_iter_cb(size_t index, wr_chapter_t *out, void *raw) {
    const wra_ctx_t *ctx = (const wra_ctx_t *)raw;
    if (ctx == NULL || out == NULL || index >= (size_t)ctx->cat_count) {
        return false;
    }
    wra_cat_item_to_chapter(ctx, &ctx->cat_items[index], out);
    return true;
}

static bool wra_open_cat_iter_cb(uint32_t index, wr_chapter_t *out_chapter,
                                 rd_chapter_meta_t *out_meta, bool *out_has_meta,
                                 void *raw) {
    const wra_ctx_t *ctx = (const wra_ctx_t *)raw;
    if (ctx == NULL || out_chapter == NULL || index >= ctx->cat_count) {
        return false;
    }
    const wra_cat_item_t *cit = &ctx->cat_items[index];
    wra_cat_item_to_chapter(ctx, cit, out_chapter);
    if (out_meta != NULL) {
        memset(out_meta, 0, sizeof(*out_meta));
        out_meta->chapter_uid   = (uint32_t)cit->chapter_uid;
        out_meta->text_raw_size = cit->text_raw_size;
        out_meta->flags         = cit->ikc_flags;
        out_meta->missing       = !(cit->src_state == WR_IKC_SRC_IKC
                                    || cit->src_state == WR_IKC_SRC_BOOK_IKB);
    }
    if (out_has_meta != NULL) {
        *out_has_meta = true;
    }
    return true;
}

static void wra_batch_list_free(const ibr_host_t *host, wra_batch_list_t *list) {
    if (list == NULL || host == NULL) {
        return;
    }
    wra_large_free(host, list->str_pool);
    wra_large_free(host, list->items);
    wra_fast_free(host, list);
}

static void wra_batch_entry_to_chapter(const wra_batch_list_t *list, uint32_t idx,
                                       wr_chapter_t *out) {
    memset(out, 0, sizeof(*out));
    if (list == NULL || idx >= list->count) {
        return;
    }
    const wra_batch_entry_t *e = &list->items[idx];
    out->chapter_uid = e->chapter_uid;
    out->chapter_idx = e->chapter_idx;
    out->level       = e->level;
    out->word_count  = e->word_count;
    out->paid        = e->paid;
    if (e->title_off != WRA_CAT_STR_EMPTY && list->str_pool != NULL
        && (size_t)e->title_off < list->str_len) {
        wra_copy_str(out->title, sizeof(out->title), list->str_pool + e->title_off);
    }
    if (e->tar_off != WRA_CAT_STR_EMPTY && list->str_pool != NULL
        && (size_t)e->tar_off < list->str_len) {
        wra_copy_str(out->tar, sizeof(out->tar), list->str_pool + e->tar_off);
    }
}

static bool append_cat_chapter_cb(const wr_chapter_t *ch, void *raw) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw;
    if (ctx == NULL || ch == NULL) {
        return true;
    }
    if (ctx->cat_count >= (uint32_t)WR_SYNC_MAX_CHAPTERS) {
        ctx->cat_oom = true;
        return false;
    }
    if (ctx->cat_count >= ctx->cat_cap) {
        uint32_t ncap = (ctx->cat_cap == 0u) ? 16u : (ctx->cat_cap * 2u);
        if (ncap > (uint32_t)WR_SYNC_MAX_CHAPTERS) {
            ncap = (uint32_t)WR_SYNC_MAX_CHAPTERS;
        }
        wra_cat_item_t *ni = (wra_cat_item_t *)wra_large_alloc(&ctx->host,
                                                               (size_t)ncap * sizeof(*ni));
        if (ni == NULL) {
            ctx->cat_oom = true;
            return false;
        }
        if (ctx->cat_count > 0u) {
            memcpy(ni, ctx->cat_items, (size_t)ctx->cat_count * sizeof(*ni));
        }
        wra_large_free(&ctx->host, ctx->cat_items);
        ctx->cat_items = ni;
        ctx->cat_cap   = ncap;
    }
    uint32_t title_off = WRA_CAT_STR_EMPTY;
    uint32_t tar_off   = WRA_CAT_STR_EMPTY;
    if (!wra_pool_append_str(&ctx->host, &ctx->cat_str_pool, &ctx->cat_str_len, &ctx->cat_str_cap,
                             ch->title, sizeof(ch->title), &title_off)
        || !wra_pool_append_str(&ctx->host, &ctx->cat_str_pool, &ctx->cat_str_len, &ctx->cat_str_cap,
                                ch->tar, sizeof(ch->tar), &tar_off)) {
        ctx->cat_oom = true;
        return false;
    }
    wra_cat_item_t *dst = &ctx->cat_items[ctx->cat_count++];
    memset(dst, 0, sizeof(*dst));
    dst->chapter_uid = ch->chapter_uid;
    dst->chapter_idx = ch->chapter_idx;
    dst->level       = ch->level;
    dst->word_count  = ch->word_count;
    dst->paid        = ch->paid;
    dst->title_off   = title_off;
    dst->tar_off     = tar_off;
    return true;
}

/* Single-pass batch catalog status query (P2: 1 book.ikb open/index scan). */
static void refresh_catalog_badges(wra_ctx_t *ctx) {
    if (ctx == NULL || ctx->client == NULL || ctx->cat_count == 0u) {
        return;
    }

    int32_t min_lv = 255;
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        int32_t lv = (ctx->cat_items[i].level < 0) ? 0 : ctx->cat_items[i].level;
        if (lv < min_lv) {
            min_lv = lv;
        }
    }
    if (min_lv > 6) {
        min_lv = 0;
    }

    int32_t *uids = (int32_t *)wra_large_alloc(&ctx->host,
                                               (size_t)ctx->cat_count * sizeof(int32_t));
    wr_ikc_chapter_status_t *statuses = (wr_ikc_chapter_status_t *)wra_large_alloc(
        &ctx->host, (size_t)ctx->cat_count * sizeof(wr_ikc_chapter_status_t));
    if (uids == NULL || statuses == NULL) {
        wra_large_free(&ctx->host, statuses);
        wra_large_free(&ctx->host, uids);
        return;
    }

    bool invalid_uid = false;
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        if (ctx->cat_items[i].chapter_uid < 0) {
            invalid_uid = true;
            uids[i] = 0;
        } else {
            uids[i] = ctx->cat_items[i].chapter_uid;
        }
    }

    wr_ikb_batch_stats_t bstats;
    memset(&bstats, 0, sizeof(bstats));
    wr_ikb_batch_report_t breport;
    memset(&breport, 0, sizeof(breport));
    wr_err_t brc = WR_ERR_INVALID_ARG;
    if (!invalid_uid) {
        brc = WR_ERR_STORAGE;
        wra_mutex_lock(&ctx->client_lock);
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            brc = wr_ikb_resolve_chapters_batch_ex(ctx->client, &ctx->cat_book,
                                                   uids, (size_t)ctx->cat_count,
                                                   NULL, statuses, &bstats, &breport);
            wra_storage_end(ctx, stok);
        }
        wra_mutex_unlock(&ctx->client_lock);
    }

    wra_mutex_lock(&ctx->job_lock);
    ctx->stats.catalog_batch_queries++;
    ctx->stats.last_catalog_ikb_opens        = bstats.book_ikb_opens;
    ctx->stats.last_catalog_ikb_index_scans  = bstats.book_ikb_index_scans;
    ctx->stats.last_catalog_ikb_header_reads = bstats.book_ikb_header_reads;
    ctx->stats.last_catalog_ikb_index_reads  = bstats.book_ikb_index_reads;
    wra_mutex_unlock(&ctx->job_lock);

    uint32_t ready_cnt = 0u;
    ikb_err_t batch_mapped = (brc == WR_OK) ? IKB_OK : rd_source_weread_map_wr_err(brc);

    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        wra_cat_item_t *it = &ctx->cat_items[i];
        int32_t lv = (it->level < min_lv) ? 0 : (it->level - min_lv);
        if (lv > 6) lv = 6;
        it->indent = (uint8_t)lv;
        snprintf(it->meta_buf, sizeof(it->meta_buf), "#%lu", (unsigned long)(i + 1u));

        if (brc != WR_OK) {
            it->corrupt       = true;
            it->init_err      = batch_mapped;
            it->src_state     = WR_IKC_MISSING;
            it->text_raw_size = 0u;
            it->ikc_flags     = 0u;
            it->badge_str     = "损坏";
            continue;
        }

        const wr_ikc_chapter_status_t *st = &statuses[i];
        if (st->err != WR_OK) {
            it->corrupt       = true;
            it->init_err      = rd_source_weread_map_wr_err(st->err);
            it->src_state     = WR_IKC_MISSING;
            it->text_raw_size = 0u;
            it->ikc_flags     = 0u;
            it->badge_str     = "损坏";
        } else {
            it->corrupt       = false;
            it->init_err      = IKB_OK;
            it->src_state     = st->source;
            it->text_raw_size = st->text_raw_size;
            it->ikc_flags     = st->ikc_flags;
            if (st->source == WR_IKC_SRC_IKC || st->source == WR_IKC_SRC_BOOK_IKB) {
                ready_cnt++;
                it->badge_str = ((it->ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u)
                              ? "缺图"
                              : "已就绪";
            } else if (st->source != WR_IKC_MISSING) {
                it->badge_str = "待展开";
            } else {
                it->badge_str = it->paid ? "需购买" : "未缓存";
            }
        }
    }

    wra_large_free(&ctx->host, statuses);
    wra_large_free(&ctx->host, uids);

    snprintf(ctx->status_buf, sizeof(ctx->status_buf),
             "就绪 %lu/%lu 章", (unsigned long)ready_cnt, (unsigned long)ctx->cat_count);
}

static bool stat_book_toc_locked(wra_ctx_t *ctx, const wr_book_t *book,
                                 int64_t *out_size, int64_t *out_mtime) {
    if (ctx == NULL || ctx->client == NULL || book == NULL) {
        return false;
    }
    char *path = (char *)wra_fast_alloc(&ctx->host, WRA_PATH_CAP);
    if (path == NULL) {
        return false;
    }
    bool ok = false;
    struct stat st;
    if (wr_store_toc_path(ctx->client, book, path, WRA_PATH_CAP) == WR_OK
        && stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        *out_size  = (int64_t)st.st_size;
        *out_mtime = (int64_t)st.st_mtime;
        ok = true;
    }
    wra_fast_free(&ctx->host, path);
    return ok;
}

static ikb_err_t load_catalog_for_shelf_book(wra_ctx_t *ctx, uint32_t shelf_idx) {
    if (ctx == NULL || ctx->client == NULL || shelf_idx >= ctx->shelf_count) {
        return IKB_ERR_NOT_FOUND;
    }

    const wr_book_t *target = &ctx->shelf[shelf_idx].book;
    wr_book_format_t target_fmt = target->format;
    if (target_fmt == WR_FORMAT_UNKNOWN) {
        target_fmt = (target->format_str[0] == 't' || target->format_str[0] == 'T')
                   ? WR_FORMAT_TXT
                   : WR_FORMAT_EPUB;
    }

    /* Fast path: reuse parsed catalog in RAM when the same book/version is
     * already loaded and toc.jsonl on disk is unchanged (size + mtime match). */
    bool reuse_loaded = false;
    int64_t toc_sz = 0;
    int64_t toc_mt = 0;
    bool have_toc_stat = false;
    if (ctx->cat_count > 0u
        && ctx->cat_toc_stat_valid
        && ctx->cat_book.version == target->version
        && ctx->cat_book.format == target_fmt
        && strcmp(ctx->cat_book.book_id, target->book_id) == 0) {
        wra_mutex_lock(&ctx->client_lock);
        void *stok0 = NULL;
        if (wra_storage_begin(ctx, &stok0)) {
            have_toc_stat = stat_book_toc_locked(ctx, &ctx->cat_book, &toc_sz, &toc_mt);
            wra_storage_end(ctx, stok0);
        }
        wra_mutex_unlock(&ctx->client_lock);
        if (have_toc_stat && toc_sz == ctx->cat_toc_size && toc_mt == ctx->cat_toc_mtime) {
            reuse_loaded = true;
        }
    }

    if (reuse_loaded) {
        ctx->cat_shelf_idx   = shelf_idx;
        ctx->cat_book        = *target;
        ctx->cat_book.format = target_fmt;
        const char *btitle = (ctx->cat_book.title[0] != '\0')
                           ? ctx->cat_book.title
                           : ctx->cat_book.book_id;
        snprintf(ctx->cat_heading, sizeof(ctx->cat_heading), "目录 · %s", btitle);
        refresh_catalog_badges(ctx);
        return IKB_OK;
    }

    free_catalog_items(ctx);
    ctx->cat_shelf_idx   = shelf_idx;
    ctx->cat_book        = *target;
    ctx->cat_book.format = target_fmt;
    wra_cat_reserve(ctx, ctx->cat_book.chapter_size);

    wr_err_t rc = WR_ERR_STORAGE;
    wra_mutex_lock(&ctx->client_lock);
    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
        rc = wr_store_load_catalog(ctx->client, &ctx->cat_book,
                                   append_cat_chapter_cb, ctx);
        if (rc == WR_OK && ctx->cat_count > 0u
            && stat_book_toc_locked(ctx, &ctx->cat_book, &toc_sz, &toc_mt)) {
            ctx->cat_toc_stat_valid = true;
            ctx->cat_toc_size       = toc_sz;
            ctx->cat_toc_mtime      = toc_mt;
        }
        wra_storage_end(ctx, stok);
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (ctx->cat_oom || rc == WR_ERR_NOMEM) {
        free_catalog_items(ctx);
        return IKB_ERR_NOMEM;
    }

    if ((rc != WR_OK || ctx->cat_count == 0u) && wra_is_online(ctx)
        && ctx->http_backend != NULL) {
        free_catalog_items(ctx);
        wra_cat_reserve(ctx, ctx->cat_book.chapter_size);
        wra_worker_hal_t *wh = (wra_worker_hal_t *)wra_fast_alloc(&ctx->host, sizeof(*wh));
        wr_session_t *sess = (wr_session_t *)wra_fast_alloc(&ctx->host, sizeof(*sess));
        char *dev_id = (char *)wra_fast_alloc(&ctx->host, WR_MAX_DEVICE_ID_LEN);
        if (wh != NULL && sess != NULL && dev_id != NULL) {
            bool logged = false;
            wra_snapshot_client_identity(ctx, dev_id, sess, &logged);
            if (logged) {
                wr_client_t *wc = wra_create_worker_client(ctx, NULL, false,
                                                           dev_id, sess, true, wh);
                if (wc != NULL) {
                    int64_t sk = 0;
                    rc = wr_book_get_chapters(wc, ctx->cat_book.book_id, 0,
                                              append_cat_chapter_cb, ctx, &sk);
                    wr_client_destroy(wc);
                }
            }
        }
        wra_fast_free(&ctx->host, dev_id);
        wra_fast_free(&ctx->host, sess);
        wra_fast_free(&ctx->host, wh);

        if (ctx->cat_oom || rc == WR_ERR_NOMEM) {
            free_catalog_items(ctx);
            return IKB_ERR_NOMEM;
        }
        if (rc != WR_OK) {
            free_catalog_items(ctx);
            return IKB_ERR_NOT_FOUND;
        }

        if (ctx->cat_count > 0u) {
            wra_mutex_lock(&ctx->client_lock);
            void *st2 = NULL;
            if (wra_storage_begin(ctx, &st2)) {
                if (wr_store_save_catalog_stream(ctx->client, &ctx->cat_book,
                                                 ctx->cat_count,
                                                 wra_cat_stream_iter_cb, ctx) == WR_OK
                    && stat_book_toc_locked(ctx, &ctx->cat_book, &toc_sz, &toc_mt)) {
                    ctx->cat_toc_stat_valid = true;
                    ctx->cat_toc_size       = toc_sz;
                    ctx->cat_toc_mtime      = toc_mt;
                }
                wra_storage_end(ctx, st2);
            }
            wra_mutex_unlock(&ctx->client_lock);
        }
    }

    if (rc != WR_OK || ctx->cat_count == 0u) {
        free_catalog_items(ctx);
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
static void wra_io_worker_fn(void *raw);

static uint8_t *push_completion_locked(wra_ctx_t *ctx, const wra_completion_t *in_comp) {
    uint8_t *dropped_png = NULL;
    if (ctx->comp_count >= WRA_COMP_RING_CAP) {
        wra_completion_t *old = &ctx->comp_ring[ctx->comp_head];
        if (old->kind == WRA_COMP_QR_READY && old->u.qr_ready.png_data != NULL) {
            dropped_png = old->u.qr_ready.png_data;
            old->u.qr_ready.png_data = NULL;
        }
        ctx->comp_head = (ctx->comp_head + 1u) % WRA_COMP_RING_CAP;
        ctx->comp_count--;
    }
    uint32_t tail = (ctx->comp_head + ctx->comp_count) % WRA_COMP_RING_CAP;
    ctx->comp_ring[tail] = *in_comp;
    ctx->comp_count++;
    return dropped_png;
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

static void submit_reader_job(wra_ctx_t *ctx, wra_job_kind_t kind,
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
        bool same_uid = (kind == WRA_JOB_PUSH_SYNC
                         || kind == WRA_JOB_FETCH_CLOUD_PROGRESS)
                     || (sl->u.reader.chapter_uid == chapter_uid);
        if (same_uid
            && jobs_can_coalesce(sl->kind, kind)
            && sl->u.reader.book.version == book->version
            && strcmp(sl->account_vid, vid) == 0
            && strcmp(sl->u.reader.book.book_id, book->book_id) == 0) {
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
    free_sl->owner                = ctx;
    free_sl->in_use               = true;
    free_sl->kind                 = kind;
    free_sl->host_doc_gen         = host_doc_gen;
    free_sl->suspend_epoch        = ctx->suspend_epoch;
    free_sl->online_epoch         = ctx->online_epoch;
    wra_copy_str(free_sl->account_vid, sizeof(free_sl->account_vid), vid);
    free_sl->u.reader.book        = *book;
    if (chapter != NULL) {
        free_sl->u.reader.chapter = *chapter;
    } else {
        free_sl->u.reader.chapter.chapter_uid = (int32_t)chapter_uid;
        free_sl->u.reader.chapter.chapter_idx = 1;
    }
    free_sl->u.reader.chapter_uid = chapter_uid;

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

static bool submit_qr_job(wra_ctx_t *ctx, wra_job_kind_t kind, uint64_t online_epoch,
                          const char *uuid, int last_errcode, uint8_t poll_round,
                          bool scanned_notified) {
    if (ctx == NULL) {
        return false;
    }
    wra_mutex_lock(&ctx->job_lock);
    if (ctx->suspended || ctx->shutting_down || online_epoch != ctx->online_epoch) {
        wra_mutex_unlock(&ctx->job_lock);
        return false;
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
        return false;
    }

    memset(free_sl, 0, sizeof(*free_sl));
    free_sl->owner                 = ctx;
    free_sl->in_use                = true;
    free_sl->kind                  = kind;
    free_sl->suspend_epoch         = ctx->suspend_epoch;
    free_sl->online_epoch          = online_epoch;
    if (uuid != NULL) {
        wra_copy_str(free_sl->u.qr.uuid, sizeof(free_sl->u.qr.uuid), uuid);
    }
    free_sl->u.qr.last_errcode     = last_errcode;
    free_sl->u.qr.poll_round       = poll_round;
    free_sl->u.qr.scanned_notified = scanned_notified;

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
            return false;
        }
    } else {
        wra_io_worker_fn(free_sl);
    }
    return true;
}

static bool submit_shelf_sync_job(wra_ctx_t *ctx, uint64_t online_epoch,
                                  const wr_session_t *seed_sess, bool has_seed_sess) {
    if (ctx == NULL) {
        return false;
    }
    wra_mutex_lock(&ctx->job_lock);
    if (ctx->suspended || ctx->shutting_down || online_epoch != ctx->online_epoch) {
        wra_mutex_unlock(&ctx->job_lock);
        return false;
    }
    if (ctx->shelf_sync_inflight && ctx->shelf_sync_epoch == online_epoch) {
        ctx->stats.jobs_coalesced++;
        wra_mutex_unlock(&ctx->job_lock);
        return true;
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
        return false;
    }

    memset(free_sl, 0, sizeof(*free_sl));
    free_sl->owner                 = ctx;
    free_sl->in_use                = true;
    free_sl->kind                  = WRA_JOB_SHELF_SYNC;
    free_sl->suspend_epoch         = ctx->suspend_epoch;
    free_sl->online_epoch          = online_epoch;
    free_sl->u.shelf.has_seed_sess = has_seed_sess;
    if (has_seed_sess && seed_sess != NULL) {
        free_sl->u.shelf.seed_sess = *seed_sess;
        wra_copy_str(free_sl->account_vid, sizeof(free_sl->account_vid), seed_sess->vid);
    }

    ctx->shelf_sync_inflight = true;
    ctx->shelf_sync_epoch    = online_epoch;
    ctx->inflight_jobs++;
    ctx->stats.inflight_jobs = ctx->inflight_jobs;
    ctx->stats.jobs_submitted++;
    wra_mutex_unlock(&ctx->job_lock);

    if (ctx->host.pal != NULL && ctx->host.pal->task.submit_io != NULL) {
        if (ctx->host.pal->task.submit_io(ctx->host.pal->task.ctx,
                                          wra_io_worker_fn, free_sl) != IKB_OK) {
            wra_mutex_lock(&ctx->job_lock);
            free_sl->in_use = false;
            if (ctx->shelf_sync_epoch == online_epoch) {
                ctx->shelf_sync_inflight = false;
            }
            if (ctx->inflight_jobs > 0u) {
                ctx->inflight_jobs--;
            }
            ctx->stats.inflight_jobs = ctx->inflight_jobs;
            wra_mutex_unlock(&ctx->job_lock);
            return false;
        }
    } else {
        wra_io_worker_fn(free_sl);
    }
    return true;
}

static bool submit_batch_cache_job(wra_ctx_t *ctx, uint64_t batch_epoch,
                                   const char *account_vid, const wr_book_t *book,
                                   wra_batch_list_t *list) {
    if (ctx == NULL || book == NULL || list == NULL || list->count == 0u) {
        return false;
    }
    wra_mutex_lock(&ctx->job_lock);
    if (ctx->suspended || ctx->shutting_down || batch_epoch != ctx->batch_epoch) {
        wra_mutex_unlock(&ctx->job_lock);
        return false;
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
        return false;
    }

    memset(free_sl, 0, sizeof(*free_sl));
    free_sl->owner                 = ctx;
    free_sl->in_use                = true;
    free_sl->kind                  = WRA_JOB_BATCH_CACHE;
    free_sl->suspend_epoch         = ctx->suspend_epoch;
    free_sl->online_epoch          = ctx->online_epoch;
    if (account_vid != NULL) {
        wra_copy_str(free_sl->account_vid, sizeof(free_sl->account_vid), account_vid);
    }
    free_sl->u.batch.book          = *book;
    free_sl->u.batch.list          = list;
    free_sl->u.batch.batch_epoch   = batch_epoch;

    ctx->batch_inflight        = true;
    ctx->batch_progress_dirty  = false;
    ctx->batch_live_done       = 0u;
    ctx->batch_live_total      = list->count;
    ctx->batch_live_saved      = 0u;
    ctx->batch_live_skipped    = 0u;
    ctx->batch_live_restricted = 0u;
    ctx->batch_live_failed     = 0u;
    ctx->batch_live_ch_title[0] = '\0';
    ctx->inflight_jobs++;
    ctx->stats.inflight_jobs   = ctx->inflight_jobs;
    ctx->stats.jobs_submitted++;
    wra_mutex_unlock(&ctx->job_lock);

    if (ctx->host.pal != NULL && ctx->host.pal->task.submit_io != NULL) {
        if (ctx->host.pal->task.submit_io(ctx->host.pal->task.ctx,
                                          wra_io_worker_fn, free_sl) != IKB_OK) {
            wra_mutex_lock(&ctx->job_lock);
            free_sl->in_use = false;
            if (ctx->batch_epoch == batch_epoch) {
                ctx->batch_inflight = false;
            }
            if (ctx->inflight_jobs > 0u) {
                ctx->inflight_jobs--;
            }
            ctx->stats.inflight_jobs = ctx->inflight_jobs;
            wra_mutex_unlock(&ctx->job_lock);
            return false;
        }
    } else {
        wra_io_worker_fn(free_sl);
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Worker Job Implementations (ALL Network Runs Without `client_lock`!)
 * ------------------------------------------------------------------------- */
typedef struct {
    const ibr_host_t *host;
    char            (*ids)[WR_MAX_BOOK_ID_LEN];
    size_t            count;
    size_t            cap;
    bool              oom;
    wra_ctx_t        *ctx;
    const wra_job_slot_t *job;
} wra_id_vec_t;

typedef struct {
    const ibr_host_t *host;
    wr_book_t        *items;
    size_t            count;
    size_t            cap;
    bool              oom;
    wra_ctx_t        *ctx;
    const wra_job_slot_t *job;
} wra_book_vec_t;

typedef struct {
    wra_book_vec_t *bv;
    const char    **req_ids;
    size_t          req_count;
    uint32_t        matched_mask;
    bool            unexpected_id;
} wra_shelf_batch_verify_t;

static bool on_sync_shelf_id(const wr_shelf_id_t *item, void *raw) {
    wra_id_vec_t *v = (wra_id_vec_t *)raw;
    if (wra_job_is_aborted(v->ctx, v->job, true)) {
        return false;
    }
    if (item == NULL || item->book_id[0] == '\0') {
        return true;
    }
    for (size_t i = 0u; i < v->count; i++) {
        if (strcmp(v->ids[i], item->book_id) == 0) {
            return true;
        }
    }
    if (v->count >= WRA_SHELF_MAX_BOOKS) {
        return false;
    }
    if (v->count >= v->cap) {
        size_t ncap = (v->cap == 0u) ? 32u : (v->cap * 2u);
        if (ncap > WRA_SHELF_MAX_BOOKS) {
            ncap = WRA_SHELF_MAX_BOOKS;
        }
        char (*ni)[WR_MAX_BOOK_ID_LEN] = (char (*)[WR_MAX_BOOK_ID_LEN])wra_large_alloc(
            v->host, ncap * WR_MAX_BOOK_ID_LEN);
        if (ni == NULL) {
            v->oom = true;
            return false;
        }
        if (v->count > 0u) {
            memcpy(ni, v->ids, v->count * WR_MAX_BOOK_ID_LEN);
        }
        wra_large_free(v->host, v->ids);
        v->ids = ni;
        v->cap = ncap;
    }
    wra_copy_str(v->ids[v->count], WR_MAX_BOOK_ID_LEN, item->book_id);
    v->count++;
    return true;
}

static bool on_sync_shelf_book(const wr_book_t *book, void *raw) {
    wra_shelf_batch_verify_t *ver = (wra_shelf_batch_verify_t *)raw;
    if (ver == NULL || ver->bv == NULL) {
        return false;
    }
    wra_book_vec_t *v = ver->bv;
    if (wra_job_is_aborted(v->ctx, v->job, true)) {
        return false;
    }
    if (book == NULL || book->book_id[0] == '\0') {
        ver->unexpected_id = true;
        return true;
    }

    size_t match_idx = ver->req_count;
    for (size_t j = 0u; j < ver->req_count; j++) {
        if (ver->req_ids[j] != NULL && strcmp(ver->req_ids[j], book->book_id) == 0) {
            match_idx = j;
            break;
        }
    }
    if (match_idx >= ver->req_count) {
        ver->unexpected_id = true;
        return true;
    }

    ver->matched_mask |= (1u << match_idx);

    for (size_t i = 0u; i < v->count; i++) {
        if (strcmp(v->items[i].book_id, book->book_id) == 0) {
            v->items[i] = *book;
            return true;
        }
    }
    if (v->count >= WRA_SHELF_MAX_BOOKS) {
        return false;
    }
    if (v->count >= v->cap) {
        size_t ncap = (v->cap == 0u) ? 32u : (v->cap * 2u);
        if (ncap > WRA_SHELF_MAX_BOOKS) {
            ncap = WRA_SHELF_MAX_BOOKS;
        }
        wr_book_t *nb = (wr_book_t *)wra_large_alloc(v->host, ncap * sizeof(wr_book_t));
        if (nb == NULL) {
            v->oom = true;
            return false;
        }
        if (v->count > 0u) {
            memcpy(nb, v->items, v->count * sizeof(wr_book_t));
        }
        wra_large_free(v->host, v->items);
        v->items = nb;
        v->cap   = ncap;
    }
    v->items[v->count++] = *book;
    return true;
}

static bool on_cover_probe_has_bytes(const uint8_t *data, size_t len, void *raw) {
    (void)data;
    bool *has_bytes = (bool *)raw;
    if (len > 0u && has_bytes != NULL) {
        *has_bytes = true;
    }
    return false; /* Stop after first chunk: presence confirmed */
}

typedef struct {
    wra_ctx_t            *ctx;
    const wra_job_slot_t *job;
} wra_sync_guard_ctx_t;

static bool wra_sync_guard_fn(void *raw) {
    wra_sync_guard_ctx_t *g = (wra_sync_guard_ctx_t *)raw;
    return !wra_job_is_aborted(g->ctx, g->job, false);
}

typedef struct {
    wra_worker_hal_t  whal;
    char              dev_id[WR_MAX_DEVICE_ID_LEN];
    wr_session_t      seed_sess;
    wr_session_t      after_sess;
    wr_ikc_resolved_t res;
    wr_sync_record_t  disk_rec;
    wr_sync_record_t  sent_rec;
    wr_progress_t     observed;
    wr_qr_session_t   qr;
    char              wx_code[128];
    wra_completion_t         comp;
    const char              *batch_ptrs[WRA_SHELF_BATCH_SIZE];
    wra_shelf_batch_verify_t batch_verify;
    char                     cov_key[WR_IMAGE_KEY_LEN];
    wr_book_t                empty_book;
    wr_chapter_t             batch_ch;

    /* Optional chained job to submit right after releasing current job slot */
    wra_job_kind_t    chain_kind;
    uint64_t          chain_online_epoch;
    char              chain_uuid[WR_MAX_UUID_LEN];
    int               chain_last_errcode;
    uint8_t           chain_round;
    bool              chain_scanned_notified;
    bool              chain_has_sess;
    wr_session_t      chain_sess;
    bool              clear_qr_polling;
    bool              store_login_sess;
    bool              session_revoked;
} wra_worker_scratch_t;

static wr_err_t worker_run_qr_start(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                    wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    wr_client_t *wc = wra_create_worker_client(ctx, job, true, ws->dev_id,
                                               NULL, false, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    wr_err_t rc = wr_auth_start_qr(wc, &ws->qr);
    bool aborted = wra_job_is_aborted(ctx, job, true);
    if (!aborted && rc == WR_OK && ws->qr.uuid[0] != '\0'
        && ws->qr.qr_image != NULL && ws->qr.qr_image_len > 0u) {
        uint8_t *png_copy = (uint8_t *)wra_large_alloc(&ctx->host, ws->qr.qr_image_len);
        if (png_copy == NULL) {
            rc = WR_ERR_NOMEM;
        } else {
            memcpy(png_copy, ws->qr.qr_image, ws->qr.qr_image_len);
            ws->comp.kind               = WRA_COMP_QR_READY;
            ws->comp.online_epoch       = job->online_epoch;
            ws->comp.suspend_epoch      = job->suspend_epoch;
            ws->comp.status             = WR_OK;
            ws->comp.u.qr_ready.png_data = png_copy;
            ws->comp.u.qr_ready.png_len  = ws->qr.qr_image_len;
            *out_emit = true;

            ws->chain_kind             = WRA_JOB_QR_POLL;
            ws->chain_online_epoch     = job->online_epoch;
            wra_copy_str(ws->chain_uuid, sizeof(ws->chain_uuid), ws->qr.uuid);
            ws->chain_last_errcode     = ws->qr.last_errcode;
            ws->chain_round            = 0u;
            ws->chain_scanned_notified = false;
        }
    }

    wr_qr_session_free(wc, &ws->qr);
    wr_client_destroy(wc);

    if (!aborted && !*out_emit) {
        if (rc == WR_OK) {
            rc = WR_ERR_JSON;
        }
        if (rc != WR_ERR_ABORTED) {
            ws->clear_qr_polling          = true;
            ws->comp.kind                 = WRA_COMP_QR_FAILED;
            ws->comp.online_epoch         = job->online_epoch;
            ws->comp.suspend_epoch        = job->suspend_epoch;
            ws->comp.status               = rc;
            ws->comp.u.qr_msg.qr_status   = WR_QR_ERROR;
            snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                     "获取二维码失败 (%s)，请点击重试", wr_err_str(rc));
            *out_emit = true;
        }
    }
    return rc;
}

static wr_err_t worker_run_qr_poll(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                   wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    wr_client_t *wc = wra_create_worker_client(ctx, job, true, ws->dev_id,
                                               NULL, false, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    memset(&ws->qr, 0, sizeof(ws->qr));
    wra_copy_str(ws->qr.uuid, sizeof(ws->qr.uuid), job->u.qr.uuid);
    ws->qr.last_errcode = job->u.qr.last_errcode;

    wr_qr_status_t qst = WR_QR_ERROR;
    ws->wx_code[0] = '\0';
    wr_err_t rc = wr_auth_poll_qr(wc, &ws->qr, &qst, ws->wx_code, sizeof(ws->wx_code));

    if (wra_job_is_aborted(ctx, job, true)) {
        wr_client_destroy(wc);
        return WR_ERR_ABORTED;
    }

    if (rc != WR_OK) {
        wr_client_destroy(wc);
        if (rc != WR_ERR_ABORTED) {
            ws->clear_qr_polling        = true;
            ws->comp.kind               = WRA_COMP_QR_FAILED;
            ws->comp.online_epoch       = job->online_epoch;
            ws->comp.suspend_epoch      = job->suspend_epoch;
            ws->comp.status             = rc;
            ws->comp.u.qr_msg.qr_status = WR_QR_ERROR;
            snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                     "登录连接中断 (%s)，请重新扫码", wr_err_str(rc));
            *out_emit = true;
        }
        return rc;
    }

    if (qst == WR_QR_WAITING || qst == WR_QR_SCANNED) {
        bool scanned_done = job->u.qr.scanned_notified;
        if (qst == WR_QR_SCANNED && !scanned_done) {
            scanned_done                = true;
            ws->comp.kind               = WRA_COMP_QR_STATUS;
            ws->comp.online_epoch       = job->online_epoch;
            ws->comp.suspend_epoch      = job->suspend_epoch;
            ws->comp.status             = WR_OK;
            ws->comp.u.qr_msg.qr_status = WR_QR_SCANNED;
            snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                     "%s", "已扫码，请在手机微信中点击确认登录...");
            *out_emit = true;
        }
        if ((uint32_t)job->u.qr.poll_round + 1u < WRA_QR_MAX_POLL_ROUNDS) {
            ws->chain_kind             = WRA_JOB_QR_POLL;
            ws->chain_online_epoch     = job->online_epoch;
            wra_copy_str(ws->chain_uuid, sizeof(ws->chain_uuid), ws->qr.uuid);
            ws->chain_last_errcode     = ws->qr.last_errcode;
            ws->chain_round            = (uint8_t)(job->u.qr.poll_round + 1u);
            ws->chain_scanned_notified = scanned_done;
        } else {
            ws->clear_qr_polling        = true;
            ws->comp.kind               = WRA_COMP_QR_FAILED;
            ws->comp.online_epoch       = job->online_epoch;
            ws->comp.suspend_epoch      = job->suspend_epoch;
            ws->comp.status             = WR_ERR_HTTP;
            ws->comp.u.qr_msg.qr_status = WR_QR_TIMEOUT;
            snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                     "%s", "二维码已过期，请点击重新扫码");
            *out_emit = true;
        }
        wr_client_destroy(wc);
        return WR_OK;
    }

    if (qst == WR_QR_CONFIRMED) {
        rc = wr_auth_login(wc, ws->wx_code);
        if (wra_job_is_aborted(ctx, job, true)) {
            wr_client_destroy(wc);
            return WR_ERR_ABORTED;
        }
        if (rc == WR_OK && wr_client_is_logged_in(wc)) {
            wr_client_get_session(wc, &ws->after_sess);
            ws->clear_qr_polling       = true;
            ws->store_login_sess       = true;
            ws->comp.kind              = WRA_COMP_LOGIN_OK;
            ws->comp.online_epoch      = job->online_epoch;
            ws->comp.suspend_epoch     = job->suspend_epoch;
            ws->comp.status            = WR_OK;
            wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid),
                         ws->after_sess.vid);
            *out_emit = true;

            /* Immediately chain online shelf sync using the freshly issued session! */
            ws->chain_kind         = WRA_JOB_SHELF_SYNC;
            ws->chain_online_epoch = job->online_epoch;
            ws->chain_has_sess     = true;
            ws->chain_sess         = ws->after_sess;
        } else {
            if (rc == WR_OK) {
                rc = WR_ERR_AUTH_EXPIRED;
            }
            ws->clear_qr_polling        = true;
            ws->comp.kind               = WRA_COMP_QR_FAILED;
            ws->comp.online_epoch       = job->online_epoch;
            ws->comp.suspend_epoch      = job->suspend_epoch;
            ws->comp.status             = rc;
            ws->comp.u.qr_msg.qr_status = WR_QR_ERROR;
            snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                     "登录验证失败 (%s)，请重试", wr_err_str(rc));
            *out_emit = true;
        }
        wr_client_destroy(wc);
        return rc;
    }

    wr_client_destroy(wc);
    ws->clear_qr_polling        = true;
    ws->comp.kind               = WRA_COMP_QR_FAILED;
    ws->comp.online_epoch       = job->online_epoch;
    ws->comp.suspend_epoch      = job->suspend_epoch;
    ws->comp.status             = WR_ERR_ABORTED;
    ws->comp.u.qr_msg.qr_status = qst;
    if (qst == WR_QR_TIMEOUT) {
        snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                 "%s", "二维码已过期，请点击刷新重试");
    } else if (qst == WR_QR_CANCELED) {
        snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                 "%s", "已在手机端取消登录，可重新扫码");
    } else {
        snprintf(ws->comp.u.qr_msg.msg, sizeof(ws->comp.u.qr_msg.msg),
                 "%s", "微信扫码状态异常，请点击重试");
    }
    *out_emit = true;
    return WR_ERR_SERVER;
}

static wr_err_t worker_run_shelf_sync(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                      wra_worker_scratch_t *ws, bool has_sess,
                                      bool *out_emit) {
    *out_emit = false;
    if (!has_sess) {
        return WR_ERR_NOT_LOGGED_IN;
    }
    wr_client_t *wc = wra_create_worker_client(ctx, job, true, ws->dev_id,
                                               &ws->seed_sess, true, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    wra_id_vec_t idv;
    memset(&idv, 0, sizeof(idv));
    idv.host = &ctx->host;
    idv.ctx  = ctx;
    idv.job  = job;

    int64_t synckey = 0;
    int32_t book_cnt = 0;
    wr_err_t rc = wr_shelf_sync_ids(wc, 0, on_sync_shelf_id, &idv, &synckey, &book_cnt);
    if (rc == WR_ERR_AUTH_EXPIRED && wr_client_is_logged_in(wc)
        && !wra_job_is_aborted(ctx, job, true)) {
        if (wr_auth_refresh(wc, "/shelf/sync") == WR_OK) {
            idv.count = 0u;
            idv.oom   = false;
            rc = wr_shelf_sync_ids(wc, 0, on_sync_shelf_id, &idv, &synckey, &book_cnt);
        }
    }
    if (idv.oom) {
        rc = WR_ERR_NOMEM;
    }

    wra_book_vec_t bv;
    memset(&bv, 0, sizeof(bv));
    bv.host = &ctx->host;
    bv.ctx  = ctx;
    bv.job  = job;

    if (rc == WR_OK && !wra_job_is_aborted(ctx, job, true)) {
        for (size_t off = 0u; off < idv.count; off += WRA_SHELF_BATCH_SIZE) {
            if (wra_job_is_aborted(ctx, job, true)) {
                rc = WR_ERR_ABORTED;
                break;
            }
            size_t batch_n = idv.count - off;
            if (batch_n > WRA_SHELF_BATCH_SIZE) {
                batch_n = WRA_SHELF_BATCH_SIZE;
            }
            for (size_t j = 0u; j < batch_n; j++) {
                ws->batch_ptrs[j] = idv.ids[off + j];
            }
            size_t prev_cnt = bv.count;
            memset(&ws->batch_verify, 0, sizeof(ws->batch_verify));
            ws->batch_verify.bv        = &bv;
            ws->batch_verify.req_ids   = ws->batch_ptrs;
            ws->batch_verify.req_count = batch_n;
            rc = wr_shelf_fetch_books(wc, ws->batch_ptrs, batch_n,
                                      on_sync_shelf_book, &ws->batch_verify);
            if (rc == WR_ERR_AUTH_EXPIRED && wr_client_is_logged_in(wc)
                && !wra_job_is_aborted(ctx, job, true)) {
                if (wr_auth_refresh(wc, "/shelf/syncbook") == WR_OK) {
                    bv.count                       = prev_cnt;
                    bv.oom                         = false;
                    ws->batch_verify.matched_mask  = 0u;
                    ws->batch_verify.unexpected_id = false;
                    rc = wr_shelf_fetch_books(wc, ws->batch_ptrs, batch_n,
                                              on_sync_shelf_book, &ws->batch_verify);
                }
            }
            if (bv.oom) {
                rc = WR_ERR_NOMEM;
            }
            if (rc == WR_OK) {
                uint32_t expected_mask = (batch_n == 32u)
                                       ? UINT32_MAX
                                       : ((1u << batch_n) - 1u);
                if (ws->batch_verify.matched_mask != expected_mask
                    || ws->batch_verify.unexpected_id) {
                    rc = WR_ERR_SERVER;
                }
            }
            if (rc != WR_OK) {
                /* Atomic snapshot guarantee: abort immediately without touching disk! */
                break;
            }
        }
    }

    if (rc == WR_OK && bv.count != idv.count) {
        rc = WR_ERR_SERVER;
    }

    /* Atomic commit: persist meta.json + shelf.jsonl ONLY after ALL batches succeed! */
    if (rc == WR_OK && !wra_job_is_aborted(ctx, job, true)) {
        void *stok = NULL;
        if (!wra_storage_begin(ctx, &stok)) {
            rc = WR_ERR_STORAGE;
        } else {
            (void)wr_store_migrate_v2(wc);
            for (size_t i = 0u; i < bv.count; i++) {
                (void)wr_store_save_book_meta(wc, &bv.items[i]);
            }
            memset(&ws->empty_book, 0, sizeof(ws->empty_book));
            rc = wr_store_save_shelf(wc, (bv.count > 0u) ? bv.items : &ws->empty_book, bv.count);
            wra_storage_end(ctx, stok);
        }
    }

    /* Best-effort cover warm for up to 10 books (non-fatal if any cover fails!). */
    if (rc == WR_OK && !wra_job_is_aborted(ctx, job, true)) {
        size_t warmed = 0u;
        for (size_t i = 0u; i < bv.count && warmed < WRA_SHELF_COVER_WARM_MAX; i++) {
            if (wra_job_is_aborted(ctx, job, true)) {
                break;
            }
            if (bv.items[i].cover[0] == '\0') {
                continue;
            }
            ws->cov_key[0] = '\0';
            if (!wr_book_cover_key(&bv.items[i], ws->cov_key)) {
                continue;
            }
            bool already_cached = false;
            void *stok = NULL;
            if (wra_storage_begin(ctx, &stok)) {
                (void)wr_image_read(wc, ws->cov_key, on_cover_probe_has_bytes, &already_cached);
                wra_storage_end(ctx, stok);
            }
            if (!already_cached && !wra_job_is_aborted(ctx, job, true)) {
                void *stok2 = NULL;
                if (wra_storage_begin(ctx, &stok2)) {
                    (void)wr_book_cover(wc, &bv.items[i], ws->cov_key);
                    wra_storage_end(ctx, stok2);
                }
            }
            warmed++;
        }
    }

    bool still_logged = wr_client_is_logged_in(wc);
    if (still_logged) {
        wr_client_get_session(wc, &ws->after_sess);
    }
    wr_client_destroy(wc);
    wra_large_free(&ctx->host, bv.items);
    wra_large_free(&ctx->host, idv.ids);

    if (wra_job_is_aborted(ctx, job, true)) {
        return WR_ERR_ABORTED;
    }

    if (!still_logged) {
        ws->session_revoked    = true;
        ws->comp.kind          = WRA_COMP_SESSION_REVOKED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = WR_ERR_AUTH_EXPIRED;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
        return WR_ERR_AUTH_EXPIRED;
    }

    wra_persist_refreshed_session(ctx, &ws->seed_sess, &ws->after_sess);

    if (rc != WR_ERR_ABORTED) {
        ws->comp.kind          = WRA_COMP_SHELF_SYNCED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = rc;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
    }
    return rc;
}

static wr_err_t worker_run_materialize(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                       wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    uint32_t uid = job->u.reader.chapter_uid;
    wr_client_t *wc = wra_create_worker_client(ctx, job, false, ws->dev_id,
                                               &ws->seed_sess, true, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    wr_err_t rc = WR_ERR_STORAGE;
    bool ready = false;
    wr_ikc_source_t src_kind = WR_IKC_MISSING;

    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
        rc = wr_ikb_resolve_chapter(wc, &job->u.reader.book, (int32_t)uid, &ws->res);
        if (rc == WR_OK) {
            src_kind = ws->res.source;
            ready    = wr_ikc_resolved_is_ready(&ws->res);
            if (!ready && src_kind != WR_IKC_MISSING) {
                rc = wr_ikb_materialize_chapter(wc, &job->u.reader.book,
                                                (int32_t)uid, &ws->res);
                ready = (rc == WR_OK && wr_ikc_resolved_is_ready(&ws->res));
            }
        }
        wra_storage_end(ctx, stok);
    }

    if (rc == WR_OK && !ready && src_kind == WR_IKC_MISSING) {
        if (wra_is_online(ctx)) {
            /* Download & unpack raw chapter WITHOUT holding ctx->client_lock! */
            void *st2 = NULL;
            if (!wra_storage_begin(ctx, &st2)) {
                rc = WR_ERR_STORAGE;
            } else {
                rc = wr_raw_chapter_save(wc, &job->u.reader.book, &job->u.reader.chapter);
                if (rc == WR_OK && !wra_job_is_aborted(ctx, job, false)) {
                    rc = wr_raw_chapter_unpack_to_ikc(wc, &job->u.reader.book, (int32_t)uid);
                }
                if (rc == WR_OK && !wra_job_is_aborted(ctx, job, false)) {
                    rc = wr_ikb_resolve_chapter(wc, &job->u.reader.book, (int32_t)uid, &ws->res);
                    ready = (rc == WR_OK && wr_ikc_resolved_is_ready(&ws->res));
                }
                wra_storage_end(ctx, st2);
            }
        } else {
            rc = WR_ERR_HTTP;
        }
    }

    bool still_logged = wr_client_is_logged_in(wc);
    if (still_logged) {
        wr_client_get_session(wc, &ws->after_sess);
    }
    wr_client_destroy(wc);

    if (wra_job_is_aborted(ctx, job, false)) {
        return WR_ERR_ABORTED;
    }
    if (!still_logged) {
        ws->session_revoked    = true;
        ws->comp.kind          = WRA_COMP_SESSION_REVOKED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = WR_ERR_AUTH_EXPIRED;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
        return WR_ERR_AUTH_EXPIRED;
    }
    wra_persist_refreshed_session(ctx, &ws->seed_sess, &ws->after_sess);

    if (ready) {
        ws->comp.kind                 = WRA_COMP_CHAPTER_READY;
        ws->comp.suspend_epoch        = job->suspend_epoch;
        ws->comp.status               = WR_OK;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
        wra_copy_str(ws->comp.u.reader.book_id, sizeof(ws->comp.u.reader.book_id),
                     job->u.reader.book.book_id);
        ws->comp.u.reader.version     = job->u.reader.book.version;
        ws->comp.u.reader.chapter_uid = uid;
        *out_emit = true;
    } else {
        if (rc == WR_OK) {
            rc = WR_ERR_STORAGE;
        }
        if (rc == WR_ERR_ARCHIVE || rc == WR_ERR_STORAGE
            || rc == WR_ERR_CRYPTO || rc == WR_ERR_JSON) {
            ws->comp.kind                 = WRA_COMP_CHAPTER_FAILED;
            ws->comp.suspend_epoch        = job->suspend_epoch;
            ws->comp.status               = rc;
            wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
            wra_copy_str(ws->comp.u.reader.book_id, sizeof(ws->comp.u.reader.book_id),
                         job->u.reader.book.book_id);
            ws->comp.u.reader.version     = job->u.reader.book.version;
            ws->comp.u.reader.chapter_uid = uid;
            *out_emit = true;
        }
    }
    return rc;
}

static wr_err_t worker_run_repair_images(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                         wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    if (!wra_is_online(ctx)) {
        return WR_ERR_HTTP;
    }
    wr_client_t *wc = wra_create_worker_client(ctx, job, false, ws->dev_id,
                                               &ws->seed_sess, true, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    wr_err_t rc = WR_ERR_STORAGE;
    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
        rc = wr_ikc_repair_missing_images(wc, &job->u.reader.book, &job->u.reader.chapter);
        wra_storage_end(ctx, stok);
    }

    bool still_logged = wr_client_is_logged_in(wc);
    if (still_logged) {
        wr_client_get_session(wc, &ws->after_sess);
    }
    wr_client_destroy(wc);

    if (wra_job_is_aborted(ctx, job, false)) {
        return WR_ERR_ABORTED;
    }
    if (!still_logged) {
        ws->session_revoked    = true;
        ws->comp.kind          = WRA_COMP_SESSION_REVOKED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = WR_ERR_AUTH_EXPIRED;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
        return WR_ERR_AUTH_EXPIRED;
    }
    wra_persist_refreshed_session(ctx, &ws->seed_sess, &ws->after_sess);

    if (rc == WR_OK) {
        ws->comp.kind                 = WRA_COMP_CHAPTER_UPDATED;
        ws->comp.suspend_epoch        = job->suspend_epoch;
        ws->comp.status               = WR_OK;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
        wra_copy_str(ws->comp.u.reader.book_id, sizeof(ws->comp.u.reader.book_id),
                     job->u.reader.book.book_id);
        ws->comp.u.reader.version     = job->u.reader.book.version;
        ws->comp.u.reader.chapter_uid = job->u.reader.chapter_uid;
        *out_emit = true;
    }
    return rc;
}

static wr_err_t worker_run_push_sync(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                     wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    if (!wra_is_online(ctx)) {
        return WR_ERR_HTTP;
    }

    /* Step 1: Load pending sync record under brief client_lock, then UNLOCK! */
    bool have_rec = false;
    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            have_rec = (wr_sync_load_record(ctx->client,
                                            job->u.reader.book.book_id,
                                            job->u.reader.book.version,
                                            &ws->sent_rec) == WR_OK);
            wra_storage_end(ctx, stok);
        }
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (!have_rec || !ws->sent_rec.pending) {
        return WR_OK;
    }

    /* Step 2: Execute ALL network calls with client_lock UNLOCKED! */
    wr_client_t *wc = wra_create_worker_client(ctx, job, false, ws->dev_id,
                                               &ws->seed_sess, true, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    wr_err_t rc = WR_OK;
    wr_sync_outcome_t outc = WR_SYNC_RETRY;
    bool already_blocked = ws->sent_rec.blocked;

    if (already_blocked) {
        /* Blocked conflict record: read-only GET to refresh observed cloud state
         * without sending any POST so the conflict dialog can always reopen! */
        rc = wr_book_get_progress(wc, job->u.reader.book.book_id, &ws->observed);
        if (rc == WR_OK) {
            outc = WR_SYNC_CONFLICT;
        }
    } else {
        wra_sync_guard_ctx_t gctx;
        gctx.ctx = ctx;
        gctx.job = job;
        outc = wr_sync_once(wc, &job->u.reader.book, &ws->sent_rec,
                            NULL, NULL, wra_sync_guard_fn, &gctx,
                            &ws->observed, &rc);
    }

    bool still_logged = wr_client_is_logged_in(wc);
    if (still_logged) {
        wr_client_get_session(wc, &ws->after_sess);
    }
    wr_client_destroy(wc);

    if (wra_job_is_aborted(ctx, job, false)) {
        return WR_ERR_ABORTED;
    }
    if (!still_logged) {
        ws->session_revoked    = true;
        ws->comp.kind          = WRA_COMP_SESSION_REVOKED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = WR_ERR_AUTH_EXPIRED;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
        return WR_ERR_AUTH_EXPIRED;
    }
    wra_persist_refreshed_session(ctx, &ws->seed_sess, &ws->after_sess);

    /* Step 3: Reconcile against latest disk .wrq under brief client_lock! */
    ws->disk_rec = ws->sent_rec;
    if (!already_blocked && (outc == WR_SYNC_CONFIRMED || outc == WR_SYNC_CONFLICT)) {
        wra_mutex_lock(&ctx->client_lock);
        if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
            wr_session_t *csess = (wr_session_t *)wra_fast_alloc(&ctx->host, sizeof(*csess));
            bool same_acc = false;
            if (csess != NULL) {
                wr_client_get_session(ctx->client, csess);
                same_acc = (strcmp(csess->vid, ws->seed_sess.vid) == 0);
                wra_fast_free(&ctx->host, csess);
            }
            if (same_acc) {
                void *stok = NULL;
                if (wra_storage_begin(ctx, &stok)) {
                    if (wr_sync_load_record(ctx->client,
                                            job->u.reader.book.book_id,
                                            job->u.reader.book.version,
                                            &ws->disk_rec) == WR_OK) {
                        if (wr_sync_reconcile(&ws->disk_rec, &ws->sent_rec,
                                              outc, &ws->observed)) {
                            (void)wr_sync_save_record(ctx->client,
                                                      job->u.reader.book.book_id,
                                                      job->u.reader.book.version,
                                                      &ws->disk_rec, false);
                        }
                    }
                    wra_storage_end(ctx, stok);
                }
            }
        }
        wra_mutex_unlock(&ctx->client_lock);
    }

    if (outc == WR_SYNC_CONFLICT) {
        ws->comp.kind               = WRA_COMP_SYNC_CONFLICT;
        ws->comp.suspend_epoch      = job->suspend_epoch;
        ws->comp.online_epoch       = job->online_epoch;
        ws->comp.status             = WR_OK;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
        wra_copy_str(ws->comp.u.conflict.book_id, sizeof(ws->comp.u.conflict.book_id),
                     job->u.reader.book.book_id);
        ws->comp.u.conflict.version   = job->u.reader.book.version;
        ws->comp.u.conflict.observed  = ws->observed;
        ws->comp.u.conflict.local_rec = ws->disk_rec;
        *out_emit = true;
        return WR_OK;
    }

    if (outc == WR_SYNC_CONFIRMED) {
        ws->comp.kind             = WRA_COMP_SYNC_DONE;
        ws->comp.suspend_epoch    = job->suspend_epoch;
        ws->comp.online_epoch     = job->online_epoch;
        ws->comp.status           = WR_OK;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
        wra_copy_str(ws->comp.u.reader.book_id, sizeof(ws->comp.u.reader.book_id),
                     job->u.reader.book.book_id);
        ws->comp.u.reader.version = job->u.reader.book.version;
        *out_emit = true;
        return WR_OK;
    }

    if (outc == WR_SYNC_RETRY || outc == WR_SYNC_UNVERIFIED) {
        ws->comp.kind             = WRA_COMP_SYNC_DONE;
        ws->comp.suspend_epoch    = job->suspend_epoch;
        ws->comp.online_epoch     = job->online_epoch;
        ws->comp.status           = (rc != WR_OK) ? rc : WR_ERR_HTTP;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
        wra_copy_str(ws->comp.u.reader.book_id, sizeof(ws->comp.u.reader.book_id),
                     job->u.reader.book.book_id);
        ws->comp.u.reader.version = job->u.reader.book.version;
        *out_emit = true;
    }
    return rc;
}

static wr_err_t worker_run_fetch_cloud(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                       wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    if (!wra_is_online(ctx)) {
        return WR_ERR_HTTP;
    }
    wr_client_t *wc = wra_create_worker_client(ctx, job, false, ws->dev_id,
                                               &ws->seed_sess, true, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    wr_err_t rc = wr_book_get_progress(wc, job->u.reader.book.book_id, &ws->observed);

    bool still_logged = wr_client_is_logged_in(wc);
    if (still_logged) {
        wr_client_get_session(wc, &ws->after_sess);
    }
    wr_client_destroy(wc);

    if (wra_job_is_aborted(ctx, job, false)) {
        return WR_ERR_ABORTED;
    }
    if (!still_logged) {
        ws->session_revoked    = true;
        ws->comp.kind          = WRA_COMP_SESSION_REVOKED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = WR_ERR_AUTH_EXPIRED;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
        return WR_ERR_AUTH_EXPIRED;
    }
    wra_persist_refreshed_session(ctx, &ws->seed_sess, &ws->after_sess);

    if (rc == WR_OK) {
        ws->comp.kind             = WRA_COMP_CLOUD_PROGRESS;
        ws->comp.suspend_epoch    = job->suspend_epoch;
        ws->comp.online_epoch     = job->online_epoch;
        ws->comp.status           = WR_OK;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
        wra_copy_str(ws->comp.u.cloud.book_id, sizeof(ws->comp.u.cloud.book_id),
                     job->u.reader.book.book_id);
        ws->comp.u.cloud.version  = job->u.reader.book.version;
        ws->comp.u.cloud.progress = ws->observed;
        *out_emit = true;
    }
    return rc;
}

static bool wra_batch_is_aborted(wra_ctx_t *ctx, const wra_job_slot_t *job) {
    if (ctx == NULL || job == NULL) {
        return true;
    }
    wra_mutex_lock(&ctx->job_lock);
    bool aborted = ctx->shutting_down
                || ctx->suspended
                || (job->suspend_epoch != ctx->suspend_epoch)
                || (job->online_epoch != ctx->online_epoch)
                || (job->u.batch.batch_epoch != ctx->batch_epoch);
    wra_mutex_unlock(&ctx->job_lock);
    return aborted;
}

static void wra_batch_publish_progress(wra_ctx_t *ctx, uint64_t batch_epoch,
                                       uint32_t done, uint32_t total,
                                       uint32_t saved, uint32_t skipped,
                                       uint32_t restricted, uint32_t failed,
                                       const char *ch_title) {
    bool wake = false;
    wra_mutex_lock(&ctx->job_lock);
    if (!ctx->shutting_down && !ctx->suspended && ctx->batch_epoch == batch_epoch) {
        ctx->batch_live_done       = done;
        ctx->batch_live_total      = total;
        ctx->batch_live_saved      = saved;
        ctx->batch_live_skipped    = skipped;
        ctx->batch_live_restricted = restricted;
        ctx->batch_live_failed     = failed;
        wra_copy_str(ctx->batch_live_ch_title, sizeof(ctx->batch_live_ch_title),
                     (ch_title != NULL) ? ch_title : "");
        ctx->batch_progress_dirty  = true;
        wake                       = true;
    }
    wra_mutex_unlock(&ctx->job_lock);
    if (wake && ctx->host.pal != NULL && ctx->host.pal->input.wake_ui != NULL) {
        ctx->host.pal->input.wake_ui(ctx->host.pal->input.ctx);
    }
}

static bool wra_src_is_ready(wr_ikc_source_t s) {
    return (s == WR_IKC_SRC_IKC || s == WR_IKC_SRC_BOOK_IKB);
}

static wr_err_t worker_run_batch_cache(wra_ctx_t *ctx, const wra_job_slot_t *job,
                                       wra_worker_scratch_t *ws, bool *out_emit) {
    *out_emit = false;
    wr_client_t *wc = wra_create_worker_client(ctx, job, false, ws->dev_id,
                                               &ws->seed_sess, true, &ws->whal);
    if (wc == NULL) {
        return WR_ERR_NOMEM;
    }

    const wra_batch_list_t *list = job->u.batch.list;
    uint32_t total      = (list != NULL) ? list->count : 0u;
    uint32_t done       = 0u;
    uint32_t saved      = 0u;
    uint32_t skipped    = 0u;
    uint32_t restricted = 0u;
    uint32_t failed     = 0u;
    uint32_t consec_net = 0u;
    wr_err_t last_err   = WR_OK;

    for (uint32_t i = 0u; i < total; i++) {
        if (wra_batch_is_aborted(ctx, job)) {
            last_err = WR_ERR_ABORTED;
            break;
        }
        wra_batch_entry_to_chapter(list, i, &ws->batch_ch);
        const wr_chapter_t *ch = &ws->batch_ch;
        int32_t uid            = ch->chapter_uid;
        wra_batch_publish_progress(ctx, job->u.batch.batch_epoch,
                                   done, total, saved, skipped, restricted, failed,
                                   ch->title);

        wr_err_t rc              = WR_ERR_STORAGE;
        bool ready               = false;
        wr_ikc_source_t src_kind = WR_IKC_MISSING;

        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            rc = wr_ikb_resolve_chapter(wc, &job->u.batch.book, uid, &ws->res);
            if (rc == WR_OK) {
                src_kind = ws->res.source;
                ready    = wr_ikc_resolved_is_ready(&ws->res);
                if (!ready && src_kind != WR_IKC_MISSING) {
                    rc    = wr_ikb_materialize_chapter(wc, &job->u.batch.book, uid, &ws->res);
                    ready = (rc == WR_OK && wr_ikc_resolved_is_ready(&ws->res));
                }
            }
            wra_storage_end(ctx, stok);
        }

        if (ready && wra_src_is_ready(src_kind)) {
            skipped++;
            done++;
            consec_net = 0u;
            continue;
        }
        if (ready) {
            saved++;
            done++;
            consec_net = 0u;
            continue;
        }

        if (rc == WR_OK && src_kind == WR_IKC_MISSING) {
            if (!wra_is_online(ctx)) {
                last_err = WR_ERR_HTTP;
                break;
            }
            void *st2 = NULL;
            if (!wra_storage_begin(ctx, &st2)) {
                rc = WR_ERR_STORAGE;
            } else {
                rc = wr_raw_chapter_save(wc, &job->u.batch.book, ch);
                if (rc == WR_OK && !wra_batch_is_aborted(ctx, job)) {
                    rc = wr_raw_chapter_unpack_to_ikc(wc, &job->u.batch.book, uid);
                }
                if (rc == WR_OK && !wra_batch_is_aborted(ctx, job)) {
                    rc    = wr_ikb_resolve_chapter(wc, &job->u.batch.book, uid, &ws->res);
                    ready = (rc == WR_OK && wr_ikc_resolved_is_ready(&ws->res));
                }
                wra_storage_end(ctx, st2);
            }
        }

        if (wra_batch_is_aborted(ctx, job)) {
            last_err = WR_ERR_ABORTED;
            break;
        }

        if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN || !wr_client_is_logged_in(wc)) {
            last_err = WR_ERR_AUTH_EXPIRED;
            break;
        }
        if (ready && rc == WR_OK) {
            saved++;
            done++;
            consec_net = 0u;
        } else if (rc == WR_ERR_NEED_PAY || rc == WR_ERR_CRYPTO) {
            restricted++;
            done++;
            consec_net = 0u;
        } else if (rc == WR_ERR_STORAGE) {
            failed++;
            last_err = WR_ERR_STORAGE;
            break;
        } else {
            failed++;
            done++;
            last_err = (rc != WR_OK) ? rc : WR_ERR_HTTP;
            if (++consec_net >= 3u) {
                break;
            }
        }
    }

    bool still_logged = wr_client_is_logged_in(wc);
    if (still_logged) {
        wr_client_get_session(wc, &ws->after_sess);
    }
    wr_client_destroy(wc);

    if (wra_batch_is_aborted(ctx, job)) {
        return WR_ERR_ABORTED;
    }
    if (!still_logged || last_err == WR_ERR_AUTH_EXPIRED) {
        ws->session_revoked    = true;
        ws->comp.kind          = WRA_COMP_SESSION_REVOKED;
        ws->comp.online_epoch  = job->online_epoch;
        ws->comp.suspend_epoch = job->suspend_epoch;
        ws->comp.status        = WR_ERR_AUTH_EXPIRED;
        wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), ws->seed_sess.vid);
        *out_emit = true;
        return WR_ERR_AUTH_EXPIRED;
    }
    wra_persist_refreshed_session(ctx, &ws->seed_sess, &ws->after_sess);

    ws->comp.kind               = WRA_COMP_BATCH_DONE;
    ws->comp.suspend_epoch      = job->suspend_epoch;
    ws->comp.online_epoch       = job->online_epoch;
    ws->comp.status             = last_err;
    wra_copy_str(ws->comp.account_vid, sizeof(ws->comp.account_vid), job->account_vid);
    ws->comp.u.batch.batch_epoch = job->u.batch.batch_epoch;
    ws->comp.u.batch.done        = done;
    ws->comp.u.batch.total       = total;
    ws->comp.u.batch.saved       = saved;
    ws->comp.u.batch.skipped     = skipped;
    ws->comp.u.batch.restricted  = restricted;
    ws->comp.u.batch.failed      = failed;
    ws->comp.u.batch.last_err    = last_err;
    *out_emit = true;
    return (last_err == WR_OK) ? WR_OK : last_err;
}

static void wra_io_worker_fn(void *raw) {
    wra_job_slot_t *job = (wra_job_slot_t *)raw;
    if (job == NULL || job->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx = job->owner;

    wra_mutex_lock(&ctx->job_lock);
    wra_job_kind_t kind        = job->kind;
    wra_batch_list_t *batch_list = (kind == WRA_JOB_BATCH_CACHE) ? job->u.batch.list : NULL;
    uint64_t batch_epoch       = (kind == WRA_JOB_BATCH_CACHE) ? job->u.batch.batch_epoch : 0ull;
    bool is_online_job         = (kind == WRA_JOB_QR_START
                                  || kind == WRA_JOB_QR_POLL
                                  || kind == WRA_JOB_SHELF_SYNC
                                  || kind == WRA_JOB_BATCH_CACHE);
    bool abort_early           = ctx->shutting_down || ctx->suspended
                               || (job->suspend_epoch != ctx->suspend_epoch)
                               || (is_online_job && job->online_epoch != ctx->online_epoch)
                               || (kind == WRA_JOB_BATCH_CACHE && batch_epoch != ctx->batch_epoch)
                               || (kind == WRA_JOB_PREFETCH && job->host_doc_gen != 0ull
                                   && job->host_doc_gen != ctx->active_host_doc_gen);
    wra_mutex_unlock(&ctx->job_lock);

    wra_worker_scratch_t *ws = NULL;
    wr_err_t rc = WR_ERR_ABORTED;
    bool emit_comp = false;

    if (!abort_early) {
        ws = (wra_worker_scratch_t *)wra_fast_alloc(&ctx->host, sizeof(*ws));
        if (ws == NULL) {
            rc = WR_ERR_NOMEM;
        } else {
            memset(ws, 0, sizeof(*ws));

            bool logged = false;
            wra_snapshot_client_identity(ctx, ws->dev_id, &ws->seed_sess, &logged);

            if (kind == WRA_JOB_QR_START) {
                rc = worker_run_qr_start(ctx, job, ws, &emit_comp);
            } else if (kind == WRA_JOB_QR_POLL) {
                rc = worker_run_qr_poll(ctx, job, ws, &emit_comp);
            } else if (kind == WRA_JOB_SHELF_SYNC) {
                if (job->u.shelf.has_seed_sess) {
                    ws->seed_sess = job->u.shelf.seed_sess;
                    logged = (ws->seed_sess.vid[0] != '\0'
                              && ws->seed_sess.access_token[0] != '\0');
                }
                rc = worker_run_shelf_sync(ctx, job, ws, logged, &emit_comp);
            } else {
                bool account_ok = logged
                               && (job->account_vid[0] == '\0'
                                   || strcmp(ws->seed_sess.vid, job->account_vid) == 0);
                if (!account_ok) {
                    rc = WR_ERR_NOT_LOGGED_IN;
                } else if (kind == WRA_JOB_MATERIALIZE || kind == WRA_JOB_PREFETCH) {
                    rc = worker_run_materialize(ctx, job, ws, &emit_comp);
                } else if (kind == WRA_JOB_REPAIR_IMAGES) {
                    rc = worker_run_repair_images(ctx, job, ws, &emit_comp);
                } else if (kind == WRA_JOB_PUSH_SYNC) {
                    rc = worker_run_push_sync(ctx, job, ws, &emit_comp);
                } else if (kind == WRA_JOB_FETCH_CLOUD_PROGRESS) {
                    rc = worker_run_fetch_cloud(ctx, job, ws, &emit_comp);
                } else if (kind == WRA_JOB_BATCH_CACHE) {
                    rc = worker_run_batch_cache(ctx, job, ws, &emit_comp);
                }
            }
        }
    }

    bool should_wake     = false;
    uint8_t *dropped_png = NULL;
    uint8_t *unused_png  = NULL;
    wra_job_kind_t chain_kind = WRA_JOB_NONE;

    wra_mutex_lock(&ctx->job_lock);
    if (rc == WR_OK) {
        ctx->stats.jobs_completed++;
    } else if (!abort_early && rc != WR_ERR_ABORTED) {
        ctx->stats.jobs_failed++;
        if (kind == WRA_JOB_MATERIALIZE || kind == WRA_JOB_PREFETCH) {
            ctx->stats.chapter_fail_count++;
            ctx->stats.last_chapter_fail_uid    = job->u.reader.chapter_uid;
            ctx->stats.last_chapter_fail_wr_err = (int32_t)rc;
        }
    }

    bool epoch_valid = !ctx->shutting_down && !ctx->suspended
                    && (job->suspend_epoch == ctx->suspend_epoch)
                    && (!is_online_job || job->online_epoch == ctx->online_epoch)
                    && (kind != WRA_JOB_BATCH_CACHE || batch_epoch == ctx->batch_epoch);

    if (kind == WRA_JOB_SHELF_SYNC && ctx->shelf_sync_epoch == job->online_epoch) {
        ctx->shelf_sync_inflight = false;
    }
    if (kind == WRA_JOB_BATCH_CACHE && ctx->batch_epoch == batch_epoch) {
        ctx->batch_inflight = false;
    }

    if (ws != NULL) {
        if (ws->clear_qr_polling && ctx->qr_online_epoch == job->online_epoch) {
            ctx->qr_polling = false;
        }
        if (epoch_valid && emit_comp) {
            /* Capture live coalesced host_doc_gen under job_lock */
            ws->comp.host_doc_gen = job->host_doc_gen;
            if (ws->store_login_sess) {
                ctx->pending_login_sess  = ws->after_sess;
                ctx->pending_login_epoch = job->online_epoch;
            }
            dropped_png = push_completion_locked(ctx, &ws->comp);
            should_wake = true;
        } else if (emit_comp && ws->comp.kind == WRA_COMP_QR_READY) {
            unused_png = ws->comp.u.qr_ready.png_data;
            ws->comp.u.qr_ready.png_data = NULL;
        }
        if (epoch_valid && ws->chain_kind != WRA_JOB_NONE) {
            chain_kind = ws->chain_kind;
        }
    }

    job->in_use = false;
    if (ctx->inflight_jobs > 0u) {
        ctx->inflight_jobs--;
    }
    ctx->stats.inflight_jobs = ctx->inflight_jobs;
    wra_mutex_unlock(&ctx->job_lock);

    if (dropped_png != NULL) {
        wra_large_free(&ctx->host, dropped_png);
    }
    if (unused_png != NULL) {
        wra_large_free(&ctx->host, unused_png);
    }
    if (batch_list != NULL) {
        wra_batch_list_free(&ctx->host, batch_list);
    }

    if (ws != NULL && chain_kind == WRA_JOB_QR_POLL) {
        if (!submit_qr_job(ctx, WRA_JOB_QR_POLL, ws->chain_online_epoch,
                           ws->chain_uuid, ws->chain_last_errcode,
                           ws->chain_round, ws->chain_scanned_notified)) {
            wra_mutex_lock(&ctx->job_lock);
            if (ctx->qr_online_epoch == ws->chain_online_epoch) {
                ctx->qr_polling = false;
            }
            wra_mutex_unlock(&ctx->job_lock);
        }
    } else if (ws != NULL && chain_kind == WRA_JOB_SHELF_SYNC) {
        (void)submit_shelf_sync_job(ctx, ws->chain_online_epoch,
                                    &ws->chain_sess, ws->chain_has_sess);
    }

    wra_fast_free(&ctx->host, ws);

    if (should_wake && ctx->host.pal != NULL && ctx->host.pal->input.wake_ui != NULL) {
        ctx->host.pal->input.wake_ui(ctx->host.pal->input.ctx);
    }
}

/* -------------------------------------------------------------------------
 * Active & Retired Reader Document Lifecycle & `ibr_doc_hooks_t` Callbacks
 * ------------------------------------------------------------------------- */
static void free_doc_cached_view(wra_ctx_t *ctx, wra_doc_t *doc) {
    if (ctx == NULL || doc == NULL) {
        return;
    }
    if (doc->cached_view_owner != NULL) {
        wra_large_free(&ctx->host, doc->cached_view_owner);
        doc->cached_view_owner = NULL;
    }
    memset(&doc->cached_view, 0, sizeof(doc->cached_view));
    doc->cached_view_uid = UINT32_MAX;
}

static void cancel_pending_restore(wra_doc_t *doc) {
    if (doc == NULL) {
        return;
    }
    doc->pending_restore_active = false;
    doc->pending_utf16_uid      = 0u;
    doc->pending_utf16_units    = -1;
    doc->pending_cloud_verified = false;
    memset(&doc->pending_cloud_prog, 0, sizeof(doc->pending_cloud_prog));
}

/* Caller holds ctx->client_lock and active storage transaction. */
static bool ensure_doc_cached_view_locked(wra_ctx_t *ctx, wra_doc_t *doc, uint32_t uid) {
    if (doc->cached_view_owner != NULL && doc->cached_view_uid == uid) {
        return true;
    }
    free_doc_cached_view(ctx, doc);

    wr_ikb_stdio_chapter_t *sch = (wr_ikb_stdio_chapter_t *)wra_fast_alloc(&ctx->host, sizeof(*sch));
    if (sch == NULL) {
        return false;
    }
    memset(sch, 0, sizeof(*sch));

    bool ok = false;
    if (wr_ikb_open_stdio_chapter(ctx->client, &doc->book, (int32_t)uid, NULL, sch) == WR_OK) {
        ikb_alloc_t lalloc;
        if (ctx->host.pal != NULL && ctx->host.pal->large_alloc.alloc != NULL
            && ctx->host.pal->large_alloc.free != NULL) {
            lalloc = ctx->host.pal->large_alloc;
        } else {
            lalloc = ctx->host.pal->fast_alloc;
        }
        if (ikc_load_meta_and_text(&sch->reader, &lalloc, &lalloc,
                                   &doc->cached_view_owner, &doc->cached_view) == IKB_OK) {
            doc->cached_view_uid = uid;
            ok = true;
        } else {
            doc->cached_view_owner = NULL;
            memset(&doc->cached_view, 0, sizeof(doc->cached_view));
            doc->cached_view_uid = UINT32_MAX;
        }
        wr_ikb_close_stdio_chapter(sch);
    }
    wra_fast_free(&ctx->host, sch);
    return ok;
}

static void destroy_doc_instance(wra_ctx_t *ctx, wra_doc_t *doc) {
    if (ctx == NULL || doc == NULL) {
        return;
    }
    free_doc_cached_view(ctx, doc);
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
    wra_mutex_lock(&ctx->job_lock);
    ctx->active_host_doc_gen = 0ull;
    wra_mutex_unlock(&ctx->job_lock);
    free_doc_cached_view(ctx, old);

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
        wra_mutex_lock(&ctx->job_lock);
        ctx->active_host_doc_gen = 0ull;
        wra_mutex_unlock(&ctx->job_lock);
        destroy_doc_instance(ctx, act);
    }
    while (ctx->retired_docs != NULL) {
        wra_doc_t *ret    = ctx->retired_docs;
        ctx->retired_docs = ret->next_retired;
        ret->next_retired = NULL;
        destroy_doc_instance(ctx, ret);
    }
}

static void build_adopted_local_pos(wra_ctx_t *ctx, uint32_t chapter_uid,
                                    uint32_t u8_offset, uint32_t ch_idx_0,
                                    uint32_t ch_total, int64_t cloud_ts,
                                    wr_position_t *out) {
    memset(out, 0, sizeof(*out));
    out->uid      = (int32_t)chapter_uid;
    out->offset   = (u8_offset < WR_SYNC_MAX_TEXT_BYTES)
                  ? u8_offset
                  : (WR_SYNC_MAX_TEXT_BYTES - 1u);
    out->chapters = (ch_total > 0u) ? ch_total : 1u;
    out->chapter  = (ch_idx_0 < out->chapters) ? (ch_idx_0 + 1u) : out->chapters;
    out->page     = 1u;
    out->pages    = 1u;
    out->sequence = 1u;
    int64_t ts    = wr_sync_normalize_ts_sec(cloud_ts);
    if (ts <= 0) {
        ts = wra_hal_now_ms(ctx) / 1000LL;
        if (ts <= 0) {
            ts = 1735600000LL;
        }
    }
    out->updated = ts;
}

static void doc_on_opened(void *doc_ctx, uint64_t doc_generation) {
    wra_doc_t *doc = (wra_doc_t *)doc_ctx;
    if (doc == NULL || doc->detached || doc->owner == NULL) {
        return;
    }
    wra_ctx_t *ctx    = doc->owner;
    doc->shell_opened = true;
    doc->host_doc_gen = doc_generation;
    doc->cur_uid      = doc->initial_pos.chapter_uid;
    wra_mutex_lock(&ctx->job_lock);
    if (ctx->active_doc == doc) {
        ctx->active_host_doc_gen = doc_generation;
    }
    wra_mutex_unlock(&ctx->job_lock);

    if (doc->needs_cloud_fetch && wra_is_online(ctx) && ctx->http_backend != NULL) {
        doc->needs_cloud_fetch = false;
        submit_reader_job(ctx, WRA_JOB_FETCH_CLOUD_PROGRESS,
                          doc->host_doc_gen, doc->account_vid,
                          &doc->book, NULL, 0u);
    }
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

    doc->cur_chapter_missing = false;

    if (doc->suppress_reload_nav) {
        doc->suppress_reload_nav    = false;
        doc->initial_pos_cb_pending = false;
        doc->cur_uid                = pos.chapter_uid;
        doc->last_pos               = pos;
        return;
    }

    if (doc->initial_pos_cb_pending && pos.chapter_uid == doc->initial_pos.chapter_uid) {
        doc->initial_pos_cb_pending = false;
        doc->cur_uid                = pos.chapter_uid;
        doc->last_pos               = pos;
        if (!doc->opened_explicit_pos) {
            /* Initial open of a book without user page turn must NOT dirty .wrq
             * or block an in-flight verified cloud resume! */
            return;
        }
    }

    /* Genuine user page/chapter navigation cancels any pending cloud restore! */
    doc->initial_pos_cb_pending = false;
    doc->user_navigated         = true;
    cancel_pending_restore(doc);

    if (doc->cur_uid != pos.chapter_uid) {
        doc->repaired_uid        = UINT32_MAX;
        doc->last_notify_uid     = 0u;
        doc->last_notify_updated = false;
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

    /* Fast RAM path: zero disk opens/reads when current chapter view is cached! */
    int32_t units = -1;
    bool have_ram_units = false;
    if (doc->cached_view_owner != NULL && doc->cached_view_uid == pos.chapter_uid) {
        if (wr_ikc_view_utf8_to_utf16(&doc->cached_view, pos.text_offset, &units) == WR_OK) {
            have_ram_units = true;
        }
    }

    wra_mutex_lock(&ctx->client_lock);
    wr_client_get_session(ctx->client, &ctx->ui_sess);
    bool same_acc = (strcmp(ctx->ui_sess.vid, doc->account_vid) == 0);
    if (same_acc) {
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            if (!have_ram_units) {
                if (ensure_doc_cached_view_locked(ctx, doc, pos.chapter_uid)) {
                    if (wr_ikc_view_utf8_to_utf16(&doc->cached_view,
                                                  pos.text_offset, &units) != WR_OK) {
                        units = -1;
                    }
                } else if (wr_ikb_chapter_utf8_to_utf16(ctx->client, &doc->book,
                                                        (int32_t)pos.chapter_uid,
                                                        pos.text_offset, &units) != WR_OK) {
                    units = -1;
                }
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
            wra_storage_end(ctx, stok);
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

    doc->cur_chapter_missing = true;
    if (!doc->suppress_reload_nav
        && (doc->user_navigated
            || chapter_uid != doc->initial_pos.chapter_uid
            || (doc->pending_restore_active && chapter_uid != doc->pending_utf16_uid))) {
        doc->initial_pos_cb_pending = false;
        doc->user_navigated         = true;
        cancel_pending_restore(doc);
    }
    if (doc->cur_uid != chapter_uid) {
        doc->last_notify_uid     = 0u;
        doc->last_notify_updated = false;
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
    submit_reader_job(ctx, WRA_JOB_MATERIALIZE, doc->host_doc_gen,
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
    submit_reader_job(ctx, WRA_JOB_PREFETCH, doc->host_doc_gen,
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

    doc->cur_chapter_missing = false;
    free_doc_cached_view(ctx, doc);

    bool is_initial_open = doc->initial_pos_cb_pending
                        && (chapter_uid == doc->initial_pos.chapter_uid);
    bool is_prog_reload  = doc->suppress_reload_nav
                        && (chapter_uid == doc->cur_uid);

    if (!is_initial_open && !is_prog_reload) {
        doc->initial_pos_cb_pending = false;
        doc->user_navigated         = true;
        cancel_pending_restore(doc);
    }

    if (doc->cur_uid != chapter_uid) {
        doc->repaired_uid        = UINT32_MAX;
        doc->last_notify_uid     = 0u;
        doc->last_notify_updated = false;
    }
    doc->cur_uid = chapter_uid;

    if ((ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u
        && wra_is_online(ctx)
        && doc->repaired_uid != chapter_uid) {
        doc->repaired_uid = chapter_uid;
        const wr_chapter_t *ch = rd_source_weread_find_uid(doc->src, chapter_uid, NULL);
        submit_reader_job(ctx, WRA_JOB_REPAIR_IMAGES, doc->host_doc_gen,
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

        wra_mutex_lock(&ctx->job_lock);
        ctx->active_host_doc_gen = 0ull;
        bool is_shutting_down = ctx->shutting_down;
        wra_mutex_unlock(&ctx->job_lock);

        bool push_sync = !is_shutting_down
                      && (ctx->screen == WRA_SCREEN_READER)
                      && wra_is_online(ctx)
                      && (ctx->http_backend != NULL);
        if (push_sync) {
            submit_reader_job(ctx, WRA_JOB_PUSH_SYNC, 0ull,
                              doc->account_vid, &doc->book, NULL, 0u);
        }
        if (!is_shutting_down && ctx->screen == WRA_SCREEN_READER) {
            if (doc->shelf_idx < ctx->shelf_count && ctx->client != NULL) {
                wra_mutex_lock(&ctx->client_lock);
                void *stok = NULL;
                if (wra_storage_begin(ctx, &stok)) {
                    refresh_shelf_item_presentation(ctx, &ctx->shelf[doc->shelf_idx]);
                    wra_storage_end(ctx, stok);
                }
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

typedef struct {
    bool                 explicit_pos;
    rd_position_t        target_pos;
    bool                 fetch_cloud;
    bool                 suppress_init_nav;
    bool                 pending_restore;
    uint32_t             pending_uid;
    int32_t              pending_u16;
    bool                 pending_verified;
    const wr_progress_t *pending_prog;
} wra_open_opts_t;

static ikb_err_t open_shelf_book_ex(wra_ctx_t *ctx, uint32_t shelf_idx,
                                    const wra_open_opts_t *opts) {
    if (ctx == NULL || ctx->client == NULL || opts == NULL || shelf_idx >= ctx->shelf_count) {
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
    doc->cached_view_uid     = UINT32_MAX;
    doc->pending_utf16_units = -1;

    wra_mutex_lock(&ctx->client_lock);
    wr_client_get_session(ctx->client, &ctx->ui_sess);
    wra_mutex_unlock(&ctx->client_lock);

    rd_source_weread_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.pal              = ctx->host.pal;
    scfg.client           = ctx->client;
    scfg.account_vid      = ctx->ui_sess.vid;
    scfg.book             = &ctx->cat_book;
    scfg.chapter_iter     = wra_open_cat_iter_cb;
    scfg.chapter_iter_ctx = ctx;
    scfg.chapter_count    = ctx->cat_count;
    scfg.lock_client      = wra_lock_client_cb;
    scfg.unlock_client    = wra_unlock_client_cb;
    scfg.lock_ctx         = ctx;

    err = rd_source_weread_create(&doc->src, &scfg, &doc->rd_src);
    if (err != IKB_OK) {
        wra_fast_free(&ctx->host, doc);
        return err;
    }

    /* Seed known corrupt/unreadable chapter errors so prefetch/missing hooks
     * never queue doomed background jobs against damaged archives on disk. */
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        if (ctx->cat_items[i].corrupt && ctx->cat_items[i].init_err != IKB_OK) {
            rd_source_weread_set_chapter_error(doc->src,
                                               (uint32_t)ctx->cat_items[i].chapter_uid,
                                               ctx->cat_items[i].init_err);
        }
    }

    rd_position_t init_pos;
    init_pos.chapter_uid  = (uint32_t)ctx->cat_items[0].chapter_uid;
    init_pos.text_offset  = 0u;
    bool     pend_active  = opts->pending_restore;
    uint32_t pend_u16_uid = opts->pending_uid;
    int32_t  pend_u16     = opts->pending_u16;
    bool     pend_ver     = opts->pending_verified;
    bool     has_pend_prog = false;

    if (opts->explicit_pos) {
        init_pos = opts->target_pos;
    } else {
        memset(&ctx->ui_lpos, 0, sizeof(ctx->ui_lpos));
        memset(&ctx->ui_cprog, 0, sizeof(ctx->ui_cprog));
        /* Unverified shelf cloud hint: used for display positioning ONLY,
         * NEVER adopted as a confirmed wr_sync_adopt_cloud baseline! */
        bool has_cloud = wr_sync_shelf_cloud_hint(&ctx->cat_book, &ctx->ui_cprog);

        wra_mutex_lock(&ctx->client_lock);
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            memset(&ctx->ui_sync_rec, 0, sizeof(ctx->ui_sync_rec));
            bool has_wrq = (wr_sync_load_record(ctx->client, ctx->cat_book.book_id,
                                                ctx->cat_book.version,
                                                &ctx->ui_sync_rec) == WR_OK);
            bool has_local = (wr_sync_load_position(ctx->client, ctx->cat_book.book_id,
                                                    ctx->cat_book.version,
                                                    &ctx->ui_lpos) == WR_OK
                              && ctx->ui_lpos.uid >= 0);

            if (has_wrq && wr_sync_record_has_pending_cloud_target(&ctx->ui_sync_rec)) {
                /* P1-2: Restore persisted unconverted WRQ2 cloud target (online & offline). */
                wr_progress_t target = ctx->ui_sync_rec.base;
                uint32_t target_ch_idx = 0u;
                bool in_cat = (rd_source_weread_find_uid(doc->src,
                                                         (uint32_t)target.chapter_uid,
                                                         &target_ch_idx) != NULL);
                if (in_cat) {
                    bool conv_ok = false;
                    uint32_t u8  = 0u;
                    if (target.chapter_offset == 0) {
                        memset(&ctx->ui_res, 0, sizeof(ctx->ui_res));
                        if (wr_ikb_resolve_chapter(ctx->client, &ctx->cat_book,
                                                   target.chapter_uid, &ctx->ui_res) == WR_OK
                            && wr_ikc_resolved_is_ready(&ctx->ui_res)) {
                            conv_ok = true;
                            u8      = 0u;
                        }
                    } else if (wr_ikb_chapter_utf16_to_utf8(ctx->client, &ctx->cat_book,
                                                            target.chapter_uid,
                                                            target.chapter_offset,
                                                            &u8) == WR_OK) {
                        conv_ok = true;
                    }

                    if (conv_ok) {
                        uint32_t ch_tot = rd_source_weread_count(doc->src);
                        build_adopted_local_pos(ctx, (uint32_t)target.chapter_uid, u8,
                                                target_ch_idx, ch_tot, target.updated,
                                                &ctx->ui_lpos);
                        wr_err_t arc = wr_sync_adopt_cloud(ctx->client,
                                                           ctx->cat_book.book_id,
                                                           ctx->cat_book.version,
                                                           &ctx->ui_lpos, &target,
                                                           &ctx->ui_sync_rec);
                        init_pos.chapter_uid = (uint32_t)target.chapter_uid;
                        init_pos.text_offset = u8;
                        if (arc == WR_OK) {
                            pend_active = false;
                            if (shelf_idx < ctx->shelf_count
                                && strcmp(ctx->shelf[shelf_idx].book.book_id,
                                          ctx->cat_book.book_id) == 0) {
                                ctx->shelf[shelf_idx].local_pos     = ctx->ui_sync_rec.local;
                                ctx->shelf[shelf_idx].has_local_pos = true;
                            }
                        } else if (arc != WR_ERR_ABORTED) {
                            pend_active   = true;
                            pend_u16_uid  = (uint32_t)target.chapter_uid;
                            pend_u16      = target.chapter_offset;
                            pend_ver      = true;
                            ctx->ui_cprog = target;
                            has_pend_prog = true;
                        }
                    } else {
                        init_pos.chapter_uid = (uint32_t)target.chapter_uid;
                        init_pos.text_offset = 0u;
                        pend_active          = true;
                        pend_u16_uid         = (uint32_t)target.chapter_uid;
                        pend_u16             = target.chapter_offset;
                        pend_ver             = true;
                        ctx->ui_cprog        = target;
                        has_pend_prog        = true;
                    }
                } else if (has_local) {
                    init_pos.chapter_uid = (uint32_t)ctx->ui_lpos.uid;
                    init_pos.text_offset = ctx->ui_lpos.offset;
                }
            } else {
                int32_t local_units = -1;
                if (has_local) {
                    if (has_wrq && !ctx->ui_sync_rec.local_unresolved
                        && wr_sync_same_anchor(&ctx->ui_sync_rec.local, &ctx->ui_lpos)) {
                        local_units = ctx->ui_sync_rec.units;
                    } else if (wr_ikb_chapter_utf8_to_utf16(ctx->client, &ctx->cat_book,
                                                            ctx->ui_lpos.uid,
                                                            ctx->ui_lpos.offset,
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
                            pend_active  = true;
                            pend_u16_uid = (uint32_t)ctx->ui_cprog.chapter_uid;
                            pend_u16     = ctx->ui_cprog.chapter_offset;
                            pend_ver     = false;
                        }
                    }
                } else if (has_local) {
                    init_pos.chapter_uid = (uint32_t)ctx->ui_lpos.uid;
                    init_pos.text_offset = ctx->ui_lpos.offset;
                }
            }
            wra_storage_end(ctx, stok);
        }
        wra_mutex_unlock(&ctx->client_lock);
    }

    doc->owner                  = ctx;
    doc->shelf_idx              = shelf_idx;
    wra_copy_str(doc->account_vid, sizeof(doc->account_vid), ctx->ui_sess.vid);
    doc->book                   = ctx->cat_book;
    doc->initial_pos            = init_pos;
    doc->last_pos               = init_pos;
    doc->prov_doc_token         = ++ctx->next_prov_token;
    doc->cur_uid                = init_pos.chapter_uid;
    doc->repaired_uid           = UINT32_MAX;
    doc->pending_restore_active = pend_active;
    doc->pending_utf16_uid      = pend_u16_uid;
    doc->pending_utf16_units    = pend_u16;
    doc->pending_cloud_verified = pend_ver;
    if (opts->pending_prog != NULL) {
        doc->pending_cloud_prog = *opts->pending_prog;
    } else if (has_pend_prog) {
        doc->pending_cloud_prog = ctx->ui_cprog;
    }
    doc->initial_pos_cb_pending = opts->suppress_init_nav;
    doc->opened_explicit_pos    = opts->explicit_pos && !opts->suppress_init_nav;
    doc->needs_cloud_fetch      = opts->fetch_cloud;

    ctx->selected_shelf_idx = shelf_idx;
    ctx->active_doc         = doc;
    ctx->screen             = WRA_SCREEN_READER;
    return IKB_OK;
}

static ikb_err_t open_shelf_book(wra_ctx_t *ctx, uint32_t shelf_idx,
                                 bool explicit_pos, rd_position_t target_pos) {
    wra_open_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.explicit_pos      = explicit_pos;
    opts.target_pos        = target_pos;
    opts.fetch_cloud       = (!explicit_pos && wra_is_online(ctx) && ctx->http_backend != NULL);
    opts.suppress_init_nav = !explicit_pos;
    opts.pending_u16       = -1;
    return open_shelf_book_ex(ctx, shelf_idx, &opts);
}

/* Shared active-chapter ready notifier used by wra_on_poll, wra_resume, and
 * WRA_ACT_RETRY_RELOAD. Preserves pending restore anchor across transient
 * conversion, save, or host reload failures (P1-3). */
static void wra_notify_active_chapter_ready(wra_ctx_t *ctx, wra_doc_t *doc,
                                            uint32_t chapter_uid) {
    if (ctx == NULL || doc == NULL || doc->detached
        || doc->host_doc_gen == 0ull || doc->cur_uid != chapter_uid) {
        return;
    }
    if (ctx->host.active_doc_generation != NULL) {
        uint64_t live_gen = ctx->host.active_doc_generation(ctx->host.host_ctx);
        if (live_gen == 0ull || live_gen != doc->host_doc_gen) {
            return;
        }
    }

    doc->last_notify_uid     = chapter_uid;
    doc->last_notify_updated = false;
    free_doc_cached_view(ctx, doc);

    if (!doc->user_navigated
        && doc->pending_restore_active
        && doc->pending_utf16_units >= 0
        && doc->pending_utf16_uid == chapter_uid) {
        int32_t       want_u16     = doc->pending_utf16_units;
        bool          was_verified = doc->pending_cloud_verified;
        wr_progress_t vprog        = doc->pending_cloud_prog;

        /* Step A: Convert UTF-16 -> UTF-8 (or confirm chapter ready for u16 == 0). */
        uint32_t resolved_u8 = 0u;
        wr_err_t crc         = WR_ERR_STORAGE;
        wra_mutex_lock(&ctx->client_lock);
        if (ctx->client != NULL) {
            void *stok = NULL;
            if (wra_storage_begin(ctx, &stok)) {
                if (want_u16 > 0) {
                    crc = wr_ikb_chapter_utf16_to_utf8(ctx->client, &doc->book,
                                                       (int32_t)chapter_uid,
                                                       want_u16, &resolved_u8);
                } else {
                    memset(&ctx->ui_res, 0, sizeof(ctx->ui_res));
                    crc = wr_ikb_resolve_chapter(ctx->client, &doc->book,
                                                 (int32_t)chapter_uid, &ctx->ui_res);
                    if (crc == WR_OK && !wr_ikc_resolved_is_ready(&ctx->ui_res)) {
                        crc = WR_ERR_STORAGE;
                    }
                    resolved_u8 = 0u;
                }
                wra_storage_end(ctx, stok);
            }
        }
        wra_mutex_unlock(&ctx->client_lock);

        if (crc != WR_OK) {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "恢复阅读位置失败 (%s)，请重试加载", wr_err_str(crc));
            return;
        }

        /* Step B: Persist adopted local position for verified cloud target. */
        if (was_verified && ctx->client != NULL) {
            uint32_t ch_idx = 0u;
            (void)rd_source_weread_find_uid(doc->src, chapter_uid, &ch_idx);
            uint32_t ch_tot = rd_source_weread_count(doc->src);
            build_adopted_local_pos(ctx, chapter_uid, resolved_u8, ch_idx, ch_tot,
                                    vprog.updated, &ctx->ui_lpos);

            wr_err_t arc = WR_ERR_STORAGE;
            bool same_acc = false;
            wra_mutex_lock(&ctx->client_lock);
            if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
                wr_client_get_session(ctx->client, &ctx->ui_sess);
                same_acc = (doc->account_vid[0] == '\0'
                            || strcmp(ctx->ui_sess.vid, doc->account_vid) == 0);
                if (same_acc) {
                    void *stok = NULL;
                    if (wra_storage_begin(ctx, &stok)) {
                        arc = wr_sync_adopt_cloud(ctx->client, doc->book.book_id,
                                                  doc->book.version, &ctx->ui_lpos,
                                                  &vprog, &ctx->ui_sync_rec);
                        if (arc == WR_OK
                            && doc->shelf_idx < ctx->shelf_count
                            && strcmp(ctx->shelf[doc->shelf_idx].book.book_id,
                                      doc->book.book_id) == 0) {
                            ctx->shelf[doc->shelf_idx].local_pos     = ctx->ui_sync_rec.local;
                            ctx->shelf[doc->shelf_idx].has_local_pos = true;
                        }
                        wra_storage_end(ctx, stok);
                    }
                } else {
                    arc = WR_ERR_ABORTED;
                }
            } else {
                arc = WR_ERR_ABORTED;
            }
            wra_mutex_unlock(&ctx->client_lock);

            if (arc == WR_ERR_ABORTED) {
                cancel_pending_restore(doc);
                return;
            }
            if (arc != WR_OK) {
                snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                         "保存云端位置失败 (%s)，请重试加载", wr_err_str(arc));
                return;
            }
        }

        /* Step C: Confirm host reload before clearing pending_restore_*! */
        ikb_err_t rrc = IKB_ERR_UNSUPPORTED;
        doc->suppress_reload_nav = true;
        if (ctx->host.notify_chapter_ready_at != NULL) {
            rrc = ctx->host.notify_chapter_ready_at(ctx->host.host_ctx,
                                                    doc->host_doc_gen,
                                                    chapter_uid, resolved_u8);
        } else if (ctx->host.notify_chapter_ready != NULL) {
            rrc = ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                                 doc->host_doc_gen,
                                                 chapter_uid);
        }
        doc->suppress_reload_nav = false;

        if (rrc == IKB_OK) {
            cancel_pending_restore(doc);
            doc->cur_chapter_missing  = false;
            doc->last_pos.chapter_uid = chapter_uid;
            doc->last_pos.text_offset = resolved_u8;
        } else if (rrc == IKB_ERR_ABORTED) {
            cancel_pending_restore(doc);
        } else {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "%s", "重载章节失败，请重试加载");
        }
        return;
    }

    if (ctx->host.notify_chapter_ready != NULL) {
        doc->suppress_reload_nav = true;
        ikb_err_t rrc = ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                                       doc->host_doc_gen,
                                                       chapter_uid);
        doc->suppress_reload_nav = false;
        if (rrc == IKB_OK) {
            doc->cur_chapter_missing = false;
        }
    }
}

/* Fast pre-scaled A2L8 cover thumbnail cache (<account>/covers/<key>.a2l8).
 * Format matches eink-firmware ImageDecode A2L8: "A2L8" + u16le w + u16le h + L8[w*h].
 * Caller holds ctx->client_lock and an active storage transaction. */
static bool try_load_cover_a2l8_locked(wra_ctx_t *ctx, const char *cover_key,
                                       rd_bitmap_t *out_bmp) {
    memset(out_bmp, 0, sizeof(*out_bmp));
    if (ctx == NULL || ctx->client == NULL || cover_key == NULL || cover_key[0] == '\0') {
        return false;
    }
    char *path = (char *)wra_fast_alloc(&ctx->host, WRA_PATH_CAP);
    if (path == NULL) {
        return false;
    }
    bool ok = false;
    if (wr_store_cover_path(ctx->client, cover_key, "a2l8", path, WRA_PATH_CAP) == WR_OK) {
        FILE *fp = fopen(path, "rb");
        if (fp != NULL) {
            uint8_t hdr[8];
            if (fread(hdr, 1u, sizeof(hdr), fp) == sizeof(hdr)
                && memcmp(hdr, "A2L8", 4u) == 0) {
                uint16_t w = (uint16_t)((uint16_t)hdr[4] | ((uint16_t)hdr[5] << 8));
                uint16_t h = (uint16_t)((uint16_t)hdr[6] | ((uint16_t)hdr[7] << 8));
                if (w > 0u && h > 0u && w <= 256u && h <= 384u) {
                    size_t raw_bytes = (size_t)w * (size_t)h;
                    uint8_t *raw_pix = (uint8_t *)wra_large_alloc(&ctx->host, raw_bytes);
                    if (raw_pix != NULL) {
                        if (fread(raw_pix, 1u, raw_bytes, fp) == raw_bytes
                            && fgetc(fp) == EOF && !ferror(fp)) {
                            if (w <= WRA_COVER_MAX_W && h <= WRA_COVER_MAX_H) {
                                out_bmp->pixels = raw_pix;
                                out_bmp->width  = w;
                                out_bmp->height = h;
                                out_bmp->stride = w;
                                raw_pix         = NULL;
                                ok              = true;
                            } else {
                                uint32_t dw = w;
                                uint32_t dh = h;
                                if (dw > WRA_COVER_MAX_W) {
                                    dh = (dh * WRA_COVER_MAX_W + dw / 2u) / dw;
                                    dw = WRA_COVER_MAX_W;
                                }
                                if (dh > WRA_COVER_MAX_H) {
                                    dw = (dw * WRA_COVER_MAX_H + dh / 2u) / dh;
                                    dh = WRA_COVER_MAX_H;
                                }
                                if (dw == 0u) dw = 1u;
                                if (dh == 0u) dh = 1u;
                                uint8_t *dst_pix = (uint8_t *)wra_large_alloc(
                                    &ctx->host, (size_t)dw * (size_t)dh);
                                if (dst_pix != NULL) {
                                    if (ikb_pixel_scale_box_l8(raw_pix, w, h, w,
                                                               dst_pix, (uint16_t)dw, (uint16_t)dh,
                                                               (uint16_t)dw) == IKB_OK) {
                                        out_bmp->pixels = dst_pix;
                                        out_bmp->width  = (uint16_t)dw;
                                        out_bmp->height = (uint16_t)dh;
                                        out_bmp->stride = (uint16_t)dw;
                                        ok              = true;
                                    } else {
                                        wra_large_free(&ctx->host, dst_pix);
                                    }
                                }
                            }
                        }
                        wra_large_free(&ctx->host, raw_pix);
                    }
                }
            }
            (void)fclose(fp);
        }
    }
    wra_fast_free(&ctx->host, path);
    return ok;
}

static void try_save_cover_a2l8_locked(wra_ctx_t *ctx, const char *cover_key,
                                       const rd_bitmap_t *bmp) {
    if (ctx == NULL || ctx->client == NULL || cover_key == NULL || cover_key[0] == '\0'
        || bmp == NULL || bmp->pixels == NULL || bmp->width == 0u || bmp->height == 0u
        || bmp->stride != bmp->width) {
        return;
    }
    char *path = (char *)wra_fast_alloc(&ctx->host, WRA_PATH_CAP);
    char *tmp  = (char *)wra_fast_alloc(&ctx->host, WRA_PATH_CAP + 8u);
    if (path != NULL && tmp != NULL
        && wr_store_cover_path(ctx->client, cover_key, "a2l8", path, WRA_PATH_CAP) == WR_OK) {
        int tn = snprintf(tmp, WRA_PATH_CAP + 8u, "%s.tmp", path);
        if (tn > 0 && (size_t)tn < WRA_PATH_CAP + 8u) {
            FILE *fp = fopen(tmp, "wb");
            if (fp != NULL) {
                uint8_t hdr[8];
                hdr[0] = 'A';
                hdr[1] = '2';
                hdr[2] = 'L';
                hdr[3] = '8';
                hdr[4] = (uint8_t)(bmp->width & 0xFFu);
                hdr[5] = (uint8_t)((bmp->width >> 8) & 0xFFu);
                hdr[6] = (uint8_t)(bmp->height & 0xFFu);
                hdr[7] = (uint8_t)((bmp->height >> 8) & 0xFFu);
                size_t nbytes = (size_t)bmp->width * (size_t)bmp->height;
                bool wrote = (fwrite(hdr, 1u, sizeof(hdr), fp) == sizeof(hdr))
                          && (fwrite(bmp->pixels, 1u, nbytes, fp) == nbytes)
                          && (fflush(fp) == 0);
                if (fclose(fp) != 0) {
                    wrote = false;
                }
                if (wrote) {
                    if (rename(tmp, path) != 0) {
                        (void)remove(path);
                        if (rename(tmp, path) != 0) {
                            (void)remove(tmp);
                        }
                    }
                } else {
                    (void)remove(tmp);
                }
            }
        }
    }
    wra_fast_free(&ctx->host, tmp);
    wra_fast_free(&ctx->host, path);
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
        bool loaded_thumb = false;
        wra_blob_buf_t blob;
        memset(&blob, 0, sizeof(blob));
        blob.host = &ctx->host;
        wr_err_t rc = WR_ERR_STORAGE;
        wra_mutex_lock(&ctx->client_lock);
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            loaded_thumb = try_load_cover_a2l8_locked(ctx, it->cover_key, &it->cover);
            if (!loaded_thumb) {
                rc = wr_image_read(ctx->client, it->cover_key, on_image_blob_chunk, &blob);
            }
            wra_storage_end(ctx, stok);
        }
        wra_mutex_unlock(&ctx->client_lock);
        if (!loaded_thumb && rc == WR_OK && !blob.oom && blob.data != NULL && blob.len >= 16u) {
            decode_blob_to_scaled_l8(ctx, blob.data, blob.len,
                                     WRA_COVER_MAX_W, WRA_COVER_MAX_H, &it->cover);
            if (it->cover.pixels != NULL) {
                wra_mutex_lock(&ctx->client_lock);
                void *stok2 = NULL;
                if (wra_storage_begin(ctx, &stok2)) {
                    try_save_cover_a2l8_locked(ctx, it->cover_key, &it->cover);
                    wra_storage_end(ctx, stok2);
                }
                wra_mutex_unlock(&ctx->client_lock);
            }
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
    const char *title = wra_cat_str(ctx, it->title_off);
    out_item->title        = (title[0] != '\0') ? title : it->meta_buf;
    out_item->meta_right   = it->meta_buf;
    out_item->badge        = it->badge_str;
    out_item->indent_level = it->indent;
    return true;
}

static ikb_err_t wra_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_ctx = NULL;
    if (host == NULL
        || host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    if (host->pal == NULL
        || host->pal->fast_alloc.alloc == NULL
        || host->pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    wra_ctx_t *ctx = (wra_ctx_t *)wra_fast_alloc(host, sizeof(*ctx));
    if (ctx == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->host           = *host;
    ctx->platform_hooks = g_platform_hooks;
    ctx->suspend_epoch  = 1ull;
    ctx->online_epoch   = 1ull;
    ctx->screen         = WRA_SCREEN_AUTH_MODAL;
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
        bool st_admitted = false;
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            st_admitted = true;
            (void)wr_store_ensure_dir(ctx->cache_dir);
            if (host->pal->fs.recover_dir == NULL) {
                (void)wr_ikb_recover_atomic_files(ctx->cache_dir);
            }
            wra_storage_end(ctx, stok);
        }
        if (st_admitted && host->pal->fs.recover_dir != NULL) {
            /* pal->fs.recover_dir manages its own storage transaction (zero nesting). */
            (void)host->pal->fs.recover_dir(host->pal->fs.ctx, ctx->cache_dir);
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
    wra_set_backend_cancelled(ctx, false);

    ctx->builtin_hal.ctx          = ctx;
    ctx->builtin_hal.http_request = wra_hal_http_request;
    ctx->builtin_hal.kv_get       = wra_hal_kv_get;
    ctx->builtin_hal.kv_set       = wra_hal_kv_set;
    ctx->builtin_hal.kv_del       = wra_hal_kv_del;
    ctx->builtin_hal.now_ms       = wra_hal_now_ms;
    ctx->builtin_hal.random_bytes = wra_hal_random_bytes;

    if (g_initial_client != NULL) {
        ctx->client            = g_initial_client;
        ctx->owns_client       = g_initial_client_owned;
        g_initial_client       = NULL;
        g_initial_client_owned = false;
    } else {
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
    }

    bool logged = false;
    if (ctx->cache_dir[0] != '\0') {
        void *st_init = NULL;
        if (wra_storage_begin(ctx, &st_init)) {
            (void)wr_client_set_cache_dir(ctx->client, ctx->cache_dir);
            wra_storage_end(ctx, st_init);
        }
        auto_restore_offline_account(ctx);
        logged = wr_client_is_logged_in(ctx->client);
        if (logged) {
            wr_client_set_metadata_max_age(ctx->client,
                                           wra_is_online(ctx) ? 300000u : UINT32_MAX);
        }
    }

    if (logged) {
        reload_shelf_from_disk(ctx);
        ctx->screen = WRA_SCREEN_SHELF;
    }

    *out_ctx = ctx;
    return IKB_OK;
}

static void wra_suspend(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }

    /* Release transient cached chapter views (PSRAM) before sleep */
    free_doc_cached_view(ctx, ctx->active_doc);
    for (wra_doc_t *d = ctx->retired_docs; d != NULL; d = d->next_retired) {
        free_doc_cached_view(ctx, d);
    }

    wra_mutex_lock(&ctx->job_lock);
    bool was_qr    = ctx->qr_polling;
    bool was_batch = ctx->batch_inflight;
    ctx->suspended           = true;
    ctx->suspend_epoch++;
    ctx->online_epoch++;
    ctx->batch_epoch++;
    ctx->qr_polling          = false;
    ctx->shelf_sync_inflight = false;
    ctx->batch_inflight      = false;
    ctx->batch_progress_dirty = false;
    ctx->pending_login_epoch = 0ull;
    memset(&ctx->pending_login_sess, 0, sizeof(ctx->pending_login_sess));
    wra_mutex_unlock(&ctx->job_lock);

    wra_set_backend_cancelled(ctx, true);
    wra_wait_pal_idle(ctx);
    wra_clear_comp_ring(ctx);

    if (was_qr || (ctx->screen == WRA_SCREEN_AUTH_MODAL && ctx->qr_bmp.pixels != NULL)) {
        wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
        memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
        snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                 "%s", "休眠已暂停登录，请重新点击扫码登录");
    }
    if (was_batch || (ctx->screen == WRA_SCREEN_BATCH_CACHE && ctx->batch_running)) {
        ctx->batch_running = false;
        snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s", "休眠已暂停全书缓存");
        snprintf(ctx->batch_body, sizeof(ctx->batch_body),
                 "%.60s\n本次已新增 %lu 章，唤醒后可继续全书缓存。",
                 (ctx->batch_book.title[0] != '\0') ? ctx->batch_book.title : ctx->batch_book.book_id,
                 (unsigned long)ctx->batch_saved);
    }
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

    /* P2: After ibr_shell_resume guarantees pal->fs.reattach_all() succeeded,
     * re-check any active placeholder chapter whose pre-suspend notification
     * was dropped by wra_suspend! */
    wra_doc_t *doc = ctx->active_doc;
    if (doc == NULL || doc->detached || !doc->cur_chapter_missing
        || doc->host_doc_gen == 0ull || doc->src == NULL || ctx->client == NULL) {
        return;
    }

    uint64_t live_gen = doc->host_doc_gen;
    if (ctx->host.active_doc_generation != NULL) {
        live_gen = ctx->host.active_doc_generation(ctx->host.host_ctx);
    }
    if (live_gen != doc->host_doc_gen) {
        return;
    }

    bool logged_same         = false;
    wr_err_t rc              = WR_ERR_STORAGE;
    bool is_ready            = false;
    wr_ikc_source_t src_kind = WR_IKC_MISSING;

    wra_mutex_lock(&ctx->client_lock);
    if (wr_client_is_logged_in(ctx->client)) {
        wr_client_get_session(ctx->client, &ctx->ui_sess);
        logged_same = (strcmp(ctx->ui_sess.vid, doc->account_vid) == 0);
        if (logged_same) {
            void *stok = NULL;
            if (wra_storage_begin(ctx, &stok)) {
                memset(&ctx->ui_res, 0, sizeof(ctx->ui_res));
                rc = wr_ikb_resolve_chapter(ctx->client, &doc->book,
                                            (int32_t)doc->cur_uid, &ctx->ui_res);
                wra_storage_end(ctx, stok);
                if (rc == WR_OK) {
                    src_kind = ctx->ui_res.source;
                    is_ready = wr_ikc_resolved_is_ready(&ctx->ui_res);
                }
            }
        }
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (!logged_same) {
        return;
    }

    if (rc == WR_OK && is_ready) {
        rd_source_weread_clear_chapter_error(doc->src, doc->cur_uid);
        wra_notify_active_chapter_ready(ctx, doc, doc->cur_uid);
    } else if (rc == WR_OK) {
        if (rd_source_weread_chapter_error(doc->src, doc->cur_uid) == IKB_OK
            && (src_kind != WR_IKC_MISSING || wra_is_online(ctx))) {
            const wr_chapter_t *ch = rd_source_weread_find_uid(doc->src, doc->cur_uid, NULL);
            submit_reader_job(ctx, WRA_JOB_MATERIALIZE, doc->host_doc_gen,
                              doc->account_vid, &doc->book, ch, doc->cur_uid);
        }
    } else {
        doc->last_notify_uid     = doc->cur_uid;
        doc->last_notify_updated = false;
        rd_source_weread_set_chapter_error(doc->src, doc->cur_uid,
                                           rd_source_weread_map_wr_err(rc));
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "恢复检查失败 (%s)，请重试加载", wr_err_str(rc));
    }
}

static void wra_prepare_shutdown(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }

    wra_mutex_lock(&ctx->job_lock);
    ctx->shutting_down        = true;
    ctx->suspended            = true;
    ctx->suspend_epoch++;
    ctx->online_epoch++;
    ctx->batch_epoch++;
    ctx->qr_polling           = false;
    ctx->shelf_sync_inflight  = false;
    ctx->batch_inflight       = false;
    ctx->batch_progress_dirty = false;
    ctx->pending_login_epoch  = 0ull;
    memset(&ctx->pending_login_sess, 0, sizeof(ctx->pending_login_sess));
    wra_mutex_unlock(&ctx->job_lock);

    wra_set_backend_cancelled(ctx, true);
}

static void wra_shutdown(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }

    wra_prepare_shutdown(ctx);
    wra_wait_pal_idle(ctx);
    wra_clear_comp_ring(ctx);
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

    if (ctx->screen == WRA_SCREEN_CONFLICT_MODAL && ctx->conflict_active) {
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = "阅读进度冲突";
        out_view->modal.body              = ctx->conflict_body;
        out_view->modal.center_image      = NULL;
        out_view->modal.progress_permille = -1;
        out_view->modal.buttons           = k_conflict_buttons;
        out_view->modal.button_count      = (uint8_t)(sizeof(k_conflict_buttons) / sizeof(k_conflict_buttons[0]));
        return IKB_OK;
    }

    bool logged_in = wra_client_logged_in_locked(ctx);
    if (!logged_in && ctx->screen == WRA_SCREEN_AUTH_MODAL) {
        bool polling_now = wra_is_qr_polling_locked(ctx) || (ctx->qr_bmp.pixels != NULL);
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = polling_now ? "微信读书扫码登录" : "微信读书";
        out_view->modal.body              = ctx->modal_body;
        out_view->modal.center_image      = (ctx->qr_bmp.pixels != NULL) ? &ctx->qr_bmp : NULL;
        out_view->modal.progress_permille = -1;
        out_view->modal.buttons           = polling_now ? k_auth_polling_buttons : k_auth_buttons;
        out_view->modal.button_count      = polling_now
            ? (uint8_t)(sizeof(k_auth_polling_buttons) / sizeof(k_auth_polling_buttons[0]))
            : (uint8_t)(sizeof(k_auth_buttons) / sizeof(k_auth_buttons[0]));
        return IKB_OK;
    }

    if (ctx->screen == WRA_SCREEN_BATCH_CACHE) {
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = (ctx->batch_title[0] != '\0') ? ctx->batch_title : "全书缓存";
        out_view->modal.body              = ctx->batch_body;
        out_view->modal.center_image      = NULL;
        out_view->modal.progress_permille = ctx->batch_progress_permille;
        if (ctx->batch_running) {
            out_view->modal.buttons      = k_batch_running_buttons;
            out_view->modal.button_count = (uint8_t)(sizeof(k_batch_running_buttons) / sizeof(k_batch_running_buttons[0]));
        } else {
            uint32_t ready_now = ctx->batch_ready_base + ctx->batch_saved;
            bool all_ready     = (ctx->batch_book_total > 0u && ready_now >= ctx->batch_book_total);
            out_view->modal.buttons      = all_ready ? k_batch_complete_buttons : k_batch_partial_buttons;
            out_view->modal.button_count = all_ready
                ? (uint8_t)(sizeof(k_batch_complete_buttons) / sizeof(k_batch_complete_buttons[0]))
                : (uint8_t)(sizeof(k_batch_partial_buttons) / sizeof(k_batch_partial_buttons[0]));
        }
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

    if (ctx->status_buf[0] == '\0' || ctx->shelf_heading[0] == '\0') {
        update_shelf_status_text(ctx);
    }
    out_view->kind                 = IBR_VIEW_LIST;
    out_view->list.heading         = (ctx->shelf_heading[0] != '\0') ? ctx->shelf_heading : "我的书架";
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
        } else {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s",
                     (err == IKB_ERR_NOMEM) ? "内存不足，无法加载本书目录"
                                            : "无法获取本书目录，请检查网络后重试");
        }
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (ctx->screen == WRA_SCREEN_CATALOG) {
        if (item_idx >= ctx->cat_count) {
            return IKB_ERR_NOT_FOUND;
        }
        rd_position_t pos;
        pos.chapter_uid = (uint32_t)ctx->cat_items[item_idx].chapter_uid;
        pos.text_offset = 0u;
        ikb_err_t err = open_shelf_book(ctx, ctx->cat_shelf_idx, true, pos);
        if (err != IKB_OK) {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s",
                     (err == IKB_ERR_NOMEM) ? "内存不足，无法打开本章"
                                            : "打开书籍失败，请重试");
        }
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (item_idx >= ctx->shelf_count) {
        return IKB_ERR_NOT_FOUND;
    }

    /* P1-1: When returning to a book with a non-dismissed deferred sync conflict
     * whose disk .wrq is still pending & blocked, promote it to the conflict modal. */
    if (ctx->client != NULL) {
        bool logged = false;
        wra_mutex_lock(&ctx->client_lock);
        logged = wr_client_is_logged_in(ctx->client);
        if (logged) {
            wr_client_get_session(ctx->client, &ctx->ui_sess);
        }
        wra_mutex_unlock(&ctx->client_lock);

        if (logged) {
            const wr_book_t *sb = &ctx->shelf[item_idx].book;
            wra_deferred_conflict_t *dc = find_deferred_conflict(
                ctx, ctx->ui_sess.vid, sb->book_id, sb->version);
            if (dc != NULL && !dc->dismissed_once) {
                bool still_blocked = false;
                wra_mutex_lock(&ctx->client_lock);
                void *stok = NULL;
                if (wra_storage_begin(ctx, &stok)) {
                    if (wr_sync_load_record(ctx->client, sb->book_id, sb->version,
                                            &ctx->ui_sync_rec) == WR_OK
                        && ctx->ui_sync_rec.pending && ctx->ui_sync_rec.blocked) {
                        still_blocked = true;
                        dc->local_rec = ctx->ui_sync_rec;
                    }
                    wra_storage_end(ctx, stok);
                }
                wra_mutex_unlock(&ctx->client_lock);

                if (still_blocked) {
                    wra_conflict_return_t ret;
                    memset(&ret, 0, sizeof(ret));
                    ret.return_screen       = WRA_SCREEN_READER;
                    ret.return_has_book     = true;
                    ret.return_shelf_idx    = item_idx;
                    ret.return_book_id      = sb->book_id;
                    ret.return_book_version = sb->version;
                    if (!dc->local_rec.local_unresolved && dc->local_rec.local.uid >= 0) {
                        ret.return_pos.chapter_uid = (uint32_t)dc->local_rec.local.uid;
                        ret.return_pos.text_offset = dc->local_rec.local.offset;
                    }
                    present_conflict_modal(ctx, item_idx, dc->account_vid, sb,
                                           &dc->local_rec, &dc->observed_cloud, &ret);
                    return IKB_OK;
                }
                remove_deferred_conflict(ctx, ctx->ui_sess.vid, sb->book_id, sb->version);
            }
        }
    }

    rd_position_t dummy = { 0u, 0u };
    ikb_err_t err = open_shelf_book(ctx, item_idx, false, dummy);
    if (err != IKB_OK) {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s",
                 (err == IKB_ERR_NOMEM) ? "内存不足，无法打开本书"
                                        : "无法获取本书目录，请检查网络后重试");
    }
    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
    return err;
}

static bool resolve_action_target_book(wra_ctx_t *ctx, uint32_t *out_shelf_idx) {
    if (ctx->screen == WRA_SCREEN_BATCH_CACHE && ctx->batch_book.book_id[0] != '\0') {
        ctx->ui_book   = ctx->batch_book;
        *out_shelf_idx = ctx->batch_shelf_idx;
        return true;
    }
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

static void wra_drain_cancel_transport(wra_ctx_t *ctx) {
    wra_set_backend_cancelled(ctx, true);
    wra_wait_pal_idle(ctx);
    wra_set_backend_cancelled(ctx, false);
}

static ikb_err_t handle_merge_or_export_ikb(wra_ctx_t *ctx, bool is_export) {
    uint32_t sidx = 0u;
    if (ctx->client == NULL || !resolve_action_target_book(ctx, &sidx)) {
        ctx->stats.last_action_err = IKB_ERR_NOT_FOUND;
        return IKB_ERR_NOT_FOUND;
    }

    /* Cancel active transport & drain worker before mutating cache */
    wra_drain_cancel_transport(ctx);

    char target_book_id[WR_MAX_BOOK_ID_LEN];
    wra_copy_str(target_book_id, sizeof(target_book_id), ctx->ui_book.book_id);
    int32_t target_ver = ctx->ui_book.version;

    wr_err_t rc = WR_ERR_STORAGE;
    wra_mutex_lock(&ctx->client_lock);
    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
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
            refresh_shelf_item_presentation(ctx, &ctx->shelf[sidx]);
        }
        wra_storage_end(ctx, stok);
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (ctx->screen == WRA_SCREEN_CATALOG) {
        refresh_catalog_badges(ctx);
    }

    if (!is_export && rc == WR_OK
        && ctx->active_doc != NULL && !ctx->active_doc->detached
        && ctx->active_doc->host_doc_gen != 0ull
        && ctx->active_doc->src != NULL
        && ctx->active_doc->book.version == target_ver
        && strcmp(ctx->active_doc->book.book_id, target_book_id) == 0
        && ctx->host.notify_chapter_updated != NULL) {
        wra_doc_t *adoc = ctx->active_doc;
        free_doc_cached_view(ctx, adoc);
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
        adoc->suppress_reload_nav = true;
        ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                         adoc->host_doc_gen,
                                         adoc->cur_uid);
        adoc->suppress_reload_nav = false;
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
    if (ctx->screen == WRA_SCREEN_BATCH_CACHE) {
        snprintf(ctx->batch_body, sizeof(ctx->batch_body),
                 "%.60s\n%s",
                 (ctx->batch_book.title[0] != '\0') ? ctx->batch_book.title : ctx->batch_book.book_id,
                 ctx->status_buf);
    }
    return ierr;
}

static uint32_t count_catalog_ready_chapters(const wra_ctx_t *ctx) {
    uint32_t ready = 0u;
    for (uint32_t i = 0u; i < ctx->cat_count; i++) {
        if (wra_src_is_ready(ctx->cat_items[i].src_state) && !ctx->cat_items[i].corrupt) {
            ready++;
        }
    }
    return ready;
}

static void format_batch_running_body(wra_ctx_t *ctx, const char *ch_title) {
    const char *bname = (ctx->batch_book.title[0] != '\0')
                      ? ctx->batch_book.title
                      : ctx->batch_book.book_id;
    uint32_t step = (ctx->batch_done < ctx->batch_total) ? (ctx->batch_done + 1u) : ctx->batch_total;
    if (ch_title != NULL && ch_title[0] != '\0') {
        snprintf(ctx->batch_body, sizeof(ctx->batch_body),
                 "%.48s\n正在缓存第 %lu / %lu 章：%.48s\n新增 %lu · 跳过 %lu · 受限 %lu · 失败 %lu",
                 bname,
                 (unsigned long)step,
                 (unsigned long)ctx->batch_total,
                 ch_title,
                 (unsigned long)ctx->batch_saved,
                 (unsigned long)ctx->batch_skipped,
                 (unsigned long)ctx->batch_restricted,
                 (unsigned long)ctx->batch_failed);
    } else {
        snprintf(ctx->batch_body, sizeof(ctx->batch_body),
                 "%.48s\n正在缓存第 %lu / %lu 章\n新增 %lu · 跳过 %lu · 受限 %lu · 失败 %lu",
                 bname,
                 (unsigned long)step,
                 (unsigned long)ctx->batch_total,
                 (unsigned long)ctx->batch_saved,
                 (unsigned long)ctx->batch_skipped,
                 (unsigned long)ctx->batch_restricted,
                 (unsigned long)ctx->batch_failed);
    }
}

static ikb_err_t handle_start_batch_cache(wra_ctx_t *ctx, bool limit_20) {
    if (ctx == NULL || ctx->client == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    /* Stop any existing batch cache job first */
    wra_mutex_lock(&ctx->job_lock);
    ctx->batch_epoch++;
    ctx->batch_inflight       = false;
    ctx->batch_progress_dirty = false;
    wra_mutex_unlock(&ctx->job_lock);
    wra_drain_cancel_transport(ctx);

    bool from_reader       = false;
    rd_position_t ret_pos  = { 0u, 0u };
    uint32_t sidx          = 0u;
    if (ctx->screen == WRA_SCREEN_READER && ctx->active_doc != NULL) {
        from_reader = true;
        ret_pos     = ctx->active_doc->last_pos;
        sidx        = ctx->active_doc->shelf_idx;
        detach_active_doc(ctx);
    } else if (ctx->screen == WRA_SCREEN_CATALOG || ctx->screen == WRA_SCREEN_BATCH_CACHE) {
        from_reader = ctx->cat_from_reader;
        ret_pos     = ctx->cat_return_pos;
        sidx        = (ctx->screen == WRA_SCREEN_BATCH_CACHE) ? ctx->batch_shelf_idx : ctx->cat_shelf_idx;
    } else if (!resolve_action_target_book(ctx, &sidx)) {
        return IKB_ERR_NOT_FOUND;
    }

    if (sidx >= ctx->shelf_count) {
        return IKB_ERR_NOT_FOUND;
    }

    if (ctx->shelf[sidx].book.format == WR_FORMAT_PDF) {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "PDF 书籍暂不支持批量缓存");
        return IKB_ERR_UNSUPPORTED;
    }

    ctx->cat_from_reader = from_reader;
    ctx->cat_return_pos  = ret_pos;
    ikb_err_t lerr = load_catalog_for_shelf_book(ctx, sidx);
    if (lerr != IKB_OK || ctx->cat_count == 0u) {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "无法获取本书目录，请联网后重试");
        return (lerr != IKB_OK) ? lerr : IKB_ERR_NOT_FOUND;
    }

    uint32_t ready_now = count_catalog_ready_chapters(ctx);
    uint32_t start_idx = 0u;
    if (limit_20) {
        uint32_t anchor_uid = from_reader ? ret_pos.chapter_uid
                            : (ctx->shelf[sidx].has_local_pos && ctx->shelf[sidx].local_pos.uid >= 0
                               ? (uint32_t)ctx->shelf[sidx].local_pos.uid : 0u);
        if (anchor_uid > 0u) {
            for (uint32_t i = 0u; i < ctx->cat_count; i++) {
                if ((uint32_t)ctx->cat_items[i].chapter_uid == anchor_uid) {
                    start_idx = i;
                    break;
                }
            }
        }
    }

    uint32_t max_take = limit_20 ? 20u : ctx->cat_count;
    uint32_t todo_cnt = 0u;
    for (uint32_t i = start_idx; i < ctx->cat_count && todo_cnt < max_take; i++) {
        if (!wra_src_is_ready(ctx->cat_items[i].src_state) || ctx->cat_items[i].corrupt) {
            todo_cnt++;
        }
    }

    ctx->batch_shelf_idx   = sidx;
    ctx->batch_book        = ctx->cat_book;
    ctx->batch_from_reader = from_reader;
    ctx->batch_return_pos  = ret_pos;
    ctx->batch_limit_20    = limit_20;
    ctx->batch_ready_base  = ready_now;
    ctx->batch_book_total  = ctx->cat_count;
    ctx->batch_total       = todo_cnt;
    ctx->batch_done        = 0u;
    ctx->batch_saved       = 0u;
    ctx->batch_skipped     = 0u;
    ctx->batch_restricted  = 0u;
    ctx->batch_failed      = 0u;

    const char *bname = (ctx->batch_book.title[0] != '\0')
                      ? ctx->batch_book.title
                      : ctx->batch_book.book_id;

    if (todo_cnt == 0u) {
        ctx->batch_running           = false;
        ctx->batch_progress_permille = (ctx->cat_count > 0u)
                                     ? (int32_t)((ready_now * 1000u) / ctx->cat_count)
                                     : 1000;
        snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s",
                 limit_20 ? "后续 20 章均已缓存" : "全书已缓存完成");
        snprintf(ctx->batch_body, sizeof(ctx->batch_body),
                 "%.60s\n已就绪 %lu / %lu 章，可直接离线阅读或合并为 book.ikb。",
                 bname, (unsigned long)ready_now, (unsigned long)ctx->cat_count);
        ctx->screen = WRA_SCREEN_BATCH_CACHE;
        return IKB_OK;
    }

    wra_batch_list_t *todo_list = (wra_batch_list_t *)wra_fast_alloc(&ctx->host, sizeof(*todo_list));
    if (todo_list == NULL) {
        snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "内存不足，无法启动全书缓存");
        return IKB_ERR_NOMEM;
    }
    memset(todo_list, 0, sizeof(*todo_list));
    todo_list->items = (wra_batch_entry_t *)wra_large_alloc(
        &ctx->host, (size_t)todo_cnt * sizeof(wra_batch_entry_t));
    if (todo_list->items == NULL) {
        wra_batch_list_free(&ctx->host, todo_list);
        snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "内存不足，无法启动全书缓存");
        return IKB_ERR_NOMEM;
    }
    uint32_t wi = 0u;
    for (uint32_t i = start_idx; i < ctx->cat_count && wi < todo_cnt; i++) {
        if (!wra_src_is_ready(ctx->cat_items[i].src_state) || ctx->cat_items[i].corrupt) {
            const wra_cat_item_t *cit = &ctx->cat_items[i];
            wra_batch_entry_t *be     = &todo_list->items[wi];
            be->chapter_uid = cit->chapter_uid;
            be->chapter_idx = cit->chapter_idx;
            be->level       = cit->level;
            be->word_count  = cit->word_count;
            be->paid        = cit->paid;
            be->title_off   = WRA_CAT_STR_EMPTY;
            be->tar_off     = WRA_CAT_STR_EMPTY;
            if (!wra_pool_append_str(&ctx->host, &todo_list->str_pool,
                                     &todo_list->str_len, &todo_list->str_cap,
                                     wra_cat_str(ctx, cit->title_off), WR_MAX_TITLE_LEN,
                                     &be->title_off)
                || !wra_pool_append_str(&ctx->host, &todo_list->str_pool,
                                        &todo_list->str_len, &todo_list->str_cap,
                                        wra_cat_str(ctx, cit->tar_off), 512u,
                                        &be->tar_off)) {
                wra_batch_list_free(&ctx->host, todo_list);
                snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "内存不足，无法启动全书缓存");
                return IKB_ERR_NOMEM;
            }
            wi++;
        }
    }
    todo_list->count = wi;

    wra_mutex_lock(&ctx->client_lock);
    wr_client_get_session(ctx->client, &ctx->ui_sess);
    wra_mutex_unlock(&ctx->client_lock);

    wra_mutex_lock(&ctx->job_lock);
    uint64_t new_epoch = ++ctx->batch_epoch;
    wra_mutex_unlock(&ctx->job_lock);

    const char *first_title = (todo_list->count > 0u
                               && todo_list->items[0].title_off != WRA_CAT_STR_EMPTY
                               && todo_list->str_pool != NULL)
                            ? (todo_list->str_pool + todo_list->items[0].title_off)
                            : NULL;
    ctx->batch_running           = true;
    ctx->batch_progress_permille = 0;
    snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s",
             limit_20 ? "缓存后续 20 章" : "全书离线缓存");
    format_batch_running_body(ctx, first_title);
    ctx->screen = WRA_SCREEN_BATCH_CACHE;

    if (!submit_batch_cache_job(ctx, new_epoch, ctx->ui_sess.vid,
                                &ctx->batch_book, todo_list)) {
        wra_batch_list_free(&ctx->host, todo_list);
        ctx->batch_running = false;
        snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s", "全书缓存启动失败");
        snprintf(ctx->batch_body, sizeof(ctx->batch_body),
                 "%.60s\n后台任务繁忙，请稍后重试。", bname);
        return IKB_ERR_IO;
    }
    return IKB_OK;
}

static ikb_err_t handle_cancel_batch_cache(wra_ctx_t *ctx) {
    if (ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    wra_mutex_lock(&ctx->job_lock);
    ctx->batch_epoch++;
    ctx->batch_inflight       = false;
    ctx->batch_progress_dirty = false;
    uint32_t saved            = ctx->batch_live_saved;
    uint32_t skipped          = ctx->batch_live_skipped;
    uint32_t restricted       = ctx->batch_live_restricted;
    uint32_t failed           = ctx->batch_live_failed;
    uint32_t done             = ctx->batch_live_done;
    wra_mutex_unlock(&ctx->job_lock);

    wra_drain_cancel_transport(ctx);

    ctx->batch_running    = false;
    ctx->batch_done       = done;
    ctx->batch_saved      = saved;
    ctx->batch_skipped    = skipped;
    ctx->batch_restricted = restricted;
    ctx->batch_failed     = failed;

    if (ctx->batch_shelf_idx < ctx->shelf_count) {
        (void)load_catalog_for_shelf_book(ctx, ctx->batch_shelf_idx);
        wra_mutex_lock(&ctx->client_lock);
        void *stok = NULL;
        if (ctx->client != NULL && wra_storage_begin(ctx, &stok)) {
            refresh_shelf_item_presentation(ctx, &ctx->shelf[ctx->batch_shelf_idx]);
            wra_storage_end(ctx, stok);
        }
        wra_mutex_unlock(&ctx->client_lock);
    }

    uint32_t ready_now = count_catalog_ready_chapters(ctx);
    ctx->batch_ready_base        = (ready_now >= saved) ? (ready_now - saved) : 0u;
    ctx->batch_progress_permille = (ctx->batch_book_total > 0u)
                                 ? (int32_t)((ready_now * 1000u) / ctx->batch_book_total)
                                 : 0;
    const char *bname = (ctx->batch_book.title[0] != '\0')
                      ? ctx->batch_book.title
                      : ctx->batch_book.book_id;
    snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s", "全书缓存已停止");
    snprintf(ctx->batch_body, sizeof(ctx->batch_body),
             "%.60s\n当前已就绪 %lu / %lu 章（本次新增 %lu，受限 %lu，失败 %lu）。",
             bname,
             (unsigned long)ready_now,
             (unsigned long)ctx->batch_book_total,
             (unsigned long)saved,
             (unsigned long)restricted,
             (unsigned long)failed);
    return IKB_OK;
}

static void leave_batch_cache_screen(wra_ctx_t *ctx) {
    if (ctx->batch_running) {
        (void)handle_cancel_batch_cache(ctx);
    } else if (ctx->batch_shelf_idx < ctx->shelf_count) {
        (void)load_catalog_for_shelf_book(ctx, ctx->batch_shelf_idx);
    }
    ctx->cat_from_reader = ctx->batch_from_reader;
    ctx->cat_return_pos  = ctx->batch_return_pos;
    ctx->screen          = WRA_SCREEN_CATALOG;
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
    wra_drain_cancel_transport(ctx);

    wr_err_t rc = WR_ERR_STORAGE;
    wra_mutex_lock(&ctx->client_lock);
    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
        rc = wr_store_delete_book_cache(ctx->client, &ctx->ui_book);
        if (sidx < ctx->shelf_count) {
            refresh_shelf_item_presentation(ctx, &ctx->shelf[sidx]);
        }
        wra_storage_end(ctx, stok);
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

static void perform_local_logout_and_reset(wra_ctx_t *ctx, const char *modal_msg) {
    wra_mutex_lock(&ctx->job_lock);
    ctx->online_epoch++;
    ctx->qr_polling          = false;
    ctx->shelf_sync_inflight = false;
    ctx->pending_login_epoch = 0ull;
    memset(&ctx->pending_login_sess, 0, sizeof(ctx->pending_login_sess));
    wra_mutex_unlock(&ctx->job_lock);

    detach_active_doc(ctx);
    wra_drain_cancel_transport(ctx);
    wra_clear_comp_ring(ctx);
    detach_client_from_all_docs(ctx);

    if (ctx->client != NULL) {
        wra_mutex_lock(&ctx->client_lock);
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            clear_account_vid_marker(ctx);
            wra_storage_end(ctx, stok);
        } else {
            ctx->mem_kv_count = 0u;
        }
        wr_client_logout_local(ctx->client);
        wra_mutex_unlock(&ctx->client_lock);
    }

    wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
    memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
    clear_all_deferred_conflicts(ctx);
    free_catalog_items(ctx);
    free_shelf_items(ctx);
    ctx->screen = WRA_SCREEN_AUTH_MODAL;
    snprintf(ctx->modal_body, sizeof(ctx->modal_body), "%s", modal_msg);
    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
}

static ikb_err_t handle_login_start(wra_ctx_t *ctx) {
    wra_mutex_lock(&ctx->job_lock);
    ctx->online_epoch++;
    uint64_t epoch           = ctx->online_epoch;
    ctx->qr_polling          = false;
    ctx->qr_online_epoch     = epoch;
    ctx->pending_login_epoch = 0ull;
    memset(&ctx->pending_login_sess, 0, sizeof(ctx->pending_login_sess));
    wra_mutex_unlock(&ctx->job_lock);

    wra_drain_cancel_transport(ctx);
    wra_clear_comp_ring(ctx);
    wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
    memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
    ctx->screen = WRA_SCREEN_AUTH_MODAL;

    if (!wra_is_online(ctx) || ctx->http_backend == NULL) {
        snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                 "%s", "当前处于离线模式，请连接网络后重试或打开离线书架");
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    wra_mutex_lock(&ctx->job_lock);
    ctx->qr_polling      = true;
    ctx->qr_online_epoch = epoch;
    wra_mutex_unlock(&ctx->job_lock);

    snprintf(ctx->modal_body, sizeof(ctx->modal_body),
             "%s", "正在连接微信获取登录二维码...");
    if (!submit_qr_job(ctx, WRA_JOB_QR_START, epoch, NULL, 0, 0u, false)) {
        wra_mutex_lock(&ctx->job_lock);
        if (ctx->qr_online_epoch == epoch) {
            ctx->qr_polling = false;
        }
        wra_mutex_unlock(&ctx->job_lock);
        snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                 "%s", "任务队列忙，请稍后重试扫码登录");
    }

    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
    return IKB_OK;
}

static ikb_err_t handle_login_cancel(wra_ctx_t *ctx) {
    wra_mutex_lock(&ctx->job_lock);
    ctx->online_epoch++;
    ctx->qr_polling          = false;
    ctx->pending_login_epoch = 0ull;
    memset(&ctx->pending_login_sess, 0, sizeof(ctx->pending_login_sess));
    wra_mutex_unlock(&ctx->job_lock);

    wra_drain_cancel_transport(ctx);
    wra_clear_comp_ring(ctx);

    wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
    memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
    snprintf(ctx->modal_body, sizeof(ctx->modal_body),
             "%s", "已取消扫码登录，使用手机微信扫码同步书架与阅读进度");

    if (ctx->shelf_count > 0u || wra_client_logged_in_locked(ctx)) {
        ctx->screen = WRA_SCREEN_SHELF;
    } else {
        ctx->screen = WRA_SCREEN_AUTH_MODAL;
    }
    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
    return IKB_OK;
}

static void restore_conflict_return_context(wra_ctx_t *ctx) {
    wra_screen_t ret_screen = ctx->conflict_return_screen;
    if (ret_screen == WRA_SCREEN_CONFLICT_MODAL) {
        ret_screen = WRA_SCREEN_SHELF;
    }

    if (ret_screen == WRA_SCREEN_READER && ctx->conflict_return_has_book
        && ctx->conflict_return_book_id[0] != '\0') {
        uint32_t rsidx = ctx->conflict_return_shelf_idx;
        if (rsidx >= ctx->shelf_count
            || strcmp(ctx->shelf[rsidx].book.book_id, ctx->conflict_return_book_id) != 0) {
            rsidx = find_shelf_idx_by_book_id(ctx, ctx->conflict_return_book_id);
        }
        if (rsidx < ctx->shelf_count
            && ctx->shelf[rsidx].book.version == ctx->conflict_return_book_version) {
            wra_open_opts_t opts;
            memset(&opts, 0, sizeof(opts));
            if (ctx->conflict_return_pos.chapter_uid != 0u) {
                opts.explicit_pos = true;
                opts.target_pos   = ctx->conflict_return_pos;
            }
            opts.fetch_cloud       = false;
            opts.suppress_init_nav = true;
            opts.pending_u16       = -1;
            if (open_shelf_book_ex(ctx, rsidx, &opts) == IKB_OK) {
                return;
            }
        }
        ctx->screen = WRA_SCREEN_SHELF;
        update_shelf_status_text(ctx);
        return;
    }

    ctx->screen = ret_screen;
    if (ctx->screen == WRA_SCREEN_SHELF) {
        update_shelf_status_text(ctx);
    }
}

static ikb_err_t handle_conflict_action(wra_ctx_t *ctx, uint32_t action_id) {
    if (!ctx->conflict_active) {
        return IKB_OK;
    }

    bool logged_in      = false;
    bool stale_conflict = false;
    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
        wr_client_get_session(ctx->client, &ctx->ui_sess);
        logged_in = true;
        if (ctx->conflict_account_vid[0] != '\0'
            && strcmp(ctx->ui_sess.vid, ctx->conflict_account_vid) != 0) {
            stale_conflict = true;
        }
    } else {
        stale_conflict = true;
    }
    wra_mutex_unlock(&ctx->client_lock);

    uint32_t sidx = ctx->conflict_shelf_idx;
    if (sidx >= ctx->shelf_count
        || strcmp(ctx->shelf[sidx].book.book_id, ctx->conflict_book.book_id) != 0) {
        sidx = find_shelf_idx_by_book_id(ctx, ctx->conflict_book.book_id);
    }
    if (!stale_conflict && sidx < ctx->shelf_count
        && ctx->shelf[sidx].book.version != ctx->conflict_book.version) {
        stale_conflict = true;
    }

    if (stale_conflict) {
        remove_deferred_conflict(ctx, ctx->conflict_account_vid,
                                 ctx->conflict_book.book_id,
                                 ctx->conflict_book.version);
        ctx->conflict_active = false;
        if (!logged_in) {
            ctx->screen = WRA_SCREEN_AUTH_MODAL;
        } else {
            restore_conflict_return_context(ctx);
        }
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "%s", "账号或书籍版本已变更，已忽略过期冲突");
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_CONFLICT_DISMISS) {
        upsert_deferred_conflict(ctx, ctx->conflict_account_vid,
                                 &ctx->conflict_book,
                                 &ctx->conflict_local_rec,
                                 &ctx->conflict_observed_cloud,
                                 true, true);
        ctx->conflict_active = false;
        restore_conflict_return_context(ctx);
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "%s", "已暂存进度冲突，稍后可点击同步处理");
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_CONFLICT_USE_CLOUD) {
        const wr_progress_t *obs = &ctx->conflict_observed_cloud;
        if (!obs->present || obs->chapter_uid < 0 || obs->chapter_offset < 0) {
            ctx->conflict_active = false;
            ctx->screen          = WRA_SCREEN_SHELF;
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "%s", "云端无有效进度记录，请改选保留本地");
            if (ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
            return IKB_OK;
        }

        bool ch_ready = false;
        uint32_t u8   = 0u;
        wr_err_t rrc  = WR_ERR_STORAGE;

        wra_mutex_lock(&ctx->client_lock);
        if (ctx->client != NULL) {
            void *stok = NULL;
            if (wra_storage_begin(ctx, &stok)) {
                if (obs->chapter_offset == 0) {
                    memset(&ctx->ui_res, 0, sizeof(ctx->ui_res));
                    if (wr_ikb_resolve_chapter(ctx->client, &ctx->conflict_book,
                                               obs->chapter_uid, &ctx->ui_res) == WR_OK
                        && wr_ikc_resolved_is_ready(&ctx->ui_res)) {
                        ch_ready = true;
                        u8       = 0u;
                    }
                } else if (wr_ikb_chapter_utf16_to_utf8(ctx->client, &ctx->conflict_book,
                                                        obs->chapter_uid,
                                                        obs->chapter_offset, &u8) == WR_OK) {
                    ch_ready = true;
                }

                if (ch_ready) {
                    uint32_t ch_tot = (ctx->conflict_book.chapter_size > 0)
                                    ? (uint32_t)ctx->conflict_book.chapter_size
                                    : (uint32_t)((obs->chapter_idx > 0) ? obs->chapter_idx : 1);
                    uint32_t ch_i0  = (obs->chapter_idx > 0)
                                    ? (uint32_t)(obs->chapter_idx - 1)
                                    : 0u;
                    build_adopted_local_pos(ctx, (uint32_t)obs->chapter_uid, u8,
                                            ch_i0, ch_tot, obs->updated, &ctx->ui_lpos);
                    rrc = wr_sync_resolve_use_cloud(ctx->client,
                                                    ctx->conflict_book.book_id,
                                                    ctx->conflict_book.version,
                                                    &ctx->ui_lpos, obs, &ctx->ui_sync_rec);
                } else {
                    rrc = wr_sync_resolve_use_cloud(ctx->client,
                                                    ctx->conflict_book.book_id,
                                                    ctx->conflict_book.version,
                                                    NULL, obs, &ctx->ui_sync_rec);
                }
                if (rrc == WR_OK && sidx < ctx->shelf_count) {
                    refresh_shelf_item_presentation(ctx, &ctx->shelf[sidx]);
                }
                wra_storage_end(ctx, stok);
            }
        }
        wra_mutex_unlock(&ctx->client_lock);

        if (rrc == WR_OK) {
            remove_deferred_conflict(ctx, ctx->conflict_account_vid,
                                     ctx->conflict_book.book_id,
                                     ctx->conflict_book.version);
        }
        ctx->conflict_active = false;
        if (rrc == WR_OK && sidx < ctx->shelf_count) {
            wra_open_opts_t opts;
            memset(&opts, 0, sizeof(opts));
            opts.explicit_pos           = true;
            opts.target_pos.chapter_uid = (uint32_t)obs->chapter_uid;
            opts.target_pos.text_offset = ch_ready ? u8 : 0u;
            opts.fetch_cloud            = false;
            opts.suppress_init_nav      = true;
            opts.pending_restore        = !ch_ready;
            opts.pending_uid            = !ch_ready ? (uint32_t)obs->chapter_uid : 0u;
            opts.pending_u16            = !ch_ready ? obs->chapter_offset : -1;
            opts.pending_verified       = !ch_ready;
            opts.pending_prog           = !ch_ready ? obs : NULL;
            if (open_shelf_book_ex(ctx, sidx, &opts) != IKB_OK) {
                ctx->screen = WRA_SCREEN_SHELF;
            }
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "已采用云端阅读进度");
        } else {
            ctx->screen = WRA_SCREEN_SHELF;
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "采用云端进度失败");
        }
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return (rrc == WR_OK) ? IKB_OK : rd_source_weread_map_wr_err(rrc);
    }

    if (action_id == WRA_ACT_CONFLICT_KEEP_LOCAL) {
        wr_err_t rrc = WR_ERR_STORAGE;
        wra_mutex_lock(&ctx->client_lock);
        if (ctx->client != NULL) {
            void *stok = NULL;
            if (wra_storage_begin(ctx, &stok)) {
                rrc = wr_sync_resolve_keep_local(ctx->client,
                                                 ctx->conflict_book.book_id,
                                                 ctx->conflict_book.version,
                                                 &ctx->conflict_observed_cloud,
                                                 &ctx->ui_sync_rec);
                wra_storage_end(ctx, stok);
            }
        }
        wra_mutex_unlock(&ctx->client_lock);

        if (rrc == WR_OK) {
            remove_deferred_conflict(ctx, ctx->conflict_account_vid,
                                     ctx->conflict_book.book_id,
                                     ctx->conflict_book.version);
        }
        ctx->conflict_active = false;
        restore_conflict_return_context(ctx);

        if (rrc == WR_OK && wra_is_online(ctx) && ctx->http_backend != NULL) {
            submit_reader_job(ctx, WRA_JOB_PUSH_SYNC, 0ull,
                              ctx->conflict_account_vid, &ctx->conflict_book,
                              NULL, 0u);
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "%s", "已选择保留本地，正在同步至云端...");
        } else {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "%s", (rrc == WR_OK) ? "已保留本地进度，联网后自动同步" : "保存选择失败");
        }
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return (rrc == WR_OK) ? IKB_OK : rd_source_weread_map_wr_err(rrc);
    }

    return IKB_OK;
}

static ikb_err_t wra_on_action(void *raw_ctx, uint32_t action_id) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    if (action_id == WRA_ACT_CONFLICT_USE_CLOUD
        || action_id == WRA_ACT_CONFLICT_KEEP_LOCAL
        || action_id == WRA_ACT_CONFLICT_DISMISS) {
        return handle_conflict_action(ctx, action_id);
    }

    if (action_id == WRA_ACT_NET_SETUP) {
        if (ctx->host.pal != NULL && ctx->host.pal->sys.open_network_settings != NULL) {
            ctx->host.pal->sys.open_network_settings(ctx->host.pal->sys.ctx);
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_LOGIN_START) {
        return handle_login_start(ctx);
    }

    if (action_id == WRA_ACT_LOGIN_CANCEL) {
        return handle_login_cancel(ctx);
    }

    if (action_id == WRA_ACT_LOGOUT) {
        perform_local_logout_and_reset(ctx, "已退出当前账号，使用手机微信扫码重新登录");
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

    if (action_id == WRA_ACT_CACHE_ALL || action_id == WRA_ACT_CACHE_NEXT20) {
        ikb_err_t err = handle_start_batch_cache(ctx, action_id == WRA_ACT_CACHE_NEXT20);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (action_id == WRA_ACT_CACHE_CANCEL) {
        ikb_err_t err = handle_cancel_batch_cache(ctx);
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return err;
    }

    if (action_id == WRA_ACT_BATCH_DONE) {
        leave_batch_cache_screen(ctx);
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
            uint64_t live_gen = doc->host_doc_gen;
            if (ctx->host.active_doc_generation != NULL) {
                live_gen = ctx->host.active_doc_generation(ctx->host.host_ctx);
            }
            if (live_gen == 0ull || live_gen != doc->host_doc_gen) {
                return IKB_OK;
            }
            uint32_t target_uid = (doc->last_notify_uid != 0u)
                                ? doc->last_notify_uid
                                : doc->cur_uid;
            bool is_cur = (target_uid == doc->cur_uid);
            if (doc->src != NULL) {
                rd_source_weread_clear_chapter_error(doc->src, target_uid);
            }
            if (is_cur || doc->cached_view_uid == target_uid) {
                free_doc_cached_view(ctx, doc);
            }
            if (!doc->last_notify_updated && is_cur
                && !doc->user_navigated && doc->pending_restore_active) {
                wra_notify_active_chapter_ready(ctx, doc, target_uid);
            } else {
                ikb_err_t rrc = IKB_OK;
                if (is_cur) {
                    doc->suppress_reload_nav = true;
                }
                if (doc->last_notify_updated && ctx->host.notify_chapter_updated != NULL) {
                    rrc = ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                                           doc->host_doc_gen, target_uid);
                } else if (ctx->host.notify_chapter_ready != NULL) {
                    rrc = ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                                         doc->host_doc_gen, target_uid);
                }
                if (is_cur) {
                    doc->suppress_reload_nav = false;
                    if (rrc == IKB_OK) {
                        doc->cur_chapter_missing = false;
                    }
                }
            }
            if (ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
        }
        return IKB_OK;
    }

    if (action_id == WRA_ACT_SYNC_CLOUD) {
        if (!wra_is_online(ctx)) {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "%s", "离线状态：进度已保存在本地队列");
            return IKB_OK;
        }
        if (ctx->active_doc != NULL && !ctx->active_doc->detached) {
            wra_doc_t *doc = ctx->active_doc;
            submit_reader_job(ctx, WRA_JOB_PUSH_SYNC, doc->host_doc_gen,
                              doc->account_vid, &doc->book, NULL, doc->cur_uid);
        } else {
            for (uint32_t i = 0u; i < ctx->shelf_count; i++) {
                bool has_pending = false;
                wra_mutex_lock(&ctx->client_lock);
                if (ctx->client != NULL) {
                    wr_client_get_session(ctx->client, &ctx->ui_sess);
                    void *stok = NULL;
                    if (wra_storage_begin(ctx, &stok)) {
                        has_pending = (wr_sync_load_record(ctx->client,
                                                           ctx->shelf[i].book.book_id,
                                                           ctx->shelf[i].book.version,
                                                           &ctx->ui_sync_rec) == WR_OK
                                       && ctx->ui_sync_rec.pending);
                        wra_storage_end(ctx, stok);
                    }
                }
                wra_mutex_unlock(&ctx->client_lock);
                if (has_pending) {
                    submit_reader_job(ctx, WRA_JOB_PUSH_SYNC, 0ull, ctx->ui_sess.vid,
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
            if (wra_is_online(ctx) && ctx->http_backend != NULL) {
                wra_mutex_lock(&ctx->job_lock);
                uint64_t oep = ctx->online_epoch;
                wra_mutex_unlock(&ctx->job_lock);
                if (submit_shelf_sync_job(ctx, oep, NULL, false)) {
                    snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                             "正在刷新在线书架 · 本地 %lu 本",
                             (unsigned long)ctx->shelf_count);
                }
            }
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
    if (ctx->screen == WRA_SCREEN_CONFLICT_MODAL && ctx->conflict_active) {
        (void)handle_conflict_action(ctx, WRA_ACT_CONFLICT_DISMISS);
        return true;
    }
    if (ctx->screen == WRA_SCREEN_AUTH_MODAL
        && (wra_is_qr_polling_locked(ctx) || ctx->qr_bmp.pixels != NULL)) {
        (void)handle_login_cancel(ctx);
        return true;
    }
    if (ctx->screen == WRA_SCREEN_BATCH_CACHE) {
        leave_batch_cache_screen(ctx);
        return true;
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

/* -------------------------------------------------------------------------
 * UI-Thread Poll Handlers (Online Login/Shelf, Cloud Progress, Conflicts, IKC)
 * ------------------------------------------------------------------------- */
static void poll_handle_online_comp(wra_ctx_t *ctx, wra_completion_t *rec,
                                    uint64_t cur_susp_epoch, uint64_t cur_online_epoch) {
    bool valid_epoch = (rec->suspend_epoch == cur_susp_epoch)
                    && (rec->online_epoch == cur_online_epoch);

    if (rec->kind == WRA_COMP_QR_READY) {
        uint8_t *png = rec->u.qr_ready.png_data;
        size_t   len = rec->u.qr_ready.png_len;
        rec->u.qr_ready.png_data = NULL;
        if (!valid_epoch || wra_client_logged_in_locked(ctx)) {
            wra_large_free(&ctx->host, png);
            ctx->stats.stale_notifications_dropped++;
            return;
        }
        wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
        memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
        if (png != NULL && len > 0u) {
            decode_blob_to_scaled_l8(ctx, png, len,
                                     WRA_QR_MAX_DIM, WRA_QR_MAX_DIM, &ctx->qr_bmp);
        }
        wra_large_free(&ctx->host, png);
        snprintf(ctx->modal_body, sizeof(ctx->modal_body),
                 "%s", "请使用手机微信扫描二维码确认登录");
        ctx->screen = WRA_SCREEN_AUTH_MODAL;
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return;
    }

    if (rec->kind == WRA_COMP_QR_STATUS || rec->kind == WRA_COMP_QR_FAILED) {
        if (!valid_epoch || wra_client_logged_in_locked(ctx)) {
            ctx->stats.stale_notifications_dropped++;
            return;
        }
        if (rec->kind == WRA_COMP_QR_FAILED) {
            wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
            memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
        }
        if (strcmp(ctx->modal_body, rec->u.qr_msg.msg) != 0) {
            wra_copy_str(ctx->modal_body, sizeof(ctx->modal_body), rec->u.qr_msg.msg);
            if (ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
        }
        return;
    }

    if (rec->kind == WRA_COMP_LOGIN_OK) {
        if (!valid_epoch) {
            ctx->stats.stale_notifications_dropped++;
            return;
        }
        bool have_sess = false;
        wra_mutex_lock(&ctx->job_lock);
        if (ctx->pending_login_epoch == rec->online_epoch
            && ctx->pending_login_sess.vid[0] != '\0'
            && ctx->pending_login_sess.access_token[0] != '\0') {
            ctx->ui_sess = ctx->pending_login_sess;
            have_sess    = true;
        }
        wra_mutex_unlock(&ctx->job_lock);
        if (!have_sess) {
            ctx->stats.stale_notifications_dropped++;
            return;
        }

        wra_mutex_lock(&ctx->client_lock);
        if (ctx->client != NULL) {
            (void)wr_client_set_session(ctx->client, &ctx->ui_sess);
            void *stok = NULL;
            if (wra_storage_begin(ctx, &stok)) {
                save_account_vid_marker(ctx);
                wra_storage_end(ctx, stok);
            }
        }
        wra_mutex_unlock(&ctx->client_lock);

        wra_large_free(&ctx->host, ctx->qr_bmp.pixels);
        memset(&ctx->qr_bmp, 0, sizeof(ctx->qr_bmp));
        reload_shelf_from_disk(ctx);
        ctx->screen = WRA_SCREEN_SHELF;
        snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                 "%s", "登录成功，正在同步在线书架...");
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return;
    }

    if (rec->kind == WRA_COMP_SHELF_SYNCED) {
        if (!valid_epoch || !wra_client_logged_in_locked(ctx)) {
            ctx->stats.stale_notifications_dropped++;
            return;
        }
        if (rec->status == WR_OK) {
            reload_shelf_from_disk(ctx);
            if (ctx->screen == WRA_SCREEN_AUTH_MODAL) {
                ctx->screen = WRA_SCREEN_SHELF;
            }
        } else {
            /* Keep previous complete snapshot untouched; surface retryable status! */
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "刷新失败 (%s)，已保留上次书架 · 共 %lu 本",
                     wr_err_str(rec->status), (unsigned long)ctx->shelf_count);
        }
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return;
    }

    if (rec->kind == WRA_COMP_SESSION_REVOKED) {
        if (rec->suspend_epoch != cur_susp_epoch) {
            ctx->stats.stale_notifications_dropped++;
            return;
        }
        bool matches_cur = false;
        wra_mutex_lock(&ctx->client_lock);
        if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
            wr_client_get_session(ctx->client, &ctx->ui_sess);
            matches_cur = (rec->account_vid[0] == '\0'
                           || strcmp(ctx->ui_sess.vid, rec->account_vid) == 0);
        }
        wra_mutex_unlock(&ctx->client_lock);
        if (!matches_cur) {
            ctx->stats.stale_notifications_dropped++;
            return;
        }
        perform_local_logout_and_reset(ctx, "登录状态已失效，请重新使用手机微信扫码登录");
    }
}

static void poll_handle_sync_comp(wra_ctx_t *ctx, const wra_completion_t *rec,
                                  uint64_t cur_susp_epoch) {
    if (rec->suspend_epoch != cur_susp_epoch) {
        ctx->stats.stale_notifications_dropped++;
        return;
    }
    bool same_acc = false;
    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && wr_client_is_logged_in(ctx->client)) {
        wr_client_get_session(ctx->client, &ctx->ui_sess);
        same_acc = (rec->account_vid[0] == '\0'
                    || strcmp(ctx->ui_sess.vid, rec->account_vid) == 0);
    }
    wra_mutex_unlock(&ctx->client_lock);
    if (!same_acc) {
        ctx->stats.stale_notifications_dropped++;
        return;
    }

    if (rec->kind == WRA_COMP_SYNC_DONE) {
        if (rec->status == WR_OK) {
            uint32_t sidx = find_shelf_idx_by_book_id(ctx, rec->u.reader.book_id);
            if (sidx < ctx->shelf_count && ctx->client != NULL) {
                wra_mutex_lock(&ctx->client_lock);
                void *stok = NULL;
                if (wra_storage_begin(ctx, &stok)) {
                    refresh_shelf_item_presentation(ctx, &ctx->shelf[sidx]);
                    wra_storage_end(ctx, stok);
                }
                wra_mutex_unlock(&ctx->client_lock);
            }
            snprintf(ctx->status_buf, sizeof(ctx->status_buf), "%s", "阅读进度已同步至云端");
        } else {
            snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                     "同步失败 (%s)，已保留本地记录可重试", wr_err_str(rec->status));
        }
        if (ctx->screen != WRA_SCREEN_READER && ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return;
    }

    if (rec->kind == WRA_COMP_SYNC_CONFLICT) {
        const char *eff_vid = (rec->account_vid[0] != '\0')
                            ? rec->account_vid
                            : ctx->ui_sess.vid;
        uint32_t sidx = UINT32_MAX;
        if (ctx->active_doc != NULL && !ctx->active_doc->detached
            && strcmp(ctx->active_doc->book.book_id, rec->u.conflict.book_id) == 0
            && ctx->active_doc->book.version == rec->u.conflict.version
            && strcmp(ctx->active_doc->account_vid, eff_vid) == 0) {
            sidx         = ctx->active_doc->shelf_idx;
            ctx->ui_book = ctx->active_doc->book;
        } else {
            sidx = find_shelf_idx_by_book_id(ctx, rec->u.conflict.book_id);
            if (sidx < ctx->shelf_count) {
                if (ctx->shelf[sidx].book.version != rec->u.conflict.version) {
                    ctx->stats.stale_notifications_dropped++;
                    return;
                }
                ctx->ui_book = ctx->shelf[sidx].book;
            } else {
                memset(&ctx->ui_book, 0, sizeof(ctx->ui_book));
                wra_copy_str(ctx->ui_book.book_id,
                             sizeof(ctx->ui_book.book_id),
                             rec->u.conflict.book_id);
                ctx->ui_book.version = rec->u.conflict.version;
                ctx->ui_book.format  = WR_FORMAT_EPUB;
            }
        }

        /* P1-1: Never hijack or close an unrelated active reading session (Book B)
         * or clobber a different active conflict modal; defer until returning to Book A. */
        bool reading_other_book = (ctx->screen == WRA_SCREEN_READER
                                   && ctx->active_doc != NULL
                                   && !ctx->active_doc->detached
                                   && (strcmp(ctx->active_doc->book.book_id,
                                              rec->u.conflict.book_id) != 0
                                       || ctx->active_doc->book.version != rec->u.conflict.version
                                       || strcmp(ctx->active_doc->account_vid, eff_vid) != 0));
        bool other_modal_active = (ctx->screen == WRA_SCREEN_CONFLICT_MODAL
                                   && ctx->conflict_active
                                   && (strcmp(ctx->conflict_book.book_id,
                                              rec->u.conflict.book_id) != 0
                                       || ctx->conflict_book.version != rec->u.conflict.version
                                       || strcmp(ctx->conflict_account_vid, eff_vid) != 0));

        if (reading_other_book || other_modal_active) {
            upsert_deferred_conflict(ctx, eff_vid, &ctx->ui_book,
                                     &rec->u.conflict.local_rec,
                                     &rec->u.conflict.observed,
                                     true, false);
            return;
        }

        wra_conflict_return_t ret;
        memset(&ret, 0, sizeof(ret));
        ret.return_screen = ctx->screen;
        if (ctx->screen == WRA_SCREEN_READER && ctx->active_doc != NULL
            && !ctx->active_doc->detached) {
            ret.return_has_book     = true;
            ret.return_shelf_idx    = ctx->active_doc->shelf_idx;
            ret.return_book_id      = ctx->active_doc->book.book_id;
            ret.return_book_version = ctx->active_doc->book.version;
            ret.return_pos          = ctx->active_doc->last_pos;
        }

        upsert_deferred_conflict(ctx, eff_vid, &ctx->ui_book,
                                 &rec->u.conflict.local_rec,
                                 &rec->u.conflict.observed,
                                 true, false);
        present_conflict_modal(ctx, sidx, eff_vid, &ctx->ui_book,
                               &rec->u.conflict.local_rec,
                               &rec->u.conflict.observed, &ret);
    }
}

static void poll_handle_cloud_progress(wra_ctx_t *ctx, wra_doc_t *doc,
                                       const wr_progress_t *vc) {
    if (doc->user_navigated || !vc->present
        || vc->chapter_uid < 0 || vc->chapter_offset < 0 || ctx->client == NULL) {
        return;
    }

    uint32_t target_ch_idx = 0u;
    if (rd_source_weread_find_uid(doc->src, (uint32_t)vc->chapter_uid, &target_ch_idx) == NULL) {
        return;
    }
    uint32_t ch_total = rd_source_weread_count(doc->src);

    bool     has_wrq     = false;
    bool     has_local   = false;
    bool     wrq_pending = false;
    bool     wrq_known   = false;
    bool     cloud_newer = false;
    bool     same_local  = false;
    bool     ch_ready    = false;
    wr_err_t adopt_rc    = WR_OK;
    uint32_t resolved_u8 = 0u;

    wra_mutex_lock(&ctx->client_lock);
    void *stok = NULL;
    if (wra_storage_begin(ctx, &stok)) {
        has_wrq = (wr_sync_load_record(ctx->client, doc->book.book_id,
                                       doc->book.version, &ctx->ui_sync_rec) == WR_OK);
        wrq_pending = has_wrq && ctx->ui_sync_rec.pending;
        wrq_known   = has_wrq && ctx->ui_sync_rec.known;

        has_local = (wr_sync_load_position(ctx->client, doc->book.book_id,
                                           doc->book.version, &ctx->ui_lpos) == WR_OK
                     && ctx->ui_lpos.uid >= 0);

        if (!wrq_pending) {
            int32_t local_units = -1;
            if (has_local) {
                if (has_wrq && !ctx->ui_sync_rec.local_unresolved
                    && wr_sync_same_anchor(&ctx->ui_sync_rec.local, &ctx->ui_lpos)) {
                    local_units = ctx->ui_sync_rec.units;
                } else if (wr_ikb_chapter_utf8_to_utf16(ctx->client, &doc->book,
                                                        ctx->ui_lpos.uid,
                                                        ctx->ui_lpos.offset,
                                                        &local_units) != WR_OK) {
                    local_units = -1;
                }
            }

            cloud_newer = wr_sync_cloud_is_newer(vc, has_local ? &ctx->ui_lpos : NULL,
                                                 local_units);
            same_local  = (!has_wrq || !wrq_known) && has_local
                       && (vc->chapter_uid == ctx->ui_lpos.uid)
                       && (local_units >= 0)
                       && (vc->chapter_offset == local_units);

            if (cloud_newer) {
                if (vc->chapter_offset == 0) {
                    memset(&ctx->ui_res, 0, sizeof(ctx->ui_res));
                    if (wr_ikb_resolve_chapter(ctx->client, &doc->book,
                                               vc->chapter_uid, &ctx->ui_res) == WR_OK
                        && wr_ikc_resolved_is_ready(&ctx->ui_res)) {
                        ch_ready    = true;
                        resolved_u8 = 0u;
                    }
                } else if (wr_ikb_chapter_utf16_to_utf8(ctx->client, &doc->book,
                                                        vc->chapter_uid,
                                                        vc->chapter_offset,
                                                        &resolved_u8) == WR_OK) {
                    ch_ready = true;
                }

                if (ch_ready) {
                    build_adopted_local_pos(ctx, (uint32_t)vc->chapter_uid,
                                            resolved_u8, target_ch_idx, ch_total,
                                            vc->updated, &ctx->ui_lpos);
                    adopt_rc = wr_sync_adopt_cloud(ctx->client, doc->book.book_id,
                                                   doc->book.version, &ctx->ui_lpos,
                                                   vc, &ctx->ui_sync_rec);
                    if (adopt_rc == WR_OK
                        && doc->shelf_idx < ctx->shelf_count
                        && strcmp(ctx->shelf[doc->shelf_idx].book.book_id,
                                  doc->book.book_id) == 0) {
                        ctx->shelf[doc->shelf_idx].local_pos     = ctx->ui_sync_rec.local;
                        ctx->shelf[doc->shelf_idx].has_local_pos = true;
                    }
                } else {
                    adopt_rc = wr_sync_adopt_cloud(ctx->client, doc->book.book_id,
                                                   doc->book.version, NULL,
                                                   vc, &ctx->ui_sync_rec);
                }
            } else if (same_local) {
                (void)wr_sync_adopt_cloud(ctx->client, doc->book.book_id,
                                          doc->book.version, &ctx->ui_lpos,
                                          vc, &ctx->ui_sync_rec);
            }
        }
        wra_storage_end(ctx, stok);
    }
    wra_mutex_unlock(&ctx->client_lock);

    if (wrq_pending || !cloud_newer || adopt_rc == WR_ERR_ABORTED) {
        return;
    }

    if (ch_ready && adopt_rc == WR_OK) {
        if ((uint32_t)vc->chapter_uid == doc->cur_uid) {
            free_doc_cached_view(ctx, doc);
            doc->last_notify_uid     = doc->cur_uid;
            doc->last_notify_updated = false;
            doc->suppress_reload_nav = true;
            ikb_err_t rrc = IKB_ERR_UNSUPPORTED;
            if (ctx->host.notify_chapter_ready_at != NULL) {
                rrc = ctx->host.notify_chapter_ready_at(ctx->host.host_ctx,
                                                        doc->host_doc_gen,
                                                        doc->cur_uid, resolved_u8);
            } else if (ctx->host.notify_chapter_ready != NULL) {
                rrc = ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                                     doc->host_doc_gen, doc->cur_uid);
            }
            doc->suppress_reload_nav = false;
            if (rrc == IKB_OK) {
                cancel_pending_restore(doc);
                doc->cur_chapter_missing  = false;
                doc->last_pos.chapter_uid = doc->cur_uid;
                doc->last_pos.text_offset = resolved_u8;
            } else if (rrc == IKB_ERR_ABORTED) {
                cancel_pending_restore(doc);
            } else {
                doc->pending_restore_active = true;
                doc->pending_utf16_uid      = (uint32_t)vc->chapter_uid;
                doc->pending_utf16_units    = vc->chapter_offset;
                doc->pending_cloud_verified = true;
                doc->pending_cloud_prog     = *vc;
                snprintf(ctx->status_buf, sizeof(ctx->status_buf),
                         "%s", "重载章节失败，请重试加载");
            }
        } else {
            cancel_pending_restore(doc);
            wra_open_opts_t opts;
            memset(&opts, 0, sizeof(opts));
            opts.explicit_pos           = true;
            opts.target_pos.chapter_uid = (uint32_t)vc->chapter_uid;
            opts.target_pos.text_offset = resolved_u8;
            opts.fetch_cloud            = false;
            opts.suppress_init_nav      = true;
            opts.pending_u16            = -1;
            if (open_shelf_book_ex(ctx, doc->shelf_idx, &opts) == IKB_OK
                && ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
        }
    } else {
        if ((uint32_t)vc->chapter_uid == doc->cur_uid) {
            doc->last_notify_uid        = doc->cur_uid;
            doc->last_notify_updated    = false;
            doc->pending_restore_active = true;
            doc->pending_utf16_uid      = (uint32_t)vc->chapter_uid;
            doc->pending_utf16_units    = vc->chapter_offset;
            doc->pending_cloud_verified = true;
            doc->pending_cloud_prog     = *vc;
        } else {
            wra_open_opts_t opts;
            memset(&opts, 0, sizeof(opts));
            opts.explicit_pos           = true;
            opts.target_pos.chapter_uid = (uint32_t)vc->chapter_uid;
            opts.target_pos.text_offset = 0u;
            opts.fetch_cloud            = false;
            opts.suppress_init_nav      = true;
            opts.pending_restore        = true;
            opts.pending_uid            = (uint32_t)vc->chapter_uid;
            opts.pending_u16            = vc->chapter_offset;
            opts.pending_verified       = true;
            opts.pending_prog           = vc;
            if (open_shelf_book_ex(ctx, doc->shelf_idx, &opts) == IKB_OK
                && ctx->host.request_redraw != NULL) {
                ctx->host.request_redraw(ctx->host.host_ctx);
            }
        }
    }
}

static void poll_handle_batch_progress(wra_ctx_t *ctx) {
    bool dirty        = false;
    uint32_t done     = 0u;
    uint32_t total    = 0u;
    uint32_t saved    = 0u;
    uint32_t skipped  = 0u;
    uint32_t restr    = 0u;
    uint32_t failed   = 0u;
    char ch_title[96];
    ch_title[0] = '\0';

    wra_mutex_lock(&ctx->job_lock);
    if (ctx->batch_progress_dirty) {
        dirty                   = true;
        ctx->batch_progress_dirty = false;
        done                    = ctx->batch_live_done;
        total                   = ctx->batch_live_total;
        saved                   = ctx->batch_live_saved;
        skipped                 = ctx->batch_live_skipped;
        restr                   = ctx->batch_live_restricted;
        failed                  = ctx->batch_live_failed;
        wra_copy_str(ch_title, sizeof(ch_title), ctx->batch_live_ch_title);
    }
    wra_mutex_unlock(&ctx->job_lock);

    if (!dirty || !ctx->batch_running || ctx->screen != WRA_SCREEN_BATCH_CACHE) {
        return;
    }
    ctx->batch_done       = done;
    ctx->batch_total      = total;
    ctx->batch_saved      = saved;
    ctx->batch_skipped    = skipped;
    ctx->batch_restricted = restr;
    ctx->batch_failed     = failed;
    ctx->batch_progress_permille = (total > 0u) ? (int32_t)((done * 1000u) / total) : 0;
    format_batch_running_body(ctx, ch_title);
    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
}

static void poll_handle_batch_done(wra_ctx_t *ctx, const wra_completion_t *rec,
                                   uint64_t cur_susp_epoch, uint64_t cur_online_epoch,
                                   uint64_t cur_batch_epoch) {
    bool valid = (rec->suspend_epoch == cur_susp_epoch)
              && (rec->online_epoch == cur_online_epoch)
              && (rec->u.batch.batch_epoch == cur_batch_epoch);
    if (!valid) {
        ctx->stats.stale_notifications_dropped++;
        return;
    }

    ctx->batch_running    = false;
    ctx->batch_done       = rec->u.batch.done;
    ctx->batch_total      = rec->u.batch.total;
    ctx->batch_saved      = rec->u.batch.saved;
    ctx->batch_skipped    = rec->u.batch.skipped;
    ctx->batch_restricted = rec->u.batch.restricted;
    ctx->batch_failed     = rec->u.batch.failed;

    if (ctx->batch_shelf_idx < ctx->shelf_count) {
        (void)load_catalog_for_shelf_book(ctx, ctx->batch_shelf_idx);
        wra_mutex_lock(&ctx->client_lock);
        void *stok = NULL;
        if (ctx->client != NULL && wra_storage_begin(ctx, &stok)) {
            refresh_shelf_item_presentation(ctx, &ctx->shelf[ctx->batch_shelf_idx]);
            wra_storage_end(ctx, stok);
        }
        wra_mutex_unlock(&ctx->client_lock);
    }

    uint32_t ready_now = count_catalog_ready_chapters(ctx);
    ctx->batch_ready_base        = (ready_now >= ctx->batch_saved)
                                 ? (ready_now - ctx->batch_saved) : 0u;
    ctx->batch_progress_permille = (ctx->batch_book_total > 0u)
                                 ? (int32_t)((ready_now * 1000u) / ctx->batch_book_total)
                                 : 1000;

    const char *bname = (ctx->batch_book.title[0] != '\0')
                      ? ctx->batch_book.title
                      : ctx->batch_book.book_id;
    wr_err_t lerr = rec->u.batch.last_err;

    if (lerr == WR_OK && ctx->batch_failed == 0u) {
        snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s",
                 ctx->batch_limit_20 ? "后续 20 章缓存完成" : "全书缓存完成");
    } else if (lerr == WR_ERR_STORAGE) {
        snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s", "缓存中断 · 存储异常");
    } else {
        snprintf(ctx->batch_title, sizeof(ctx->batch_title), "%s", "缓存中断 · 网络异常");
    }

    snprintf(ctx->batch_body, sizeof(ctx->batch_body),
             "%.56s\n已就绪 %lu / %lu 章\n本次新增 %lu · 跳过 %lu · 需购买/受限 %lu · 失败 %lu",
             bname,
             (unsigned long)ready_now,
             (unsigned long)ctx->batch_book_total,
             (unsigned long)ctx->batch_saved,
             (unsigned long)ctx->batch_skipped,
             (unsigned long)ctx->batch_restricted,
             (unsigned long)ctx->batch_failed);

    if (ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
}

static void wra_on_poll(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    wra_mutex_lock(&ctx->job_lock);
    bool skip = ctx->suspended || ctx->shutting_down;
    wra_mutex_unlock(&ctx->job_lock);
    if (skip) {
        return;
    }

    poll_handle_batch_progress(ctx);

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
        uint64_t cur_susp_epoch   = ctx->suspend_epoch;
        uint64_t cur_online_epoch = ctx->online_epoch;
        uint64_t cur_batch_epoch  = ctx->batch_epoch;
        wra_mutex_unlock(&ctx->job_lock);

        if (rec->kind == WRA_COMP_BATCH_DONE) {
            poll_handle_batch_done(ctx, rec, cur_susp_epoch, cur_online_epoch, cur_batch_epoch);
            continue;
        }

        if (rec->kind == WRA_COMP_QR_READY
            || rec->kind == WRA_COMP_QR_STATUS
            || rec->kind == WRA_COMP_QR_FAILED
            || rec->kind == WRA_COMP_LOGIN_OK
            || rec->kind == WRA_COMP_SHELF_SYNCED
            || rec->kind == WRA_COMP_SESSION_REVOKED) {
            poll_handle_online_comp(ctx, rec, cur_susp_epoch, cur_online_epoch);
            continue;
        }

        if (rec->kind == WRA_COMP_SYNC_DONE || rec->kind == WRA_COMP_SYNC_CONFLICT) {
            poll_handle_sync_comp(ctx, rec, cur_susp_epoch);
            continue;
        }

        wra_doc_t *doc = ctx->active_doc;
        uint64_t host_live_gen = (doc != NULL) ? doc->host_doc_gen : 0ull;
        if (ctx->host.active_doc_generation != NULL) {
            host_live_gen = ctx->host.active_doc_generation(ctx->host.host_ctx);
        }

        const char *rec_bid = (rec->kind == WRA_COMP_CLOUD_PROGRESS)
                            ? rec->u.cloud.book_id
                            : rec->u.reader.book_id;
        int32_t     rec_ver = (rec->kind == WRA_COMP_CLOUD_PROGRESS)
                            ? rec->u.cloud.version
                            : rec->u.reader.version;

        bool valid_active = (doc != NULL)
                         && !doc->detached
                         && rec->suspend_epoch == cur_susp_epoch
                         && rec->host_doc_gen != 0ull
                         && rec->host_doc_gen == doc->host_doc_gen
                         && rec->host_doc_gen == host_live_gen
                         && rec_ver == doc->book.version
                         && strcmp(rec->account_vid, doc->account_vid) == 0
                         && strcmp(rec_bid, doc->book.book_id) == 0;

        if (!valid_active) {
            ctx->stats.stale_notifications_dropped++;
            continue;
        }

        if (rec->kind == WRA_COMP_CLOUD_PROGRESS) {
            poll_handle_cloud_progress(ctx, doc, &rec->u.cloud.progress);
            continue;
        }

        if (rec->kind == WRA_COMP_CHAPTER_FAILED) {
            if (doc->src != NULL) {
                rd_source_weread_set_chapter_error(doc->src,
                                                   rec->u.reader.chapter_uid,
                                                   rd_source_weread_map_wr_err(rec->status));
            }
            continue;
        }

        if (rec->kind == WRA_COMP_CHAPTER_READY) {
            uint32_t uid = rec->u.reader.chapter_uid;
            if (doc->src != NULL) {
                rd_source_weread_mark_ready(doc->src, uid);
            }
            if (doc->cur_uid == uid) {
                wra_notify_active_chapter_ready(ctx, doc, uid);
            } else if (ctx->host.notify_chapter_ready != NULL) {
                /* User already navigated away to another chapter -> NEVER hijack
                 * current chapter/page/saved position; only invalidate stale cache! */
                ctx->host.notify_chapter_ready(ctx->host.host_ctx,
                                               rec->host_doc_gen, uid);
            }
            continue;
        }

        if (rec->kind == WRA_COMP_CHAPTER_UPDATED) {
            uint32_t uid = rec->u.reader.chapter_uid;
            bool is_cur  = (doc->cur_uid == uid);
            if (is_cur || doc->cached_view_uid == uid) {
                free_doc_cached_view(ctx, doc);
            }
            if (is_cur) {
                doc->last_notify_uid     = uid;
                doc->last_notify_updated = true;
                doc->suppress_reload_nav = true;
            }
            if (ctx->host.notify_chapter_updated != NULL) {
                ctx->host.notify_chapter_updated(ctx->host.host_ctx,
                                                 rec->host_doc_gen, uid);
            }
            if (is_cur) {
                doc->suppress_reload_nav = false;
            }
        }
    }

    wra_fast_free(&ctx->host, rec);
}

static const ibr_provider_t k_weread_provider = {
    "weread",
    "微信读书",
    IBR_PROVIDER_API_V2,
    wra_init,
    wra_suspend,
    wra_resume,
    wra_shutdown,
    wra_describe_view,
    wra_on_select_item,
    wra_on_action,
    wra_on_back,
    wra_on_poll,
    (uint32_t)sizeof(ibr_provider_t),
    wra_prepare_shutdown
};

WRA_API_EXPORT const ibr_provider_t *weread_provider_get(void) {
    return &k_weread_provider;
}

WRA_API_EXPORT ikb_err_t weread_provider_attach_client(void *provider_ctx, wr_client_t *client,
                                                       bool take_ownership) {
    wra_ctx_t *ctx = (wra_ctx_t *)provider_ctx;
    if (ctx == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    wra_mutex_lock(&ctx->job_lock);
    ctx->online_epoch++;
    ctx->qr_polling          = false;
    ctx->shelf_sync_inflight = false;
    ctx->pending_login_epoch = 0ull;
    memset(&ctx->pending_login_sess, 0, sizeof(ctx->pending_login_sess));
    wra_mutex_unlock(&ctx->job_lock);

    detach_active_doc(ctx);
    wra_drain_cancel_transport(ctx);
    wra_clear_comp_ring(ctx);
    detach_client_from_all_docs(ctx);

    wra_mutex_lock(&ctx->client_lock);
    if (ctx->client != NULL && ctx->owns_client && ctx->client != client) {
        wr_client_destroy(ctx->client);
    }
    ctx->client      = client;
    ctx->owns_client = (client != NULL) ? take_ownership : false;
    if (ctx->client != NULL && ctx->cache_dir[0] != '\0') {
        void *stok = NULL;
        if (wra_storage_begin(ctx, &stok)) {
            (void)wr_client_set_cache_dir(ctx->client, ctx->cache_dir);
            wra_storage_end(ctx, stok);
        }
        auto_restore_offline_account(ctx);
    }
    bool logged = (ctx->client != NULL && wr_client_is_logged_in(ctx->client));
    wra_mutex_unlock(&ctx->client_lock);

    clear_all_deferred_conflicts(ctx);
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

WRA_API_EXPORT void weread_provider_get_stats(const void *provider_ctx,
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
