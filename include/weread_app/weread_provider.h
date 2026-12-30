#ifndef WEREAD_PROVIDER_H
#define WEREAD_PROVIDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_ui/ibr_provider.h"
#include "weread/weread.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * WeRead Content Provider for ibreader & standalone weread-app
 *
 * Exposes a single `ibr_provider_t` descriptor (`IBR_PROVIDER_API_V1`) that
 * drives identically across:
 *   1) Turnkey standalone `weread-app` (boots straight into WeRead QR/Shelf,
 *      with zero plugin configuration UI);
 *   2) Dynamic `libibr_weread` `.so`/`.dylib` plugin inside `ibreader`
 *      (loaded via `dlopen` -> `ibr_plugin_entry()`, zero non-VTable calls);
 *   3) Static XIP component inside `eink-firmware` (ESP32-S31 / ESP32-S3).
 * ------------------------------------------------------------------------- */
typedef enum {
    WRA_ACT_REFRESH      = 1,
    WRA_ACT_LOGIN_START  = 2,
    WRA_ACT_CACHE_MGR    = 3,
    WRA_ACT_SYNC_CLOUD   = 4,
    WRA_ACT_LOGOUT       = 5,
    WRA_ACT_NET_SETUP    = 6,
    WRA_ACT_TOC          = 7,
    WRA_ACT_MERGE_IKB    = 8,
    WRA_ACT_EXPORT_IKB   = 9,
    WRA_ACT_DELETE_CACHE = 10,
    WRA_ACT_RETRY_RELOAD = 11,
    WRA_ACT_BACK_SHELF   = 12,
    WRA_ACT_LOGIN_CANCEL = 13
} wra_action_id_t;

typedef struct {
    void    *(*create_ctx)(void);
    wr_err_t (*http_request)(void *backend_ctx,
                             const wr_http_req_t *req,
                             wr_http_on_header_cb on_header,
                             wr_http_on_body_cb on_body,
                             void *cb_ctx,
                             wr_http_resp_t *resp);
    void     (*set_cancelled)(void *backend_ctx, bool cancelled);
    void     (*destroy_ctx)(void *backend_ctx);
} wra_http_backend_t;

typedef struct {
    uint32_t jobs_submitted;
    uint32_t jobs_coalesced;
    uint32_t jobs_completed;
    uint32_t jobs_failed;
    uint32_t stale_notifications_dropped;
    uint32_t inflight_jobs;
    ikb_err_t last_action_err;
} wra_provider_stats_t;

const ibr_provider_t *weread_provider_get(void);

/* Optional HTTP transport backend registration for POSIX standalone / plugin
 * builds (respects `pal->sys.network_online` at runtime; core remains curl-free). */
void weread_provider_set_http_backend(const wra_http_backend_t *backend);

/* Bind an external `wr_client_t` (owned or borrowed) to an active provider
 * context created via `weread_provider_get()->init(&ctx, host)`. */
ikb_err_t weread_provider_attach_client(void *provider_ctx, wr_client_t *client,
                                        bool take_ownership);

void weread_provider_get_stats(const void *provider_ctx,
                               wra_provider_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_PROVIDER_H */
