#include "weread_app/wra_core.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifndef WR_WITH_IKB
#error "weread_core requires libweread built with WR_WITH_IKB enabled"
#endif

/* -------------------------------------------------------------------------
 * Internal String & Callback Helpers
 * ------------------------------------------------------------------------- */
static void core_copy_str(char *dst, size_t dst_cap, const char *src) {
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_cap, "%s", src);
}

static bool core_is_aborted(bool (*is_aborted)(void *ctx), void *ctx) {
    return (is_aborted != NULL) && is_aborted(ctx);
}

static bool core_is_online(bool (*is_online)(void *ctx), void *ctx) {
    return (is_online == NULL) || is_online(ctx);
}

/* -------------------------------------------------------------------------
 * Environment Helpers
 * ------------------------------------------------------------------------- */
void *wra_env_fast_alloc(const wra_env_t *env, size_t size) {
    if (env != NULL && env->fast_alloc.alloc != NULL) {
        return env->fast_alloc.alloc(env->fast_alloc.ctx, size);
    }
    return NULL;
}

void wra_env_fast_free(const wra_env_t *env, void *ptr) {
    if (ptr != NULL && env != NULL && env->fast_alloc.free != NULL) {
        env->fast_alloc.free(env->fast_alloc.ctx, ptr);
    }
}

void *wra_env_large_alloc(const wra_env_t *env, size_t size, bool *out_from_large) {
    if (out_from_large != NULL) {
        *out_from_large = false;
    }
    if (env == NULL) {
        return NULL;
    }
    if (env->large_alloc.alloc != NULL && env->large_alloc.free != NULL) {
        void *p = env->large_alloc.alloc(env->large_alloc.ctx, size);
        if (p != NULL) {
            if (out_from_large != NULL) {
                *out_from_large = true;
            }
            return p;
        }
    }
    return wra_env_fast_alloc(env, size);
}

void wra_env_large_free(const wra_env_t *env, void *ptr, bool from_large) {
    if (ptr == NULL || env == NULL) {
        return;
    }
    if (from_large && env->large_alloc.free != NULL) {
        env->large_alloc.free(env->large_alloc.ctx, ptr);
    } else {
        wra_env_fast_free(env, ptr);
    }
}

bool wra_env_storage_begin(const wra_env_t *env, void **out_token) {
    if (out_token != NULL) {
        *out_token = NULL;
    }
    if (env != NULL && env->storage.begin != NULL) {
        return env->storage.begin(env->storage.ctx, out_token);
    }
    return true;
}

void wra_env_storage_end(const wra_env_t *env, void *token) {
    if (env != NULL && env->storage.end != NULL) {
        env->storage.end(env->storage.ctx, token);
    }
}

/* -------------------------------------------------------------------------
 * 1) Cross-Book Isolated Deferred Sync-Conflict Table (P1-1)
 * ------------------------------------------------------------------------- */
void wra_conflicts_clear(wra_conflict_table_t *table) {
    if (table == NULL) {
        return;
    }
    memset(table, 0, sizeof(*table));
}

wra_deferred_conflict_t *wra_conflicts_find(wra_conflict_table_t *table,
                                            const char *account_vid,
                                            const char *book_id,
                                            int32_t version) {
    if (table == NULL || book_id == NULL || book_id[0] == '\0') {
        return NULL;
    }
    const char *vid = (account_vid != NULL) ? account_vid : "";
    for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
        wra_deferred_conflict_t *d = &table->entries[i];
        if (d->active
            && d->book.version == version
            && strcmp(d->book.book_id, book_id) == 0
            && strcmp(d->account_vid, vid) == 0) {
            return d;
        }
    }
    return NULL;
}

