#include "weread_app/rd_source_weread.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#ifndef WR_WITH_IKB
#error "weread-app requires libweread built with WR_WITH_IKB enabled"
#endif

#define RD_WR_STR_EMPTY UINT32_MAX
#define RD_WR_VIEW_RING_SLOTS 4u

typedef struct {
    int32_t   chapter_uid;
    int32_t   chapter_idx;
    int32_t   level;
    int32_t   word_count;
    uint32_t  title_off;      /* offset into src->str_pool, or RD_WR_STR_EMPTY */
    uint32_t  tar_off;        /* offset into src->str_pool, or RD_WR_STR_EMPTY */
    uint32_t  text_raw_size;
    uint16_t  ikc_flags;
    uint8_t   paid;
    uint8_t   known_ready;
    ikb_err_t last_err;
} rd_wr_entry_t;

typedef struct rd_wr_handle_s {
    rd_source_weread_t    *owner;
    ikb_io_t               pal_io;
    FILE                  *stdio_fp;
    uint64_t               stdio_size;
    bool                   using_pal_fs;
    uint32_t               chapter_index;
    uint32_t               chapter_uid;
    struct rd_wr_handle_s *prev;
    struct rd_wr_handle_s *next;
} rd_wr_handle_t;

struct rd_source_weread_s {
    const ibr_pal_t    *pal;
    wr_client_t        *client;
    char                account_vid[WR_MAX_VID_LEN];
    wr_book_t           book;
    ikb_limits_t        limits;
    rd_wr_lock_fn       lock_client;
    rd_wr_lock_fn       unlock_client;
    void               *lock_ctx;

    rd_wr_entry_t      *entries;
    bool                entries_from_large;
    uint32_t            chapter_count;

    char               *str_pool;
    bool                str_pool_from_large;
    size_t              str_pool_len;
    size_t              str_pool_cap;

    rd_wr_handle_t     *open_head;
    size_t              open_count;

    ikb_err_t           last_err;
    uint32_t            last_err_uid;

    /* Heap-resident scratch buffers keep every function stack frame < 512 B */
    wr_ikc_resolved_t   scratch_res;
    wr_session_t        scratch_sess;
    wr_chapter_t        view_ring[RD_WR_VIEW_RING_SLOTS];
    uint8_t             view_ring_next;
};

static void *src_fast_alloc(const ibr_pal_t *pal, size_t sz) {
    if (pal != NULL && pal->fast_alloc.alloc != NULL) {
        return pal->fast_alloc.alloc(pal->fast_alloc.ctx, sz);
    }
    return NULL;
}

static void src_fast_free(const ibr_pal_t *pal, void *ptr) {
    if (ptr != NULL && pal != NULL && pal->fast_alloc.free != NULL) {
        pal->fast_alloc.free(pal->fast_alloc.ctx, ptr);
    }
}

static void *src_entries_alloc(const ibr_pal_t *pal, size_t sz, bool *out_large) {
    *out_large = false;
    if (pal != NULL && pal->large_alloc.alloc != NULL && pal->large_alloc.free != NULL) {
        void *p = pal->large_alloc.alloc(pal->large_alloc.ctx, sz);
        if (p != NULL) {
            *out_large = true;
            return p;
        }
    }
    return src_fast_alloc(pal, sz);
}

static void src_entries_free(const ibr_pal_t *pal, void *ptr, bool from_large) {
    if (ptr == NULL || pal == NULL) {
        return;
    }
    if (from_large && pal->large_alloc.free != NULL) {
        pal->large_alloc.free(pal->large_alloc.ctx, ptr);
    } else {
        src_fast_free(pal, ptr);
    }
}

