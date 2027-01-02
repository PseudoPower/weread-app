#ifndef WEREAD_APP_RD_SOURCE_WEREAD_H
#define WEREAD_APP_RD_SOURCE_WEREAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef WRA_NO_IBR_PAL
#include "ibr_pal/ibr_pal.h"
#endif
#include "reader/rd_source.h"
#include "weread/weread.h"
#include "weread_app/wra_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * WeRead -> ibreader Content Source Adapter (`rd_source_weread`, D4 Scheme B)
 *
 * Maps an immutable catalog snapshot (`wr_chapter_t[]`) for a fixed
 * `(wr_client_t *, account_vid, wr_book_t)` edition to `rd_source_t`:
 *   - Non-blocking `open_chapter`: resolves ready `.ikc` or `book.ikb` slice
 *     and opens it via `env.fs.open_read` (or stdio fallback) + `ikc_open_slice`
 *     (allowing multiple concurrent open handles on the same chapter index
 *     during `rd_session_reload_chapter` and zero-handle `pal->fs.detach_all`).
 *   - Returns `IKB_ERR_NOT_FOUND` for pending `.wrz` / `.wrc` / `book.epub`
 *     or uncached chapters so `rd_session` shows a placeholder and triggers
 *     background materialization.
 *   - Preserves concrete I/O & archive errors (`!= IKB_ERR_NOT_FOUND`) so
 *     corrupt cached files never cause infinite download loops.
 * ------------------------------------------------------------------------- */
typedef struct rd_source_weread_s rd_source_weread_t;

typedef void (*rd_wr_lock_fn)(void *lock_ctx);

typedef bool (*rd_wr_chapter_iter_fn)(uint32_t index,
                                      wr_chapter_t *out_chapter,
                                      rd_chapter_meta_t *out_meta,
                                      bool *out_has_meta,
                                      void *iter_ctx);

typedef struct {
    wra_env_t                env;
    wr_client_t             *client;
    const char              *account_vid;
    const wr_book_t         *book;
    const wr_chapter_t      *chapters;        /* optional when chapter_iter != NULL */
    const rd_chapter_meta_t *initial_metas;   /* optional cached sizes/flags, length chapter_count */
    rd_wr_chapter_iter_fn    chapter_iter;    /* optional zero-copy feeder when chapters == NULL */
    void                    *chapter_iter_ctx;
    uint32_t                 chapter_count;
    const ikb_limits_t      *limits;          /* optional; NULL -> ikb_limits_default */
    rd_wr_lock_fn            lock_client;     /* optional mutex around wr_client_t */
    rd_wr_lock_fn            unlock_client;
    void                    *lock_ctx;
} rd_source_weread_env_cfg_t;

ikb_err_t rd_source_weread_create_env(rd_source_weread_t **out_src,
                                      const rd_source_weread_env_cfg_t *cfg,
                                      rd_source_t *out_rd_source);

#ifndef WRA_NO_IBR_PAL
typedef struct {
    const ibr_pal_t         *pal;
    wr_client_t             *client;
    const char              *account_vid;
    const wr_book_t         *book;
    const wr_chapter_t      *chapters;        /* optional when chapter_iter != NULL */
    const rd_chapter_meta_t *initial_metas;   /* optional cached sizes/flags, length chapter_count */
    rd_wr_chapter_iter_fn    chapter_iter;    /* optional zero-copy feeder when chapters == NULL */
    void                    *chapter_iter_ctx;
    uint32_t                 chapter_count;
    const ikb_limits_t      *limits;          /* optional; NULL -> ikb_limits_default */
    rd_wr_lock_fn            lock_client;     /* optional mutex around wr_client_t */
    rd_wr_lock_fn            unlock_client;
    void                    *lock_ctx;
} rd_source_weread_cfg_t;

ikb_err_t rd_source_weread_create(rd_source_weread_t **out_src,
                                  const rd_source_weread_cfg_t *cfg,
                                  rd_source_t *out_rd_source);

static inline ikb_err_t rd_source_weread_create_via_pal(
    rd_source_weread_t **out_src,
    const rd_source_weread_cfg_t *cfg,
    rd_source_t *out_rd_source) {
    if (out_src != NULL) {
        *out_src = NULL;
    }
    if (cfg == NULL || cfg->pal == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    rd_source_weread_env_cfg_t ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.env.fast_alloc.alloc  = cfg->pal->fast_alloc.alloc;
    ecfg.env.fast_alloc.free   = cfg->pal->fast_alloc.free;
    ecfg.env.fast_alloc.ctx    = cfg->pal->fast_alloc.ctx;
    ecfg.env.large_alloc.alloc = cfg->pal->large_alloc.alloc;
    ecfg.env.large_alloc.free  = cfg->pal->large_alloc.free;
    ecfg.env.large_alloc.ctx   = cfg->pal->large_alloc.ctx;
    ecfg.env.fs.open_read      = cfg->pal->fs.open_read;
    ecfg.env.fs.close_io       = cfg->pal->fs.close_io;
    ecfg.env.fs.ctx            = cfg->pal->fs.ctx;
    ecfg.client                = cfg->client;
    ecfg.account_vid           = cfg->account_vid;
    ecfg.book                  = cfg->book;
    ecfg.chapters              = cfg->chapters;
    ecfg.initial_metas         = cfg->initial_metas;
    ecfg.chapter_iter          = cfg->chapter_iter;
    ecfg.chapter_iter_ctx      = cfg->chapter_iter_ctx;
    ecfg.chapter_count         = cfg->chapter_count;
    ecfg.limits                = cfg->limits;
    ecfg.lock_client           = cfg->lock_client;
    ecfg.unlock_client         = cfg->unlock_client;
    ecfg.lock_ctx              = cfg->lock_ctx;
    return rd_source_weread_create_env(out_src, &ecfg, out_rd_source);
}
#endif /* WRA_NO_IBR_PAL */

void      rd_source_weread_destroy(rd_source_weread_t *src);
void      rd_source_weread_detach_client(rd_source_weread_t *src);

uint32_t            rd_source_weread_count(const rd_source_weread_t *src);
const wr_book_t    *rd_source_weread_book(const rd_source_weread_t *src);
const char         *rd_source_weread_account_vid(const rd_source_weread_t *src);
const wr_chapter_t *rd_source_weread_chapter_at(const rd_source_weread_t *src,
                                                uint32_t index);
const wr_chapter_t *rd_source_weread_find_uid(const rd_source_weread_t *src,
                                              uint32_t chapter_uid,
                                              uint32_t *out_index);

ikb_err_t           rd_source_weread_chapter_error(const rd_source_weread_t *src,
                                                   uint32_t chapter_uid);
void                rd_source_weread_set_chapter_error(rd_source_weread_t *src,
                                                       uint32_t chapter_uid,
                                                       ikb_err_t err);
void                rd_source_weread_clear_chapter_error(rd_source_weread_t *src,
                                                         uint32_t chapter_uid);
void                rd_source_weread_mark_ready(rd_source_weread_t *src,
                                                uint32_t chapter_uid);
ikb_err_t           rd_source_weread_last_error(const rd_source_weread_t *src,
                                                uint32_t *out_chapter_uid);
size_t              rd_source_weread_open_handle_count(const rd_source_weread_t *src);

ikb_err_t           rd_source_weread_map_wr_err(wr_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_APP_RD_SOURCE_WEREAD_H */
