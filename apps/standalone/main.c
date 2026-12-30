#define _POSIX_C_SOURCE 200809L
#define SDL_MAIN_HANDLED

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef WRA_HAVE_SDL2
#include "SDL.h"
#endif

#include "ibr_pal/ibr_pal_posix.h"
#include "ibr_ui/ibr_shell.h"
#include "weread_app/weread_provider.h"
#include "wr_hal_posix.h"

/* -------------------------------------------------------------------------
 * POSIX libcurl HTTP Transport Adapter for Turnkey `weread-app`
 * ------------------------------------------------------------------------- */
typedef struct {
    wr_hal_posix_t *posix;
    wr_hal_t        hal;
} app_http_ctx_t;

static void *app_http_create(void) {
    app_http_ctx_t *c = (app_http_ctx_t *)calloc(1u, sizeof(*c));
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

static wr_err_t app_http_request(void *backend_ctx,
                                 const wr_http_req_t *req,
                                 wr_http_on_header_cb on_header,
                                 wr_http_on_body_cb on_body,
                                 void *cb_ctx,
                                 wr_http_resp_t *resp) {
    app_http_ctx_t *c = (app_http_ctx_t *)backend_ctx;
    if (c == NULL || c->hal.http_request == NULL) {
        return WR_ERR_HTTP;
    }
    return c->hal.http_request(c->hal.ctx, req, on_header, on_body, cb_ctx, resp);
}

static void app_http_set_cancelled(void *backend_ctx, bool cancelled) {
    app_http_ctx_t *c = (app_http_ctx_t *)backend_ctx;
    if (c != NULL && c->posix != NULL) {
        wr_hal_posix_set_cancelled(c->posix, cancelled);
    }
}

static void app_http_destroy(void *backend_ctx) {
    app_http_ctx_t *c = (app_http_ctx_t *)backend_ctx;
    if (c != NULL) {
        if (c->posix != NULL) {
            wr_hal_posix_destroy(c->posix);
        }
        free(c);
    }
}

static const wra_http_backend_t k_app_posix_http = {
    app_http_create,
    app_http_request,
    app_http_set_cancelled,
    app_http_destroy
};

static void print_usage(const char *prog) {
    printf(
        "weread-app: Turnkey cross-platform WeRead E-Ink client (powered by libweread + ibreader)\n"
        "\n"
        "Usage:\n"
        "  %s [options]\n"
        "\n"
        "Options:\n"
        "  --data-dir <dir>            WeRead offline cache & session root directory\n"
        "  --books-dir <dir>           Destination directory for exported .ikb books (D3)\n"
        "  --profile <s31|s3>          Hardware E-Ink profile (s31=684x1216 I4, s3=480x800 I1)\n"
        "  --font <path.ttf>           TTF/OTF font path (falls back to built-in bitmap font)\n"
        "  --size <px>                 Base reading font size in px [12..72] (default: 28)\n"
        "  --scale <float>             Desktop SDL2 window scale [0.25..4.0] (default: 0.75)\n"
        "  --offline                   Start with network offline\n"
        "  --check                     Headless boot, render, and zero-leak smoke check\n"
        "  --render-first-page <pgm>   Render initial view into an L8 PGM file and exit\n"
        "  -h, --help                  Show this help message and exit\n",
        prog
    );
}

static bool write_pgm_snapshot(const char *path, const uint8_t *l8,
                               uint16_t width, uint16_t height) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return false;
    }
    size_t npx = (size_t)width * (size_t)height;
    bool ok = (fprintf(fp, "P5\n%u %u\n255\n", (unsigned)width, (unsigned)height) > 0)
           && (fwrite(l8, 1u, npx, fp) == npx);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok;
}

