#include "weread_app/weread_provider.h"

#include <string.h>

typedef enum {
    WRA_SCREEN_AUTH_PROMPT = 0,
    WRA_SCREEN_SHELF       = 1
} wra_screen_t;

typedef struct {
    ibr_host_t   host;
    wr_client_t *client;
    bool         owns_client;
    bool         suspended;
    wra_screen_t screen;
} wra_ctx_t;

static const ibr_action_item_t k_auth_buttons[] = {
    { WRA_ACT_LOGIN_START, "扫码登录", true  },
    { WRA_ACT_NET_SETUP,   "网络设置", false }
};

static const ibr_action_item_t k_shelf_toolbar[] = {
    { WRA_ACT_REFRESH,   "刷新", false },
    { WRA_ACT_CACHE_MGR, "离线", false },
    { WRA_ACT_LOGOUT,    "账号", false }
};

static void *wra_alloc(const ibr_host_t *host, size_t size) {
    if (host != NULL && host->pal != NULL && host->pal->fast_alloc.alloc != NULL) {
        return host->pal->fast_alloc.alloc(host->pal->fast_alloc.ctx, size);
    }
    return NULL;
}

static void wra_free(const ibr_host_t *host, void *ptr) {
    if (ptr != NULL && host != NULL && host->pal != NULL && host->pal->fast_alloc.free != NULL) {
        host->pal->fast_alloc.free(host->pal->fast_alloc.ctx, ptr);
    }
}

static ikb_err_t wra_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL || host == NULL || host->pal == NULL ||
        host->pal->fast_alloc.alloc == NULL || host->pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    wra_ctx_t *ctx = (wra_ctx_t *)wra_alloc(host, sizeof(*ctx));
    if (ctx == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->host   = *host;
    ctx->screen = WRA_SCREEN_AUTH_PROMPT;
    *out_ctx    = ctx;
    return IKB_OK;
}

static void wra_suspend(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    ctx->suspended = true;
}

static void wra_resume(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    ctx->suspended = false;
}

static void wra_shutdown(void *raw_ctx) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    if (ctx->client != NULL && ctx->owns_client) {
        wr_client_destroy(ctx->client);
    }
    ibr_host_t host = ctx->host;
    wra_free(&host, ctx);
}

static bool wra_get_shelf_item(void *raw_ctx, uint32_t index, ibr_list_item_t *out_item) {
    (void)raw_ctx;
    (void)index;
    if (out_item == NULL) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));
    return false;
}

static ikb_err_t wra_describe_view(void *raw_ctx, ibr_view_desc_t *out_view) {
    wra_ctx_t *ctx = (wra_ctx_t *)raw_ctx;
    if (ctx == NULL || out_view == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    memset(out_view, 0, sizeof(*out_view));

    bool logged_in = (ctx->client != NULL && wr_client_is_logged_in(ctx->client));
    if (!logged_in && ctx->screen == WRA_SCREEN_AUTH_PROMPT) {
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = "微信读书";
        out_view->modal.body              = "使用手机微信扫码同步书架与阅读进度";
        out_view->modal.progress_permille = -1;
        out_view->modal.buttons           = k_auth_buttons;
        out_view->modal.button_count      = (uint8_t)(sizeof(k_auth_buttons) / sizeof(k_auth_buttons[0]));
        return IKB_OK;
    }

    out_view->kind                 = IBR_VIEW_LIST;
    out_view->list.heading         = "微信读书 · 书架";
    out_view->list.status_text     = logged_in ? "已登录" : "离线书架";
    out_view->list.item_count      = 0u;
    out_view->list.with_covers     = true;
    out_view->list.get_item        = wra_get_shelf_item;
    out_view->list.toolbar_actions = k_shelf_toolbar;
    out_view->list.toolbar_count   = (uint8_t)(sizeof(k_shelf_toolbar) / sizeof(k_shelf_toolbar[0]));
    return IKB_OK;
}

static ikb_err_t wra_on_select_item(void *raw_ctx, uint32_t index) {
    (void)raw_ctx;
    (void)index;
    return IKB_ERR_NOT_FOUND;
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
    if (action_id == WRA_ACT_REFRESH) {
        ctx->screen = WRA_SCREEN_SHELF;
        if (ctx->host.request_redraw != NULL) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return IKB_OK;
    }
    return IKB_OK;
}

static bool wra_on_back(void *raw_ctx) {
    (void)raw_ctx;
    return false;
}

static void wra_on_poll(void *raw_ctx) {
    (void)raw_ctx;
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
    if (ctx->client != NULL && ctx->owns_client && ctx->client != client) {
        wr_client_destroy(ctx->client);
    }
    ctx->client      = client;
    ctx->owns_client = (client != NULL) ? take_ownership : false;
    return IKB_OK;
}
