#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weread_app/weread_provider.h"
#include "wr_hal_posix.h"

static void *std_alloc(void *ctx, size_t size) {
    (void)ctx;
    return malloc(size);
}

static void std_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("weread-app: Turnkey cross-platform WeRead E-Ink client (powered by libweread + ibreader)\n");
            printf("Usage: %s [--data-dir <dir>] [--check]\n", argv[0]);
            return 0;
        }
    }

    ibr_pal_t pal;
    memset(&pal, 0, sizeof(pal));
    pal.fast_alloc.alloc  = std_alloc;
    pal.fast_alloc.free   = std_free;
    pal.large_alloc.alloc = std_alloc;
    pal.large_alloc.free  = std_free;

    ibr_host_t host;
    memset(&host, 0, sizeof(host));
    host.pal = &pal;

    const ibr_provider_t *prov = weread_provider_get();
    void *ctx = NULL;
    if (prov->init(&ctx, &host) != IKB_OK) {
        fprintf(stderr, "weread-app: provider init failed\n");
        return 1;
    }

    ibr_view_desc_t view;
    if (prov->describe_view(ctx, &view) == IKB_OK) {
        printf("weread-app initialized (%s, api_v%u, initial_view=%d)\n",
               prov->display_name, prov->api_version, (int)view.kind);
    }

    prov->shutdown(ctx);
    return 0;
}