#ifdef WRA_HAVE_SDL2
static int run_sdl2_loop(ibr_shell_t *shell, ibr_pal_posix_t *pal_posix,
                         const ibr_pal_t *pal, double win_scale) {
    ibr_display_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    pal->display.get_caps(pal->display.ctx, &caps);

    size_t pix_count  = (size_t)caps.width * (size_t)caps.height;
    uint8_t  *l8_buf  = (uint8_t *)malloc(pix_count);
    uint32_t *argb    = (uint32_t *)malloc(pix_count * sizeof(uint32_t));
    if (l8_buf == NULL || argb == NULL) {
        free(l8_buf);
        free(argb);
        return 1;
    }

    int win_w = (int)((double)caps.width * win_scale + 0.5);
    int win_h = (int)((double)caps.height * win_scale + 0.5);
    if (win_w < 1) win_w = 1;
    if (win_h < 1) win_h = 1;

    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "weread-app: SDL_Init failed: %s\n", SDL_GetError());
        free(l8_buf);
        free(argb);
        return 1;
    }
    (void)SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");

    SDL_Window *window = SDL_CreateWindow(
        "微信读书 · weread-app",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        win_w,
        win_h,
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );
    SDL_Renderer *renderer = (window != NULL)
                           ? SDL_CreateRenderer(window, -1,
                                                SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC)
                           : NULL;
    if (window != NULL && renderer == NULL) {
        renderer = SDL_CreateRenderer(window, -1, 0u);
    }
    SDL_Texture *texture = (renderer != NULL)
                         ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
                                             SDL_TEXTUREACCESS_STREAMING,
                                             (int)caps.width, (int)caps.height)
                         : NULL;
    if (window == NULL || renderer == NULL || texture == NULL) {
        if (texture != NULL) SDL_DestroyTexture(texture);
        if (renderer != NULL) SDL_DestroyRenderer(renderer);
        if (window != NULL) SDL_DestroyWindow(window);
        SDL_Quit();
        free(l8_buf);
        free(argb);
        return 1;
    }

    uint32_t shown_cnt = 0u;
    bool need_blit = true;
    bool running   = true;

    while (running) {
        uint32_t cur_cnt = 0u;
        if (ibr_pal_posix_get_last_frame(pal_posix, NULL, NULL, &cur_cnt)
            && (need_blit || cur_cnt != shown_cnt)) {
            if (ibr_pal_posix_copy_last_frame_l8(pal_posix, l8_buf, pix_count) == IKB_OK) {
                for (size_t i = 0u; i < pix_count; i++) {
                    uint32_t g = l8_buf[i];
                    argb[i] = 0xFF000000u | (g << 16) | (g << 8) | g;
                }
                (void)SDL_UpdateTexture(texture, NULL, argb,
                                        (int)((size_t)caps.width * sizeof(uint32_t)));
                (void)SDL_RenderClear(renderer);
                (void)SDL_RenderCopy(renderer, texture, NULL, NULL);
                SDL_RenderPresent(renderer);
                shown_cnt = cur_cnt;
                need_blit = false;
            }
        }

        ibr_event_t pevt;
        while (pal->input.poll_event(pal->input.ctx, 0, &pevt)) {
            bool q = false;
            (void)ibr_shell_handle_event(shell, &pevt, &q);
            if (q) {
                running = false;
            }
        }
        if (!running) {
            break;
        }

        SDL_Event ev;
        if (SDL_WaitEventTimeout(&ev, 50) == 0) {
            continue;
        }

        if (ev.type == SDL_QUIT) {
            running = false;
        } else if (ev.type == SDL_WINDOWEVENT) {
            if (ev.window.event == SDL_WINDOWEVENT_EXPOSED
                || ev.window.event == SDL_WINDOWEVENT_RESIZED
                || ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                need_blit = true;
            }
        } else if (ev.type == SDL_KEYDOWN) {
            SDL_Keycode sym = ev.key.keysym.sym;
            ibr_event_t ievt;
            memset(&ievt, 0, sizeof(ievt));
            ievt.type = IBR_EVT_KEY;

            if (sym == SDLK_q) {
                running = false;
            } else if (sym == SDLK_RIGHT || sym == SDLK_DOWN
                       || sym == SDLK_PAGEDOWN || sym == SDLK_SPACE) {
                ievt.key = IBR_KEY_NEXT;
            } else if (sym == SDLK_LEFT || sym == SDLK_UP || sym == SDLK_PAGEUP) {
                ievt.key = IBR_KEY_PREV;
            } else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                ievt.key = IBR_KEY_SELECT;
            } else if (sym == SDLK_ESCAPE || sym == SDLK_BACKSPACE) {
                ievt.key = IBR_KEY_BACK;
            } else if (sym == SDLK_m || sym == SDLK_TAB) {
                ievt.key = IBR_KEY_MENU;
            } else if (sym == SDLK_PLUS || sym == SDLK_EQUALS || sym == SDLK_KP_PLUS) {
                uint16_t cur_sz = ibr_shell_get_font_size(shell);
                if (cur_sz + 2u <= IBR_SHELL_MAX_FONT_PX) {
                    (void)ibr_shell_set_font_size(shell, (uint16_t)(cur_sz + 2u));
                    (void)ibr_shell_present_if_needed(shell);
                }
            } else if (sym == SDLK_MINUS || sym == SDLK_KP_MINUS) {
                uint16_t cur_sz = ibr_shell_get_font_size(shell);
                if (cur_sz >= IBR_SHELL_MIN_FONT_PX + 2u) {
                    (void)ibr_shell_set_font_size(shell, (uint16_t)(cur_sz - 2u));
                    (void)ibr_shell_present_if_needed(shell);
                }
            }

            if (ievt.key != IBR_KEY_NONE) {
                bool q = false;
                (void)ibr_shell_handle_event(shell, &ievt, &q);
                if (q) {
                    running = false;
                }
            }
        } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
            int cur_w = win_w;
            int cur_h = win_h;
            SDL_GetWindowSize(window, &cur_w, &cur_h);
            if (cur_w <= 0) cur_w = win_w;
            if (cur_h <= 0) cur_h = win_h;
            int32_t vx = (int32_t)(((int64_t)ev.button.x * (int64_t)caps.width) / (int64_t)cur_w);
            int32_t vy = (int32_t)(((int64_t)ev.button.y * (int64_t)caps.height) / (int64_t)cur_h);
            ibr_event_t tevt;
            memset(&tevt, 0, sizeof(tevt));
            tevt.type = IBR_EVT_TAP;
            tevt.x    = (int16_t)vx;
            tevt.y    = (int16_t)vy;
            bool q = false;
            (void)ibr_shell_handle_event(shell, &tevt, &q);
            if (q) {
                running = false;
            }
        } else if (ev.type == SDL_MOUSEWHEEL) {
            ibr_event_t wevt;
            memset(&wevt, 0, sizeof(wevt));
            wevt.type = IBR_EVT_KEY;
            wevt.key  = (ev.wheel.y < 0) ? IBR_KEY_NEXT : IBR_KEY_PREV;
            (void)ibr_shell_handle_event(shell, &wevt, NULL);
        }
    }

    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    free(l8_buf);
    free(argb);
    return 0;
}
#endif

