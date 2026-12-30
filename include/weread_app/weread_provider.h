#ifndef WEREAD_PROVIDER_H
#define WEREAD_PROVIDER_H

#include "ibr_ui/ibr_provider.h"
#include "weread/weread.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * WeRead Content Provider for ibreader & standalone weread-app
 *
 * Exposes a single `ibr_provider_t` descriptor that drives:
 *   - Turnkey standalone `weread-app` (boots directly into WeRead QR/Shelf,
 *     with zero plugin configuration UI);
 *   - Loadable `libibr_weread` plugin inside multi-source `ibreader`;
 *   - Embedded WeRead launcher inside `eink-firmware` (ESP32-S31 / ESP32-S3).
 * ------------------------------------------------------------------------- */
typedef enum {
    WRA_ACT_REFRESH     = 1,
    WRA_ACT_LOGIN_START = 2,
    WRA_ACT_CACHE_MGR   = 3,
    WRA_ACT_SYNC_CLOUD  = 4,
    WRA_ACT_LOGOUT      = 5,
    WRA_ACT_NET_SETUP   = 6
} wra_action_id_t;

const ibr_provider_t *weread_provider_get(void);

/* Bind an initialized `wr_client_t` (owned or borrowed) to an active provider
 * context created via `weread_provider_get()->init(&ctx, host)`. */
ikb_err_t weread_provider_attach_client(void *provider_ctx, wr_client_t *client,
                                        bool take_ownership);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_PROVIDER_H */