void wra_conflicts_upsert(wra_conflict_table_t *table,
                          const char *account_vid,
                          const wr_book_t *book,
                          const wr_sync_record_t *local_rec,
                          const wr_progress_t *observed,
                          bool set_dismissed,
                          bool dismissed_val) {
    if (table == NULL || book == NULL || book->book_id[0] == '\0'
        || local_rec == NULL || observed == NULL) {
        return;
    }
    const char *vid = (account_vid != NULL) ? account_vid : "";
    wra_deferred_conflict_t *slot = wra_conflicts_find(table, vid,
                                                       book->book_id, book->version);
    if (slot == NULL) {
        for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
            if (!table->entries[i].active) {
                slot = &table->entries[i];
                break;
            }
        }
    }
    if (slot == NULL) {
        for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
            if (table->entries[i].dismissed_once) {
                slot = &table->entries[i];
                break;
            }
        }
    }
    if (slot == NULL) {
        slot = &table->entries[0];
    }
    bool prev_dismissed = slot->active ? slot->dismissed_once : false;
    slot->active         = true;
    slot->dismissed_once = set_dismissed ? dismissed_val : prev_dismissed;
    core_copy_str(slot->account_vid, sizeof(slot->account_vid), vid);
    slot->book           = *book;
    slot->local_rec      = *local_rec;
    slot->observed_cloud = *observed;
}

void wra_conflicts_remove(wra_conflict_table_t *table,
                          const char *account_vid,
                          const char *book_id,
                          int32_t version) {
    wra_deferred_conflict_t *d = wra_conflicts_find(table, account_vid,
                                                    book_id, version);
    if (d != NULL) {
        memset(d, 0, sizeof(*d));
    }
}

void wra_conflicts_prune_stale(
    wra_conflict_table_t *table,
    bool logged_in,
    const char *current_vid,
    bool (*get_shelf_book_version)(void *ctx, const char *book_id,
                                   int32_t *out_version),
    void *ctx) {
    if (table == NULL) {
        return;
    }
    const char *vid = (current_vid != NULL) ? current_vid : "";
    for (uint32_t i = 0u; i < WRA_MAX_DEFERRED_CONFLICTS; i++) {
        wra_deferred_conflict_t *d = &table->entries[i];
        if (!d->active) {
            continue;
        }
        bool stale = !logged_in
                  || (d->account_vid[0] != '\0'
                      && strcmp(d->account_vid, vid) != 0);
        if (!stale && get_shelf_book_version != NULL) {
            int32_t shelf_ver = 0;
            if (get_shelf_book_version(ctx, d->book.book_id, &shelf_ver)
                && shelf_ver != d->book.version) {
                stale = true;
            }
        }
        if (stale) {
            memset(d, 0, sizeof(*d));
        }
    }
}

/* -------------------------------------------------------------------------
 * 2) Session JSON & Offline Account VID Marker Helpers
 * ------------------------------------------------------------------------- */
bool wra_extract_json_str_field(const char *json, const char *key,
                                char *out, size_t out_cap) {
    if (json == NULL || key == NULL || out == NULL || out_cap == 0u) {
        return false;
    }
    out[0] = '\0';
    size_t klen = strlen(key);
    if (klen == 0u) {
        return false;
    }
    const char *p = json;
    while ((p = strstr(p, key)) != NULL) {
        if (p > json && p[-1] == '"' && p[klen] == '"') {
            const char *q = p + klen + 1u;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                q++;
            }
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                    q++;
                }
                if (*q == '"') {
                    q++;
                    size_t o = 0u;
                    while (*q != '\0' && *q != '"') {
                        if (*q == '\\' && q[1] != '\0') {
                            q++;
                        }
                        if (o + 1u < out_cap) {
                            out[o++] = *q;
                        }
                        q++;
                    }
                    if (*q == '"') {
                        out[o] = '\0';
                        return o > 0u;
                    }
                }
            }
        }
        p += klen;
    }
    return false;
}

