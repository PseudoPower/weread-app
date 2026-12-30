#include "weread_app/weread_provider.h"
#include "wr_hal_posix.h"

#include <stdlib.h>

#if defined(_WIN32)
#define WRA_EXPORT __declspec(dllexport)
#else
#define WRA_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
    wr_hal_posix_t *posix;
    wr_hal_t        hal;
} wra_posix_http_ctx_t;

static void *plugin_http_create(void) {
    wra_posix_http_ctx_t *c = (wra_posix_http_ctx_t *)calloc(1u, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }
    c->posix = wr_hal_posix_create("/dev/null", false);
    if (c->posix == NULL) {
        free(c);
        return NULL;
    }
    wr_hal_posix_fill(c->posix, &c->hal);
    return c;
}

static wr_err_t plugin_http_request(void *backend_ctx,
                                    const wr_http_req_t *req,
                                    wr_http_on_header_cb on_header,
                                    wr_http_on_body_cb on_body,
                                    void *cb_ctx,
                                    wr_http_resp_t *resp) {
    wra_posix_http_ctx_t *c = (wra_posix_http_ctx_t *)backend_ctx;
    if (c == NULL || c->hal.http_request == NULL) {
        return WR_ERR_HTTP;
    }
    return c->hal.http_request(c->hal.ctx, req, on_header, on_body, cb_ctx, resp);
}

static void plugin_http_set_cancelled(void *backend_ctx, bool cancelled) {
    wra_posix_http_ctx_t *c = (wra_posix_http_ctx_t *)backend_ctx;
    if (c != NULL && c->posix != NULL) {
        wr_hal_posix_set_cancelled(c->posix, cancelled);
    }
}

static void plugin_http_destroy(void *backend_ctx) {
    wra_posix_http_ctx_t *c = (wra_posix_http_ctx_t *)backend_ctx;
    if (c != NULL) {
        if (c->posix != NULL) {
            wr_hal_posix_destroy(c->posix);
        }
        free(c);
    }
}

static const wra_http_backend_t k_plugin_posix_http = {
    plugin_http_create,
    plugin_http_request,
    plugin_http_set_cancelled,
    plugin_http_destroy
};

WRA_EXPORT const ibr_provider_t *ibr_plugin_entry(void);

const ibr_provider_t *ibr_plugin_entry(void) {
    weread_provider_set_http_backend(&k_plugin_posix_http);
    return weread_provider_get();
}