static bool src_str_pool_add(rd_source_weread_t *src, const char *s, size_t max_len,
                             uint32_t *out_off) {
    *out_off = RD_WR_STR_EMPTY;
    if (s == NULL || s[0] == '\0') {
        return true;
    }
    size_t slen = 0u;
    while (slen + 1u < max_len && s[slen] != '\0') {
        slen++;
    }
    if (slen == 0u) {
        return true;
    }
    size_t need = slen + 1u;
    if (need > SIZE_MAX - src->str_pool_len) {
        return false;
    }
    if (src->str_pool_len + need > src->str_pool_cap) {
        size_t ncap = (src->str_pool_cap == 0u) ? 1024u : src->str_pool_cap;
        while (ncap < src->str_pool_len + need) {
            if (ncap > SIZE_MAX / 2u) {
                ncap = src->str_pool_len + need;
                break;
            }
            ncap *= 2u;
        }
        bool nlarge = false;
        char *np = (char *)src_entries_alloc(src->pal, ncap, &nlarge);
        if (np == NULL) {
            return false;
        }
        if (src->str_pool_len > 0u) {
            memcpy(np, src->str_pool, src->str_pool_len);
        }
        src_entries_free(src->pal, src->str_pool, src->str_pool_from_large);
        src->str_pool            = np;
        src->str_pool_from_large = nlarge;
        src->str_pool_cap        = ncap;
    }
    if (src->str_pool_len >= (size_t)RD_WR_STR_EMPTY) {
        return false;
    }
    *out_off = (uint32_t)src->str_pool_len;
    memcpy(src->str_pool + src->str_pool_len, s, slen);
    src->str_pool[src->str_pool_len + slen] = '\0';
    src->str_pool_len += need;
    return true;
}

static const wr_chapter_t *src_materialize_entry_view(const rd_source_weread_t *src,
                                                      const rd_wr_entry_t *e) {
    rd_source_weread_t *msrc = (rd_source_weread_t *)src;
    wr_chapter_t *slot = &msrc->view_ring[msrc->view_ring_next];
    msrc->view_ring_next = (uint8_t)((msrc->view_ring_next + 1u) % RD_WR_VIEW_RING_SLOTS);
    memset(slot, 0, sizeof(*slot));
    slot->chapter_uid = e->chapter_uid;
    slot->chapter_idx = e->chapter_idx;
    slot->level       = e->level;
    slot->word_count  = e->word_count;
    slot->paid        = (e->paid != 0u);
    if (e->title_off != RD_WR_STR_EMPTY && src->str_pool != NULL) {
        snprintf(slot->title, sizeof(slot->title), "%s", src->str_pool + e->title_off);
    }
    if (e->tar_off != RD_WR_STR_EMPTY && src->str_pool != NULL) {
        snprintf(slot->tar, sizeof(slot->tar), "%s", src->str_pool + e->tar_off);
    }
    return slot;
}

static void src_client_lock(const rd_source_weread_t *src) {
    if (src != NULL && src->lock_client != NULL) {
        src->lock_client(src->lock_ctx);
    }
}

static void src_client_unlock(const rd_source_weread_t *src) {
    if (src != NULL && src->unlock_client != NULL) {
        src->unlock_client(src->lock_ctx);
    }
}

ikb_err_t rd_source_weread_map_wr_err(wr_err_t err) {
    switch (err) {
        case WR_OK:              return IKB_OK;
        case WR_ERR_INVALID_ARG: return IKB_ERR_INVALID_ARG;
        case WR_ERR_NOMEM:       return IKB_ERR_NOMEM;
        case WR_ERR_ABORTED:     return IKB_ERR_ABORTED;
        case WR_ERR_ARCHIVE:
        case WR_ERR_JSON:        return IKB_ERR_FORMAT;
        case WR_ERR_CRYPTO:      return IKB_ERR_UNSUPPORTED;
        case WR_ERR_STORAGE:
        default:                 return IKB_ERR_IO;
    }
}

/* -------------------------------------------------------------------------
 * Per-Handle Stateless Random-Access IO Wrapper
 * ------------------------------------------------------------------------- */