bool wra_try_load_session_json(const char *json_path, wra_sess_probe_t *pr) {
    if (json_path == NULL || pr == NULL) {
        return false;
    }
    FILE *fp = fopen(json_path, "rb");
    if (fp == NULL) {
        return false;
    }
    size_t n = fread(pr->buf, 1u, sizeof(pr->buf) - 1u, fp);
    (void)fclose(fp);
    if (n == 0u) {
        return false;
    }
    pr->buf[n] = '\0';
    memset(&pr->sess, 0, sizeof(pr->sess));
    if (!wra_extract_json_str_field(pr->buf, "vid", pr->sess.vid,
                                    sizeof(pr->sess.vid))) {
        return false;
    }
    if (!wra_extract_json_str_field(pr->buf, "access_token",
                                    pr->sess.access_token,
                                    sizeof(pr->sess.access_token))) {
        (void)wra_extract_json_str_field(pr->buf, "accessToken",
                                         pr->sess.access_token,
                                         sizeof(pr->sess.access_token));
    }
    if (pr->sess.access_token[0] == '\0') {
        snprintf(pr->sess.access_token, sizeof(pr->sess.access_token),
                 "%s", "offline");
    }
    if (!wra_extract_json_str_field(pr->buf, "refresh_token",
                                    pr->sess.refresh_token,
                                    sizeof(pr->sess.refresh_token))) {
        (void)wra_extract_json_str_field(pr->buf, "refreshToken",
                                         pr->sess.refresh_token,
                                         sizeof(pr->sess.refresh_token));
    }
    if (!wra_extract_json_str_field(pr->buf, "user_name",
                                    pr->sess.user_name,
                                    sizeof(pr->sess.user_name))) {
        (void)wra_extract_json_str_field(pr->buf, "userName",
                                         pr->sess.user_name,
                                         sizeof(pr->sess.user_name));
    }
    return true;
}

bool wra_try_load_vid_marker(const char *vid_path, wra_sess_probe_t *pr) {
    if (vid_path == NULL || pr == NULL) {
        return false;
    }
    FILE *fp = fopen(vid_path, "rb");
    if (fp == NULL) {
        return false;
    }
    size_t n = fread(pr->buf, 1u, sizeof(pr->sess.vid) - 1u, fp);
    (void)fclose(fp);
    while (n > 0u && (pr->buf[n - 1u] == '\n'
                      || pr->buf[n - 1u] == '\r'
                      || pr->buf[n - 1u] == ' ')) {
        n--;
    }
    if (n == 0u) {
        return false;
    }
    pr->buf[n] = '\0';
    memset(&pr->sess, 0, sizeof(pr->sess));
    core_copy_str(pr->sess.vid, sizeof(pr->sess.vid), pr->buf);
    core_copy_str(pr->sess.access_token, sizeof(pr->sess.access_token), "offline");
    return true;
}