int main(int argc, char **argv) {
    const char      *data_dir        = NULL;
    const char      *books_dir       = NULL;
    const char      *font_path       = NULL;
    const char      *render_pgm_path = NULL;
    ibr_hw_profile_t profile         = IBR_PROFILE_S31;
    uint16_t         font_size_px    = 28u;
    double           win_scale       = 0.75;
    bool             offline         = false;
    bool             headless_check  = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if ((strcmp(arg, "--data-dir") == 0 || strcmp(arg, "--cache-dir") == 0)
                   && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (strcmp(arg, "--books-dir") == 0 && i + 1 < argc) {
            books_dir = argv[++i];
        } else if (strcmp(arg, "--profile") == 0 && i + 1 < argc) {
            const char *pr = argv[++i];
            if (strcmp(pr, "s31") == 0 || strcmp(pr, "S31") == 0) {
                profile = IBR_PROFILE_S31;
            } else if (strcmp(pr, "s3") == 0 || strcmp(pr, "S3") == 0) {
                profile = IBR_PROFILE_S3;
            } else {
                fprintf(stderr, "weread-app: invalid --profile '%s' (expected s31|s3)\n", pr);
                return 1;
            }
        } else if (strcmp(arg, "--font") == 0 && i + 1 < argc) {
            font_path = argv[++i];
        } else if (strcmp(arg, "--size") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v < IBR_SHELL_MIN_FONT_PX || v > IBR_SHELL_MAX_FONT_PX) {
                fprintf(stderr, "weread-app: invalid --size (expected %u..%u)\n",
                        IBR_SHELL_MIN_FONT_PX, IBR_SHELL_MAX_FONT_PX);
                return 1;
            }
            font_size_px = (uint16_t)v;
        } else if (strcmp(arg, "--scale") == 0 && i + 1 < argc) {
            double sc = strtod(argv[++i], NULL);
            if (sc >= 0.25 && sc <= 4.0) {
                win_scale = sc;
            }
        } else if (strcmp(arg, "--offline") == 0) {
            offline = true;
        } else if (strcmp(arg, "--check") == 0) {
            headless_check = true;
        } else if (strcmp(arg, "--render-first-page") == 0 && i + 1 < argc) {
            render_pgm_path = argv[++i];
            headless_check  = true;
        } else {
            fprintf(stderr, "weread-app: unknown or incomplete option '%s'\n", arg);
            print_usage(argv[0]);
            return 1;
        }
    }

    char default_dir[512];
    default_dir[0] = '\0';
    if (!headless_check && data_dir == NULL) {
        const char *home = getenv("HOME");
        if (home != NULL && home[0] != '\0') {
            snprintf(default_dir, sizeof(default_dir), "%s/.weread_app_cache", home);
        } else {
            snprintf(default_dir, sizeof(default_dir), "%s", ".weread_app_cache");
        }
        (void)wr_store_ensure_dir(default_dir);
        data_dir = default_dir;
    }

    weread_provider_set_http_backend(&k_app_posix_http);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, profile);
    pcfg.ui_ttf_path    = font_path;
    pcfg.book_ttf_path  = font_path;
    pcfg.network_online = !offline;

    ibr_pal_posix_t *pal_posix = NULL;
    ibr_pal_t pal;
    if (ibr_pal_posix_init(&pal_posix, &pcfg, &pal) != IKB_OK) {
        fprintf(stderr, "weread-app: failed to initialize POSIX PAL\n");
        return 1;
    }

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.books_dir            = books_dir;
    scfg.cache_dir            = data_dir;
    scfg.default_font_size_px = font_size_px;

    ibr_shell_t *shell = NULL;
    if (ibr_shell_create(&shell, &scfg) != IKB_OK) {
        fprintf(stderr, "weread-app: failed to create E-Ink UI shell\n");
        ibr_pal_posix_destroy(pal_posix);
        return 1;
    }

    /* Mount weread_provider as sole turnkey root provider (zero switcher chrome) */
    const ibr_provider_t *prov = weread_provider_get();
    if (ibr_shell_add_provider(shell, prov, NULL) != IKB_OK
        || ibr_shell_present_if_needed(shell) != IKB_OK) {
        fprintf(stderr, "weread-app: failed to mount WeRead root provider\n");
        ibr_shell_destroy(shell);
        ibr_pal_posix_destroy(pal_posix);
        return 1;
    }

    int exit_code = 0;
    rd_fb_t fb;
    uint32_t present_cnt = 0u;
    if (!ibr_pal_posix_get_last_frame(pal_posix, &fb, NULL, &present_cnt)
        || present_cnt == 0u) {
        fprintf(stderr, "weread-app: initial frame presentation failed\n");
        exit_code = 1;
    }

    if (exit_code == 0 && render_pgm_path != NULL) {
        size_t npx = (size_t)fb.width * (size_t)fb.height;
        uint8_t *l8 = (uint8_t *)malloc(npx);
        if (l8 == NULL
            || ibr_pal_posix_copy_last_frame_l8(pal_posix, l8, npx) != IKB_OK
            || !write_pgm_snapshot(render_pgm_path, l8, fb.width, fb.height)) {
            fprintf(stderr, "weread-app: failed to write PGM '%s'\n", render_pgm_path);
            exit_code = 1;
        }
        free(l8);
    }

    if (exit_code == 0 && headless_check) {
        ibr_view_kind_t vk = ibr_shell_active_view_kind(shell);
        printf("weread-app check OK (%s, api_v%u, profile=%ux%u, initial_view=%d, frames=%u)\n",
               prov->display_name, (unsigned)prov->api_version,
               (unsigned)fb.width, (unsigned)fb.height,
               (int)vk, (unsigned)present_cnt);
    } else if (exit_code == 0) {
#ifdef WRA_HAVE_SDL2
        exit_code = run_sdl2_loop(shell, pal_posix, &pal, win_scale);
#else
        (void)win_scale;
        printf("weread-app built without SDL2; rendered initial %ux%u frame headlessly (use --check).\n",
               (unsigned)fb.width, (unsigned)fb.height);
#endif
    }

    ibr_shell_destroy(shell);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_posix, &mst);
    if (mst.fast_live_bytes != 0u || mst.large_live_bytes != 0u
        || ibr_pal_posix_open_file_count(pal_posix) != 0u) {
        fprintf(stderr, "weread-app: memory or handle leak detected (fast=%zu, large=%zu, files=%zu)\n",
                mst.fast_live_bytes, mst.large_live_bytes,
                ibr_pal_posix_open_file_count(pal_posix));
        exit_code = 1;
    }

    ibr_pal_posix_destroy(pal_posix);
    return exit_code;
}