static ikb_err_t handle_io_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    rd_wr_handle_t *h = (rd_wr_handle_t *)ctx;
    if (h == NULL || (n > 0u && buf == NULL)) {
        return IKB_ERR_INVALID_ARG;
    }
    if (h->using_pal_fs) {
        if (h->pal_io.read_at == NULL) {
            return IKB_ERR_IO;
        }
        return h->pal_io.read_at(h->pal_io.ctx, offset, buf, n);
    }
    if (h->stdio_fp == NULL) {
        return IKB_ERR_IO;
    }
    if (n == 0u) {
        return IKB_OK;
    }
    if (offset > h->stdio_size || (uint64_t)n > h->stdio_size - offset
        || offset > (uint64_t)LONG_MAX) {
        return IKB_ERR_FORMAT;
    }
    if (fseek(h->stdio_fp, (long)offset, SEEK_SET) != 0) {
        return IKB_ERR_IO;
    }
    size_t got = fread(buf, 1u, n, h->stdio_fp);
    if (got < n) {
        return feof(h->stdio_fp) ? IKB_ERR_FORMAT : IKB_ERR_IO;
    }
    return IKB_OK;
}

static ikb_err_t handle_io_get_size(void *ctx, uint64_t *out_size) {
    rd_wr_handle_t *h = (rd_wr_handle_t *)ctx;
    if (h == NULL || out_size == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (h->using_pal_fs) {
        if (h->pal_io.get_size == NULL) {
            return IKB_ERR_IO;
        }
        return h->pal_io.get_size(h->pal_io.ctx, out_size);
    }
    if (h->stdio_fp == NULL) {
        return IKB_ERR_IO;
    }
    *out_size = h->stdio_size;
    return IKB_OK;
}

static void close_and_free_handle(rd_source_weread_t *src, rd_wr_handle_t *h) {
    if (src == NULL || h == NULL) {
        return;
    }
    if (h->prev != NULL) {
        h->prev->next = h->next;
    } else if (src->open_head == h) {
        src->open_head = h->next;
    }
    if (h->next != NULL) {
        h->next->prev = h->prev;
    }
    if (src->open_count > 0u) {
        src->open_count--;
    }

    if (h->using_pal_fs) {
        if (src->pal != NULL && src->pal->fs.close_io != NULL && h->pal_io.ctx != NULL) {
            src->pal->fs.close_io(src->pal->fs.ctx, &h->pal_io);
        }
    } else if (h->stdio_fp != NULL) {
        (void)fclose(h->stdio_fp);
        h->stdio_fp = NULL;
    }

    src_fast_free(src->pal, h);
}

static ikb_err_t open_handle_for_path(rd_source_weread_t *src, const char *path,
                                      uint32_t chapter_index, uint32_t chapter_uid,
                                      rd_wr_handle_t **out_h) {
    *out_h = NULL;
    rd_wr_handle_t *h = (rd_wr_handle_t *)src_fast_alloc(src->pal, sizeof(*h));
    if (h == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(h, 0, sizeof(*h));
    h->owner         = src;
    h->chapter_index = chapter_index;
    h->chapter_uid   = chapter_uid;

    if (src->pal->fs.open_read != NULL) {
        ikb_err_t err = src->pal->fs.open_read(src->pal->fs.ctx, path, &h->pal_io);
        if (err != IKB_OK) {
            src_fast_free(src->pal, h);
            return err;
        }
        h->using_pal_fs = true;
    } else {
        FILE *fp = fopen(path, "rb");
        if (fp == NULL) {
            src_fast_free(src->pal, h);
            return IKB_ERR_IO;
        }
        if (fseek(fp, 0, SEEK_END) != 0) {
            (void)fclose(fp);
            src_fast_free(src->pal, h);
            return IKB_ERR_IO;
        }
        long sz = ftell(fp);
        if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
            (void)fclose(fp);
            src_fast_free(src->pal, h);
            return IKB_ERR_IO;
        }
        h->stdio_fp     = fp;
        h->stdio_size   = (uint64_t)sz;
        h->using_pal_fs = false;
    }

    h->next = src->open_head;
    if (src->open_head != NULL) {
        src->open_head->prev = h;
    }
    src->open_head = h;
    src->open_count++;
    *out_h = h;
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * `rd_source_t` VTable Implementation
 * ------------------------------------------------------------------------- */
static uint32_t wr_src_chapter_count(void *ctx) {
    const rd_source_weread_t *src = (const rd_source_weread_t *)ctx;
    return (src != NULL) ? src->chapter_count : 0u;
}

static ikb_err_t wr_src_chapter_meta(void *ctx, uint32_t index, rd_chapter_meta_t *out) {
    const rd_source_weread_t *src = (const rd_source_weread_t *)ctx;
    if (src == NULL || out == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (index >= src->chapter_count) {
        return IKB_ERR_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    const rd_wr_entry_t *e = &src->entries[index];
    out->chapter_uid = (uint32_t)e->chapter_uid;
    if (e->text_raw_size > 0u) {
        out->text_raw_size = e->text_raw_size;
    } else if (e->word_count > 0) {
        uint64_t est = (uint64_t)(uint32_t)e->word_count * 3ull;
        out->text_raw_size = (est > (uint64_t)WR_SYNC_MAX_TEXT_BYTES)
                           ? WR_SYNC_MAX_TEXT_BYTES
                           : (uint32_t)est;
    } else {
        out->text_raw_size = 0u;
    }
    out->flags   = e->ikc_flags;
    out->missing = (e->known_ready == 0u);
    return IKB_OK;
}

static void record_chapter_err(rd_source_weread_t *src, rd_wr_entry_t *e,
                               uint32_t uid, ikb_err_t err) {
    e->last_err       = err;
    src->last_err     = err;
    src->last_err_uid = uid;
}

static ikb_err_t wr_src_open_chapter(void *ctx, uint32_t index, ikc_reader_t *out_ch) {
    rd_source_weread_t *src = (rd_source_weread_t *)ctx;
    if (src == NULL || out_ch == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (index >= src->chapter_count) {
        return IKB_ERR_NOT_FOUND;
    }

    rd_wr_entry_t *e = &src->entries[index];
    int32_t uid      = e->chapter_uid;
    if (uid < 0) {
        record_chapter_err(src, e, 0u, IKB_ERR_FORMAT);
        return IKB_ERR_FORMAT;
    }

    src_client_lock(src);
    if (src->client == NULL || !wr_client_is_logged_in(src->client)) {
        src_client_unlock(src);
        return IKB_ERR_ABORTED;
    }
    wr_client_get_session(src->client, &src->scratch_sess);
    if (src->account_vid[0] != '\0'
        && strcmp(src->scratch_sess.vid, src->account_vid) != 0) {
        src_client_unlock(src);
        return IKB_ERR_ABORTED;
    }

    memset(&src->scratch_res, 0, sizeof(src->scratch_res));
    wr_err_t rc = wr_ikb_resolve_chapter(src->client, &src->book, uid, &src->scratch_res);
    if (rc != WR_OK) {
        src_client_unlock(src);
        ikb_err_t merr = rd_source_weread_map_wr_err(rc);
        record_chapter_err(src, e, (uint32_t)uid, merr);
        return merr;
    }

    if (!wr_ikc_resolved_is_ready(&src->scratch_res)) {
        src_client_unlock(src);
        e->known_ready = 0u;
        e->last_err    = IKB_OK;
        return IKB_ERR_NOT_FOUND;
    }

    uint64_t base_off   = src->scratch_res.base_offset;
    uint32_t slice_sz   = src->scratch_res.slice_size;
    uint32_t raw_sz     = src->scratch_res.text_raw_size;
    uint16_t ikc_fl     = src->scratch_res.ikc_flags;

    rd_wr_handle_t *h = NULL;
    ikb_err_t err = open_handle_for_path(src, src->scratch_res.path,
                                         index, (uint32_t)uid, &h);
    src_client_unlock(src);

    if (err != IKB_OK) {
        if (err != IKB_ERR_NOT_FOUND) {
            record_chapter_err(src, e, (uint32_t)uid, err);
        }
        return err;
    }

    ikb_io_t wio;
    memset(&wio, 0, sizeof(wio));
    wio.read_at  = handle_io_read_at;
    wio.get_size = handle_io_get_size;
    wio.ctx      = h;

    err = ikc_open_slice(out_ch, &wio, base_off, slice_sz, &src->limits);
    if (err != IKB_OK) {
        close_and_free_handle(src, h);
        memset(out_ch, 0, sizeof(*out_ch));
        if (err != IKB_ERR_NOT_FOUND) {
            record_chapter_err(src, e, (uint32_t)uid, err);
        }
        return err;
    }

    if (out_ch->hdr.chapter_uid != (uint32_t)uid) {
        close_and_free_handle(src, h);
        memset(out_ch, 0, sizeof(*out_ch));
        record_chapter_err(src, e, (uint32_t)uid, IKB_ERR_FORMAT);
        return IKB_ERR_FORMAT;
    }

    e->text_raw_size = (raw_sz > 0u) ? raw_sz : out_ch->hdr.text_raw_size;
    e->ikc_flags     = (ikc_fl != 0u) ? ikc_fl : out_ch->hdr.flags;
    e->known_ready   = 1u;
    e->last_err      = IKB_OK;
    return IKB_OK;
}

static void wr_src_close_chapter(void *ctx, uint32_t index, ikc_reader_t *ch) {
    (void)index;
    rd_source_weread_t *src = (rd_source_weread_t *)ctx;
    if (src == NULL || ch == NULL) {
        return;
    }
    rd_wr_handle_t *target = (rd_wr_handle_t *)ch->io.ctx;
    if (target != NULL) {
        for (rd_wr_handle_t *cur = src->open_head; cur != NULL; cur = cur->next) {
            if (cur == target) {
                close_and_free_handle(src, cur);
                break;
            }
        }
    }
    memset(ch, 0, sizeof(*ch));
}

/* -------------------------------------------------------------------------
 * Public Lifecycle & Diagnostics
 * ------------------------------------------------------------------------- */
ikb_err_t rd_source_weread_create(rd_source_weread_t **out_src,
                                  const rd_source_weread_cfg_t *cfg,
                                  rd_source_t *out_rd_source) {
    if (out_src != NULL) {
        *out_src = NULL;
    }
    if (out_src == NULL || cfg == NULL || out_rd_source == NULL
        || cfg->pal == NULL || cfg->client == NULL || cfg->book == NULL
        || cfg->book->book_id[0] == '\0'
        || (cfg->chapters == NULL && cfg->chapter_iter == NULL)
        || cfg->chapter_count == 0u
        || cfg->chapter_count > (uint32_t)WR_SYNC_MAX_CHAPTERS
        || cfg->pal->fast_alloc.alloc == NULL || cfg->pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    memset(out_rd_source, 0, sizeof(*out_rd_source));

    rd_source_weread_t *src = (rd_source_weread_t *)src_fast_alloc(cfg->pal, sizeof(*src));
    if (src == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(src, 0, sizeof(*src));
    src->pal = cfg->pal;

    size_t entries_bytes = (size_t)cfg->chapter_count * sizeof(rd_wr_entry_t);
    bool from_large = false;
    rd_wr_entry_t *entries = (rd_wr_entry_t *)src_entries_alloc(cfg->pal, entries_bytes, &from_large);
    if (entries == NULL) {
        src_fast_free(cfg->pal, src);
        return IKB_ERR_NOMEM;
    }
    memset(entries, 0, entries_bytes);
    src->entries            = entries;
    src->entries_from_large = from_large;

    /* Pre-size string pool modestly (~32 B/chapter) so large books avoid repeated copies */
    size_t init_pool = (size_t)cfg->chapter_count * 32u;
    if (init_pool < 1024u) {
        init_pool = 1024u;
    }
    if (init_pool > 256u * 1024u) {
        init_pool = 256u * 1024u;
    }
    bool pool_large = false;
    char *pool = (char *)src_entries_alloc(cfg->pal, init_pool, &pool_large);
    if (pool != NULL) {
        src->str_pool            = pool;
        src->str_pool_from_large = pool_large;
        src->str_pool_cap        = init_pool;
    }

    for (uint32_t i = 0u; i < cfg->chapter_count; i++) {
        const wr_chapter_t *ch = NULL;
        rd_chapter_meta_t iter_meta;
        bool has_iter_meta = false;
        if (cfg->chapters != NULL) {
            ch = &cfg->chapters[i];
        } else {
            memset(&src->view_ring[0], 0, sizeof(src->view_ring[0]));
            memset(&iter_meta, 0, sizeof(iter_meta));
            if (!cfg->chapter_iter(i, &src->view_ring[0], &iter_meta, &has_iter_meta,
                                   cfg->chapter_iter_ctx)) {
                src_entries_free(cfg->pal, src->str_pool, src->str_pool_from_large);
                src_entries_free(cfg->pal, entries, from_large);
                src_fast_free(cfg->pal, src);
                return IKB_ERR_INVALID_ARG;
            }
            ch = &src->view_ring[0];
        }
        if (ch->chapter_uid < 0) {
            src_entries_free(cfg->pal, src->str_pool, src->str_pool_from_large);
            src_entries_free(cfg->pal, entries, from_large);
            src_fast_free(cfg->pal, src);
            return IKB_ERR_INVALID_ARG;
        }
        entries[i].chapter_uid = ch->chapter_uid;
        entries[i].chapter_idx = ch->chapter_idx;
        entries[i].level       = ch->level;
        entries[i].word_count  = ch->word_count;
        entries[i].paid        = ch->paid ? 1u : 0u;
        entries[i].title_off   = RD_WR_STR_EMPTY;
        entries[i].tar_off     = RD_WR_STR_EMPTY;
        entries[i].last_err    = IKB_OK;

        if (!src_str_pool_add(src, ch->title, sizeof(ch->title), &entries[i].title_off)
            || !src_str_pool_add(src, ch->tar, sizeof(ch->tar), &entries[i].tar_off)) {
            src_entries_free(cfg->pal, src->str_pool, src->str_pool_from_large);
            src_entries_free(cfg->pal, entries, from_large);
            src_fast_free(cfg->pal, src);
            return IKB_ERR_NOMEM;
        }

        if (cfg->initial_metas != NULL) {
            entries[i].text_raw_size = cfg->initial_metas[i].text_raw_size;
            entries[i].ikc_flags     = cfg->initial_metas[i].flags;
            entries[i].known_ready   = cfg->initial_metas[i].missing ? 0u : 1u;
        } else if (has_iter_meta) {
            entries[i].text_raw_size = iter_meta.text_raw_size;
            entries[i].ikc_flags     = iter_meta.flags;
            entries[i].known_ready   = iter_meta.missing ? 0u : 1u;
        }
    }

    src->client             = cfg->client;
    src->book               = *cfg->book;
    src->lock_client        = cfg->lock_client;
    src->unlock_client      = cfg->unlock_client;
    src->lock_ctx           = cfg->lock_ctx;
    src->chapter_count      = cfg->chapter_count;
    src->last_err           = IKB_OK;

    if (cfg->book->format == WR_FORMAT_UNKNOWN) {
        if (cfg->book->format_str[0] == 't' || cfg->book->format_str[0] == 'T') {
            src->book.format = WR_FORMAT_TXT;
        } else {
            src->book.format = WR_FORMAT_EPUB;
        }
    }

    if (cfg->account_vid != NULL && cfg->account_vid[0] != '\0') {
        snprintf(src->account_vid, sizeof(src->account_vid), "%s", cfg->account_vid);
    } else {
        src_client_lock(src);
        wr_client_get_session(cfg->client, &src->scratch_sess);
        src_client_unlock(src);
        snprintf(src->account_vid, sizeof(src->account_vid), "%s", src->scratch_sess.vid);
    }

    if (cfg->limits != NULL) {
        src->limits = *cfg->limits;
    } else {
        ikb_limits_default(&src->limits);
    }

    out_rd_source->chapter_count = wr_src_chapter_count;
    out_rd_source->chapter_meta  = wr_src_chapter_meta;
    out_rd_source->open_chapter  = wr_src_open_chapter;
    out_rd_source->close_chapter = wr_src_close_chapter;
    out_rd_source->ctx           = src;

    *out_src = src;
    return IKB_OK;
}

void rd_source_weread_destroy(rd_source_weread_t *src) {
    if (src == NULL) {
        return;
    }
    while (src->open_head != NULL) {
        close_and_free_handle(src, src->open_head);
    }
    const ibr_pal_t *pal = src->pal;
    src_entries_free(pal, src->str_pool, src->str_pool_from_large);
    src_entries_free(pal, src->entries, src->entries_from_large);
    src_fast_free(pal, src);
}

void rd_source_weread_detach_client(rd_source_weread_t *src) {
    if (src == NULL) {
        return;
    }
    src_client_lock(src);
    src->client = NULL;
    src_client_unlock(src);
}

uint32_t rd_source_weread_count(const rd_source_weread_t *src) {
    return (src != NULL) ? src->chapter_count : 0u;
}

const wr_book_t *rd_source_weread_book(const rd_source_weread_t *src) {
    return (src != NULL) ? &src->book : NULL;
}

const char *rd_source_weread_account_vid(const rd_source_weread_t *src) {
    return (src != NULL) ? src->account_vid : "";
}

const wr_chapter_t *rd_source_weread_chapter_at(const rd_source_weread_t *src,
                                                uint32_t index) {
    if (src == NULL || index >= src->chapter_count) {
        return NULL;
    }
    return src_materialize_entry_view(src, &src->entries[index]);
}

const wr_chapter_t *rd_source_weread_find_uid(const rd_source_weread_t *src,
                                              uint32_t chapter_uid,
                                              uint32_t *out_index) {
    if (src == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < src->chapter_count; i++) {
        if ((uint32_t)src->entries[i].chapter_uid == chapter_uid) {
            if (out_index != NULL) {
                *out_index = i;
            }
            return src_materialize_entry_view(src, &src->entries[i]);
        }
    }
    return NULL;
}

ikb_err_t rd_source_weread_chapter_error(const rd_source_weread_t *src,
                                         uint32_t chapter_uid) {
    if (src == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < src->chapter_count; i++) {
        if ((uint32_t)src->entries[i].chapter_uid == chapter_uid) {
            return src->entries[i].last_err;
        }
    }
    return IKB_OK;
}

void rd_source_weread_set_chapter_error(rd_source_weread_t *src,
                                        uint32_t chapter_uid,
                                        ikb_err_t err) {
    if (src == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < src->chapter_count; i++) {
        if ((uint32_t)src->entries[i].chapter_uid == chapter_uid) {
            src->entries[i].last_err = err;
        }
    }
    if (err != IKB_OK) {
        src->last_err     = err;
        src->last_err_uid = chapter_uid;
    } else if (src->last_err_uid == chapter_uid) {
        src->last_err     = IKB_OK;
        src->last_err_uid = 0u;
    }
}

void rd_source_weread_clear_chapter_error(rd_source_weread_t *src,
                                          uint32_t chapter_uid) {
    if (src == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < src->chapter_count; i++) {
        if ((uint32_t)src->entries[i].chapter_uid == chapter_uid) {
            src->entries[i].last_err = IKB_OK;
        }
    }
    if (src->last_err_uid == chapter_uid) {
        src->last_err     = IKB_OK;
        src->last_err_uid = 0u;
    }
}

void rd_source_weread_mark_ready(rd_source_weread_t *src,
                                 uint32_t chapter_uid) {
    if (src == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < src->chapter_count; i++) {
        if ((uint32_t)src->entries[i].chapter_uid == chapter_uid) {
            src->entries[i].known_ready = 1u;
            src->entries[i].last_err    = IKB_OK;
        }
    }
    if (src->last_err_uid == chapter_uid) {
        src->last_err     = IKB_OK;
        src->last_err_uid = 0u;
    }
}

ikb_err_t rd_source_weread_last_error(const rd_source_weread_t *src,
                                      uint32_t *out_chapter_uid) {
    if (src == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (out_chapter_uid != NULL) {
        *out_chapter_uid = src->last_err_uid;
    }
    return src->last_err;
}

size_t rd_source_weread_open_handle_count(const rd_source_weread_t *src) {
    return (src != NULL) ? src->open_count : 0u;
}