bool wra_write_vid_marker(wr_client_t *client, const char *cache_dir,
                          wra_sess_probe_t *scratch) {
    if (client == NULL || !wr_client_is_logged_in(client)
        || cache_dir == NULL || cache_dir[0] == '\0' || scratch == NULL) {
        return false;
    }
    if (wr_store_account_dir(client, scratch->path, sizeof(scratch->path)) != WR_OK) {
        return false;
    }
    (void)wr_store_ensure_dir(scratch->path);
    struct stat st;
    if (stat(scratch->path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    wr_client_get_session(client, &scratch->sess);
    if (scratch->sess.vid[0] == '\0') {
        return false;
    }
    int n = snprintf(scratch->sub_path, sizeof(scratch->sub_path),
                     "%s/.vid", scratch->path);
    if (n <= 0 || (size_t)n >= sizeof(scratch->sub_path)) {
        return false;
    }
    FILE *fp = fopen(scratch->sub_path, "wb");
    if (fp == NULL) {
        return false;
    }
    bool ok = (fprintf(fp, "%s\n", scratch->sess.vid) > 0);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok;
}

void wra_remove_vid_marker(wr_client_t *client, const char *cache_dir,
                           wra_sess_probe_t *scratch) {
    if (cache_dir == NULL || cache_dir[0] == '\0' || scratch == NULL) {
        return;
    }
    if (client != NULL
        && wr_store_account_dir(client, scratch->path, sizeof(scratch->path)) == WR_OK) {
        int n = snprintf(scratch->sub_path, sizeof(scratch->sub_path),
                         "%s/.vid", scratch->path);
        if (n > 0 && (size_t)n < sizeof(scratch->sub_path)) {
            (void)remove(scratch->sub_path);
        }
        n = snprintf(scratch->sub_path, sizeof(scratch->sub_path),
                     "%s/session.json", scratch->path);
        if (n > 0 && (size_t)n < sizeof(scratch->sub_path)) {
            (void)remove(scratch->sub_path);
        }
    }
    int rn = snprintf(scratch->sub_path, sizeof(scratch->sub_path),
                      "%s/session.json", cache_dir);
    if (rn > 0 && (size_t)rn < sizeof(scratch->sub_path)) {
        (void)remove(scratch->sub_path);
    }
    DIR *dir = opendir(cache_dir);
    if (dir != NULL) {
        struct dirent *de = NULL;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.') {
                continue;
            }
            int sn = snprintf(scratch->sub_path, sizeof(scratch->sub_path),
                              "%s/%s/.vid", cache_dir, de->d_name);
            if (sn > 0 && (size_t)sn < sizeof(scratch->sub_path)) {
                (void)remove(scratch->sub_path);
            }
            sn = snprintf(scratch->sub_path, sizeof(scratch->sub_path),
                          "%s/%s/session.json", cache_dir, de->d_name);
            if (sn > 0 && (size_t)sn < sizeof(scratch->sub_path)) {
                (void)remove(scratch->sub_path);
            }
        }
        (void)closedir(dir);
    }
}

bool wra_discover_offline_session(const char *cache_dir, wra_sess_probe_t *pr) {
    if (cache_dir == NULL || cache_dir[0] == '\0' || pr == NULL) {
        return false;
    }
    memset(pr, 0, sizeof(*pr));
    bool found = false;
    int n = snprintf(pr->path, sizeof(pr->path), "%s/session.json", cache_dir);
    if (n > 0 && (size_t)n < sizeof(pr->path)) {
        found = wra_try_load_session_json(pr->path, pr);
    }
    if (!found) {
        DIR *dir = opendir(cache_dir);
        if (dir != NULL) {
            struct dirent *de = NULL;
            while (!found && (de = readdir(dir)) != NULL) {
                if (de->d_name[0] == '.') {
                    continue;
                }
                int sn = snprintf(pr->sub_path, sizeof(pr->sub_path),
                                  "%s/%s/session.json", cache_dir, de->d_name);
                if (sn > 0 && (size_t)sn < sizeof(pr->sub_path)
                    && wra_try_load_session_json(pr->sub_path, pr)) {
                    found = true;
                    break;
                }
                sn = snprintf(pr->sub_path, sizeof(pr->sub_path),
                              "%s/%s/.vid", cache_dir, de->d_name);
                if (sn > 0 && (size_t)sn < sizeof(pr->sub_path)
                    && wra_try_load_vid_marker(pr->sub_path, pr)) {
                    found = true;
                    break;
                }
            }
            (void)closedir(dir);
        }
    }
    return found && pr->sess.vid[0] != '\0';
}

/* -------------------------------------------------------------------------
 * 3) Atomic Multi-Batch Shelf Sync & Bitmap Completeness Verifier (P0-2)
 * ------------------------------------------------------------------------- */
typedef struct {
    const wra_shelf_sync_cfg_t *cfg;
    char                      (*ids)[WR_MAX_BOOK_ID_LEN];
    size_t                      count;
    size_t                      cap;
    bool                        from_large;
    bool                        oom;
} core_id_vec_t;

typedef struct {
    const wra_shelf_sync_cfg_t *cfg;
    wr_book_t                  *items;
    size_t                      count;
    size_t                      cap;
    bool                        from_large;
    bool                        oom;
} core_book_vec_t;

