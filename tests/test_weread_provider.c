#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weread_app/weread_provider.h"

static void *test_alloc(void *ctx, size_t size) {
    (void)ctx;
    return malloc(size);
}

static void test_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

static void on_net_settings(void *ctx) {
    int *called = (int *)ctx;
    (*called)++;
}

int main(void) {
    int net_called = 0;
    ibr_pal_t pal;
    memset(&pal, 0, sizeof(pal));
    pal.fast_alloc.alloc          = test_alloc;
    pal.fast_alloc.free           = test_free;
    pal.large_alloc.alloc         = test_alloc;
    pal.large_alloc.free          = test_free;
    pal.sys.open_network_settings = on_net_settings;
    pal.sys.ctx                   = &net_called;

    ibr_host_t host;
    memset(&host, 0, sizeof(host));
    host.pal = &pal;

    const ibr_provider_t *prov = weread_provider_get();
    if (prov == NULL || strcmp(prov->id, "weread") != 0 ||
        prov->api_version != IBR_PROVIDER_API_V1) {
        fprintf(stderr, "FAIL: provider metadata mismatch\n");
        return 1;
    }

    void *ctx = NULL;
    if (prov->init(&ctx, &host) != IKB_OK || ctx == NULL) {
        fprintf(stderr, "FAIL: provider init failed\n");
        return 1;
    }

    ibr_view_desc_t view;
    if (prov->describe_view(ctx, &view) != IKB_OK || view.kind != IBR_VIEW_MODAL) {
        fprintf(stderr, "FAIL: expected initial auth modal view\n");
        prov->shutdown(ctx);
        return 1;
    }

    if (prov->on_action(ctx, WRA_ACT_NET_SETUP) != IKB_OK || net_called != 1) {
        fprintf(stderr, "FAIL: network setup delegation failed\n");
        prov->shutdown(ctx);
        return 1;
    }

    if (prov->on_action(ctx, WRA_ACT_REFRESH) != IKB_OK ||
        prov->describe_view(ctx, &view) != IKB_OK || view.kind != IBR_VIEW_LIST) {
        fprintf(stderr, "FAIL: shelf view transition failed\n");
        prov->shutdown(ctx);
        return 1;
    }

    prov->suspend(ctx);
    prov->resume(ctx);
    prov->shutdown(ctx);

#ifdef WRA_PLUGIN_MODULE_PATH
    void *dl = dlopen(WRA_PLUGIN_MODULE_PATH, RTLD_NOW | RTLD_LOCAL);
    if (dl == NULL) {
        fprintf(stderr, "FAIL: dlopen(%s): %s\n", WRA_PLUGIN_MODULE_PATH, dlerror());
        return 1;
    }
    union {
        void               *sym;
        ibr_plugin_entry_fn fn;
    } entry;
    entry.sym = dlsym(dl, IBR_PLUGIN_ENTRY_SYMBOL);
    if (entry.sym == NULL) {
        fprintf(stderr, "FAIL: dlsym(%s) missing\n", IBR_PLUGIN_ENTRY_SYMBOL);
        dlclose(dl);
        return 1;
    }
    const ibr_provider_t *plug = entry.fn();
    if (plug == NULL || strcmp(plug->id, "weread") != 0) {
        fprintf(stderr, "FAIL: plugin entry returned invalid descriptor\n");
        dlclose(dl);
        return 1;
    }
    dlclose(dl);
#endif

    printf("PASS: test_weread_provider (static provider + dynamic plugin ABI)\n");
    return 0;
}
