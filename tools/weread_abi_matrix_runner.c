#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ibr_pal/ibr_pal_posix.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_plugin.h"
#include "ibr_ui/ibr_provider.h"
#include "ibr_ui/ibr_shell.h"

#define REQUIRE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "WRA_ABI_MATRIX_FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

static int dl_open_flags(void) {
    int flags = RTLD_NOW | RTLD_LOCAL;
#if defined(__SANITIZE_ADDRESS__) && defined(RTLD_NODELETE)
    flags |= RTLD_NODELETE;
#elif defined(__has_feature) && defined(RTLD_NODELETE)
#if __has_feature(address_sanitizer)
    flags |= RTLD_NODELETE;
#endif
#endif
    return flags;
}

static bool copy_file_simple(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (in == NULL) return false;
    FILE *out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        return false;
    }
    uint8_t buf[4096];
    size_t n = 0u;
    bool ok = true;
    while ((n = fread(buf, 1u, sizeof(buf), in)) > 0u) {
        if (fwrite(buf, 1u, n, out) != n) {
            ok = false;
            break;
        }
    }
    if (fclose(out) != 0) ok = false;
    fclose(in);
    return ok;
}

static void rm_rf_simple(const char *path) {
    struct stat sb;
    if (lstat(path, &sb) != 0) return;
    if (!S_ISDIR(sb.st_mode) || S_ISLNK(sb.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *de = NULL;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            rm_rf_simple(child);
        }
        closedir(d);
    }
    (void)rmdir(path);
}

static bool setup_books_sandbox(const char *sample_book, char *root_out, size_t root_cap,
                                char *books_out, size_t books_cap,
                                char *cache_out, size_t cache_cap) {
    snprintf(root_out, root_cap, "/tmp/wra_abi_run_%ld", (long)getpid());
    rm_rf_simple(root_out);
    if (mkdir(root_out, 0755) != 0) return false;
    snprintf(books_out, books_cap, "%s/books", root_out);
    snprintf(cache_out, cache_cap, "%s/cache", root_out);
    if (mkdir(books_out, 0755) != 0 || mkdir(cache_out, 0755) != 0) return false;
    char dst[768];
    snprintf(dst, sizeof(dst), "%s/sample_book.ikb", books_out);
    return copy_file_simple(sample_book, dst);
}

static int cmd_probe(const char *label) {
    printf("PROBE %-14s | sizeof(ibr_host_t)=%zu | offsetof(host_ctx)=%zu"
           " | sizeof(ibr_provider_t)=%zu | offsetof(api_version)=%zu"
           " | V1=%u",
           label,
           sizeof(ibr_host_t),
           offsetof(ibr_host_t, host_ctx),
           sizeof(ibr_provider_t),
           offsetof(ibr_provider_t, api_version),
           (unsigned)IBR_PROVIDER_API_V1);
#ifdef IBR_PROVIDER_API_V2
    printf(" | V2=%u | offsetof(struct_size)=%zu | offsetof(prepare_shutdown)=%zu",
           (unsigned)IBR_PROVIDER_API_V2,
           offsetof(ibr_provider_t, struct_size),
           offsetof(ibr_provider_t, prepare_shutdown));
#endif
    printf("\n");
    return 0;
}