typedef struct {
    core_book_vec_t *bv;
    const char     **req_ids;
    size_t           req_count;
    uint32_t         matched_mask;
    bool             unexpected_id;
} core_shelf_batch_verify_t;

typedef struct {
    core_id_vec_t             idv;
    core_book_vec_t           bv;
    const char               *batch_ptrs[WRA_SHELF_BATCH_SIZE];
    core_shelf_batch_verify_t batch_verify;
    char                      cov_key[WR_IMAGE_KEY_LEN];
    wr_book_t                 empty_book;
} core_shelf_sync_scratch_t;

static bool on_core_sync_shelf_id(const wr_shelf_id_t *item, void *raw) {
    core_id_vec_t *v = (core_id_vec_t *)raw;
    if (v == NULL || v->cfg == NULL) {
        return false;
    }
    if (core_is_aborted(v->cfg->is_aborted, v->cfg->abort_ctx)) {
        return false;
    }
    if (item == NULL || item->book_id[0] == '\0') {
        return true;
    }
    for (size_t i = 0u; i < v->count; i++) {
        if (strcmp(v->ids[i], item->book_id) == 0) {
            return true;
        }
    }
    if (v->count >= WRA_SHELF_MAX_BOOKS) {
        return false;
    }
    if (v->count >= v->cap) {
        size_t ncap = (v->cap == 0u) ? 32u : (v->cap * 2u);
        if (ncap > WRA_SHELF_MAX_BOOKS) {
            ncap = WRA_SHELF_MAX_BOOKS;
        }
        bool nlarge = false;
        char (*ni)[WR_MAX_BOOK_ID_LEN] =
            (char (*)[WR_MAX_BOOK_ID_LEN])wra_env_large_alloc(
                &v->cfg->env, ncap * WR_MAX_BOOK_ID_LEN, &nlarge);
        if (ni == NULL) {
            v->oom = true;
            return false;
        }
        if (v->count > 0u) {
            memcpy(ni, v->ids, v->count * WR_MAX_BOOK_ID_LEN);
        }
        wra_env_large_free(&v->cfg->env, v->ids, v->from_large);
        v->ids        = ni;
        v->from_large = nlarge;
        v->cap        = ncap;
    }
    core_copy_str(v->ids[v->count], WR_MAX_BOOK_ID_LEN, item->book_id);
    v->count++;
    return true;
}

static bool on_core_sync_shelf_book(const wr_book_t *book, void *raw) {
    core_shelf_batch_verify_t *ver = (core_shelf_batch_verify_t *)raw;
    if (ver == NULL || ver->bv == NULL || ver->bv->cfg == NULL) {
        return false;
    }
    core_book_vec_t *v = ver->bv;
    if (core_is_aborted(v->cfg->is_aborted, v->cfg->abort_ctx)) {
        return false;
    }
    if (book == NULL || book->book_id[0] == '\0') {
        ver->unexpected_id = true;
        return true;
    }

    size_t match_idx = ver->req_count;
    for (size_t j = 0u; j < ver->req_count; j++) {
        if (ver->req_ids[j] != NULL
            && strcmp(ver->req_ids[j], book->book_id) == 0) {
            match_idx = j;
            break;
        }
    }
    if (match_idx >= ver->req_count) {
        ver->unexpected_id = true;
        return true;
    }
    if ((ver->matched_mask & (1u << match_idx)) != 0u) {
        /* Reject duplicate book_id within the same batch */
        ver->unexpected_id = true;
        return true;
    }

    ver->matched_mask |= (1u << match_idx);

    for (size_t i = 0u; i < v->count; i++) {
        if (strcmp(v->items[i].book_id, book->book_id) == 0) {
            v->items[i] = *book;
            return true;
        }
    }
    if (v->count >= WRA_SHELF_MAX_BOOKS) {
        return false;
    }
    if (v->count >= v->cap) {
        size_t ncap = (v->cap == 0u) ? 32u : (v->cap * 2u);
        if (ncap > WRA_SHELF_MAX_BOOKS) {
            ncap = WRA_SHELF_MAX_BOOKS;
        }
        bool nlarge = false;
        wr_book_t *nb = (wr_book_t *)wra_env_large_alloc(
            &v->cfg->env, ncap * sizeof(wr_book_t), &nlarge);
        if (nb == NULL) {
            v->oom = true;
            return false;
        }
        if (v->count > 0u) {
            memcpy(nb, v->items, v->count * sizeof(wr_book_t));
        }
        wra_env_large_free(&v->cfg->env, v->items, v->from_large);
        v->items      = nb;
        v->from_large = nlarge;
        v->cap        = ncap;
    }
    v->items[v->count++] = *book;
    return true;
}

