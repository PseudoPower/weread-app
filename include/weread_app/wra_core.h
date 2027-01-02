#ifndef WEREAD_APP_WRA_CORE_H
#define WEREAD_APP_WRA_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ikb/ikb_types.h"
#include "reader/rd_source.h"
#include "weread/weread.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * UI-Free & PAL-Independent WeRead Business Core (`weread_core`)
 *
 * Pure C11 business orchestration layer with ZERO dependency on `ibr_pal`,
 * `ibr_ui`, or `ibr_core`. Uses `wra_env_t` callbacks so callers can
 * bind either `ibr_pal_t` + platform storage guards or lightweight pure
 * C/POSIX/RTOS environments directly.
 * ------------------------------------------------------------------------- */

#define WRA_PATH_CAP               620u
#define WRA_SHELF_BATCH_SIZE       20u
#define WRA_SHELF_COVER_WARM_MAX   10u
#define WRA_SHELF_MAX_BOOKS        4096u
#define WRA_MAX_DEFERRED_CONFLICTS 8u

_Static_assert(WRA_SHELF_BATCH_SIZE <= 32u,
               "WRA_SHELF_BATCH_SIZE must fit in uint32_t matched_mask");

/* -------------------------------------------------------------------------
 * Environment Callbacks (Allocator, Random-Access FS, Storage Guard)
 * ------------------------------------------------------------------------- */
typedef struct {
    void *(*alloc)(void *ctx, size_t size);
    void  (*free)(void *ctx, void *ptr);
    void   *ctx;
} wra_alloc_t;

typedef struct {
    ikb_err_t (*open_read)(void *ctx, const char *path, ikb_io_t *out_io);
    void      (*close_io)(void *ctx, ikb_io_t *io);
    void       *ctx;
} wra_fs_t;

typedef struct {
    bool (*begin)(void *ctx, void **out_token);
    void (*end)(void *ctx, void *token);
    void  *ctx;
} wra_storage_guard_t;

typedef struct {
    wra_alloc_t         fast_alloc;
    wra_alloc_t         large_alloc;
    wra_fs_t            fs;
    wra_storage_guard_t storage;
} wra_env_t;

void *wra_env_fast_alloc(const wra_env_t *env, size_t size);
void  wra_env_fast_free(const wra_env_t *env, void *ptr);
void *wra_env_large_alloc(const wra_env_t *env, size_t size, bool *out_from_large);
void  wra_env_large_free(const wra_env_t *env, void *ptr, bool from_large);
bool  wra_env_storage_begin(const wra_env_t *env, void **out_token);
void  wra_env_storage_end(const wra_env_t *env, void *token);

/* -------------------------------------------------------------------------
 * 1) Cross-Book Isolated Deferred Sync-Conflict Table (P1-1)
 * ------------------------------------------------------------------------- */
typedef struct {
    bool             active;
    bool             dismissed_once;
    char             account_vid[WR_MAX_VID_LEN];
    wr_book_t        book;
    wr_sync_record_t local_rec;
    wr_progress_t    observed_cloud;
} wra_deferred_conflict_t;

typedef struct {
    wra_deferred_conflict_t entries[WRA_MAX_DEFERRED_CONFLICTS];
} wra_conflict_table_t;

void wra_conflicts_clear(wra_conflict_table_t *table);

wra_deferred_conflict_t *wra_conflicts_find(wra_conflict_table_t *table,
                                            const char *account_vid,
                                            const char *book_id,
                                            int32_t version);

void wra_conflicts_upsert(wra_conflict_table_t *table,
                          const char *account_vid,
                          const wr_book_t *book,
                          const wr_sync_record_t *local_rec,
                          const wr_progress_t *observed,
                          bool set_dismissed,
                          bool dismissed_val);

void wra_conflicts_remove(wra_conflict_table_t *table,
                          const char *account_vid,
                          const char *book_id,
                          int32_t version);

void wra_conflicts_prune_stale(
    wra_conflict_table_t *table,
    bool logged_in,
    const char *current_vid,
    bool (*get_shelf_book_version)(void *ctx, const char *book_id,
                                   int32_t *out_version),
    void *ctx);

/* -------------------------------------------------------------------------
 * 2) Session JSON & Offline Account VID Marker Helpers
 * ------------------------------------------------------------------------- */
typedef struct {
    char         buf[2048];
    char         path[WRA_PATH_CAP];
    char         sub_path[WRA_PATH_CAP];
    wr_session_t sess;
} wra_sess_probe_t;

bool wra_extract_json_str_field(const char *json, const char *key,
                                char *out, size_t out_cap);
bool wra_try_load_session_json(const char *json_path, wra_sess_probe_t *pr);
bool wra_try_load_vid_marker(const char *vid_path, wra_sess_probe_t *pr);

/* Caller must hold active storage transaction if required by platform. */
bool wra_write_vid_marker(wr_client_t *client, const char *cache_dir,
                          wra_sess_probe_t *scratch);
void wra_remove_vid_marker(wr_client_t *client, const char *cache_dir,
                           wra_sess_probe_t *scratch);
bool wra_discover_offline_session(const char *cache_dir, wra_sess_probe_t *pr);

/* -------------------------------------------------------------------------
 * 3) Atomic Multi-Batch Shelf Sync & Bitmap Completeness Verifier (P0-2)
 * ------------------------------------------------------------------------- */
typedef struct {
    wra_env_t  env;
    size_t     cover_warm_max; /* max covers to warm (0 disables warming) */
    bool     (*is_aborted)(void *ctx);
    void      *abort_ctx;
    int64_t   *out_synckey;    /* optional */
    size_t    *out_book_count; /* optional */
} wra_shelf_sync_cfg_t;

wr_err_t wra_shelf_sync_run(wr_client_t *wc, const wra_shelf_sync_cfg_t *cfg);

/* -------------------------------------------------------------------------
 * 4) Chapter Materialization & Missing-Image Repair Workflow
 * ------------------------------------------------------------------------- */
typedef struct {
    wra_env_t           env;
    const wr_book_t    *book;
    const wr_chapter_t *chapter;
    uint32_t            chapter_uid; /* used when chapter == NULL */
    bool              (*is_online)(void *ctx); /* NULL treated as online */
    void               *online_ctx;
    bool              (*is_aborted)(void *ctx);
    void               *abort_ctx;
} wra_chapter_op_cfg_t;

wr_err_t wra_chapter_materialize_run(wr_client_t *wc,
                                     const wra_chapter_op_cfg_t *cfg,
                                     wr_ikc_resolved_t *out_res);

wr_err_t wra_chapter_repair_images_run(wr_client_t *wc,
                                       const wra_chapter_op_cfg_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_APP_WRA_CORE_H */