static int verify_local_provider_healthy(ibr_shell_t *shell, void *local_ctx) {
    REQUIRE(ibr_local_provider_book_count(local_ctx) == 1u);
    REQUIRE(ibr_shell_switch_provider(shell, 0u) == IKB_OK);
    REQUIRE(ibr_shell_force_present(shell) == IKB_OK);
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_SELECT, 0, 0 };
    REQUIRE(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    REQUIRE(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    REQUIRE(sess != NULL && !sess->cur.missing);
    ev.key = IBR_KEY_BACK;
    REQUIRE(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    REQUIRE(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    return 0;
}

static int exercise_weread_plugin(ibr_shell_t *shell,
                                  ibr_pal_posix_t *pal_p,
                                  const char *so_path,
                                  bool expect_v2) {
    /* Run 2 full load -> mount -> render -> suspend/resume -> remove -> unload cycles
     * to prove repeated dynamic loading/unloading leaves zero leaked resources. */
    for (int cycle = 0; cycle < 2; cycle++) {
        ibr_plugin_t plug;
        void *pctx = NULL;
        REQUIRE(ibr_plugin_load(so_path, &plug) == IKB_OK);
        REQUIRE(plug.dl_handle != NULL && plug.provider != NULL);
        REQUIRE(strcmp(plug.provider->id, "weread") == 0);
#ifdef IBR_PROVIDER_API_V2
        if (expect_v2) {
            REQUIRE(plug.provider->api_version == IBR_PROVIDER_API_V2);
            REQUIRE(plug.provider->struct_size == (uint32_t)sizeof(ibr_provider_t));
            REQUIRE(plug.provider->prepare_shutdown != NULL);
        }
#else
        (void)expect_v2;
        REQUIRE(plug.provider->api_version == IBR_PROVIDER_API_V1);
#endif

        REQUIRE(ibr_shell_add_provider(shell, plug.provider, &pctx) == IKB_OK && pctx != NULL);
        REQUIRE(ibr_shell_provider_count(shell) == 2u);
        REQUIRE(ibr_shell_switch_provider(shell, 1u) == IKB_OK);
        REQUIRE(ibr_shell_force_present(shell) == IKB_OK);

        /* Offline empty cache starts on AUTH_MODAL, switching to shelf via action works */
        REQUIRE(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);
        REQUIRE(plug.provider->on_action != NULL);
        REQUIRE(plug.provider->on_action(pctx, 1u /* WRA_ACT_REFRESH */) == IKB_OK);
        REQUIRE(ibr_shell_force_present(shell) == IKB_OK);
        REQUIRE(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

        /* Exercise suspend / resume / poll lifecycle */
        ibr_event_t ev_sus = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
        ibr_event_t ev_res = { IBR_EVT_RESUME,  IBR_KEY_NONE, 0, 0 };
        REQUIRE(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
        REQUIRE(ibr_pal_posix_open_file_count(pal_p) == 0u);
        REQUIRE(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
        REQUIRE(ibr_shell_poll_providers(shell) == IKB_OK);

        /* Remove & unload cleanly */
        REQUIRE(ibr_shell_remove_provider(shell, plug.provider) == IKB_OK);
        REQUIRE(ibr_shell_provider_count(shell) == 1u);
        REQUIRE(ibr_pal_posix_pending_io_count(pal_p) == 0u);
        ibr_plugin_unload(&plug);
        REQUIRE(plug.dl_handle == NULL && plug.provider == NULL);
        REQUIRE(ibr_shell_poll_providers(shell) == IKB_OK);
    }
    return 0;
}

/* Mode: accept <sample_book> <plugin_so> <0|1 expect_v2> */
static int cmd_accept(const char *sample_book, const char *plugin_so, bool expect_v2) {
    char root[512], books_dir[560], cache_dir[560];
    REQUIRE(setup_books_sandbox(sample_book, root, sizeof(root),
                                books_dir, sizeof(books_dir),
                                cache_dir, sizeof(cache_dir)));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    REQUIRE(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.books_dir = books_dir;
    scfg.cache_dir = cache_dir;
    ibr_shell_t *shell = NULL;
    REQUIRE(ibr_shell_create(&shell, &scfg) == IKB_OK);

    void *local_ctx = NULL;
    REQUIRE(ibr_shell_add_provider(shell, ibr_local_provider_get(), &local_ctx) == IKB_OK);

    int rc = exercise_weread_plugin(shell, pal_p, plugin_so, expect_v2);
    if (rc == 0) {
        rc = verify_local_provider_healthy(shell, local_ctx);
    }

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    REQUIRE(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    REQUIRE(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    REQUIRE(ibr_pal_posix_open_file_count(pal_p) == 0u);
    REQUIRE(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf_simple(root);
    return rc;
}

/* Mode: reject <sample_book> <bad_plugin_so> [followup_good_v2_so] */
static int cmd_reject(const char *sample_book, const char *bad_so,
                      const char *good_v2_so) {
    char root[512], books_dir[560], cache_dir[560];
    REQUIRE(setup_books_sandbox(sample_book, root, sizeof(root),
                                books_dir, sizeof(books_dir),
                                cache_dir, sizeof(cache_dir)));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    REQUIRE(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.books_dir = books_dir;
    scfg.cache_dir = cache_dir;
    ibr_shell_t *shell = NULL;
    REQUIRE(ibr_shell_create(&shell, &scfg) == IKB_OK);

    void *local_ctx = NULL;
    REQUIRE(ibr_shell_add_provider(shell, ibr_local_provider_get(), &local_ctx) == IKB_OK);

    ibr_pal_mem_stats_t mem_before;
    ibr_pal_posix_mem_stats(pal_p, &mem_before);

    /* (1) Dynamic loader path: ibr_plugin_load MUST fail closed with IKB_ERR_UNSUPPORTED */
    ibr_plugin_t bad_plug;
    ikb_err_t dl_err = ibr_plugin_load(bad_so, &bad_plug);
    REQUIRE(dl_err == IKB_ERR_UNSUPPORTED);
    REQUIRE(bad_plug.dl_handle == NULL && bad_plug.provider == NULL);
    REQUIRE(ibr_shell_provider_count(shell) == 1u);

    /* (2) Static mount path: fetch raw ibr_provider_t* & pass to ibr_shell_add_provider
     *     -> MUST fail closed BEFORE calling init (0 PAL allocations)! */
    void *raw_dl = dlopen(bad_so, dl_open_flags());
    REQUIRE(raw_dl != NULL);
    void *sym = dlsym(raw_dl, IBR_PLUGIN_ENTRY_SYMBOL);
    REQUIRE(sym != NULL);
    ibr_plugin_entry_fn entry_fn = NULL;
    memcpy(&entry_fn, &sym, sizeof(entry_fn));
    const ibr_provider_t *raw_prov = entry_fn();
    REQUIRE(raw_prov != NULL);

    void *bad_ctx = (void *)(uintptr_t)0x1u;
    ikb_err_t add_err = ibr_shell_add_provider(shell, raw_prov, &bad_ctx);
    REQUIRE(add_err == IKB_ERR_UNSUPPORTED);
    REQUIRE(bad_ctx == NULL);
    REQUIRE(ibr_shell_provider_count(shell) == 1u);
    (void)dlclose(raw_dl);

    /* Zero memory allocated by the rejected plugin */
    ibr_pal_mem_stats_t mem_after;
    ibr_pal_posix_mem_stats(pal_p, &mem_after);
    REQUIRE(mem_after.fast_live_blocks == mem_before.fast_live_blocks);
    REQUIRE(mem_after.large_live_blocks == mem_before.large_live_blocks);

    /* local_provider MUST remain completely unaffected */
    int rc = verify_local_provider_healthy(shell, local_ctx);

    /* Optionally verify a compatible V2 plugin loads & runs cleanly afterward */
    if (rc == 0 && good_v2_so != NULL && good_v2_so[0] != '\0') {
        rc = exercise_weread_plugin(shell, pal_p, good_v2_so, true);
        if (rc == 0) {
            rc = verify_local_provider_healthy(shell, local_ctx);
        }
    }

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    REQUIRE(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    REQUIRE(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    REQUIRE(ibr_pal_posix_open_file_count(pal_p) == 0u);
    REQUIRE(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf_simple(root);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <probe|accept|reject> ...\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "probe") == 0 && argc >= 3) {
        return cmd_probe(argv[2]);
    }
    if (strcmp(argv[1], "accept") == 0 && argc >= 5) {
        return cmd_accept(argv[2], argv[3], strcmp(argv[4], "1") == 0);
    }
    if (strcmp(argv[1], "reject") == 0 && argc >= 4) {
        const char *good_v2 = (argc >= 5) ? argv[4] : NULL;
        return cmd_reject(argv[2], argv[3], good_v2);
    }
    fprintf(stderr, "invalid arguments\n");
    return 2;
}