static bool on_core_cover_probe_has_bytes(const uint8_t *data, size_t len, void *raw) {
    (void)data;
    bool *has_bytes = (bool *)raw;
    if (len > 0u && has_bytes != NULL) {
        *has_bytes = true;
    }
    return false;
}

wr_err_t wra_shelf_sync_run(wr_client_t *wc, const wra_shelf_sync_cfg_t *cfg) {
    if (wc == NULL || cfg == NULL
        || cfg->env.fast_alloc.alloc == NULL
        || cfg->env.fast_alloc.free == NULL) {
        return WR_ERR_INVALID_ARG;
    }
    if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        return WR_ERR_ABORTED;
    }

    core_shelf_sync_scratch_t *sc = (core_shelf_sync_scratch_t *)wra_env_fast_alloc(
        &cfg->env, sizeof(*sc));
    if (sc == NULL) {
        return WR_ERR_NOMEM;
    }
    memset(sc, 0, sizeof(*sc));
    sc->idv.cfg = cfg;
    sc->bv.cfg  = cfg;

    int64_t synckey  = 0;
    int32_t book_cnt = 0;
    wr_err_t rc = wr_shelf_sync_ids(wc, 0, on_core_sync_shelf_id, &sc->idv,
                                    &synckey, &book_cnt);
    if (rc == WR_ERR_AUTH_EXPIRED && wr_client_is_logged_in(wc)
        && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        if (wr_auth_refresh(wc, "/shelf/sync") == WR_OK) {
            sc->idv.count = 0u;
            sc->idv.oom   = false;
            rc = wr_shelf_sync_ids(wc, 0, on_core_sync_shelf_id, &sc->idv,
                                   &synckey, &book_cnt);
        }
    }
    if (sc->idv.oom) {
        rc = WR_ERR_NOMEM;
    }

    if (rc == WR_OK && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        for (size_t off = 0u; off < sc->idv.count; off += WRA_SHELF_BATCH_SIZE) {
            if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
                rc = WR_ERR_ABORTED;
                break;
            }
            size_t batch_n = sc->idv.count - off;
            if (batch_n > WRA_SHELF_BATCH_SIZE) {
                batch_n = WRA_SHELF_BATCH_SIZE;
            }
            for (size_t j = 0u; j < batch_n; j++) {
                sc->batch_ptrs[j] = sc->idv.ids[off + j];
            }
            size_t prev_cnt = sc->bv.count;
            memset(&sc->batch_verify, 0, sizeof(sc->batch_verify));
            sc->batch_verify.bv        = &sc->bv;
            sc->batch_verify.req_ids   = sc->batch_ptrs;
            sc->batch_verify.req_count = batch_n;
            rc = wr_shelf_fetch_books(wc, sc->batch_ptrs, batch_n,
                                      on_core_sync_shelf_book, &sc->batch_verify);
            if (rc == WR_ERR_AUTH_EXPIRED && wr_client_is_logged_in(wc)
                && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
                if (wr_auth_refresh(wc, "/shelf/syncbook") == WR_OK) {
                    sc->bv.count                   = prev_cnt;
                    sc->bv.oom                     = false;
                    sc->batch_verify.matched_mask  = 0u;
                    sc->batch_verify.unexpected_id = false;
                    rc = wr_shelf_fetch_books(wc, sc->batch_ptrs, batch_n,
                                              on_core_sync_shelf_book,
                                              &sc->batch_verify);
                }
            }
            if (sc->bv.oom) {
                rc = WR_ERR_NOMEM;
            }
            if (rc == WR_OK) {
                uint32_t expected_mask = (batch_n == 32u)
                                       ? UINT32_MAX
                                       : ((1u << batch_n) - 1u);
                if (sc->batch_verify.matched_mask != expected_mask
                    || sc->batch_verify.unexpected_id) {
                    rc = WR_ERR_SERVER;
                }
            }
            if (rc != WR_OK) {
                /* Atomic snapshot guarantee: abort without touching disk! */
                break;
            }
        }
    }

    if (rc == WR_OK && sc->bv.count != sc->idv.count) {
        rc = WR_ERR_SERVER;
    }

    /* Atomic commit: persist meta.json + shelf.jsonl ONLY after ALL batches pass. */
    if (rc == WR_OK && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        void *stok = NULL;
        if (!wra_env_storage_begin(&cfg->env, &stok)) {
            rc = WR_ERR_STORAGE;
        } else {
            (void)wr_store_migrate_v2(wc);
            for (size_t i = 0u; i < sc->bv.count; i++) {
                (void)wr_store_save_book_meta(wc, &sc->bv.items[i]);
            }
            rc = wr_store_save_shelf(
                wc, (sc->bv.count > 0u) ? sc->bv.items : &sc->empty_book,
                sc->bv.count);
            wra_env_storage_end(&cfg->env, stok);
        }
    }

    /* Best-effort cover warm for up to cover_warm_max books (non-fatal). */
    if (rc == WR_OK && cfg->cover_warm_max > 0u
        && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        size_t warmed = 0u;
        for (size_t i = 0u; i < sc->bv.count && warmed < cfg->cover_warm_max; i++) {
            if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
                break;
            }
            if (sc->bv.items[i].cover[0] == '\0') {
                continue;
            }
            sc->cov_key[0] = '\0';
            if (!wr_book_cover_key(&sc->bv.items[i], sc->cov_key)) {
                continue;
            }
            bool already_cached = false;
            void *stok = NULL;
            if (wra_env_storage_begin(&cfg->env, &stok)) {
                (void)wr_image_read(wc, sc->cov_key,
                                    on_core_cover_probe_has_bytes,
                                    &already_cached);
                wra_env_storage_end(&cfg->env, stok);
            }
            if (!already_cached
                && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
                void *stok2 = NULL;
                if (wra_env_storage_begin(&cfg->env, &stok2)) {
                    (void)wr_book_cover(wc, &sc->bv.items[i], sc->cov_key);
                    wra_env_storage_end(&cfg->env, stok2);
                }
            }
            warmed++;
        }
    }

    if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        rc = WR_ERR_ABORTED;
    }

    if (rc == WR_OK) {
        if (cfg->out_synckey != NULL) {
            *cfg->out_synckey = synckey;
        }
        if (cfg->out_book_count != NULL) {
            *cfg->out_book_count = sc->bv.count;
        }
    }

    wra_env_large_free(&cfg->env, sc->bv.items, sc->bv.from_large);
    wra_env_large_free(&cfg->env, sc->idv.ids, sc->idv.from_large);
    wra_env_fast_free(&cfg->env, sc);
    return rc;
}

/* -------------------------------------------------------------------------
 * 4) Chapter Materialization & Missing-Image Repair Workflow
 * ------------------------------------------------------------------------- */
wr_err_t wra_chapter_materialize_run(wr_client_t *wc,
                                     const wra_chapter_op_cfg_t *cfg,
                                     wr_ikc_resolved_t *out_res) {
    if (out_res != NULL) {
        memset(out_res, 0, sizeof(*out_res));
    }
    if (wc == NULL || cfg == NULL || cfg->book == NULL
        || cfg->book->book_id[0] == '\0') {
        return WR_ERR_INVALID_ARG;
    }
    int32_t uid = (cfg->chapter != NULL)
                ? cfg->chapter->chapter_uid
                : (int32_t)cfg->chapter_uid;
    if (uid < 0) {
        return WR_ERR_INVALID_ARG;
    }
    if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        return WR_ERR_ABORTED;
    }

    wr_ikc_resolved_t *res = out_res;
    bool owned_res = false;
    if (res == NULL) {
        res = (wr_ikc_resolved_t *)wra_env_fast_alloc(&cfg->env, sizeof(*res));
        if (res == NULL) {
            return WR_ERR_NOMEM;
        }
        memset(res, 0, sizeof(*res));
        owned_res = true;
    }

    wr_err_t rc = WR_ERR_STORAGE;
    bool ready = false;
    wr_ikc_source_t src_kind = WR_IKC_MISSING;

    void *stok = NULL;
    if (wra_env_storage_begin(&cfg->env, &stok)) {
        rc = wr_ikb_resolve_chapter(wc, cfg->book, uid, res);
        if (rc == WR_OK) {
            src_kind = res->source;
            ready    = wr_ikc_resolved_is_ready(res);
            if (!ready && src_kind != WR_IKC_MISSING) {
                rc = wr_ikb_materialize_chapter(wc, cfg->book, uid, res);
                ready = (rc == WR_OK && wr_ikc_resolved_is_ready(res));
            }
        }
        wra_env_storage_end(&cfg->env, stok);
    }

    if (rc == WR_OK && !ready && src_kind == WR_IKC_MISSING) {
        if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
            rc = WR_ERR_ABORTED;
        } else if (!core_is_online(cfg->is_online, cfg->online_ctx)) {
            rc = WR_ERR_HTTP;
        } else if (cfg->chapter == NULL) {
            rc = WR_ERR_INVALID_ARG;
        } else {
            void *st2 = NULL;
            if (!wra_env_storage_begin(&cfg->env, &st2)) {
                rc = WR_ERR_STORAGE;
            } else {
                rc = wr_raw_chapter_save(wc, cfg->book, cfg->chapter);
                if (rc == WR_OK
                    && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
                    rc = wr_raw_chapter_unpack_to_ikc(wc, cfg->book, uid);
                }
                if (rc == WR_OK
                    && !core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
                    rc = wr_ikb_resolve_chapter(wc, cfg->book, uid, res);
                    ready = (rc == WR_OK && wr_ikc_resolved_is_ready(res));
                }
                wra_env_storage_end(&cfg->env, st2);
            }
        }
    }

    if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        rc = WR_ERR_ABORTED;
    } else if (rc == WR_OK && !ready) {
        rc = WR_ERR_STORAGE;
    }

    if (owned_res) {
        wra_env_fast_free(&cfg->env, res);
    }
    return rc;
}

wr_err_t wra_chapter_repair_images_run(wr_client_t *wc,
                                       const wra_chapter_op_cfg_t *cfg) {
    if (wc == NULL || cfg == NULL || cfg->book == NULL
        || cfg->book->book_id[0] == '\0' || cfg->chapter == NULL) {
        return WR_ERR_INVALID_ARG;
    }
    if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        return WR_ERR_ABORTED;
    }
    if (!core_is_online(cfg->is_online, cfg->online_ctx)) {
        return WR_ERR_HTTP;
    }

    wr_err_t rc = WR_ERR_STORAGE;
    void *stok = NULL;
    if (wra_env_storage_begin(&cfg->env, &stok)) {
        rc = wr_ikc_repair_missing_images(wc, cfg->book, cfg->chapter);
        wra_env_storage_end(&cfg->env, stok);
    }
    if (core_is_aborted(cfg->is_aborted, cfg->abort_ctx)) {
        return WR_ERR_ABORTED;
    }
    return rc;
}
