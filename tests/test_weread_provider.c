#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ibr_pal/ibr_pal_posix.h"
#include "ibr_ui/ibr_plugin.h"
#include "ibr_ui/ibr_shell.h"
#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_codec.h"
#include "ikb_stdio.h"
#include "weread_app/rd_source_weread.h"
#include "weread_app/weread_provider.h"

/* External crypto helpers in libweread used ONLY to construct realistic
 * encrypted commercial `.wrz` fixtures for Decision D3 offline testing. */
extern size_t  wr_aes128_cbc_encrypt_pkcs7(const uint8_t key[16],
                                           const uint8_t iv[16],
                                           const uint8_t *in,
                                           size_t in_len,
                                           uint8_t *out,
                                           size_t out_cap);

typedef struct {
    uint32_t keys[3];
} test_zipcrypto_t;

extern void    wr_zipcrypto_init(test_zipcrypto_t *z, const uint8_t *pwd, size_t pwd_len);
extern uint8_t wr_zipcrypto_encrypt_byte(test_zipcrypto_t *z, uint8_t plain_byte);

static int g_tests_run    = 0;
static int g_tests_failed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int _before = g_tests_failed; \
    g_tests_run++; \
    fn(); \
    if (g_tests_failed == _before) { \
        printf("  [PASS] %s\n", #fn); \
    } else { \
        printf("  [FAIL] %s\n", #fn); \
    } \
} while (0)

/* -------------------------------------------------------------------------
 * Filesystem & Hash Test Helpers
 * ------------------------------------------------------------------------- */
static bool file_exists_reg(const char *path) {
    struct stat sb;
    return stat(path, &sb) == 0 && S_ISREG(sb.st_mode);
}

static bool write_raw_file(const char *path, const void *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return false;
    }
    bool ok = (len == 0u) || (fwrite(data, 1u, len, fp) == len);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok;
}

static uint8_t *read_raw_file(const char *path, size_t *out_len) {
    *out_len = 0u;
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        (void)fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        (void)fclose(fp);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf == NULL) {
        (void)fclose(fp);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1u, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        (void)fclose(fp);
        return NULL;
    }
    buf[sz] = 0u;
    (void)fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static void rm_rf(const char *path) {
    struct stat sb;
    if (lstat(path, &sb) != 0) {
        return;
    }
    if (!S_ISDIR(sb.st_mode) || S_ISLNK(sb.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (dir != NULL) {
        struct dirent *de = NULL;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            rm_rf(child);
        }
        (void)closedir(dir);
    }
    (void)rmdir(path);
}

static void make_temp_dir(const char *tag, char *out, size_t cap) {
    snprintf(out, cap, "/tmp/wra_test_%s_%ld", tag, (long)getpid());
    rm_rf(out);
    (void)mkdir(out, 0755);
}

static uint64_t fnv1a_bytes(const uint8_t *data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* -------------------------------------------------------------------------
 * Valid Decodable 24x24 Grayscale PNG Builder (RFC 2083 + stb_image + wr_image)
 * ------------------------------------------------------------------------- */
typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} byte_vec_t;

static void bv_append(byte_vec_t *v, const void *src, size_t n) {
    if (n == 0u) {
        return;
    }
    if (v->len + n > v->cap) {
        size_t ncap = (v->cap == 0u) ? 1024u : (v->cap * 2u);
        while (ncap < v->len + n) {
            ncap *= 2u;
        }
        uint8_t *nb = (uint8_t *)realloc(v->data, ncap);
        if (nb == NULL) {
            abort();
        }
        v->data = nb;
        v->cap  = ncap;
    }
    memcpy(v->data + v->len, src, n);
    v->len += n;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void append_png_chunk(byte_vec_t *png, const char type4[4],
                             const uint8_t *payload, uint32_t len) {
    uint8_t len_be[4];
    put_be32(len_be, len);
    bv_append(png, len_be, 4u);
    bv_append(png, type4, 4u);
    if (len > 0u && payload != NULL) {
        bv_append(png, payload, len);
    }
    uint32_t crc = ikb_crc32_update(0u, type4, 4u);
    if (len > 0u && payload != NULL) {
        crc = ikb_crc32_update(crc, payload, len);
    }
    uint8_t crc_be[4];
    put_be32(crc_be, crc);
    bv_append(png, crc_be, 4u);
}

static void build_valid_gray_png(byte_vec_t *out_png, uint8_t seed_bias) {
    memset(out_png, 0, sizeof(*out_png));
    static const uint8_t k_sig[8] = { 137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u };
    bv_append(out_png, k_sig, 8u);

    uint8_t ihdr[13];
    memset(ihdr, 0, sizeof(ihdr));
    put_be32(ihdr + 0u, 24u); /* width = 24 */
    put_be32(ihdr + 4u, 24u); /* height = 24 */
    ihdr[8] = 8u;             /* 8-bit grayscale */
    ihdr[9] = 0u;             /* color_type = 0 */
    append_png_chunk(out_png, "IHDR", ihdr, 13u);

    /* 24 rows * (1 filter byte + 24 pixels) = 600 raw bytes */
    uint8_t raw[600];
    size_t rp = 0u;
    for (uint32_t y = 0u; y < 24u; y++) {
        raw[rp++] = 0u; /* filter None */
        for (uint32_t x = 0u; x < 24u; x++) {
            uint8_t cell = (uint8_t)((((x / 3u) ^ (y / 3u)) & 1u) ? 0x20u : 0xDFu);
            raw[rp++] = (uint8_t)(cell ^ (seed_bias & 0x1Fu));
        }
    }

    /* Zlib wrapper with uncompressed final DEFLATE block + Adler-32 */
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    for (size_t i = 0u; i < sizeof(raw); i++) {
        s1 = (s1 + raw[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    uint32_t adler = (s2 << 16) | s1;

    byte_vec_t zdat;
    memset(&zdat, 0, sizeof(zdat));
    uint8_t zhdr[7];
    zhdr[0] = 0x78u;
    zhdr[1] = 0x01u;
    zhdr[2] = 0x01u; /* BFINAL=1, BTYPE=00 (stored) */
    put_le16(zhdr + 3u, (uint16_t)sizeof(raw));
    put_le16(zhdr + 5u, (uint16_t)(~((uint16_t)sizeof(raw))));
    bv_append(&zdat, zhdr, sizeof(zhdr));
    bv_append(&zdat, raw, sizeof(raw));
    uint8_t ad_be[4];
    put_be32(ad_be, adler);
    bv_append(&zdat, ad_be, 4u);

    append_png_chunk(out_png, "IDAT", zdat.data, (uint32_t)zdat.len);
    free(zdat.data);
    append_png_chunk(out_png, "IEND", NULL, 0u);
}

/* -------------------------------------------------------------------------
 * Mock WeRead Archive & Offline Cache Fixture Builder (Zero Real Network!)
 * ------------------------------------------------------------------------- */
static void b64_encode_small(const uint8_t *in, size_t len, char *out) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0u;
    for (size_t i = 0u; i < len; i += 3u) {
        uint32_t v = ((uint32_t)in[i] << 16)
                   | ((i + 1u < len) ? ((uint32_t)in[i + 1u] << 8) : 0u)
                   | ((i + 2u < len) ? (uint32_t)in[i + 2u] : 0u);
        out[o++] = tab[(v >> 18) & 0x3Fu];
        out[o++] = tab[(v >> 12) & 0x3Fu];
        out[o++] = (i + 1u < len) ? tab[(v >> 6) & 0x3Fu] : '=';
        out[o++] = (i + 2u < len) ? tab[v & 0x3Fu] : '=';
    }
    out[o] = '\0';
}

static void make_encryptkey_b64(const char *vid, const char *pwd, char out_b64[128]) {
    uint8_t key_iv[32];
    size_t vlen = strlen(vid);
    for (size_t i = 0u; i < 32u; i++) {
        key_iv[i] = (uint8_t)vid[i % vlen];
    }
    uint8_t ct[64];
    size_t ct_len = wr_aes128_cbc_encrypt_pkcs7(key_iv, key_iv + 16u,
                                                (const uint8_t *)pwd, strlen(pwd),
                                                ct, sizeof(ct));
    b64_encode_small(ct, ct_len, out_b64);
}

static void append_store_zip_entry(byte_vec_t *zip, const char *name,
                                   const uint8_t *plain, size_t plain_len,
                                   const char *pwd) {
    uint32_t crc = ikb_crc32(plain, plain_len);
    bool enc = (pwd != NULL && pwd[0] != '\0');
    uint16_t flags = (uint16_t)(enc ? 1u : 0u);
    uint32_t comp_sz = (uint32_t)(plain_len + (enc ? 12u : 0u));

    uint8_t lfh[30];
    memset(lfh, 0, sizeof(lfh));
    put_le32(lfh + 0u,  0x04034B50u);
    put_le16(lfh + 4u,  20u);
    put_le16(lfh + 6u,  flags);
    put_le16(lfh + 8u,  0u); /* STORE */
    put_le32(lfh + 14u, crc);
    put_le32(lfh + 18u, comp_sz);
    put_le32(lfh + 22u, (uint32_t)plain_len);
    put_le16(lfh + 26u, (uint16_t)strlen(name));

    bv_append(zip, lfh, sizeof(lfh));
    bv_append(zip, name, strlen(name));

    if (enc) {
        test_zipcrypto_t zc;
        wr_zipcrypto_init(&zc, (const uint8_t *)pwd, strlen(pwd));
        uint8_t hdr12[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, (uint8_t)(crc >> 24) };
        for (int i = 0; i < 12; i++) {
            uint8_t c = wr_zipcrypto_encrypt_byte(&zc, hdr12[i]);
            bv_append(zip, &c, 1u);
        }
        for (size_t i = 0u; i < plain_len; i++) {
            uint8_t c = wr_zipcrypto_encrypt_byte(&zc, plain[i]);
            bv_append(zip, &c, 1u);
        }
    } else {
        bv_append(zip, plain, plain_len);
    }
}

static char *build_rich_xhtml(const char *book_tag, int uid, uint32_t para_count,
                              bool include_remote_img) {
    byte_vec_t xh;
    memset(&xh, 0, sizeof(xh));
    char hdr[320];
    snprintf(hdr, sizeof(hdr),
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<html><body>"
             "<h1>%s 第 %d 章 · 墨水屏排版测试</h1>"
             "<p>%s Lead paragraph UID=%d with inline icon "
             "<img class=\"s-pic\" src=\"../images/fig.png\" alt=\"内联图标\"/> "
             "and footnote<img class=\"qqreader-footnote\" alt=\"%s 脚注说明文本\"/>。</p>",
             book_tag, uid, book_tag, uid, book_tag);
    bv_append(&xh, hdr, strlen(hdr));

    if (include_remote_img) {
        const char *rem = "<img src=\"https://res.weread.qq.com/wrepub/remote_repair.png\" alt=\"待补齐插图\"/>";
        bv_append(&xh, rem, strlen(rem));
    } else {
        const char *blk = "<img src=\"../images/fig.png\" alt=\"章节插图\"/>";
        bv_append(&xh, blk, strlen(blk));
    }

    for (uint32_t i = 0u; i < para_count; i++) {
        char p[256];
        snprintf(p, sizeof(p),
                 "<p>%s-UID%d-P%03u 微信读书跨平台墨水屏引擎混合排版段落，"
                 "验证字号缩放后的 UTF-8 字节锚点不漂移与双入口像素级完全一致。</p>",
                 book_tag, uid, (unsigned)i);
        bv_append(&xh, p, strlen(p));
    }

    const char *tail = "</body></html>";
    bv_append(&xh, tail, strlen(tail) + 1u);
    return (char *)xh.data;
}

typedef struct {
    byte_vec_t png_a;
    byte_vec_t png_b;
    bool       allow_remote_img;
} fixture_http_t;

static int64_t fix_now_ms(void *ctx) {
    (void)ctx;
    return 1735600000000LL;
}

static void fix_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0u; i < len; i++) {
        out[i] = (uint8_t)(0x33u + i);
    }
}

static wr_err_t fix_http_req(void *ctx, const wr_http_req_t *req,
                             wr_http_on_header_cb on_hdr,
                             wr_http_on_body_cb on_body,
                             void *cb_ctx,
                             wr_http_resp_t *resp) {
    fixture_http_t *fh = (fixture_http_t *)ctx;
    resp->status_code  = 200;

    if (strstr(req->url, "https://static.reader.qq.com/cover_a.png") != NULL) {
        (void)on_body(fh->png_a.data, fh->png_a.len, cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "https://static.reader.qq.com/cover_b.png") != NULL) {
        (void)on_body(fh->png_b.data, fh->png_b.len, cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "https://res.weread.qq.com/wrepub/remote_repair.png") != NULL) {
        if (!fh->allow_remote_img) {
            resp->status_code = 503;
            return WR_OK;
        }
        (void)on_body(fh->png_a.data, fh->png_a.len, cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/chapterdownload") != NULL) {
        bool is_book_a = (strstr(req->url, "bookId=BOOK_A") != NULL);
        int uid = 101;
        if (strstr(req->url, "chapters=102") != NULL) {
            uid = 102;
        } else if (strstr(req->url, "chapters=103") != NULL) {
            uid = 103;
        }

        const char *btag = is_book_a ? "BookA_Alpha" : "BookB_Bravo";
        bool remote_img  = (is_book_a && uid == 103);
        char *xhtml      = build_rich_xhtml(btag, uid, 48u, remote_img);

        /* BookA is encrypted commercial (.wrz has encryptKey -> D3 forbids export);
         * BookB is unencrypted clear (.wrz has no encryptKey -> D3 allows export). */
        const char *pwd = is_book_a ? "wra_book_a_zip_key" : NULL;
        if (pwd != NULL && on_hdr != NULL) {
            char ek[128];
            make_encryptkey_b64("77001", pwd, ek);
            on_hdr("encryptkey", ek, cb_ctx);
        }

        const byte_vec_t *fig = is_book_a ? &fh->png_a : &fh->png_b;
        byte_vec_t zip;
        memset(&zip, 0, sizeof(zip));
        append_store_zip_entry(&zip, "OEBPS/images/fig.png", fig->data, fig->len, pwd);
        append_store_zip_entry(&zip, "OEBPS/Text/ch.xhtml",
                               (const uint8_t *)xhtml, strlen(xhtml), pwd);
        (void)on_body(zip.data, zip.len, cb_ctx);

        free(zip.data);
        free(xhtml);
        return WR_OK;
    }

    resp->status_code = 404;
    return WR_OK;
}

/* Populate offline v2 cache_dir for account "77001":
 *   - BookA ("BOOK_A", v1, encrypted):
 *       uid=101 -> ready .ikc (+ .wrz)
 *       uid=102 -> pending .wrz ONLY (no .ikc yet!)
 *       uid=103 -> ready .ikc with IKC_FLAG_HAS_MISSING_IMAGES, while
 *                  remote_repair.png is then warmed into cache/img/ so
 *                  offline/local repair succeeds with zero external sockets!
 *   - BookB ("BOOK_B", v1, clear unencrypted, SAME chapter_uids 101 & 102!):
 *       uid=101 -> ready .ikc (+ clear .wrz)
 *       uid=102 -> ready .ikc (+ clear .wrz)
 */
static bool populate_offline_weread_fixture(const char *cache_dir) {
    fixture_http_t fh;
    memset(&fh, 0, sizeof(fh));
    build_valid_gray_png(&fh.png_a, 0x05u);
    build_valid_gray_png(&fh.png_b, 0x17u);
    fh.allow_remote_img = false;

    wr_hal_t hal;
    memset(&hal, 0, sizeof(hal));
    hal.ctx          = &fh;
    hal.http_request = fix_http_req;
    hal.now_ms       = fix_now_ms;
    hal.random_bytes = fix_random;

    wr_client_t *c = wr_client_create(&hal, NULL);
    if (c == NULL) {
        free(fh.png_a.data);
        free(fh.png_b.data);
        return false;
    }

    wr_session_t sess;
    memset(&sess, 0, sizeof(sess));
    snprintf(sess.vid, sizeof(sess.vid), "%s", "77001");
    snprintf(sess.access_token, sizeof(sess.access_token), "%s", "offline_test_token");
    snprintf(sess.refresh_token, sizeof(sess.refresh_token), "%s", "offline_refresh_token");
    snprintf(sess.user_name, sizeof(sess.user_name), "%s", "OfflineTester");

    bool ok = (wr_client_set_session(c, &sess) == WR_OK)
           && (wr_client_set_cache_dir(c, cache_dir) == WR_OK);

    wr_book_t books[2];
    memset(books, 0, sizeof(books));

    snprintf(books[0].book_id, sizeof(books[0].book_id), "%s", "BOOK_A");
    snprintf(books[0].title, sizeof(books[0].title), "%s", "甲书 · 加密商业测试");
    snprintf(books[0].author, sizeof(books[0].author), "%s", "作者甲");
    snprintf(books[0].format_str, sizeof(books[0].format_str), "%s", "epub");
    books[0].format       = WR_FORMAT_EPUB;
    books[0].version      = 1;
    books[0].chapter_size = 3;
    snprintf(books[0].cover, sizeof(books[0].cover), "%s", "https://static.reader.qq.com/cover_a.png");

    snprintf(books[1].book_id, sizeof(books[1].book_id), "%s", "BOOK_B");
    snprintf(books[1].title, sizeof(books[1].title), "%s", "乙书 · 同UID明文测试");
    snprintf(books[1].author, sizeof(books[1].author), "%s", "作者乙");
    snprintf(books[1].format_str, sizeof(books[1].format_str), "%s", "epub");
    books[1].format       = WR_FORMAT_EPUB;
    books[1].version      = 1;
    books[1].chapter_size = 2;
    snprintf(books[1].cover, sizeof(books[1].cover), "%s", "https://static.reader.qq.com/cover_b.png");

    wr_chapter_t cat_a[3];
    memset(cat_a, 0, sizeof(cat_a));
    cat_a[0].chapter_uid = 101; cat_a[0].chapter_idx = 1; cat_a[0].level = 1;
    snprintf(cat_a[0].title, sizeof(cat_a[0].title), "%s", "第一章 就绪章节");
    cat_a[1].chapter_uid = 102; cat_a[1].chapter_idx = 2; cat_a[1].level = 2;
    snprintf(cat_a[1].title, sizeof(cat_a[1].title), "%s", "第二章 待展开章节");
    cat_a[2].chapter_uid = 103; cat_a[2].chapter_idx = 3; cat_a[2].level = 2;
    snprintf(cat_a[2].title, sizeof(cat_a[2].title), "%s", "第三章 缺图修复章节");

    wr_chapter_t cat_b[2];
    memset(cat_b, 0, sizeof(cat_b));
    cat_b[0].chapter_uid = 101; cat_b[0].chapter_idx = 1; cat_b[0].level = 1;
    snprintf(cat_b[0].title, sizeof(cat_b[0].title), "%s", "乙书第一章 UID101");
    cat_b[1].chapter_uid = 102; cat_b[1].chapter_idx = 2; cat_b[1].level = 1;
    snprintf(cat_b[1].title, sizeof(cat_b[1].title), "%s", "乙书第二章 UID102");

    char cov_key[WR_IMAGE_KEY_LEN];
    ok = ok && (wr_book_cover(c, &books[0], cov_key) == WR_OK);
    ok = ok && (wr_book_cover(c, &books[1], cov_key) == WR_OK);
    ok = ok && (wr_store_save_shelf(c, books, 2u) == WR_OK);
    ok = ok && (wr_store_save_catalog(c, &books[0], cat_a, 3u) == WR_OK);
    ok = ok && (wr_store_save_catalog(c, &books[1], cat_b, 2u) == WR_OK);

    /* BookA: save 101, 102, 103 .wrz; unpack 101 (ready) & 103 (missing image); leave 102 as .wrz! */
    ok = ok && (wr_raw_chapter_save(c, &books[0], &cat_a[0]) == WR_OK);
    ok = ok && (wr_raw_chapter_unpack_to_ikc(c, &books[0], 101) == WR_OK);
    ok = ok && (wr_raw_chapter_save(c, &books[0], &cat_a[1]) == WR_OK);

    /* Save 103 while remote_repair.png returns 503 -> unpacks .ikc with HAS_MISSING_IMAGES */
    fh.allow_remote_img = false;
    ok = ok && (wr_raw_chapter_save(c, &books[0], &cat_a[2]) == WR_OK);
    ok = ok && (wr_raw_chapter_unpack_to_ikc(c, &books[0], 103) == WR_OK);

    char ikc_103_missing[640];
    char ikc_103_bak_copy[660];
    ok = ok && (wr_ikc_chapter_path(c, &books[0], 103, ikc_103_missing, sizeof(ikc_103_missing)) == WR_OK);
    snprintf(ikc_103_bak_copy, sizeof(ikc_103_bak_copy), "%s/103_missing_snapshot.bin", cache_dir);
    size_t snap_len = 0u;
    uint8_t *snap_bytes = ok ? read_raw_file(ikc_103_missing, &snap_len) : NULL;
    ok = ok && (snap_bytes != NULL && write_raw_file(ikc_103_bak_copy, snap_bytes, snap_len));
    free(snap_bytes);

    /* Now warm remote_repair.png into cache/img/ via mock HTTP, then restore the
     * HAS_MISSING_IMAGES .ikc snapshot so runtime repair needs ZERO HTTP calls! */
    fh.allow_remote_img = true;
    ok = ok && (wr_ikc_repair_missing_images(c, &books[0], &cat_a[2]) == WR_OK);
    snap_bytes = ok ? read_raw_file(ikc_103_bak_copy, &snap_len) : NULL;
    ok = ok && (snap_bytes != NULL && write_raw_file(ikc_103_missing, snap_bytes, snap_len));
    free(snap_bytes);
    (void)unlink(ikc_103_bak_copy);

    wr_ikc_resolved_t r103;
    ok = ok && (wr_ikb_resolve_chapter(c, &books[0], 103, &r103) == WR_OK);
    ok = ok && ((r103.ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);

    /* BookB: save & unpack both 101 and 102 (clear .wrz + ready .ikc) */
    ok = ok && (wr_raw_chapter_save(c, &books[1], &cat_b[0]) == WR_OK);
    ok = ok && (wr_raw_chapter_unpack_to_ikc(c, &books[1], 101) == WR_OK);
    ok = ok && (wr_raw_chapter_save(c, &books[1], &cat_b[1]) == WR_OK);
    ok = ok && (wr_raw_chapter_unpack_to_ikc(c, &books[1], 102) == WR_OK);

    /* Write session.json in cache_dir so both static and dlopen plugin entries
     * auto-restore account 77001 with ZERO non-VTable setup calls! */
    char sjson_path[640];
    snprintf(sjson_path, sizeof(sjson_path), "%s/session.json", cache_dir);
    const char *sjson =
        "{\"vid\":\"77001\",\"access_token\":\"offline_test_token\","
        "\"refresh_token\":\"offline_refresh_token\",\"user_name\":\"OfflineTester\"}\n";
    ok = ok && write_raw_file(sjson_path, sjson, strlen(sjson));

    wr_client_destroy(c);
    free(fh.png_a.data);
    free(fh.png_b.data);
    return ok;
}

static wr_client_t *open_inspector_client(const char *cache_dir, wr_hal_t *out_hal) {
    memset(out_hal, 0, sizeof(*out_hal));
    out_hal->http_request = fix_http_req;
    out_hal->now_ms       = fix_now_ms;
    out_hal->random_bytes = fix_random;
    wr_client_t *c = wr_client_create(out_hal, NULL);
    if (c == NULL) {
        return NULL;
    }
    wr_session_t sess;
    memset(&sess, 0, sizeof(sess));
    snprintf(sess.vid, sizeof(sess.vid), "%s", "77001");
    snprintf(sess.access_token, sizeof(sess.access_token), "%s", "offline_test_token");
    if (wr_client_set_session(c, &sess) != WR_OK
        || wr_client_set_cache_dir(c, cache_dir) != WR_OK) {
        wr_client_destroy(c);
        return NULL;
    }
    return c;
}

/* -------------------------------------------------------------------------
 * UI Navigation Helper: Select Shelf Row Matching Title Substring via Keys
 * ------------------------------------------------------------------------- */
static bool shell_select_list_item_matching(ibr_shell_t *shell,
                                            const ibr_provider_t *prov,
                                            void *pctx,
                                            const char *title_substr) {
    ibr_view_desc_t vd;
    if (prov->describe_view(pctx, &vd) != IKB_OK || vd.kind != IBR_VIEW_LIST
        || vd.list.get_item == NULL || vd.list.item_count == 0u) {
        return false;
    }

    uint32_t target_idx = UINT32_MAX;
    for (uint32_t i = 0u; i < vd.list.item_count; i++) {
        ibr_list_item_t item;
        if (vd.list.get_item(pctx, i, &item) && item.title != NULL
            && strstr(item.title, title_substr) != NULL) {
            target_idx = i;
            break;
        }
    }
    if (target_idx == UINT32_MAX) {
        return false;
    }

    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_KEY;

    /* Move list cursor to 0 first, then advance target_idx times, then SELECT */
    ev.key = IBR_KEY_PREV;
    for (uint32_t i = 0u; i < vd.list.item_count; i++) {
        if (ibr_shell_handle_event(shell, &ev, NULL) != IKB_OK) {
            return false;
        }
    }
    ev.key = IBR_KEY_NEXT;
    for (uint32_t i = 0u; i < target_idx; i++) {
        if (ibr_shell_handle_event(shell, &ev, NULL) != IKB_OK) {
            return false;
        }
    }
    ev.key = IBR_KEY_SELECT;
    return ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK;
}

/* -------------------------------------------------------------------------
 * Test 0: Empty-Cache Auth Modal, Network Delegation & Corrupt File Guard
 * ------------------------------------------------------------------------- */
static void on_net_settings_hook(void *ctx) {
    int *cnt = (int *)ctx;
    (*cnt)++;
}

static void test_auth_modal_and_corrupt_file_non_looping(void) {
    int net_called = 0;
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online           = false;
    pcfg.on_open_network_settings = on_net_settings_hook;
    pcfg.on_net_ctx               = &net_called;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    const ibr_provider_t *prov = weread_provider_get();
    CHECK(prov != NULL && strcmp(prov->id, "weread") == 0);
    CHECK(prov->api_version == IBR_PROVIDER_API_V2);
    CHECK(prov->struct_size == (uint32_t)sizeof(ibr_provider_t));
    CHECK(prov->prepare_shutdown != NULL);

    /* ABI V2 host validation BEFORE copying *host */
    void *ctx = NULL;
    CHECK(prov->init(&ctx, NULL) == IKB_ERR_UNSUPPORTED && ctx == NULL);

    ibr_host_t bad_host;
    memset(&bad_host, 0, sizeof(bad_host));
    bad_host.api_version = IBR_PROVIDER_API_V1;
    bad_host.struct_size = (uint32_t)sizeof(ibr_host_t);
    bad_host.pal         = &pal;
    CHECK(prov->init(&ctx, &bad_host) == IKB_ERR_UNSUPPORTED && ctx == NULL);

    bad_host.api_version = IBR_PROVIDER_API_V2;
    bad_host.struct_size = (uint32_t)(sizeof(ibr_host_t) - 1u);
    CHECK(prov->init(&ctx, &bad_host) == IKB_ERR_UNSUPPORTED && ctx == NULL);

    ibr_host_t host;
    memset(&host, 0, sizeof(host));
    host.api_version = IBR_PROVIDER_API_V2;
    host.struct_size = (uint32_t)sizeof(ibr_host_t);
    host.pal         = &pal;

    CHECK(prov->init(&ctx, &host) == IKB_OK && ctx != NULL);

    ibr_view_desc_t view;
    CHECK(prov->describe_view(ctx, &view) == IKB_OK && view.kind == IBR_VIEW_MODAL);
    CHECK(prov->on_action(ctx, WRA_ACT_NET_SETUP) == IKB_OK && net_called == 1);
    CHECK(prov->on_action(ctx, WRA_ACT_REFRESH) == IKB_OK);
    CHECK(prov->describe_view(ctx, &view) == IKB_OK && view.kind == IBR_VIEW_LIST);

    prov->suspend(ctx);
    prov->resume(ctx);
    prov->shutdown(ctx);

    /* Corrupt cached .ikc verification: open_chapter MUST return concrete format
     * error (!= IKB_ERR_NOT_FOUND) and MUST NOT trigger background download loops */
    char tdir[512];
    make_temp_dir("corrupt_guard", tdir, sizeof(tdir));
    CHECK(populate_offline_weread_fixture(tdir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(tdir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    char ikc_101[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 101, ikc_101, sizeof(ikc_101)) == WR_OK);
    CHECK(write_raw_file(ikc_101, "CORRUPTED_IKC_BYTES", 19u));

    wr_chapter_t ch101;
    memset(&ch101, 0, sizeof(ch101));
    ch101.chapter_uid = 101;
    ch101.chapter_idx = 1;
    snprintf(ch101.title, sizeof(ch101.title), "%s", "CorruptCh");

    rd_source_weread_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.pal           = &pal;
    scfg.client        = ic;
    scfg.account_vid   = "77001";
    scfg.book          = &book_a;
    scfg.chapters      = &ch101;
    scfg.chapter_count = 1u;

    rd_source_weread_t *wsrc = NULL;
    rd_source_t rsrc;
    CHECK(rd_source_weread_create(&wsrc, &scfg, &rsrc) == IKB_OK);

    ikc_reader_t cr;
    ikb_err_t open_err = rsrc.open_chapter(rsrc.ctx, 0u, &cr);
    CHECK(open_err == IKB_ERR_FORMAT);
    CHECK(open_err != IKB_ERR_NOT_FOUND);
    CHECK(rd_source_weread_chapter_error(wsrc, 101u) == IKB_ERR_FORMAT);

    rd_source_weread_destroy(wsrc);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);

    ibr_pal_posix_destroy(pal_p);
    rm_rf(tdir);
}

/* -------------------------------------------------------------------------
 * Unified Acceptance Suite Runner (Runs Identically on Static & Dynamic .so!)
 * ------------------------------------------------------------------------- */
typedef struct {
    uint8_t       *scen1_fb;
    size_t         scen1_fb_len;
    uint64_t       scen1_fb_hash;
    rd_position_t  scen1_saved_pos;
    uint64_t       scen2_fb_hash;
} suite_capture_t;

static void run_dual_entry_acceptance_suite(bool use_dynamic_plugin,
                                            suite_capture_t *out_cap) {
    memset(out_cap, 0, sizeof(*out_cap));

    char root_dir[512];
    char cache_dir[560];
    char books_dir[560];
    make_temp_dir(use_dynamic_plugin ? "dyn_plug" : "static_prov", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    snprintf(books_dir, sizeof(books_dir), "%s/books", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(mkdir(books_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false; /* Strictly offline: zero live network! */

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.books_dir            = books_dir;
    scfg.cache_dir            = cache_dir;
    scfg.default_font_size_px = 28u;

    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    ibr_plugin_t plug;
    memset(&plug, 0, sizeof(plug));
    const ibr_provider_t *prov = NULL;
    if (use_dynamic_plugin) {
#ifdef WRA_PLUGIN_MODULE_PATH
        CHECK(ibr_plugin_load(WRA_PLUGIN_MODULE_PATH, &plug) == IKB_OK);
        CHECK(plug.dl_handle != NULL && plug.provider != NULL);
        prov = plug.provider;
#else
        ibr_shell_destroy(shell);
        ibr_pal_posix_destroy(pal_p);
        rm_rf(root_dir);
        return;
#endif
    } else {
        prov = weread_provider_get();
    }
    CHECK(prov != NULL && strcmp(prov->id, "weread") == 0);

    /* Mount provider using ONLY standard VTable init(&pctx, host) */
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK && pctx != NULL);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Verify zero-config offline shelf auto-restore (2 books + decoded covers) */
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    ibr_view_desc_t vd;
    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.with_covers && vd.list.item_count == 2u);
    ibr_list_item_t row0;
    CHECK(vd.list.get_item(pctx, 0u, &row0));
    CHECK(row0.cover != NULL && row0.cover->pixels != NULL && row0.cover->width > 0u);

    /* =====================================================================
     * SCENARIO 1: Select BookA -> Immediate On-Open Prefetch of Pending 102,
     *             Turn Pages, Exit, Reopen (Pixel Identity) & Font Resize
     * ===================================================================== */
    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    char ikc_a_102[640];
    char wrz_a_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_a_102, sizeof(ikc_a_102)) == WR_OK);
    CHECK(wr_raw_chapter_path(ic, &book_a, 102, wrz_a_102, sizeof(wrz_a_102)) == WR_OK);
    CHECK(!file_exists_reg(ikc_a_102) && file_exists_reg(wrz_a_102));

    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->active && !sess->cur.missing);
    CHECK(sess->cur.chapter_uid == 101u);
    uint32_t pages_at_28px = sess->cur.layout.page_count;
    CHECK(pages_at_28px >= 4u);

    /* Immediate on-open prefetch MUST materialize pending 102.wrz -> 102.ikc on Page 0! */
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(file_exists_reg(ikc_a_102) && file_exists_reg(wrz_a_102));

    /* Reopen once so catalog byte totals reflect materialized 102.ikc before pixel-identity check */
    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_KEY;
    ev.key  = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    ev.key  = IBR_KEY_NEXT;
    for (int step = 0; step < 2; step++) {
        pal.task.wait_prerender(pal.task.ctx);
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur_page == 2u);
    rd_position_t saved_pos;
    CHECK(rd_session_get_position(sess, &saved_pos) == IKB_OK);
    CHECK(saved_pos.chapter_uid == 101u && saved_pos.text_offset > 0u);
    CHECK(saved_pos.text_offset + 16u <= sess->cur.view.text_size);

    char anchor_utf8[16];
    memcpy(anchor_utf8, sess->cur.view.text + saved_pos.text_offset, sizeof(anchor_utf8));

    rd_fb_t fb_before_exit;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_before_exit, NULL, NULL));
    size_t fb_len = (size_t)fb_before_exit.stride * (size_t)fb_before_exit.height;
    uint8_t *fb_snap = (uint8_t *)malloc(fb_len);
    CHECK(fb_snap != NULL);
    memcpy(fb_snap, fb_before_exit.pixels, fb_len);
    uint64_t fb_hash_before = fnv1a_bytes(fb_snap, fb_len);

    /* Exit BookA -> verify WRP3/WRQ1 persisted on disk */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    wr_position_t disk_wrp;
    CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &disk_wrp) == WR_OK);
    CHECK((uint32_t)disk_wrp.uid == saved_pos.chapter_uid);
    CHECK(disk_wrp.offset == saved_pos.text_offset);

    /* Reopen BookA at 28px -> verify exact position & byte-identical rendered page */
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    sess = ibr_shell_reader_session(shell);
    rd_position_t reopened_pos;
    CHECK(rd_session_get_position(sess, &reopened_pos) == IKB_OK);
    CHECK(reopened_pos.chapter_uid == saved_pos.chapter_uid);
    CHECK(reopened_pos.text_offset == saved_pos.text_offset);

    rd_fb_t fb_reopened;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_reopened, NULL, NULL));
    CHECK(memcmp(fb_reopened.pixels, fb_snap, fb_len) == 0);

    out_cap->scen1_fb        = fb_snap;
    out_cap->scen1_fb_len    = fb_len;
    out_cap->scen1_fb_hash   = fb_hash_before;
    out_cap->scen1_saved_pos = saved_pos;

    /* Exit BookA, change font size 28px -> 38px, reopen -> anchor preserved! */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_set_font_size(shell, 38u) == IKB_OK);

    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->layout_cfg.base_size_px == 38u);
    CHECK(sess->cur.layout.page_count > pages_at_28px);

    rd_page_info_t pinfo_38;
    CHECK(rd_session_get_page_info(sess, &pinfo_38) == IKB_OK);
    CHECK(pinfo_38.chapter_uid == saved_pos.chapter_uid);
    CHECK(saved_pos.text_offset >= pinfo_38.text_offset);
    CHECK(saved_pos.text_offset < pinfo_38.text_end_offset);
    CHECK(memcmp(sess->cur.view.text + saved_pos.text_offset,
                 anchor_utf8, sizeof(anchor_utf8)) == 0);

    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_set_font_size(shell, 28u) == IKB_OK);

    /* =====================================================================
     * SCENARIO 2: Missing Chapter Placeholder (uid=102 .wrz only) ->
     *             Coalesced Background Materialization -> Exact Target Page
     *             + Reload I/O Fault Injection & Retry (uid=103 repair)
     * ===================================================================== */
    (void)unlink(ikc_a_102);
    CHECK(!file_exists_reg(ikc_a_102) && file_exists_reg(wrz_a_102));

    /* Set BookA resume anchor to interior offset 1400 inside pending uid=102 */
    const uint32_t target_102_off = 1400u;
    wr_position_t pos_102;
    memset(&pos_102, 0, sizeof(pos_102));
    pos_102.uid      = 102;
    pos_102.offset   = target_102_off;
    pos_102.chapter  = 2u;
    pos_102.chapters = 3u;
    pos_102.page     = 2u;
    pos_102.pages    = 4u;
    pos_102.sequence = 50u;
    pos_102.updated  = 1735600100LL;
    CHECK(wr_sync_save_position(ic, "BOOK_A", 1, &pos_102) == WR_OK);

    ibr_pal_posix_set_manual_io(pal_p, true);

    /* Open BookA -> non-blocking placeholder on uid=102 + 1 background job */
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_position_t pend_pos;
    CHECK(rd_session_get_position(sess, &pend_pos) == IKB_OK);
    CHECK(pend_pos.chapter_uid == 102u && pend_pos.text_offset == target_102_off);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Fire duplicate missing-chapter request -> MUST coalesce into the 1 queued job */
    sess->on_missing_chapter(sess->missing_ctx, sess->cur.chapter_index, 102u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    if (!use_dynamic_plugin) {
        wra_provider_stats_t wst;
        weread_provider_get_stats(pctx, &wst);
        CHECK(wst.jobs_coalesced >= 1u);
    }

    /* Step background .wrz -> .ikc unpack job and poll UI wakeup */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(file_exists_reg(ikc_a_102) && file_exists_reg(wrz_a_102)); /* D1 preserves .wrz */
    CHECK(ibr_shell_step(shell, 50, NULL) == IKB_OK);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(sess->cur_page > 0u);
    rd_page_info_t pinfo_102;
    CHECK(rd_session_get_page_info(sess, &pinfo_102) == IKB_OK);
    CHECK(target_102_off >= pinfo_102.text_offset && target_102_off < pinfo_102.text_end_offset);

    uint32_t mat_page   = sess->cur_page;
    uint32_t mat_anchor = sess->anchor_offset;
    rd_fb_t fb_mat;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_mat, NULL, NULL));
    uint64_t hash_mat = fnv1a_bytes(fb_mat.pixels, fb_len);
    out_cap->scen2_fb_hash = hash_mat;

    /* Close & reopen BookA when <102>.ikc is already cached -> MUST land on exact same page! */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->cur_page == mat_page && sess->anchor_offset == mat_anchor);
    rd_fb_t fb_direct;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_direct, NULL, NULL));
    CHECK(fnv1a_bytes(fb_direct.pixels, fb_len) == hash_mat);

    /* Scenario 2B: Open uid=103 (HAS_MISSING_IMAGES) via TOC -> background repair
     * -> inject reload I/O fault -> old page stays readable -> retry succeeds! */
    while (ibr_pal_posix_step_io(pal_p)) {}
    CHECK(prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    ibr_pal_posix_set_online(pal_p, true);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "第三章"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u); /* WRA_JOB_REPAIR_IMAGES queued */

    /* Turn to page 1 before repair completes so we verify non-zero anchor survival */
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    uint32_t anchor_103 = sess->anchor_offset;
    CHECK(anchor_103 > 0u);

    /* Complete background image repair job on disk, then inject 1 read failure */
    CHECK(ibr_pal_posix_step_io(pal_p));
    ibr_pal_posix_set_online(pal_p, false);

    ibr_shell_stats_t st_before_fault;
    ibr_shell_get_stats(shell, &st_before_fault);

    ibr_pal_posix_inject_io_error(pal_p, 1u);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    ibr_shell_stats_t st_after_fault;
    ibr_shell_get_stats(shell, &st_after_fault);
    CHECK(st_after_fault.chapter_reloads_failed == st_before_fault.chapter_reloads_failed + 1u);
    CHECK(st_after_fault.last_reload_err == IKB_ERR_IO);

    /* Old readable chapter view and anchor MUST remain completely intact! */
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_103);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);

    /* Retry reload via standard VTable action -> succeeds, clears flag, keeps anchor! */
    CHECK(prov->on_action(pctx, WRA_ACT_RETRY_RELOAD) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    ibr_shell_stats_t st_after_retry;
    ibr_shell_get_stats(shell, &st_after_retry);
    CHECK(st_after_retry.chapter_reloads_ok == st_after_fault.chapter_reloads_ok + 1u);
    CHECK(st_after_retry.last_reload_err == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_103);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);

    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    /* =====================================================================
     * SCENARIO 3: Cross-Book Same-UID Race (BookA uid=102 -> BookB uid=102)
     *             & Close + Reopen Same-Book Late Notification Race
     * ===================================================================== */
    CHECK(unlink(ikc_a_102) == 0);
    pos_102.offset   = 0u;
    pos_102.page     = 1u;
    pos_102.sequence = 80u;
    pos_102.updated  = 1735600200LL;
    CHECK(wr_sync_save_position(ic, "BOOK_A", 1, &pos_102) == WR_OK);

    wr_position_t pos_b_102 = pos_102;
    pos_b_102.chapters = 2u;
    CHECK(wr_sync_save_position(ic, "BOOK_B", 1, &pos_b_102) == WR_OK);

    /* 3A: Open BookA on pending uid=102 (queues job for BookA, gen=G1, uid=102) */
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Switch to BookB on ready uid=102 (gen=G2, IDENTICAL chapter_uid=102!) */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "乙书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(strstr(sess->cur.view.text, "BookB_Bravo") != NULL);

    /* Turn to page 1 of BookB so BookB saves non-zero progress */
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    wr_position_t book_b_saved;
    CHECK(wr_sync_load_position(ic, "BOOK_B", 1, &book_b_saved) == WR_OK);
    CHECK(book_b_saved.uid == 102 && book_b_saved.offset > 0u);

    rd_fb_t fb_book_b;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_book_b, NULL, NULL));
    uint64_t hash_book_b = fnv1a_bytes(fb_book_b.pixels, fb_len);

    ibr_shell_stats_t st_b_before;
    ibr_shell_get_stats(shell, &st_b_before);

    /* Complete BookA's pending uid=102 job while BookB uid=102 is active! */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    ibr_shell_stats_t st_b_after;
    ibr_shell_get_stats(shell, &st_b_after);
    CHECK(st_b_after.chapter_reloads_ok == st_b_before.chapter_reloads_ok);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && strstr(sess->cur.view.text, "BookB_Bravo") != NULL);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_book_b, NULL, NULL));
    CHECK(fnv1a_bytes(fb_book_b.pixels, fb_len) == hash_book_b);

    wr_position_t book_b_check;
    CHECK(wr_sync_load_position(ic, "BOOK_B", 1, &book_b_check) == WR_OK);
    CHECK(book_b_check.uid == book_b_saved.uid && book_b_check.offset == book_b_saved.offset);

    if (!use_dynamic_plugin) {
        wra_provider_stats_t wst;
        weread_provider_get_stats(pctx, &wst);
        CHECK(wst.stale_notifications_dropped >= 1u);
    }

    /* 3B: Close & Reopen Same-Book (BookA G3 -> BookA G4) while G3 completion arrives late */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(unlink(ikc_a_102) == 0);

    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书")); /* G3 */
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    /* Complete G3's worker (pushes G3 completion into comp_ring BEFORE UI polls it) */
    CHECK(ibr_pal_posix_step_io(pal_p));

    /* Immediately close G3 and reopen BookA (G4) before polling comp_ring! */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书")); /* G4 */
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);

    ibr_shell_stats_t st_g4_before;
    ibr_shell_get_stats(shell, &st_g4_before);

    /* Now drain G3's stale completion record -> MUST be discarded without reloading G4! */
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    ibr_shell_stats_t st_g4_after;
    ibr_shell_get_stats(shell, &st_g4_after);
    CHECK(st_g4_after.chapter_reloads_ok == st_g4_before.chapter_reloads_ok);
    if (!use_dynamic_plugin) {
        wra_provider_stats_t wst;
        weread_provider_get_stats(pctx, &wst);
        CHECK(wst.stale_notifications_dropped >= 2u);
    }

    ibr_pal_posix_set_manual_io(pal_p, false);

    /* =====================================================================
     * SCENARIO 4 (Part 1): Suspend (0 Open FILE* Handles) & Wake / Resume
     * ===================================================================== */
    pal.task.wait_prerender(pal.task.ctx);
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);

    ibr_event_t sus_ev = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &sus_ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);

    ibr_event_t res_ev = { IBR_EVT_RESUME, IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &res_ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);

    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur_page == 1u);

    /* =====================================================================
     * Decision D3 Export, book.ikb Merge & Delete Book Cache Actions
     * ===================================================================== */
    /* BookA is active (encrypted commercial book): MERGE succeeds, EXPORT rejected! */
    CHECK(prov->on_action(pctx, WRA_ACT_MERGE_IKB) == IKB_OK);
    char book_a_ikb[640];
    CHECK(wr_ikb_book_path(ic, &book_a, book_a_ikb, sizeof(book_a_ikb)) == WR_OK);
    CHECK(file_exists_reg(book_a_ikb));

    char exp_a_ikb[640];
    snprintf(exp_a_ikb, sizeof(exp_a_ikb), "%s/BOOK_A.ikb", books_dir);
    CHECK(prov->on_action(pctx, WRA_ACT_EXPORT_IKB) == IKB_ERR_UNSUPPORTED);
    CHECK(!file_exists_reg(exp_a_ikb));

    /* Switch to BookB (clear unencrypted book): EXPORT to books_dir SUCCEEDS! */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "乙书"));
    CHECK(prov->on_action(pctx, WRA_ACT_EXPORT_IKB) == IKB_OK);

    char exp_b_ikb[640];
    snprintf(exp_b_ikb, sizeof(exp_b_ikb), "%s/BOOK_B.ikb", books_dir);
    CHECK(file_exists_reg(exp_b_ikb));

    ikb_stdio_file_t exp_f;
    ikb_io_t exp_io;
    ikb_reader_t exp_rdr;
    CHECK(ikb_stdio_open_read(&exp_f, exp_b_ikb, &exp_io) == IKB_OK);
    CHECK(ikb_open(&exp_rdr, &exp_io, NULL) == IKB_OK);
    CHECK(ikb_verify_index(&exp_rdr) == IKB_OK);
    CHECK(exp_rdr.hdr.chapter_count == 2u);
    ikb_stdio_close(&exp_f);

    /* Delete BookA cache via catalog view -> removes book.ikb & chapters, keeps WRP! */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    CHECK(prov->on_action(pctx, WRA_ACT_DELETE_CACHE) == IKB_OK);
    CHECK(!file_exists_reg(book_a_ikb));
    CHECK(!file_exists_reg(ikc_a_102));
    CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &disk_wrp) == WR_OK);

    wr_client_destroy(ic);

    /* =====================================================================
     * SCENARIO 4 (Part 2): Provider Teardown, dlclose & Zero-Leak Proof
     * ===================================================================== */
    CHECK(ibr_shell_remove_provider(shell, prov) == IKB_OK);
    if (use_dynamic_plugin) {
        ibr_plugin_unload(&plug);
        CHECK(plug.dl_handle == NULL && plug.provider == NULL);
    }

    /* Pump event loop & wait_idle AFTER dlclose to prove zero dangling callbacks */
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_step(shell, 0, NULL) == IKB_OK);

    ibr_shell_destroy(shell);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    CHECK(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);

    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_static_and_dynamic_dual_entry_parity(void) {
    suite_capture_t cap_static;
    suite_capture_t cap_dynamic;
    memset(&cap_static, 0, sizeof(cap_static));
    memset(&cap_dynamic, 0, sizeof(cap_dynamic));

    run_dual_entry_acceptance_suite(false, &cap_static);
    if (g_tests_failed > 0) {
        free(cap_static.scen1_fb);
        return;
    }

#ifdef WRA_PLUGIN_MODULE_PATH
    run_dual_entry_acceptance_suite(true, &cap_dynamic);
    if (g_tests_failed == 0) {
        CHECK(cap_static.scen1_fb != NULL && cap_dynamic.scen1_fb != NULL);
        CHECK(cap_static.scen1_fb_len == cap_dynamic.scen1_fb_len);
        CHECK(cap_static.scen1_fb_hash == cap_dynamic.scen1_fb_hash);
        /* Byte-for-byte / pixel-identical rendered framebuffer across static & dlopen .so! */
        CHECK(memcmp(cap_static.scen1_fb, cap_dynamic.scen1_fb, cap_static.scen1_fb_len) == 0);
        CHECK(cap_static.scen1_saved_pos.chapter_uid == cap_dynamic.scen1_saved_pos.chapter_uid);
        CHECK(cap_static.scen1_saved_pos.text_offset == cap_dynamic.scen1_saved_pos.text_offset);
        CHECK(cap_static.scen2_fb_hash == cap_dynamic.scen2_fb_hash);
    }
#endif

    free(cap_static.scen1_fb);
    free(cap_dynamic.scen1_fb);
}

/* -------------------------------------------------------------------------
 * Test 3: Cloud UTF-16 Resume (Pending .wrz -> Exact UTF-16 Page),
 *         External `weread_provider_attach_client`, and S3 1bpp I1 Profile
 * ------------------------------------------------------------------------- */
static void test_cloud_utf16_resume_attach_client_and_s3_profile(void) {
    char root_dir[512];
    char cache_dir[560];
    make_temp_dir("cloud_s3", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    /* Compute an exact valid external UTF-16 offset inside BookA uid=101,
     * then test resuming from cloud hint on a pending .wrz chapter (uid=102)! */
    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    /* Temporarily unpack 102 to measure exact UTF-16 offset at UTF-8 byte 1500
     * (or scan to a valid scalar boundary >= 1200), then delete 102.ikc again! */
    CHECK(wr_raw_chapter_unpack_to_ikc(ic, &book_a, 102) == WR_OK);
    int32_t cloud_u16 = -1;
    uint32_t expected_u8 = 0u;
    for (uint32_t cand_u8 = 1200u; cand_u8 < 1220u; cand_u8++) {
        if (wr_ikb_chapter_utf8_to_utf16(ic, &book_a, 102, cand_u8, &cloud_u16) == WR_OK
            && cloud_u16 > 0) {
            expected_u8 = cand_u8;
            break;
        }
    }
    CHECK(cloud_u16 > 0 && expected_u8 >= 1200u);

    char ikc_a_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_a_102, sizeof(ikc_a_102)) == WR_OK);
    CHECK(unlink(ikc_a_102) == 0);

    /* Update shelf.jsonl so BookA carries a newer cloud progress hint at (uid=102, cloud_u16) */
    wr_book_t shelf_book;
    memset(&shelf_book, 0, sizeof(shelf_book));
    snprintf(shelf_book.book_id, sizeof(shelf_book.book_id), "%s", "BOOK_A");
    snprintf(shelf_book.title, sizeof(shelf_book.title), "%s", "甲书 · 云端UTF16恢复");
    snprintf(shelf_book.author, sizeof(shelf_book.author), "%s", "作者甲");
    snprintf(shelf_book.format_str, sizeof(shelf_book.format_str), "%s", "epub");
    shelf_book.format                  = WR_FORMAT_EPUB;
    shelf_book.version                 = 1;
    shelf_book.chapter_size            = 3;
    shelf_book.progress_percent        = 55;
    shelf_book.progress_chapter_uid    = 102;
    shelf_book.progress_chapter_idx    = 2;
    shelf_book.progress_chapter_offset = cloud_u16;
    shelf_book.read_update_time        = 1890000000LL;
    CHECK(wr_store_save_shelf(ic, &shelf_book, 1u) == WR_OK);

    /* Remove session.json so provider starts in MODAL, then attach `ic` explicitly! */
    char sjson[640];
    snprintf(sjson, sizeof(sjson), "%s/session.json", cache_dir);
    (void)unlink(sjson);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S3); /* 480x800 1bpp I1 (48,000 B) */
    pcfg.network_online = false;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;

    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, weread_provider_get(), &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Attach external `ic` client (take_ownership = true) -> transitions to SHELF! */
    CHECK(weread_provider_attach_client(pctx, ic, true) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    rd_fb_t fb_s3;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_s3, NULL, NULL));
    CHECK(fb_s3.width == 480u && fb_s3.height == 800u && fb_s3.fmt == IKB_PIX_I1);
    CHECK((size_t)fb_s3.stride * (size_t)fb_s3.height == 48000u);

    /* Open BookA -> pending uid=102 materializes in background and resolves cloud UTF-16! */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_SELECT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    for (int tries = 0; tries < 30; tries++) {
        const rd_session_t *s = ibr_shell_reader_session(shell);
        if (s != NULL && !s->cur.missing && s->cur_page > 0u) {
            break;
        }
        (void)ibr_shell_step(shell, 30, NULL);
    }

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);

    ibr_shell_destroy(shell);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);

    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

/* -------------------------------------------------------------------------
 * Test 4: Regressions for In-Reader `book.ikb` Merge Slice Offset Reload
 *         Across Suspend/Resume, Zero-Toolbar Cache Manager Navigation,
 *         and Known-Corrupt Next-Chapter Prefetch Suppression
 * ------------------------------------------------------------------------- */
static void test_in_reader_merge_slice_reload_and_corrupt_prefetch_guard(void) {
    char root_dir[512];
    char cache_dir[560];
    make_temp_dir("merge_slice_reg", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_b;
    memset(&book_b, 0, sizeof(book_b));
    snprintf(book_b.book_id, sizeof(book_b.book_id), "%s", "BOOK_B");
    book_b.version = 1;
    book_b.format  = WR_FORMAT_EPUB;

    /* 4A: Prepare BookB so uid=101 is temporarily uncached during initial merge
     * while uid=102 (multi-page with illustration) is embedded in book.ikb at a
     * small base_offset; then unlink standalone 102.ikc & 102.wrz and restore 101! */
    char wrz_101[640], ikc_101[640], wrz_102[640], ikc_102[640], bak_wrz_101[660], bak_ikc_101[660];
    CHECK(wr_raw_chapter_path(ic, &book_b, 101, wrz_101, sizeof(wrz_101)) == WR_OK);
    CHECK(wr_ikc_chapter_path(ic, &book_b, 101, ikc_101, sizeof(ikc_101)) == WR_OK);
    CHECK(wr_raw_chapter_path(ic, &book_b, 102, wrz_102, sizeof(wrz_102)) == WR_OK);
    CHECK(wr_ikc_chapter_path(ic, &book_b, 102, ikc_102, sizeof(ikc_102)) == WR_OK);
    snprintf(bak_wrz_101, sizeof(bak_wrz_101), "%s/101_wrz.bak_snap", root_dir);
    snprintf(bak_ikc_101, sizeof(bak_ikc_101), "%s/101_ikc.bak_snap", root_dir);

    size_t l1 = 0u, l2 = 0u;
    uint8_t *b1 = read_raw_file(wrz_101, &l1);
    uint8_t *b2 = read_raw_file(ikc_101, &l2);
    CHECK(b1 != NULL && b2 != NULL);
    CHECK(write_raw_file(bak_wrz_101, b1, l1) && write_raw_file(bak_ikc_101, b2, l2));
    CHECK(unlink(wrz_101) == 0 && unlink(ikc_101) == 0);
    CHECK(wr_book_merge_to_ikb(ic, &book_b, NULL) == WR_OK);
    CHECK(unlink(ikc_102) == 0 && unlink(wrz_102) == 0); /* uid=102 now lives ONLY as a slice inside book.ikb! */
    CHECK(write_raw_file(wrz_101, b1, l1) && write_raw_file(ikc_101, b2, l2));
    free(b1);
    free(b2);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false; /* force lazy image read on turn after resume! */
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    const ibr_provider_t *prov = weread_provider_get();
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Also exercise Shelf toolbar -> WRA_ACT_CACHE_MGR (zero-toolbar list) -> NEXT -> BACK */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_MENU, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_SELECT; /* WRA_ACT_CACHE_MGR -> WRA_SCREEN_CACHE_BOOKS (0 toolbar) */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT; /* must NOT SIGFPE! */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    /* Open BookB, jump to uid=102 via TOC, verify initial book.ikb slice base_offset */
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "乙书"));
    CHECK(prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ev.key = IBR_KEY_NEXT; /* TOC index 0 -> 1 (uid=102) */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    uint64_t old_base_off = sess->cur.reader.base_offset;
    CHECK(old_base_off > 0ull);

    /* Trigger in-reader WRA_ACT_MERGE_IKB (embeds 101.ikc ahead of 102, shifting 102's offset!) */
    CHECK(prov->on_action(pctx, WRA_ACT_MERGE_IKB) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.reader.base_offset > old_base_off);

    /* Suspend + Resume (reopens new book.ikb), then turn through all pages of uid=102
     * verifying image decoding succeeds cleanly from the updated slice offset! */
    ibr_event_t sus_ev = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    ibr_event_t res_ev = { IBR_EVT_RESUME,  IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &sus_ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_shell_handle_event(shell, &res_ev, NULL) == IKB_OK);

    uint32_t pcnt = sess->cur.layout.page_count;
    ev.key = IBR_KEY_NEXT;
    for (uint32_t p = 1u; p < pcnt; p++) {
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }

    /* 4B (Defect 5): Corrupt BookA's next chapter 102.wrz on disk, open BookA at 101
     * in manual_io_mode, turn to the last page of 101 -> verify ZERO prefetch job queued! */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;
    char wrz_a_102[640], ikc_a_102[640];
    CHECK(wr_raw_chapter_path(ic, &book_a, 102, wrz_a_102, sizeof(wrz_a_102)) == WR_OK);
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_a_102, sizeof(ikc_a_102)) == WR_OK);
    (void)unlink(ikc_a_102);
    CHECK(write_raw_file(wrz_a_102, "CORRUPT_WRZ_HEADER_DATA", 23u));

    ibr_pal_posix_set_manual_io(pal_p, true);
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    uint32_t a101_pages = sess->cur.layout.page_count;
    ev.key = IBR_KEY_NEXT;
    for (uint32_t p = 1u; p < a101_pages; p++) {
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    ibr_pal_posix_set_manual_io(pal_p, false);

    /* 4C (Logout Hygiene): Explicit WRA_ACT_LOGOUT MUST remove .vid, session.json,
     * AND session.kv so a FULL wra_shutdown + fresh wra_init + attach_client cycle
     * (simulating leave/re-enter or reboot) stays on AUTH_MODAL and does NOT
     * zombie-relogin with synthetic access_token="offline"! */
    CHECK(prov->on_action(pctx, WRA_ACT_LOGOUT) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Full teardown + re-init of provider (reproduces ESP32 WeReadScreen leave/re-enter) */
    CHECK(ibr_shell_remove_provider(shell, prov) == IKB_OK);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    wr_hal_t fresh_hal = ihal;
    wr_client_t *fresh_c = wr_client_create(&fresh_hal, NULL);
    CHECK(fresh_c != NULL && !wr_client_is_logged_in(fresh_c));
    CHECK(weread_provider_attach_client(pctx, fresh_c, true) == IKB_OK);
    CHECK(!wr_client_is_logged_in(fresh_c));
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    wr_client_destroy(ic);
    ibr_shell_destroy(shell);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

/* -------------------------------------------------------------------------
 * Dual-Entry Loader Helper (Static Provider + Dynamic dlopen `libibr_weread`)
 * ------------------------------------------------------------------------- */
typedef void (*wra_set_http_fn)(const wra_http_backend_t *);
typedef void (*wra_set_hooks_fn)(const wra_platform_hooks_t *);
typedef void (*wra_get_stats_fn)(const void *, wra_provider_stats_t *);
typedef ikb_err_t (*wra_attach_client_fn)(void *, wr_client_t *, bool);

typedef struct {
    bool                  is_dynamic;
    ibr_plugin_t          plug;
    const ibr_provider_t *prov;
    wra_set_http_fn       set_http;
    wra_set_hooks_fn      set_hooks;
    wra_get_stats_fn      get_stats;
    wra_attach_client_fn  attach_client;
} dual_entry_t;

static bool dual_entry_open(dual_entry_t *de, bool use_dynamic) {
    memset(de, 0, sizeof(*de));
    de->is_dynamic = use_dynamic;
    if (!use_dynamic) {
        de->prov          = weread_provider_get();
        de->set_http      = weread_provider_set_http_backend;
        de->set_hooks     = weread_provider_set_platform_hooks;
        de->get_stats     = weread_provider_get_stats;
        de->attach_client = weread_provider_attach_client;
        return de->prov != NULL;
    }
#ifdef WRA_PLUGIN_MODULE_PATH
    if (ibr_plugin_load(WRA_PLUGIN_MODULE_PATH, &de->plug) != IKB_OK
        || de->plug.dl_handle == NULL || de->plug.provider == NULL) {
        return false;
    }
    de->prov = de->plug.provider;
    void *s_http   = dlsym(de->plug.dl_handle, "weread_provider_set_http_backend");
    void *s_hooks  = dlsym(de->plug.dl_handle, "weread_provider_set_platform_hooks");
    void *s_stats  = dlsym(de->plug.dl_handle, "weread_provider_get_stats");
    void *s_attach = dlsym(de->plug.dl_handle, "weread_provider_attach_client");
    if (s_http == NULL || s_hooks == NULL || s_stats == NULL || s_attach == NULL) {
        ibr_plugin_unload(&de->plug);
        return false;
    }
    memcpy(&de->set_http,      &s_http,   sizeof(de->set_http));
    memcpy(&de->set_hooks,     &s_hooks,  sizeof(de->set_hooks));
    memcpy(&de->get_stats,     &s_stats,  sizeof(de->get_stats));
    memcpy(&de->attach_client, &s_attach, sizeof(de->attach_client));
    return true;
#else
    return false;
#endif
}

static void dual_entry_close(dual_entry_t *de) {
    if (de == NULL) {
        return;
    }
    if (de->set_http != NULL) {
        de->set_http(NULL);
    }
    if (de->set_hooks != NULL) {
        de->set_hooks(NULL);
    }
    if (de->is_dynamic && de->plug.dl_handle != NULL) {
        ibr_plugin_unload(&de->plug);
    }
    memset(de, 0, sizeof(*de));
}

static uint64_t monotonic_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ull;
    }
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static bool extract_json_int_field(const char *json, const char *key, int32_t *out_val) {
    if (json == NULL || key == NULL || out_val == NULL) {
        return false;
    }
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(json, needle);
    if (p == NULL) {
        return false;
    }
    p += strlen(needle);
    while (*p == ' ' || *p == '\t') p++;
    char *endp = NULL;
    long v = strtol(p, &endp, 10);
    if (endp == p) {
        return false;
    }
    *out_val = (int32_t)v;
    return true;
}

static void drain_manual_io_and_poll(ibr_pal_posix_t *pal_p, ibr_shell_t *shell, int max_steps) {
    for (int i = 0; i < max_steps; i++) {
        bool stepped = ibr_pal_posix_step_io(pal_p);
        (void)ibr_shell_poll_providers(shell);
        if (!stepped && ibr_pal_posix_pending_io_count(pal_p) == 0u) {
            break;
        }
    }
}

/* =========================================================================
 * Test 5 (Plan B P0): Unified Online QR Login Poll, Cancellation,
 *                     Multi-Batch Shelf Sync & Cover Warm (Static + Dynamic)
 * ========================================================================= */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            cancelled;
    bool            pause_poll;
    bool            poll_entered;
    bool            release_poll;
    bool            kick_on_shelf;
    int             poll_step;
    int             poll_calls;
    int             qr_start_calls;
    int             login_calls;
    int             shelf_ids_calls;
    int             syncbook_calls;
    int             shelf_round; /* 0: B01..B24, 1: B01..B20+B25..B28, 2: fail batch 2, 3: B01..B20+B25..B28 */
    byte_vec_t      qr_png;
    char           *qr_b64;
    byte_vec_t      cover_png;
} p0_mock_state_t;

static p0_mock_state_t *g_p0_state = NULL;

static void *p0_http_create(void) {
    if (g_p0_state != NULL) {
        pthread_mutex_lock(&g_p0_state->mu);
        g_p0_state->cancelled = false;
        pthread_mutex_unlock(&g_p0_state->mu);
    }
    return g_p0_state;
}

static void p0_http_destroy(void *raw) {
    (void)raw;
}

static void p0_http_set_cancelled(void *raw, bool cancelled) {
    p0_mock_state_t *st = (p0_mock_state_t *)raw;
    if (st == NULL) return;
    pthread_mutex_lock(&st->mu);
    st->cancelled = cancelled;
    if (cancelled) {
        pthread_cond_broadcast(&st->cv);
    }
    pthread_mutex_unlock(&st->mu);
}

static wr_err_t p0_http_request(void *raw,
                                const wr_http_req_t *req,
                                wr_http_on_header_cb on_header,
                                wr_http_on_body_cb on_body,
                                void *cb_ctx,
                                wr_http_resp_t *resp) {
    (void)on_header;
    p0_mock_state_t *st = (p0_mock_state_t *)raw;
    if (st == NULL || req == NULL || req->url == NULL || resp == NULL) {
        return WR_ERR_HTTP;
    }
    resp->status_code = 200;

    pthread_mutex_lock(&st->mu);
    if (st->cancelled) {
        pthread_mutex_unlock(&st->mu);
        return WR_ERR_ABORTED;
    }

    if (strstr(req->url, "/wxticket") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"timeStamp\":\"1735600000\",\"signature\":\"sig_p0\"}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "open.weixin.qq.com/connect/sdk/qrconnect") != NULL) {
        st->qr_start_calls++;
        int qid = st->qr_start_calls;
        const char *b64 = st->qr_b64;
        pthread_mutex_unlock(&st->mu);

        byte_vec_t body;
        memset(&body, 0, sizeof(body));
        char hdr[160];
        snprintf(hdr, sizeof(hdr),
                 "{\"errcode\":0,\"uuid\":\"uuid_p0_%d\",\"qrcode\":{\"qrcodebase64\":\"", qid);
        bv_append(&body, hdr, strlen(hdr));
        bv_append(&body, b64, strlen(b64));
        const char *tail = "\"}}";
        bv_append(&body, tail, strlen(tail));
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "long.open.weixin.qq.com/connect/l/qrconnect") != NULL) {
        st->poll_calls++;
        if (st->pause_poll) {
            st->poll_entered = true;
            pthread_cond_broadcast(&st->cv);
            while (!st->release_poll && !st->cancelled) {
                pthread_cond_wait(&st->cv, &st->mu);
            }
            if (st->cancelled) {
                pthread_mutex_unlock(&st->mu);
                return WR_ERR_ABORTED;
            }
        }
        int step = st->poll_step++;
        pthread_mutex_unlock(&st->mu);

        const char *resp_json = "{\"wx_errcode\":408}";
        if (step == 0) {
            resp_json = "{\"wx_errcode\":408}";
        } else if (step == 1) {
            resp_json = "{\"wx_errcode\":404}";
        } else {
            resp_json = "{\"wx_errcode\":405,\"wx_code\":\"wx_code_ok_88001\"}";
        }
        (void)on_body((const uint8_t *)resp_json, strlen(resp_json), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/login") != NULL) {
        st->login_calls++;
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"vid\":\"88001\",\"accessToken\":\"tok_p0_1\","
                        "\"refreshToken\":\"ref_p0_1\",\"name\":\"P0User\"}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/sync?") != NULL) {
        st->shelf_ids_calls++;
        int round = st->shelf_round;
        bool kick = st->kick_on_shelf;
        pthread_mutex_unlock(&st->mu);

        if (kick) {
            const char *kb = "{\"errcode\":-2013,\"errmsg\":\"kicked\"}";
            (void)on_body((const uint8_t *)kb, strlen(kb), cb_ctx);
            return WR_OK;
        }

        byte_vec_t body;
        memset(&body, 0, sizeof(body));
        const char *pre = "{\"synckey\":100,\"bookCount\":24,\"bookIds\":[";
        bv_append(&body, pre, strlen(pre));
        /* Emit B01..B20 plus one duplicate B02 to test deduplication */
        for (int i = 1; i <= 20; i++) {
            char tok[32];
            snprintf(tok, sizeof(tok), "%s\"B%02d\"", (i > 1) ? "," : "", i);
            bv_append(&body, tok, strlen(tok));
        }
        bv_append(&body, ",\"B02\"", 6u);
        /* Batch 2: B21..B24 on round 0; B25..B28 on rounds 1/2/3 */
        int b2_start = (round == 0) ? 21 : 25;
        for (int i = 0; i < 4; i++) {
            char tok[32];
            snprintf(tok, sizeof(tok), ",\"B%02d\"", b2_start + i);
            bv_append(&body, tok, strlen(tok));
        }
        bv_append(&body, "]}", 2u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/syncbook") != NULL) {
        st->syncbook_calls++;
        int round = st->shelf_round;
        pthread_mutex_unlock(&st->mu);

        const char *rbody = (req->body != NULL) ? (const char *)req->body : "";
        bool is_batch2 = (strstr(rbody, "\"B21\"") != NULL || strstr(rbody, "\"B25\"") != NULL);
        if (is_batch2 && round == 2) {
            resp->status_code = 503;
            return WR_ERR_HTTP;
        }

        byte_vec_t body;
        memset(&body, 0, sizeof(body));
        bv_append(&body, "{\"books\":[", 10u);
        int start_id = is_batch2 ? ((round == 0) ? 21 : 25) : 1;
        int end_id   = is_batch2 ? (start_id + 3) : 20;
        for (int id = start_id; id <= end_id; id++) {
            char item[384];
            const char *cov = "https://static.reader.qq.com/p0_cover_ok.png";
            if (id == 2) {
                cov = "https://static.reader.qq.com/p0_cover_fail.png";
            } else if (id > 3) {
                cov = "";
            }
            snprintf(item, sizeof(item),
                     "%s{\"bookId\":\"B%02d\",\"title\":\"在线书%02d\",\"author\":\"作者%02d\","
                     "\"format\":\"epub\",\"version\":1,\"chapterSize\":2,"
                     "\"readUpdateTime\":%d,\"cover\":\"%s\"}",
                     (id > start_id) ? "," : "",
                     id, id, id, 1735600000 + (30 - id), cov);
            bv_append(&body, item, strlen(item));
        }
        bv_append(&body, "],\"bookProgress\":[]}", 20u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "p0_cover_ok.png") != NULL) {
        const uint8_t *d = st->cover_png.data;
        size_t l = st->cover_png.len;
        pthread_mutex_unlock(&st->mu);
        (void)on_body(d, l, cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "p0_cover_fail.png") != NULL) {
        pthread_mutex_unlock(&st->mu);
        resp->status_code = 500;
        return WR_OK;
    }

    if (strstr(req->url, "/book/chapterInfos") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"data\":[{\"bookId\":\"B02\",\"synckey\":1,\"updated\":["
                        "{\"chapterUid\":101,\"chapterIdx\":1,\"level\":1,\"title\":\"第一章\"}]}]}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/getProgress") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"book\":null}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    pthread_mutex_unlock(&st->mu);
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t k_p0_mock_http = {
    p0_http_create,
    p0_http_request,
    p0_http_set_cancelled,
    p0_http_destroy
};

static bool list_contains_title(const ibr_provider_t *prov, void *pctx, const char *substr) {
    ibr_view_desc_t vd;
    if (prov->describe_view(pctx, &vd) != IKB_OK || vd.kind != IBR_VIEW_LIST
        || vd.list.get_item == NULL) {
        return false;
    }
    for (uint32_t i = 0u; i < vd.list.item_count; i++) {
        ibr_list_item_t it;
        if (vd.list.get_item(pctx, i, &it) && it.title != NULL
            && strstr(it.title, substr) != NULL) {
            return true;
        }
    }
    return false;
}

static void run_p0_suite_for_entry(bool use_dynamic, uint32_t *out_book_count,
                                   uint64_t *out_titles_hash) {
    *out_book_count  = 0u;
    *out_titles_hash = 0ull;

    p0_mock_state_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    pthread_cond_init(&st.cv, NULL);
    build_valid_gray_png(&st.qr_png, 0x09u);
    build_valid_gray_png(&st.cover_png, 0x11u);
    st.qr_b64 = (char *)malloc(st.qr_png.len * 2u + 16u);
    CHECK(st.qr_b64 != NULL);
    b64_encode_small(st.qr_png.data, st.qr_png.len, st.qr_b64);
    g_p0_state = &st;

    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p0_dyn" : "p0_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p0_mock_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK && pctx != NULL);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* 1. Start online QR login -> QR ready -> WAITING -> SCANNED -> CONFIRMED -> Login -> 2-batch Shelf */
    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Step QR_START -> decodes QR bitmap & chains 1 QR_POLL */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    ibr_view_desc_t vd;
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.center_image != NULL && vd.modal.center_image->pixels != NULL);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Step QR_POLL #1 (WR_QR_WAITING) -> chains next poll, stays on MODAL */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Step QR_POLL #2 (WR_QR_SCANNED) -> updates modal status, chains next poll */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.body != NULL && strstr(vd.modal.body, "已扫码") != NULL);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Step QR_POLL #3 (WR_QR_CONFIRMED -> /login -> chains SHELF_SYNC) */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Step SHELF_SYNC (ids + 2 batches of 20+4 + cover warm with B02 failing cover) */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.syncbook_calls == 2);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.item_count == 24u);
    CHECK(list_contains_title(de.prov, pctx, "在线书01"));
    CHECK(list_contains_title(de.prov, pctx, "在线书02"));
    CHECK(list_contains_title(de.prov, pctx, "在线书24"));

    /* Compute title hash for static vs dynamic parity + check B01 cover decoded & B02 selectable! */
    uint64_t thash = 1469598103934665603ULL;
    bool b01_has_cover = false;
    for (uint32_t i = 0u; i < vd.list.item_count; i++) {
        ibr_list_item_t it;
        CHECK(vd.list.get_item(pctx, i, &it) && it.title != NULL);
        thash = fnv1a_bytes((const uint8_t *)it.title, strlen(it.title)) ^ (thash * 1099511628211ULL);
        if (strstr(it.title, "在线书01") != NULL) {
            b01_has_cover = (it.cover != NULL && it.cover->pixels != NULL && it.cover->width > 0u);
        }
    }
    CHECK(b01_has_cover);
    *out_book_count  = vd.list.item_count;
    *out_titles_hash = thash;

    /* Select B02 (whose cover download returned 500) -> MUST still be selectable! */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "在线书02"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    /* 2. Refresh Round 1: batch 2 changes from B21..B24 -> B25..B28 */
    st.shelf_round = 1;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 24u);
    CHECK(!list_contains_title(de.prov, pctx, "在线书21"));
    CHECK(list_contains_title(de.prov, pctx, "在线书25"));
    CHECK(list_contains_title(de.prov, pctx, "在线书28"));

    /* 3. Refresh Round 2: batch 2 fails with HTTP 503 -> MUST preserve previous complete snapshot! */
    st.shelf_round = 2;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 24u);
    CHECK(list_contains_title(de.prov, pctx, "在线书01"));
    CHECK(list_contains_title(de.prov, pctx, "在线书28"));

    /* 4. Retry Round 3 succeeds */
    st.shelf_round = 3;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 24u);
    CHECK(list_contains_title(de.prov, pctx, "在线书28"));

    /* 5. Restart completely OFFLINE -> saved 24-book shelf immediately visible! */
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    ibr_pal_posix_set_online(pal_p, false);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 24u);
    CHECK(list_contains_title(de.prov, pctx, "在线书01"));
    CHECK(list_contains_title(de.prov, pctx, "在线书28"));

    /* 6. Kicked session (-2013) during online refresh -> clears markers & returns to AUTH_MODAL */
    ibr_pal_posix_set_online(pal_p, true);
    st.kick_on_shelf = true;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);
    st.kick_on_shelf = false;

    /* 7. Mid-poll Cancel, Suspend, Logout, Unload + Single-Chain Guarantee (real threaded IO!) */
    ibr_pal_posix_set_manual_io(pal_p, false);

    /* 7A: Cancel mid-poll -> stale response cannot switch views or re-login; restart has 1 chain */
    pthread_mutex_lock(&st.mu);
    st.pause_poll   = true;
    st.poll_entered = false;
    st.release_poll = false;
    st.poll_step    = 2; /* would confirm if not cancelled! */
    st.login_calls  = 0;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    pthread_mutex_lock(&st.mu);
    while (!st.poll_entered) {
        pthread_cond_wait(&st.cv, &st.mu);
    }
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_CANCEL) == IKB_OK);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);
    CHECK(st.login_calls == 0);

    /* Restart in manual_io_mode and verify strictly 1 poll chain */
    ibr_pal_posix_set_manual_io(pal_p, true);
    pthread_mutex_lock(&st.mu);
    st.pause_poll = false;
    st.poll_step  = 0;
    st.poll_calls = 0;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* QR_START */
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* QR_POLL #1 */
    CHECK(st.poll_calls == 1);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* 7B: Suspend mid-poll -> stale queued poll MUST NOT run or login after resume! */
    ibr_event_t ev_sus = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    ibr_event_t ev_res = { IBR_EVT_RESUME,  IBR_KEY_NONE, 0, 0 };
    st.poll_step = 2; /* would confirm if stale job ran! */
    CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(st.login_calls == 0);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* 7C: Logout mid-poll -> stale queued poll MUST NOT login! */
    st.poll_step = 2;
    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* QR_START -> queues QR_POLL */
    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGOUT) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(st.login_calls == 0);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* 7D: Unload mid-poll (real thread paused inside poll!) -> clean cancel, 0 leaks, 0 callbacks */
    ibr_pal_posix_set_manual_io(pal_p, false);
    pthread_mutex_lock(&st.mu);
    st.pause_poll   = true;
    st.poll_entered = false;
    st.release_poll = false;
    st.poll_step    = 2;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    pthread_mutex_lock(&st.mu);
    while (!st.poll_entered) {
        pthread_cond_wait(&st.cv, &st.mu);
    }
    pthread_mutex_unlock(&st.mu);

    /* Suspend cancels the blocking 60s long-poll immediately before remove+dlclose! */
    CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_step(shell, 0, NULL) == IKB_OK);
    CHECK(st.login_calls == 0);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    g_p0_state = NULL;
    free(st.qr_b64);
    free(st.qr_png.data);
    free(st.cover_png.data);
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    rm_rf(root_dir);
}

static void test_p0_online_login_batched_shelf_and_cancellation(void) {
    uint32_t cnt_stat = 0u, cnt_dyn = 0u;
    uint64_t hash_stat = 0ull, hash_dyn = 0ull;

    run_p0_suite_for_entry(false, &cnt_stat, &hash_stat);
    if (g_tests_failed > 0) return;

#ifdef WRA_PLUGIN_MODULE_PATH
    run_p0_suite_for_entry(true, &cnt_dyn, &hash_dyn);
    if (g_tests_failed == 0) {
        CHECK(cnt_stat == 24u && cnt_dyn == 24u);
        CHECK(hash_stat == hash_dyn);
    }
#endif
}

/* =========================================================================
 * Test 6 (Plan B P1): Non-Blocking Slow-Network Page Turns & Cached Switch
 *                     (Paused GET /book/getProgress & Paused Prefetch)
 * ========================================================================= */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            cancelled;
    bool            pause_get;
    bool            get_started;
    bool            release_get;
    bool            pause_dl;
    bool            dl_started;
    bool            release_dl;
    int32_t         server_uid;
    int32_t         server_offset;
    int             post_count;
} p1_slow_state_t;

static p1_slow_state_t *g_p1_slow = NULL;

static void *p1_slow_create(void) {
    if (g_p1_slow != NULL) {
        pthread_mutex_lock(&g_p1_slow->mu);
        g_p1_slow->cancelled = false;
        pthread_mutex_unlock(&g_p1_slow->mu);
    }
    return g_p1_slow;
}
static void  p1_slow_destroy(void *raw) { (void)raw; }

static void p1_slow_set_cancelled(void *raw, bool cancelled) {
    p1_slow_state_t *st = (p1_slow_state_t *)raw;
    if (st == NULL) return;
    pthread_mutex_lock(&st->mu);
    st->cancelled = cancelled;
    if (cancelled) pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->mu);
}

static wr_err_t p1_slow_http_req(void *raw, const wr_http_req_t *req,
                                 wr_http_on_header_cb on_hdr,
                                 wr_http_on_body_cb on_body,
                                 void *cb_ctx, wr_http_resp_t *resp) {
    (void)on_hdr;
    p1_slow_state_t *st = (p1_slow_state_t *)raw;
    resp->status_code = 200;

    pthread_mutex_lock(&st->mu);
    if (st->cancelled) {
        pthread_mutex_unlock(&st->mu);
        return WR_ERR_ABORTED;
    }

    if (strstr(req->url, "/book/getProgress") != NULL) {
        if (st->pause_get) {
            st->pause_get   = false; /* pause only first GET */
            st->get_started = true;
            pthread_cond_broadcast(&st->cv);
            while (!st->release_get && !st->cancelled) {
                pthread_cond_wait(&st->cv, &st->mu);
            }
            if (st->cancelled) {
                pthread_mutex_unlock(&st->mu);
                return WR_ERR_ABORTED;
            }
        }
        int32_t suid = st->server_uid;
        int32_t soff = st->server_offset;
        pthread_mutex_unlock(&st->mu);

        char body[256];
        snprintf(body, sizeof(body),
                 "{\"book\":{\"bookId\":\"BOOK_A\",\"chapterUid\":%d,\"chapterIdx\":1,"
                 "\"chapterOffset\":%d,\"progress\":10,\"updateTime\":1800000000}}",
                 (int)suid, (int)soff);
        (void)on_body((const uint8_t *)body, strlen(body), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/feature") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"feature\":{\"guest_token\":\"tok_slow\"}}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/read") != NULL) {
        const char *rb = (req->body != NULL) ? (const char *)req->body : "";
        int32_t uid = 101, off = 0;
        (void)extract_json_int_field(rb, "chapterUid", &uid);
        (void)extract_json_int_field(rb, "chapterOffset", &off);
        st->server_uid    = uid;
        st->server_offset = off;
        st->post_count++;
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"succ\":1}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/chapterdownload") != NULL) {
        if (st->pause_dl) {
            st->pause_dl   = false;
            st->dl_started = true;
            pthread_cond_broadcast(&st->cv);
            while (!st->release_dl && !st->cancelled) {
                pthread_cond_wait(&st->cv, &st->mu);
            }
            if (st->cancelled) {
                pthread_mutex_unlock(&st->mu);
                return WR_ERR_ABORTED;
            }
        }
        pthread_mutex_unlock(&st->mu);
        resp->status_code = 503;
        return WR_ERR_HTTP;
    }

    pthread_mutex_unlock(&st->mu);
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t k_p1_slow_http = {
    p1_slow_create,
    p1_slow_http_req,
    p1_slow_set_cancelled,
    p1_slow_destroy
};

static void run_p1_slow_network_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p1_slow_dyn" : "p1_slow_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    /* Unpack BookA uid=102 so 101 & 102 are cached; remove 103 so prefetch hits HTTP! */
    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);
    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;
    CHECK(wr_raw_chapter_unpack_to_ikc(ic, &book_a, 102) == WR_OK);

    /* Establish verified cloud baseline at (101, 0) so sync pushes cleanly */
    wr_progress_t base_p;
    memset(&base_p, 0, sizeof(base_p));
    base_p.present        = true;
    base_p.chapter_uid    = 101;
    base_p.chapter_idx    = 1;
    base_p.chapter_offset = 0;
    base_p.percent        = 10;
    base_p.updated        = 1800000000LL;
    CHECK(wr_sync_adopt_cloud(ic, "BOOK_A", 1, NULL, &base_p, NULL) == WR_OK);

    p1_slow_state_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    pthread_cond_init(&st.cv, NULL);
    st.server_uid    = 101;
    st.server_offset = 0;
    g_p1_slow = &st;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = false; /* Real background IO pthread! */
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p1_slow_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* Measure idle cached page turn latency (page 0 -> page 1) */
    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    uint64_t t0 = monotonic_now_us();
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    uint64_t idle_us = monotonic_now_us() - t0;

    /* Part A: Pause background GET /book/getProgress on ibr_io, then turn 2 pages! */
    pthread_mutex_lock(&st.mu);
    st.pause_get   = true;
    st.get_started = false;
    st.release_get = false;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);

    pthread_mutex_lock(&st.mu);
    while (!st.get_started) {
        pthread_cond_wait(&st.cv, &st.mu);
    }
    pthread_mutex_unlock(&st.mu);

    uint32_t pres_before = 0u;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, NULL, NULL, &pres_before));

    /* Turn 2 pages WHILE GET /book/getProgress is still blocked on condvar! */
    uint64_t td0 = monotonic_now_us();
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    uint64_t delayed_us = monotonic_now_us() - td0;

    uint32_t pres_after = 0u;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, NULL, NULL, &pres_after));
    CHECK(pres_after >= pres_before + 2u);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur_page == 3u);
    rd_position_t latest_pos;
    CHECK(rd_session_get_position(sess, &latest_pos) == IKB_OK);
    CHECK(latest_pos.chapter_uid == 101u && latest_pos.text_offset > 0u);

    /* Confirm local .wrp & .wrq updated BEFORE releasing paused GET! */
    wr_position_t wrp_mid;
    CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &wrp_mid) == WR_OK);
    CHECK(wrp_mid.offset == latest_pos.text_offset);

    pthread_mutex_lock(&st.mu);
    CHECK(!st.release_get); /* Strict event-order proof: turns finished BEFORE GET released! */
    st.release_get = true;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);

    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* After old sync completes, latest local position MUST remain recoverable & pending! */
    wr_position_t wrp_after;
    wr_sync_record_t wrq_after;
    CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &wrp_after) == WR_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_after) == WR_OK);
    CHECK(wrp_after.offset == latest_pos.text_offset);
    CHECK(wrq_after.local.offset == latest_pos.text_offset);
    CHECK(wrq_after.pending && !wrq_after.blocked);

    printf("    [P1-Timing %s] idle_turn=%.2f ms, 2_turns_during_blocked_GET=%.2f ms\n",
           use_dynamic ? "dynamic" : "static",
           (double)idle_us / 1000.0, (double)delayed_us / 1000.0);

    /* Part B: Pause background prefetch download for uncached 103, switch to cached 101! */
    char ikc_103[640], wrz_103[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 103, ikc_103, sizeof(ikc_103)) == WR_OK);
    CHECK(wr_raw_chapter_path(ic, &book_a, 103, wrz_103, sizeof(wrz_103)) == WR_OK);
    (void)unlink(ikc_103);
    (void)unlink(wrz_103);

    /* Jump to chapter 102 via TOC -> immediately triggers WRA_JOB_PREFETCH(103)! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    pthread_mutex_lock(&st.mu);
    st.pause_dl   = true;
    st.dl_started = false;
    st.release_dl = false;
    pthread_mutex_unlock(&st.mu);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "第二章"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);

    pthread_mutex_lock(&st.mu);
    while (!st.dl_started) {
        pthread_cond_wait(&st.cv, &st.mu);
    }
    pthread_mutex_unlock(&st.mu);

    /* WHILE prefetch(103) is blocked on HTTP, open TOC and switch to cached chapter 101! */
    CHECK(ibr_pal_posix_get_last_frame(pal_p, NULL, NULL, &pres_before));
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "第一章"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, NULL, NULL, &pres_after));
    CHECK(pres_after > pres_before);

    pthread_mutex_lock(&st.mu);
    CHECK(!st.release_dl); /* Switched to cached chapter 101 BEFORE prefetch HTTP released! */
    st.release_dl = true;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);

    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    g_p1_slow = NULL;
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    rm_rf(root_dir);
}

static void test_p1_nonblocking_slow_network_page_turns(void) {
    run_p1_slow_network_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_p1_slow_network_for_entry(true);
#endif
}

/* =========================================================================
 * Test 7 (Plan B P1): Verified Cloud Resume Baseline (600 -> 610) &
 *                     Conflict Resolution Modal (650: Use Cloud / Keep Local)
 * ========================================================================= */
typedef struct {
    pthread_mutex_t mu;
    bool            cancelled;
    bool            fail_network;
    bool            present;
    int32_t         chapter_uid;
    int32_t         chapter_idx;
    int32_t         chapter_offset;
    int32_t         percent;
    int64_t         updated;
    int             get_count;
    int             post_count;
    int32_t         last_post_offset;
} p1_sync_mock_t;

static p1_sync_mock_t *g_p1_sync = NULL;

static void *p1_sync_create(void) {
    if (g_p1_sync != NULL) {
        pthread_mutex_lock(&g_p1_sync->mu);
        g_p1_sync->cancelled = false;
        pthread_mutex_unlock(&g_p1_sync->mu);
    }
    return g_p1_sync;
}
static void  p1_sync_destroy(void *raw) { (void)raw; }

static void p1_sync_set_cancelled(void *raw, bool cancelled) {
    p1_sync_mock_t *st = (p1_sync_mock_t *)raw;
    if (st == NULL) return;
    pthread_mutex_lock(&st->mu);
    st->cancelled = cancelled;
    pthread_mutex_unlock(&st->mu);
}

static wr_err_t p1_sync_http_req(void *raw, const wr_http_req_t *req,
                                 wr_http_on_header_cb on_hdr,
                                 wr_http_on_body_cb on_body,
                                 void *cb_ctx, wr_http_resp_t *resp) {
    (void)on_hdr;
    p1_sync_mock_t *st = (p1_sync_mock_t *)raw;
    resp->status_code = 200;

    pthread_mutex_lock(&st->mu);
    if (st->cancelled) {
        pthread_mutex_unlock(&st->mu);
        return WR_ERR_ABORTED;
    }
    if (st->fail_network) {
        pthread_mutex_unlock(&st->mu);
        resp->status_code = 503;
        return WR_ERR_HTTP;
    }

    if (strstr(req->url, "/book/getProgress") != NULL) {
        st->get_count++;
        bool pres     = st->present;
        int32_t uid   = st->chapter_uid;
        int32_t cidx  = st->chapter_idx;
        int32_t off   = st->chapter_offset;
        int32_t pct   = st->percent;
        int64_t upd   = st->updated;
        pthread_mutex_unlock(&st->mu);

        char body[320];
        if (!pres) {
            snprintf(body, sizeof(body), "{\"book\":null}");
        } else {
            snprintf(body, sizeof(body),
                     "{\"book\":{\"bookId\":\"BOOK_A\",\"chapterUid\":%d,"
                     "\"chapterIdx\":%d,\"chapterOffset\":%d,\"progress\":%d,"
                     "\"updateTime\":%lld}}",
                     (int)uid, (int)cidx, (int)off, (int)pct, (long long)upd);
        }
        (void)on_body((const uint8_t *)body, strlen(body), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/feature") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"feature\":{\"guest_token\":\"tok_sync\"}}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/read") != NULL) {
        const char *rb = (req->body != NULL) ? (const char *)req->body : "";
        int32_t uid = 101, cidx = 1, off = 0, pct = 20;
        (void)extract_json_int_field(rb, "chapterUid", &uid);
        (void)extract_json_int_field(rb, "chapterIdx", &cidx);
        (void)extract_json_int_field(rb, "chapterOffset", &off);
        (void)extract_json_int_field(rb, "progress", &pct);
        st->present          = true;
        st->chapter_uid      = uid;
        st->chapter_idx      = cidx;
        st->chapter_offset   = off;
        st->percent          = pct;
        st->updated         += 10LL;
        st->post_count++;
        st->last_post_offset = off;
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"succ\":1}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    pthread_mutex_unlock(&st->mu);
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t k_p1_sync_http = {
    p1_sync_create,
    p1_sync_http_req,
    p1_sync_set_cancelled,
    p1_sync_destroy
};

/* Helper: Write a clean TEXT_VERBATIM .ikc for BookA uid=101 whose text length
 * guarantees >= 4 pages and exact UTF-16 offset 600 -> next page == 610! */
static bool ensure_parent_dir_test(const char *path) {
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (slash != NULL && slash != tmp) {
        *slash = '\0';
        return wr_store_ensure_dir(tmp) == WR_OK;
    }
    return true;
}

static bool write_plain_ikc_for_chapter(wr_client_t *ic, const wr_book_t *book,
                                        int32_t uid, const char *text, uint32_t text_len) {
    char ikc_path[640];
    if (wr_ikc_chapter_path(ic, book, uid, ikc_path, sizeof(ikc_path)) != WR_OK
        || !ensure_parent_dir_test(ikc_path)) {
        return false;
    }
    ikb_stdio_file_t sf;
    ikb_io_t io;
    if (ikb_stdio_open_rw(&sf, ikc_path, true, &io) != IKB_OK) {
        return false;
    }
    ikc_build_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.chapter_uid   = (uint32_t)uid;
    meta.flags         = IKC_FLAG_TEXT_VERBATIM;
    meta.text_codec    = (uint8_t)IKB_CODEC_RAW;
    meta.compute_utf16 = true;
    meta.text          = text;
    meta.text_size     = text_len;
    ikc_header_t hdr;
    ikb_err_t err = ikc_write(&io, &meta, NULL, NULL, NULL, &hdr);
    ikb_stdio_close(&sf);
    return err == IKB_OK;
}

/* Construct ASCII chapter text for BookA uid=101 so that at 684x1216 / 28px:
 *   - UTF-16 offset 600 lies on page 0, and
 *   - page 1 starts at EXACTLY UTF-16 offset 610! */
static bool build_tuned_600_610_chapter(wr_client_t *ic, const wr_book_t *book,
                                        const ibr_pal_t *pal) {
    rd_layout_cfg_t lcfg;
    rd_layout_cfg_default(&lcfg);
    lcfg.viewport_w    = 684u;
    lcfg.viewport_h    = 1216u;
    lcfg.base_size_px  = 28u;
    /* Match ibr_core default preset (line_gap=15%, para_gap=42%, margins=24/20, bottom>=44) */
    lcfg.line_gap      = (int16_t)((28u * 15u + 50u) / 100u);
    lcfg.para_gap      = (int16_t)((28u * 42u + 50u) / 100u);
    lcfg.margin_left   = 24u;
    lcfg.margin_right  = 24u;
    lcfg.margin_top    = 20u;
    lcfg.margin_bottom = 44u;
    lcfg.cjk_latin_gap = 0;

    /* Probe exact non-wrapping lines per page using short 10-char lines ("0123456789\n") */
    char tuned[4096];
    size_t lp = 0u;
    for (int i = 0; i < 120; i++) {
        int n = snprintf(tuned + lp, sizeof(tuned) - lp, "0123456789\n");
        lp += (size_t)n;
    }
    tuned[--lp] = '\0';
    if (!write_plain_ikc_for_chapter(ic, book, 101, tuned, (uint32_t)lp)) {
        return false;
    }

    wr_ikb_stdio_chapter_t sch;
    if (wr_ikb_open_stdio_chapter(ic, book, 101, NULL, &sch) != WR_OK) {
        return false;
    }
    void *owner = NULL;
    ikc_chapter_view_t view;
    ikb_err_t err = ikc_load_meta_and_text(&sch.reader, &pal->large_alloc, &pal->large_alloc,
                                           &owner, &view);
    wr_ikb_close_stdio_chapter(&sch);
    if (err != IKB_OK) {
        return false;
    }

    rd_layout_t lay;
    memset(&lay, 0, sizeof(lay));
    err = rd_layout_build(&lay, &view, &pal->book_font, &lcfg, &pal->large_alloc);
    uint32_t lines_p0 = 0u;
    if (err == IKB_OK && lay.page_count >= 2u) {
        lines_p0 = rd_layout_page_offset(&lay, 1u) / 11u;
        rd_layout_free(&lay);
    }
    pal->large_alloc.free(pal->large_alloc.ctx, owner);
    if (lines_p0 < 2u) {
        return false;
    }

    /* Distribute 610 bytes evenly across lines_p0 non-wrapping lines (each ~18-24 chars
     * at 28px on 684px -> guaranteed 0 wrapping!) so page 1 starts at LITERALLY 610! */
    uint32_t base_per_line = 610u / lines_p0;
    uint32_t rem           = 610u % lines_p0;
    lp = 0u;
    for (uint32_t li = 0u; li < lines_p0; li++) {
        uint32_t want = base_per_line + ((li < rem) ? 1u : 0u);
        for (uint32_t c = 0u; c + 1u < want; c++) {
            tuned[lp++] = (char)('a' + (c % 26u));
        }
        tuned[lp++] = '\n';
    }
    for (uint32_t li = 0u; li < 120u && lp + 24u < sizeof(tuned); li++) {
        int n = snprintf(tuned + lp, sizeof(tuned) - lp, "0123456789abcdef\n");
        lp += (size_t)n;
    }
    tuned[--lp] = '\0';
    if (!write_plain_ikc_for_chapter(ic, book, 101, tuned, (uint32_t)lp)) {
        return false;
    }

    if (wr_ikb_open_stdio_chapter(ic, book, 101, NULL, &sch) != WR_OK) {
        return false;
    }
    owner = NULL;
    err = ikc_load_meta_and_text(&sch.reader, &pal->large_alloc, &pal->large_alloc,
                                 &owner, &view);
    wr_ikb_close_stdio_chapter(&sch);
    if (err != IKB_OK) {
        return false;
    }
    memset(&lay, 0, sizeof(lay));
    err = rd_layout_build(&lay, &view, &pal->book_font, &lcfg, &pal->large_alloc);
    uint32_t page_start = 0u;
    if (err == IKB_OK && lay.page_count >= 2u) {
        page_start = rd_layout_page_offset(&lay, 1u);
        rd_layout_free(&lay);
    }
    pal->large_alloc.free(pal->large_alloc.ctx, owner);
    return page_start == 610u;
}

static void delete_book_progress_files(wr_client_t *ic, const char *book_id, int32_t ver) {
    const char *exts[4] = { "wrp", "wrp.bak", "wrq", "wrq.bak" };
    for (int i = 0; i < 4; i++) {
        char p[640];
        if (wr_store_progress_path(ic, book_id, ver, exts[i], p, sizeof(p)) == WR_OK) {
            (void)unlink(p);
        }
    }
}

static void run_p1_cloud_sync_and_conflict_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p1_sync_dyn" : "p1_sync_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;
    CHECK(build_tuned_600_610_chapter(ic, &book_a, &pal));
    delete_book_progress_files(ic, "BOOK_A", 1);

    p1_sync_mock_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    st.present        = true;
    st.chapter_uid    = 101;
    st.chapter_idx    = 1;
    st.chapter_offset = 600;
    st.percent        = 20;
    st.updated        = 1800000000LL;
    g_p1_sync = &st;

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.cache_dir            = cache_dir;
    scfg.default_font_size_px = 28u;
    scfg.enable_prerender     = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p1_sync_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* ---- 7A: First Cloud Resume from 600 -> Turn to 610 -> 1 POST -> Confirmed -> Restart ---- */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* Verified baseline 600 adopted with pending=false, blocked=false, known=true! */
    wr_sync_record_t rec;
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.known && !rec.pending && !rec.blocked);
    CHECK(rec.base.present && rec.base.chapter_uid == 101 && rec.base.chapter_offset == 600);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(600u >= pinfo.text_offset && 600u < pinfo.text_end_offset);

    /* Turn 1 page -> lands at EXACT UTF-16 offset 610! */
    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.pending && !rec.blocked && rec.known);
    CHECK(rec.units == 610 && rec.base.chapter_offset == 600);

    /* Sync once -> EXACTLY 1 POST of 610, readback confirms pending=false, blocked=false! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 1 && st.last_post_offset == 610 && st.chapter_offset == 610);

    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked && rec.known);
    CHECK(rec.base.chapter_offset == 610);

    /* Restart provider -> reopen BookA -> still restores exact 610 page! */
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(610u >= pinfo.text_offset && 610u < pinfo.text_end_offset);

    /* ---- 7B: Conflict Detection (0 POST) + Dismiss + Use Cloud (650) ---- */
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);

    delete_book_progress_files(ic, "BOOK_A", 1);
    pthread_mutex_lock(&st.mu);
    st.chapter_offset = 600;
    st.updated        = 1800000000LL;
    st.post_count     = 0;
    pthread_mutex_unlock(&st.mu);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* local 600 -> 610 */

    /* Another device advances server 600 -> 650! */
    pthread_mutex_lock(&st.mu);
    st.chapter_offset = 650;
    st.updated        = 1800000100LL;
    pthread_mutex_unlock(&st.mu);

    /* Auto-sync via exit -> MUST send 0 POST, keep blocked=true, show conflict modal! */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 0);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    ibr_view_desc_t vd;
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.title != NULL && strstr(vd.modal.title, "冲突") != NULL);
    CHECK(vd.modal.body != NULL && strstr(vd.modal.body, "610") != NULL
          && strstr(vd.modal.body, "650") != NULL);
    CHECK(vd.modal.button_count == 3u);

    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.pending && rec.blocked);

    /* Dismiss -> returns to shelf, record stays blocked; clicking Sync reopens modal with 0 POST */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_DISMISS) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 0);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Choose USE_CLOUD -> lands on 650, pending=false, blocked=false; next turn syncs cleanly! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(650u >= pinfo.text_offset && 650u < pinfo.text_end_offset);

    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked && rec.known && rec.base.chapter_offset == 650);

    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 1 && st.chapter_offset > 650);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked);

    /* ---- 7C: Conflict + KEEP_LOCAL (with network failure retry -> then succeeds!) ---- */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);

    delete_book_progress_files(ic, "BOOK_A", 1);
    pthread_mutex_lock(&st.mu);
    st.chapter_offset = 600;
    st.updated        = 1800000000LL;
    st.post_count     = 0;
    st.fail_network   = false;
    pthread_mutex_unlock(&st.mu);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* local -> 610 */

    pthread_mutex_lock(&st.mu);
    st.chapter_offset = 650;
    st.updated        = 1800000200LL;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 0 && ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Inject network failure during KEEP_LOCAL push -> record stays retryable (pending=true, blocked=false)! */
    pthread_mutex_lock(&st.mu);
    st.fail_network = true;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_KEEP_LOCAL) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 0);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.pending && !rec.blocked && rec.known && rec.units == 610
          && rec.base.chapter_offset == 650);

    /* Restore network -> retry Sync -> pushes 610 and confirms! */
    pthread_mutex_lock(&st.mu);
    st.fail_network = false;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 1 && st.chapter_offset == 610);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked && rec.known && rec.base.chapter_offset == 610);

    /* Subsequent page turn syncs cleanly */
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 2 && st.chapter_offset > 610);

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    g_p1_sync = NULL;
    pthread_mutex_destroy(&st.mu);
    rm_rf(root_dir);
}

static void test_p1_verified_cloud_resume_and_conflict_resolution(void) {
    run_p1_cloud_sync_and_conflict_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_p1_cloud_sync_and_conflict_for_entry(true);
#endif
}

/* =========================================================================
 * Test 8 (Plan B P1): Late Chapter Materialization Must Never Undo Navigation
 * ========================================================================= */
static void run_p1_late_materialize_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p1_latemat_dyn" : "p1_latemat_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    /* Measure valid non-zero cloud UTF-16 offset inside BookA uid=102, then remove 102.ikc! */
    CHECK(wr_raw_chapter_unpack_to_ikc(ic, &book_a, 102) == WR_OK);
    int32_t cloud_u16 = -1;
    uint32_t expected_u8 = 0u;
    for (uint32_t cand = 3600u; cand < 3630u; cand++) {
        if (wr_ikb_chapter_utf8_to_utf16(ic, &book_a, 102, cand, &cloud_u16) == WR_OK
            && cloud_u16 > 0) {
            expected_u8 = cand;
            break;
        }
    }
    CHECK(cloud_u16 > 0 && expected_u8 >= 3600u);

    char ikc_a_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_a_102, sizeof(ikc_a_102)) == WR_OK);

    /* Save shelf with BookA (cloud hint at uid=102, cloud_u16) and BookB */
    wr_book_t sbooks[2];
    memset(sbooks, 0, sizeof(sbooks));
    snprintf(sbooks[0].book_id, sizeof(sbooks[0].book_id), "%s", "BOOK_A");
    snprintf(sbooks[0].title, sizeof(sbooks[0].title), "%s", "甲书 · 补章防劫持");
    snprintf(sbooks[0].author, sizeof(sbooks[0].author), "%s", "作者甲");
    snprintf(sbooks[0].format_str, sizeof(sbooks[0].format_str), "%s", "epub");
    sbooks[0].format                  = WR_FORMAT_EPUB;
    sbooks[0].version                 = 1;
    sbooks[0].chapter_size            = 3;
    sbooks[0].progress_chapter_uid    = 102;
    sbooks[0].progress_chapter_idx    = 2;
    sbooks[0].progress_chapter_offset = cloud_u16;
    sbooks[0].read_update_time        = 1890000000LL;

    snprintf(sbooks[1].book_id, sizeof(sbooks[1].book_id), "%s", "BOOK_B");
    snprintf(sbooks[1].title, sizeof(sbooks[1].title), "%s", "乙书");
    snprintf(sbooks[1].author, sizeof(sbooks[1].author), "%s", "作者乙");
    snprintf(sbooks[1].format_str, sizeof(sbooks[1].format_str), "%s", "epub");
    sbooks[1].format       = WR_FORMAT_EPUB;
    sbooks[1].version      = 1;
    sbooks[1].chapter_size = 2;
    CHECK(wr_store_save_shelf(ic, sbooks, 2u) == WR_OK);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Capture direct-cache-hit baseline page & framebuffer hash for (102, cloud_u16) */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    uint32_t direct_page = sess->cur_page;
    CHECK(direct_page > 0u);
    rd_fb_t fb_dir;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_dir, NULL, NULL));
    size_t fb_len = (size_t)fb_dir.stride * (size_t)fb_dir.height;
    uint64_t direct_hash = fnv1a_bytes(fb_dir.pixels, fb_len);

    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    ibr_event_t ev_prev = { IBR_EVT_KEY, IBR_KEY_PREV, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* ---- Group A: User turns 102 (placeholder) -> 103 (cached) BEFORE 102 finishes! ---- */
    CHECK(unlink(ikc_a_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Turn to cached chapter 103 and advance 1 page inside 103! */
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    uint32_t page_103   = sess->cur_page;
    uint32_t anchor_103 = sess->anchor_offset;
    CHECK(anchor_103 > 0u);
    rd_fb_t fb_103;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_103, NULL, NULL));
    uint64_t hash_103 = fnv1a_bytes(fb_103.pixels, fb_len);

    /* Release paused 102 materialization & poll UI! */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(file_exists_reg(ikc_a_102));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* Current chapter, page, anchor, framebuffer, and disk .wrp MUST STAY ON 103! */
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK(sess->cur_page == page_103 && sess->anchor_offset == anchor_103);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_103, NULL, NULL));
    CHECK(fnv1a_bytes(fb_103.pixels, fb_len) == hash_103);
    wr_position_t disk_pos;
    CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &disk_pos) == WR_OK);
    CHECK(disk_pos.uid == 103 && disk_pos.offset == anchor_103);

    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* ---- Group B (Control): Stay on 102 waiting -> lands on exact direct-cache page! ---- */
    CHECK(unlink(ikc_a_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(sess->cur_page == direct_page);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);
    rd_fb_t fb_ctrl;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_ctrl, NULL, NULL));
    CHECK(fnv1a_bytes(fb_ctrl.pixels, fb_len) == direct_hash);

    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* ---- Group C: Leave 102 -> 103 -> manually return to 102 BEFORE 102 finishes ---- */
    CHECK(unlink(ikc_a_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* -> 103 (cancels pending!) */
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_uid == 103u);
    CHECK(ibr_shell_handle_event(shell, &ev_prev, NULL) == IKB_OK); /* manually back to 102 */
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);
    CHECK(ibr_shell_reader_session(shell)->cur.missing);

    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* Must NOT hijack back to old cloud_u16 page (`direct_page`); stays at manual return page 0! */
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(sess->cur_page != direct_page);

    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* ---- Group D: Switch to BookB AND Close+Reopen BookA(101) while BookA(102) pending ---- */
    CHECK(unlink(ikc_a_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "乙书"));
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_uid == 101u);
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && strstr(sess->cur.view.text, "BookB_Bravo") != NULL);
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* Close + Reopen same book (BookA on chapter 101 via TOC) while old 102 job finishes! */
    CHECK(unlink(ikc_a_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_reader_session(shell)->cur.missing && ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(de.prov->on_select_item(pctx, 0u) == IKB_OK); /* reopen BookA at chapter 101 */
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_uid == 101u);
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);

    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_p1_late_materialization_never_undoes_navigation(void) {
    run_p1_late_materialize_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_p1_late_materialize_for_entry(true);
#endif
}

/* =========================================================================
 * Test 9 (Plan B P2): Wake Re-Check of Active Placeholder Chapter &
 *                     Fail-Closed Mount Guard (0 Storage Reads on Fail)
 * ========================================================================= */
typedef struct {
    ikb_err_t (*orig_reattach)(void *ctx);
    void       *orig_fs_ctx;
    bool        fail_reattach;
    uint32_t    storage_begin_calls;
} p2_wake_guard_t;

static ikb_err_t wrapped_reattach_all(void *raw) {
    p2_wake_guard_t *g = (p2_wake_guard_t *)raw;
    if (g->fail_reattach) {
        return IKB_ERR_IO;
    }
    return g->orig_reattach(g->orig_fs_ctx);
}

static bool p2_storage_begin(void *raw, void **out_tok) {
    p2_wake_guard_t *g = (p2_wake_guard_t *)raw;
    g->storage_begin_calls++;
    *out_tok = g;
    return true;
}

static void p2_storage_end(void *raw, void *tok) {
    (void)raw;
    (void)tok;
}

static void run_p2_wake_recheck_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p2_wake_dyn" : "p2_wake_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    char ikc_a_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_a_102, sizeof(ikc_a_102)) == WR_OK);

    const uint32_t target_off = 1400u;
    wr_position_t pos_102;
    memset(&pos_102, 0, sizeof(pos_102));
    pos_102.uid      = 102;
    pos_102.offset   = target_off;
    pos_102.chapter  = 2u;
    pos_102.chapters = 3u;
    pos_102.page     = 2u;
    pos_102.pages    = 4u;
    pos_102.sequence = 10u;
    pos_102.updated  = 1735600100LL;
    CHECK(wr_sync_save_position(ic, "BOOK_A", 1, &pos_102) == WR_OK);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    p2_wake_guard_t guard;
    memset(&guard, 0, sizeof(guard));
    guard.orig_reattach = pal.fs.reattach_all;
    guard.orig_fs_ctx   = pal.fs.ctx;
    /* Keep other fs callbacks bound to pal_p; only override reattach_all via a thin
     * wrapper? Wait: pal.fs.ctx is shared by all fs callbacks, so wrap only when
     * testing failed mount via a small proxy pal_fs! Actually we can save pal.fs.ctx
     * and set a custom pal.fs.reattach_all only if we dispatch to orig_fs_ctx! */
    static p2_wake_guard_t *s_guard = NULL;
    s_guard = &guard;
    /* Use a tiny thunk with original pal.fs.ctx untouched for open_read/close_io/detach_all */
    /* We'll intercept via a dedicated static helper below — wait: C11 has no nested funcs,
     * so let's instead put pal.fs.reattach_all to a file-scope thunk using a global pointer! */
    (void)wrapped_reattach_all;
    (void)s_guard;

    wra_platform_hooks_t phooks;
    phooks.ctx           = &guard;
    phooks.storage_begin = p2_storage_begin;
    phooks.storage_end   = p2_storage_end;

    /* Note: pal.fs.reattach_all fails automatically whenever a detached file cannot be
     * reopened, OR we can install our file-scope reattach interceptor! Let's install
     * file-scope interceptor right below via global pointer. */
    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_hooks(&phooks);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Part A: 102 finishes materializing on disk BEFORE UI polls -> Suspend drops comp_ring ->
     * Resume renders real content immediately with ZERO key press & ZERO re-download! */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Materialize 102 on disk, DO NOT poll UI yet! */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(file_exists_reg(ikc_a_102));

    /* Suspend drops completion ring & closes open files */
    ibr_event_t ev_sus = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    ibr_event_t ev_res = { IBR_EVT_RESUME,  IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);

    /* Resume (offline -> 0 network!) -> MUST immediately render 102 with ZERO key presses! */
    CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(sess->cur_page > 0u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(target_off >= pinfo.text_offset && target_off < pinfo.text_end_offset);

    /* Part B: 102 still pending (.wrz only) at wake -> AT MOST 1 fresh materialize job queued! */
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    CHECK(unlink(ikc_a_102) == 0);
    CHECK(wr_sync_save_position(ic, "BOOK_A", 1, &pos_102) == WR_OK);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    /* Drain pre-suspend job without executing? Instead suspend BEFORE stepping -> old job
     * becomes stale (old suspend_epoch) and wake queues AT MOST 1 fresh job! */
    CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
    /* Step the stale pre-suspend job while suspended -> must abort immediately */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(!file_exists_reg(ikc_a_102));
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);

    /* Part C: Corrupt 102.ikc at wake -> 0 reload loops, 0 new jobs, retryable after repair! */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    CHECK(unlink(ikc_a_102) == 0);
    CHECK(wr_sync_save_position(ic, "BOOK_A", 1, &pos_102) == WR_OK);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
    while (ibr_pal_posix_step_io(pal_p)) {}
    /* Corrupt 102.ikc on disk during sleep! */
    CHECK(write_raw_file(ikc_a_102, "CORRUPT_WAKE_IKC", 16u));

    ibr_shell_stats_t st_pre;
    ibr_shell_get_stats(shell, &st_pre);
    CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u); /* No download/materialize loop! */
    ibr_shell_stats_t st_post;
    ibr_shell_get_stats(shell, &st_post);
    CHECK(st_post.chapter_reloads_failed == st_pre.chapter_reloads_failed);

    /* Repair 102.ikc on disk and trigger RETRY_RELOAD -> succeeds cleanly! */
    CHECK(unlink(ikc_a_102) == 0);
    CHECK(wr_raw_chapter_unpack_to_ikc(ic, &book_a, 102) == WR_OK);
    CHECK(de.prov->on_action(pctx, WRA_ACT_RETRY_RELOAD) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static p2_wake_guard_t *g_reattach_guard = NULL;

static ikb_err_t fail_guard_reattach_all(void *fs_ctx) {
    if (g_reattach_guard != NULL && g_reattach_guard->fail_reattach) {
        return IKB_ERR_IO;
    }
    return g_reattach_guard->orig_reattach(fs_ctx);
}

static void run_p2_failed_reattach_zero_reads_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p2_mnt_dyn" : "p2_mnt_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);
    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;
    wr_position_t pos_102;
    memset(&pos_102, 0, sizeof(pos_102));
    pos_102.uid = 102; pos_102.offset = 1400u; pos_102.chapter = 2u; pos_102.chapters = 3u;
    pos_102.page = 1u; pos_102.pages = 4u; pos_102.sequence = 5u; pos_102.updated = 1735600100LL;
    CHECK(wr_sync_save_position(ic, "BOOK_A", 1, &pos_102) == WR_OK);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    p2_wake_guard_t guard;
    memset(&guard, 0, sizeof(guard));
    guard.orig_reattach = pal.fs.reattach_all;
    guard.orig_fs_ctx   = pal.fs.ctx;
    g_reattach_guard    = &guard;
    pal.fs.reattach_all = fail_guard_reattach_all;

    wra_platform_hooks_t phooks = { &guard, p2_storage_begin, p2_storage_end };

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_hooks(&phooks);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_pal_posix_step_io(pal_p)); /* 102.ikc materialized, not polled yet */

    ibr_event_t ev_sus = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    ibr_event_t ev_res = { IBR_EVT_RESUME,  IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);

    /* Simulate failed mount on resume -> MUST return error & perform 0 storage reads! */
    guard.fail_reattach       = true;
    guard.storage_begin_calls = 0u;
    CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_ERR_IO);
    CHECK(guard.storage_begin_calls == 0u);

    /* Now mount succeeds -> resume re-checks placeholder & renders real 102 immediately! */
    guard.fail_reattach = false;
    CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
    CHECK(guard.storage_begin_calls >= 1u);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);
    g_reattach_guard = NULL;

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_p2_wake_recheck_active_placeholder_chapter(void) {
    run_p2_wake_recheck_for_entry(false);
    run_p2_failed_reattach_zero_reads_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_p2_wake_recheck_for_entry(true);
    run_p2_failed_reattach_zero_reads_for_entry(true);
#endif
}

/* =========================================================================
 * Test 10 (Plan B P2): 1,000-Chapter Batch Catalog Query & Mixed States
 * ========================================================================= */
static bool build_1000_chapter_ikb_only_book(const char *cache_dir) {
    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    if (ic == NULL) return false;

    wr_book_t bk;
    memset(&bk, 0, sizeof(bk));
    snprintf(bk.book_id, sizeof(bk.book_id), "%s", "BOOK_1K");
    snprintf(bk.title, sizeof(bk.title), "%s", "千章整书批量查询测试");
    snprintf(bk.author, sizeof(bk.author), "%s", "测试作者");
    snprintf(bk.format_str, sizeof(bk.format_str), "%s", "epub");
    bk.format       = WR_FORMAT_EPUB;
    bk.version      = 1;
    bk.chapter_size = 1000;

    const uint32_t N = 1000u;
    wr_chapter_t *cat = (wr_chapter_t *)calloc(N, sizeof(*cat));
    ikb_toc_input_t *toc = (ikb_toc_input_t *)calloc(N, sizeof(*toc));
    if (cat == NULL || toc == NULL) {
        free(cat);
        free(toc);
        wr_client_destroy(ic);
        return false;
    }

    for (uint32_t i = 0u; i < N; i++) {
        cat[i].chapter_uid = (int32_t)(1001u + i);
        cat[i].chapter_idx = (int32_t)(i + 1u);
        cat[i].level       = 1;
        snprintf(cat[i].title, sizeof(cat[i].title), "第 %u 章", (unsigned)(i + 1u));
        toc[i].chapter_index = i;
        toc[i].title         = cat[i].title;
        toc[i].title_len     = (uint16_t)strlen(cat[i].title);
        toc[i].level         = 0u;
    }

    bool ok = (wr_store_save_shelf(ic, &bk, 1u) == WR_OK)
           && (wr_store_save_catalog(ic, &bk, cat, N) == WR_OK);

    char ikb_path[640];
    ok = ok && (wr_ikb_book_path(ic, &bk, ikb_path, sizeof(ikb_path)) == WR_OK)
            && ensure_parent_dir_test(ikb_path);

    ikb_stdio_file_t sf;
    ikb_io_t dst_io;
    ok = ok && (ikb_stdio_open_rw(&sf, ikb_path, true, &dst_io) == IKB_OK);

    ikb_merger_t merger;
    if (ok) {
        ikb_book_meta_buf_t mbuf = { NULL, 0u, 0u };
        ok = (ikb_merge_begin(&merger, &dst_io, &mbuf, NULL, toc, N, N,
                              ikb_stdio_alloc_ptr()) == IKB_OK);
    }

    ikb_grow_io_t ch_mem;
    ikb_io_t ch_io;
    ikb_grow_io_init(&ch_mem, false, &ch_io);

    for (uint32_t i = 0u; ok && i < N; i++) {
        char txt[96];
        int n = snprintf(txt, sizeof(txt), "Chapter %u UID=%u body text.",
                         (unsigned)(i + 1u), (unsigned)(1001u + i));
        ch_mem.size = 0u;
        ikc_build_meta_t cm;
        memset(&cm, 0, sizeof(cm));
        cm.chapter_uid   = 1001u + i;
        cm.flags         = IKC_FLAG_TEXT_VERBATIM;
        cm.text_codec    = (uint8_t)IKB_CODEC_RAW;
        cm.compute_utf16 = true;
        cm.text          = txt;
        cm.text_size     = (uint32_t)n;
        ikc_header_t hdr;
        if (ikc_write(&ch_io, &cm, NULL, NULL, NULL, &hdr) != IKB_OK
            || ikb_merge_add_ikc(&merger, &ch_io, false) != IKB_OK) {
            ok = false;
        }
    }

    if (ok) {
        ok = (ikb_merge_finish(&merger) == IKB_OK);
    } else {
        ikb_merge_abort(&merger);
    }
    ikb_stdio_close(&sf);

    char sjson_path[640];
    snprintf(sjson_path, sizeof(sjson_path), "%s/session.json", cache_dir);
    const char *sjson = "{\"vid\":\"77001\",\"access_token\":\"offline_test_token\"}\n";
    ok = ok && write_raw_file(sjson_path, sjson, strlen(sjson));

    ikb_grow_io_free(&ch_mem);
    free(toc);
    free(cat);
    wr_client_destroy(ic);
    return ok;
}

static void run_p2_batch_catalog_for_entry(bool use_dynamic) {
    /* ---- Part A: 1,000-chapter book.ikb-only single-pass batch query ---- */
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "p2_1k_dyn" : "p2_1k_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(build_1000_chapter_ikb_only_book(cache_dir));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Open catalog (1 book on shelf -> enters CATALOG directly) */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    wra_provider_stats_t wst;
    de.get_stats(pctx, &wst);
    CHECK(wst.catalog_batch_queries == 1u);
    CHECK(wst.last_catalog_ikb_opens == 1u);
    CHECK(wst.last_catalog_ikb_index_scans == 1u);
    CHECK(wst.last_catalog_ikb_header_reads == 1u);
    CHECK(wst.last_catalog_ikb_index_reads == 125u);

    ibr_view_desc_t vd;
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.item_count == 1000u);
    CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "就绪 1000/1000") != NULL);

    /* Open chapter #500 (index 499, UID 1500) -> actual chapter open works cleanly! */
    size_t open_before_ch = ibr_pal_posix_open_file_count(pal_p);
    CHECK(open_before_ch == 0u); /* Catalog batch query closed book.ikb handle! */
    CHECK(de.prov->on_select_item(pctx, 499u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 1500u);
    CHECK(strstr(sess->cur.view.text, "UID=1500") != NULL);
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);
    printf("    [P2-Catalog-1K %s] batch_queries=%u opens=%u scans=%u hdr_reads=%u idx_reads=%u (open_ch_handles=%zu)\n",
           use_dynamic ? "dynamic" : "static",
           (unsigned)wst.catalog_batch_queries,
           (unsigned)wst.last_catalog_ikb_opens,
           (unsigned)wst.last_catalog_ikb_index_scans,
           (unsigned)wst.last_catalog_ikb_header_reads,
           (unsigned)wst.last_catalog_ikb_index_reads,
           ibr_pal_posix_open_file_count(pal_p));

    /* Corrupt book.ikb CRC -> catalog refresh MUST mark all 1000 chapters as "损坏" (ready=0)! */
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);
    wr_book_t bk1k;
    memset(&bk1k, 0, sizeof(bk1k));
    snprintf(bk1k.book_id, sizeof(bk1k.book_id), "%s", "BOOK_1K");
    bk1k.version = 1;
    bk1k.format  = WR_FORMAT_EPUB;
    char ikb_1k[640];
    CHECK(wr_ikb_book_path(ic, &bk1k, ikb_1k, sizeof(ikb_1k)) == WR_OK);
    CHECK(write_raw_file(ikb_1k, "CORRUPT_IKB_HEADER_DATA", 23u));

    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 1000u);
    CHECK(strstr(vd.list.status_text, "就绪 0/1000") != NULL);
    ibr_list_item_t r0, r999;
    CHECK(vd.list.get_item(pctx, 0u, &r0) && r0.badge != NULL && strcmp(r0.badge, "损坏") == 0);
    CHECK(vd.list.get_item(pctx, 999u, &r999) && r999.badge != NULL && strcmp(r999.badge, "损坏") == 0);

    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    wr_client_destroy(ic);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);

    /* ---- Part B: Mixed-state catalog (ikc, book.ikb, 缺图, 待展开, 未缓存, 需购买, 损坏) ---- */
    make_temp_dir(use_dynamic ? "p2_mix_dyn" : "p2_mix_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    /* Extend BookA catalog to 7 chapters covering ALL states:
     *   0 (uid 101): standalone .ikc ready       -> "已就绪"
     *   1 (uid 102): pending .wrz only           -> "待展开"
     *   2 (uid 103): ready .ikc missing images   -> "缺图"
     *   3 (uid 104): book.ikb slice ONLY         -> "已就绪"
     *   4 (uid 105): uncached free               -> "未缓存"
     *   5 (uid 106): uncached paid               -> "需购买"
     *   6 (uid 107): corrupt .ikc                -> "损坏" */
    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    snprintf(book_a.title, sizeof(book_a.title), "%s", "甲书 · 混合状态目录");
    snprintf(book_a.format_str, sizeof(book_a.format_str), "%s", "epub");
    book_a.format       = WR_FORMAT_EPUB;
    book_a.version      = 1;
    book_a.chapter_size = 7;

    wr_chapter_t mcat[7];
    memset(mcat, 0, sizeof(mcat));
    for (int i = 0; i < 7; i++) {
        mcat[i].chapter_uid = 101 + i;
        mcat[i].chapter_idx = i + 1;
        mcat[i].level       = 1;
        snprintf(mcat[i].title, sizeof(mcat[i].title), "混测第 %d 章", i + 1);
    }
    mcat[5].paid = true;

    CHECK(wr_store_save_shelf(ic, &book_a, 1u) == WR_OK);
    CHECK(wr_store_save_catalog(ic, &book_a, mcat, 7u) == WR_OK);

    /* Create standalone 104.ikc, merge into book.ikb (only 104), then delete standalone 104.ikc
     * AND delete 102's accidental unpack if any -> actually create book.ikb containing ONLY 104! */
    const char *txt104 = "Chapter 104 embedded only inside book.ikb slice.";
    CHECK(write_plain_ikc_for_chapter(ic, &book_a, 104, txt104, (uint32_t)strlen(txt104)));
    /* Temporarily hide 102.wrz during merge so 102 stays WRZ-only after merge! */
    char wrz_102[640], wrz_102_hide[660], ikc_104[640], ikc_107[640];
    CHECK(wr_raw_chapter_path(ic, &book_a, 102, wrz_102, sizeof(wrz_102)) == WR_OK);
    snprintf(wrz_102_hide, sizeof(wrz_102_hide), "%s/hide_102.wrz", root_dir);
    CHECK(rename(wrz_102, wrz_102_hide) == 0);
    CHECK(wr_book_merge_to_ikb(ic, &book_a, NULL) == WR_OK);
    CHECK(rename(wrz_102_hide, wrz_102) == 0);
    CHECK(wr_ikc_chapter_path(ic, &book_a, 104, ikc_104, sizeof(ikc_104)) == WR_OK);
    CHECK(unlink(ikc_104) == 0); /* 104 now exists ONLY as book.ikb slice! */

    /* Write corrupt 107.ikc */
    CHECK(wr_ikc_chapter_path(ic, &book_a, 107, ikc_107, sizeof(ikc_107)) == WR_OK);
    CHECK(write_raw_file(ikc_107, "BROKEN_IKC_107", 14u));

    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    pcfg.manual_io_mode = true;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    CHECK(dual_entry_open(&de, use_dynamic));
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 7u);
    CHECK(strstr(vd.list.status_text, "就绪 3/7") != NULL); /* 101 + 103 + 104 */

    const char *expected_badges[7] = {
        "已就绪", "待展开", "缺图", "已就绪", "未缓存", "需购买", "损坏"
    };
    for (uint32_t i = 0u; i < 7u; i++) {
        ibr_list_item_t row;
        CHECK(vd.list.get_item(pctx, i, &row) && row.badge != NULL);
        CHECK(strcmp(row.badge, expected_badges[i]) == 0);
    }

    /* Open 104 (book.ikb slice) -> ready! */
    CHECK(de.prov->on_select_item(pctx, 3u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 104u);
    drain_manual_io_and_poll(pal_p, shell, 4);

    /* Open 103 (缺图) -> ready with IKC_FLAG_HAS_MISSING_IMAGES! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 2u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);

    /* Open 105 (未缓存) -> placeholder (missing == true)! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 4u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_reader_session(shell)->cur.missing
          && ibr_shell_reader_session(shell)->cur.chapter_uid == 105u);
    drain_manual_io_and_poll(pal_p, shell, 4);

    /* Open 107 (损坏) -> fails with format error and queues 0 background jobs! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 6u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    /* Return to catalog, open 102 (待展开) -> materialize -> return to catalog -> 4/7 ready! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 1u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    drain_manual_io_and_poll(pal_p, shell, 4);
    CHECK(!ibr_shell_reader_session(shell)->cur.missing);

    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK);
    CHECK(strstr(vd.list.status_text, "就绪 4/7") != NULL);
    ibr_list_item_t row1;
    CHECK(vd.list.get_item(pctx, 1u, &row1) && strcmp(row1.badge, "已就绪") == 0);

    /* Remove corrupt 107.ikc -> merge -> verify badges & re-entered catalog count (4/7)! */
    CHECK(unlink(ikc_107) == 0);
    CHECK(de.prov->on_action(pctx, WRA_ACT_MERGE_IKB) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK);
    CHECK(strstr(vd.list.status_text, "book.ikb") != NULL);
    const char *after_merge_badges[7] = {
        "已就绪", "已就绪", "缺图", "已就绪", "未缓存", "需购买", "未缓存"
    };
    for (uint32_t i = 0u; i < 7u; i++) {
        ibr_list_item_t row;
        CHECK(vd.list.get_item(pctx, i, &row) && row.badge != NULL);
        CHECK(strcmp(row.badge, after_merge_badges[i]) == 0);
    }
    CHECK(de.prov->on_back(pctx));
    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK);
    CHECK(strstr(vd.list.status_text, "就绪 4/7") != NULL);

    /* Delete cache -> badges & re-entered catalog consistent with disk (0/7)! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_DELETE_CACHE) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK);
    for (uint32_t i = 0u; i < 7u; i++) {
        ibr_list_item_t row;
        CHECK(vd.list.get_item(pctx, i, &row) && row.badge != NULL);
        CHECK(strcmp(row.badge, (i == 5u) ? "需购买" : "未缓存") == 0);
    }
    CHECK(de.prov->on_back(pctx));
    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK);
    CHECK(strstr(vd.list.status_text, "就绪 0/7") != NULL);

    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    wr_client_destroy(ic);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_p2_thousand_chapter_batch_catalog_and_mixed_states(void) {
    run_p2_batch_catalog_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_p2_batch_catalog_for_entry(true);
#endif
}

/* =========================================================================
 * Test 11 (QA Regressions):
 *   11A) First user page turn after pending .wrz cloud resume AND after
 *        WRA_ACT_CONFLICT_USE_CLOUD onto unmaterialized .wrz
 *   11B) WRA_JOB_REPAIR_IMAGES completing BEFORE WRA_JOB_FETCH_CLOUD_PROGRESS
 *        + WRA_ACT_MERGE_IKB + WRA_ACT_RETRY_RELOAD (no spurious .wrq,
 *        user_navigated stays false, cloud 600 resume still lands!)
 *   11C) Platform storage_begin() == false fail-closed guard during wra_init
 *        and WRA_ACT_LOGOUT + strict non-nesting SdAccessTransaction check
 * ========================================================================= */
typedef struct {
    void (*fn)(void *arg);
    void *arg;
} reorder_io_job_t;

typedef struct {
    ibr_pal_task_t   orig;
    reorder_io_job_t jobs[8];
    int              count;
    bool             capture;
} reorder_io_ctx_t;

static ikb_err_t reorder_submit_io(void *ctx, ibr_job_fn fn, void *arg) {
    reorder_io_ctx_t *rc = (reorder_io_ctx_t *)ctx;
    if (rc->capture && rc->count < 8) {
        rc->jobs[rc->count].fn  = fn;
        rc->jobs[rc->count].arg = arg;
        rc->count++;
        return IKB_OK;
    }
    return rc->orig.submit_io(rc->orig.ctx, fn, arg);
}

static ikb_err_t reorder_submit_prerender(void *ctx, ibr_job_fn fn, void *arg) {
    reorder_io_ctx_t *rc = (reorder_io_ctx_t *)ctx;
    return rc->orig.submit_prerender(rc->orig.ctx, fn, arg);
}

static void reorder_wait_prerender(void *ctx) {
    reorder_io_ctx_t *rc = (reorder_io_ctx_t *)ctx;
    if (rc->orig.wait_prerender != NULL) {
        rc->orig.wait_prerender(rc->orig.ctx);
    }
}

static void reorder_wait_idle(void *ctx) {
    reorder_io_ctx_t *rc = (reorder_io_ctx_t *)ctx;
    if (rc->orig.wait_idle != NULL) {
        rc->orig.wait_idle(rc->orig.ctx);
    }
}

static uint64_t reorder_clock_us(void *ctx) {
    reorder_io_ctx_t *rc = (reorder_io_ctx_t *)ctx;
    return rc->orig.clock_us(rc->orig.ctx);
}

static void run_qa_11a_pending_wrz_first_turn(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "qa11a_dyn" : "qa11a_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;
    delete_book_progress_files(ic, "BOOK_A", 1);

    /* Ensure 102 is strictly unmaterialized (.wrz only, no 102.ikc) */
    char ikc_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_102, sizeof(ikc_102)) == WR_OK);
    (void)unlink(ikc_102);

    p1_sync_mock_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    st.present        = true;
    st.chapter_uid    = 102;
    st.chapter_idx    = 2;
    st.chapter_offset = 600;
    st.percent        = 45;
    st.updated        = 1800000500LL;
    g_p1_sync = &st;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p1_sync_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* ---- Part 1: Pending .wrz cloud resume (102 @ 600) -> materialize -> 1st turn ---- */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    /* Step 1: FETCH_CLOUD_PROGRESS finishes -> opens pending 102.wrz -> queues MATERIALIZE */
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    /* Step 2: MATERIALIZE finishes -> notify_chapter_ready_at(102, u8_600) */
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);

    uint32_t expected_u8 = 0u;
    CHECK(wr_ikb_chapter_utf16_to_utf8(ic, &book_a, 102, 600, &expected_u8) == WR_OK);
    CHECK(expected_u8 > 0u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);

    wr_sync_record_t rec;
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.known && !rec.pending && !rec.blocked);
    CHECK(rec.base.chapter_uid == 102 && rec.base.chapter_offset == 600);

    /* VERY FIRST user page turn MUST NOT be swallowed! */
    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.pending && !rec.blocked && rec.known);
    CHECK(rec.local.uid == 102 && rec.units > 600);
    int32_t first_turn_u16 = rec.units;

    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 1 && st.last_post_offset == first_turn_u16);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked && rec.base.chapter_offset == first_turn_u16);

    /* ---- Part 2: WRA_ACT_CONFLICT_USE_CLOUD onto unmaterialized 102.wrz -> 1st turn ---- */
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* Reset: delete 102.ikc (back to .wrz only!) and start clean at 101 @ 0 */
    CHECK(unlink(ikc_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);
    pthread_mutex_lock(&st.mu);
    st.present        = true;
    st.chapter_uid    = 101;
    st.chapter_idx    = 1;
    st.chapter_offset = 0;
    st.updated        = 1800001000LL;
    st.post_count     = 0;
    pthread_mutex_unlock(&st.mu);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* local 101 moved forward */

    /* Another device jumps remote to unmaterialized 102 @ 600 */
    pthread_mutex_lock(&st.mu);
    st.chapter_uid    = 102;
    st.chapter_idx    = 2;
    st.chapter_offset = 600;
    st.updated        = 1800002000LL;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 0);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Choose USE_CLOUD -> opens unmaterialized 102.wrz -> materializes -> lands @ 600 */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);

    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.known && !rec.pending && !rec.blocked);
    CHECK(rec.base.chapter_uid == 102 && rec.base.chapter_offset == 600);

    /* VERY FIRST user page turn after USE_CLOUD on unmaterialized .wrz MUST NOT be swallowed! */
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.pending && !rec.blocked && rec.known);
    CHECK(rec.local.uid == 102 && rec.units > 600);
    int32_t second_turn_u16 = rec.units;

    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    pal.task.wait_idle(pal.task.ctx);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(st.post_count == 1 && st.last_post_offset == second_turn_u16);

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);
    g_p1_sync = NULL;
    pthread_mutex_destroy(&st.mu);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void run_qa_11b_repair_before_cloud_progress(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "qa11b_dyn" : "qa11b_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    /* Make BookA start at chapter 103 (which has IKC_FLAG_HAS_MISSING_IMAGES and
     * warmed image in cache/img/) with ZERO .wrp / .wrq! */
    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    snprintf(book_a.title, sizeof(book_a.title), "%s", "甲书 · 缺图先于云进度测试");
    snprintf(book_a.format_str, sizeof(book_a.format_str), "%s", "epub");
    book_a.format       = WR_FORMAT_EPUB;
    book_a.version      = 1;
    book_a.chapter_size = 3;

    wr_chapter_t cat_a[3];
    memset(cat_a, 0, sizeof(cat_a));
    cat_a[0].chapter_uid = 103; cat_a[0].chapter_idx = 1; cat_a[0].level = 1;
    snprintf(cat_a[0].title, sizeof(cat_a[0].title), "%s", "第一章 缺图章103");
    cat_a[1].chapter_uid = 101; cat_a[1].chapter_idx = 2; cat_a[1].level = 1;
    snprintf(cat_a[1].title, sizeof(cat_a[1].title), "%s", "第二章 就绪章101");
    cat_a[2].chapter_uid = 102; cat_a[2].chapter_idx = 3; cat_a[2].level = 1;
    snprintf(cat_a[2].title, sizeof(cat_a[2].title), "%s", "第三章 待展开102");
    CHECK(wr_store_save_shelf(ic, &book_a, 1u) == WR_OK);
    CHECK(wr_store_save_catalog(ic, &book_a, cat_a, 3u) == WR_OK);
    delete_book_progress_files(ic, "BOOK_A", 1);

    p1_sync_mock_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    st.present        = true;
    st.chapter_uid    = 103;
    st.chapter_idx    = 1;
    st.chapter_offset = 600;
    st.percent        = 30;
    st.updated        = 1800003000LL;
    g_p1_sync = &st;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    /* Intercept submit_io so we deterministically run WRA_JOB_REPAIR_IMAGES
     * BEFORE WRA_JOB_FETCH_CLOUD_PROGRESS! */
    reorder_io_ctx_t rctx;
    memset(&rctx, 0, sizeof(rctx));
    rctx.orig                 = pal.task;
    rctx.capture              = true;
    pal.task.ctx              = &rctx;
    pal.task.submit_io        = reorder_submit_io;
    pal.task.submit_prerender = reorder_submit_prerender;
    pal.task.wait_prerender   = reorder_wait_prerender;
    pal.task.wait_idle        = reorder_wait_idle;
    pal.task.clock_us         = reorder_clock_us;

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p1_sync_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Open BookA -> opens 103 with IKC_FLAG_HAS_MISSING_IMAGES and captures 2 jobs:
     *   rctx.jobs[0] = WRA_JOB_FETCH_CLOUD_PROGRESS
     *   rctx.jobs[1] = WRA_JOB_REPAIR_IMAGES */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
    CHECK(rctx.count == 2);

    /* Execute jobs[1] (WRA_JOB_REPAIR_IMAGES) FIRST, then poll! */
    rctx.capture = false;
    rctx.jobs[1].fn(rctx.jobs[1].arg);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* Chapter 103 is repaired & reloaded, ZERO spurious .wrq written! */
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);
    wr_sync_record_t rec;
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) != WR_OK);

    /* Now execute jobs[0] (WRA_JOB_FETCH_CLOUD_PROGRESS @ 600), then poll! */
    rctx.jobs[0].fn(rctx.jobs[0].arg);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    /* user_navigated stayed false -> cloud offset 600 MUST be adopted & jumped to! */
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.known && !rec.pending && !rec.blocked);
    CHECK(rec.base.chapter_uid == 103 && rec.base.chapter_offset == 600);

    uint32_t expected_u8 = 0u;
    CHECK(wr_ikb_chapter_utf16_to_utf8(ic, &book_a, 103, 600, &expected_u8) == WR_OK);
    CHECK(expected_u8 > 0u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);

    /* WRA_ACT_MERGE_IKB and WRA_ACT_RETRY_RELOAD must ALSO NOT dirty .wrq! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_MERGE_IKB) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked && rec.base.chapter_offset == 600);

    CHECK(de.prov->on_action(pctx, WRA_ACT_RETRY_RELOAD) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(!rec.pending && !rec.blocked && rec.base.chapter_offset == 600);

    /* Subsequent real user turn MUST still update .wrq cleanly! */
    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec) == WR_OK);
    CHECK(rec.pending && !rec.blocked && rec.units > 600);

    /* Exit reader and drain manual IO queue before removing/unloading plugin */
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);
    g_p1_sync = NULL;
    pthread_mutex_destroy(&st.mu);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

typedef struct {
    bool     allow_storage;
    int      active_depth;
    uint32_t begin_calls;
    uint32_t begin_denied;
    uint32_t end_calls;
    uint32_t nested_violations;
    uint32_t end_without_begin;
} qa_storage_hook_t;

static bool qa_storage_begin(void *raw, void **out_token) {
    qa_storage_hook_t *st = (qa_storage_hook_t *)raw;
    *out_token = NULL;
    st->begin_calls++;
    if (st->active_depth > 0) {
        st->nested_violations++;
        return false;
    }
    if (!st->allow_storage) {
        st->begin_denied++;
        return false;
    }
    st->active_depth++;
    *out_token = (void *)(uintptr_t)0x51A6u;
    return true;
}

static void qa_storage_end(void *raw, void *token) {
    qa_storage_hook_t *st = (qa_storage_hook_t *)raw;
    st->end_calls++;
    if (token != (void *)(uintptr_t)0x51A6u || st->active_depth <= 0) {
        st->end_without_begin++;
        return;
    }
    st->active_depth--;
}

static void run_qa_11c_storage_hooks_fail_closed(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "qa11c_dyn" : "qa11c_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    /* Also pre-create session.kv and account .vid marker on disk */
    char kv_path[640], kv_tmp_path[660], sjson_path[640], acc_dir[640], vid_path[660];
    snprintf(kv_path, sizeof(kv_path), "%s/session.kv", cache_dir);
    snprintf(kv_tmp_path, sizeof(kv_tmp_path), "%s/session.kv.tmp", cache_dir);
    snprintf(sjson_path, sizeof(sjson_path), "%s/session.json", cache_dir);

    const char *kv_orig = "vid=77001\naccess_token=offline_test_token\n";
    CHECK(write_raw_file(kv_path, kv_orig, strlen(kv_orig)));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);
    CHECK(wr_store_account_dir(ic, acc_dir, sizeof(acc_dir)) == WR_OK);
    snprintf(vid_path, sizeof(vid_path), "%s/.vid", acc_dir);
    CHECK(write_raw_file(vid_path, "77001\n", 6u));
    wr_client_destroy(ic);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    qa_storage_hook_t sh;
    memset(&sh, 0, sizeof(sh));
    wra_platform_hooks_t hooks = { &sh, qa_storage_begin, qa_storage_end };

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_hooks(&hooks);

    /* ---- Part 1: storage_begin() == false during wra_init -> 0 disk reads/writes ---- */
    sh.allow_storage = false;
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(sh.begin_denied >= 1u);
    CHECK(sh.end_calls == 0u);
    CHECK(sh.nested_violations == 0u && sh.end_without_begin == 0u);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Verify session.kv, session.json, .vid untouched and no .tmp created */
    size_t klen = 0u;
    uint8_t *kbuf = read_raw_file(kv_path, &klen);
    CHECK(kbuf != NULL && klen == strlen(kv_orig) && memcmp(kbuf, kv_orig, klen) == 0);
    free(kbuf);
    struct stat st_chk;
    CHECK(stat(kv_tmp_path, &st_chk) != 0);
    CHECK(stat(sjson_path, &st_chk) == 0);
    CHECK(stat(vid_path, &st_chk) == 0);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);

    /* ---- Part 2: Normal init (allow_storage=true, 0 nested violations!) ---- */
    sh.allow_storage = true;
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(sh.nested_violations == 0u && sh.end_without_begin == 0u && sh.active_depth == 0);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    /* Re-read kv_path exact bytes before denied logout */
    size_t kv_before_len = 0u;
    uint8_t *kv_before = read_raw_file(kv_path, &kv_before_len);
    CHECK(kv_before != NULL && kv_before_len > 0u);

    /* ---- Part 3: storage_begin() == false during WRA_ACT_LOGOUT -> 0 disk deletes! ---- */
    sh.allow_storage = false;
    uint32_t denied_before = sh.begin_denied;
    uint32_t ends_before   = sh.end_calls;
    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGOUT) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(sh.begin_denied > denied_before);
    CHECK(sh.end_calls == ends_before);
    CHECK(sh.nested_violations == 0u && sh.end_without_begin == 0u && sh.active_depth == 0);
    /* In-memory logout completed cleanly -> auth modal shown */
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Disk files MUST still exist with identical contents! */
    size_t kv_after_len = 0u;
    uint8_t *kv_after = read_raw_file(kv_path, &kv_after_len);
    CHECK(kv_after != NULL && kv_after_len == kv_before_len
          && memcmp(kv_after, kv_before, kv_before_len) == 0);
    free(kv_after);
    free(kv_before);
    CHECK(stat(sjson_path, &st_chk) == 0);
    CHECK(stat(vid_path, &st_chk) == 0);
    CHECK(stat(kv_tmp_path, &st_chk) != 0);

    /* ---- Part 4: Allow storage again -> WRA_ACT_LOGOUT cleanly deletes disk files ---- */
    sh.allow_storage = true;
    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGOUT) == IKB_OK);
    CHECK(sh.nested_violations == 0u && sh.end_without_begin == 0u && sh.active_depth == 0);
    CHECK(stat(kv_path, &st_chk) != 0);
    CHECK(stat(sjson_path, &st_chk) != 0);
    CHECK(stat(vid_path, &st_chk) != 0);

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_qa_regressions_pending_turn_repair_and_storage_hooks(void) {
    run_qa_11a_pending_wrz_first_turn(false);
    run_qa_11b_repair_before_cloud_progress(false);
    run_qa_11c_storage_hooks_fail_closed(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_qa_11a_pending_wrz_first_turn(true);
    run_qa_11b_repair_before_cloud_progress(true);
    run_qa_11c_storage_hooks_fail_closed(true);
#endif
}

/* =========================================================================
 * Round-2 Regression Tests (ABI V2, P0-1, P0-2, P1-1, P1-2, P1-3, P2-1)
 * Every regression runs identically on BOTH static & dynamic dlopen entries!
 * ========================================================================= */

/* -------------------------------------------------------------------------
 * Test 12 (R2 P0-1 + ABI V2): Direct Destroy / Remove Cancels Before Quiesce
 *   - Cancellable backend exits well before 400 ms release (0 login/shelf)
 *   - Cancel-ignoring stubborn backend returning WR_QR_CONFIRMED -> 0 login/
 *     0 shelf/0 session writes/0 UI updates
 *   - Direct destroy/remove while reading online -> 0 doc_on_close PUSH_SYNC
 *   - Re-mount & re-login spawns strictly 1 poll chain & 2 batches for 24 books
 *   - Dynamic plugin ABI V2 metadata & V1-host rejection check
 * ------------------------------------------------------------------------- */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            cancelled;
    bool            cancelled_seen;
    bool            ignore_cancel;
    bool            pause_poll;
    bool            poll_entered;
    bool            release_poll;
    bool            stop_helper;
    int             poll_step;
    int             poll_calls;
    int             login_calls;
    int             shelf_ids_calls;
    int             syncbook_calls;
    int             progress_calls;
    int             shelf_mode; /* 0:B01..B24, 1:empty[], 2:miss1, 3:dup_sub, 4:wrong_id, 5:503, 6:ooo+ok, 7:empty_ids */
    byte_vec_t      qr_png;
    char           *qr_b64;
    byte_vec_t      cover_png;
} r2_p0_mock_t;

static r2_p0_mock_t *g_r2_p0 = NULL;

static void *r2_p0_http_create(void) {
    /* Intentionally do NOT clear `cancelled` here so wra_init's explicit
     * `wra_set_backend_cancelled(ctx, false)` is actually exercised! */
    return g_r2_p0;
}

static void r2_p0_http_destroy(void *raw) {
    (void)raw;
}

static void r2_p0_http_set_cancelled(void *raw, bool cancelled) {
    r2_p0_mock_t *st = (r2_p0_mock_t *)raw;
    if (st == NULL) return;
    pthread_mutex_lock(&st->mu);
    st->cancelled = cancelled;
    if (cancelled) {
        st->cancelled_seen = true;
        pthread_cond_broadcast(&st->cv);
    }
    pthread_mutex_unlock(&st->mu);
}

static wr_err_t r2_p0_http_request(void *raw,
                                   const wr_http_req_t *req,
                                   wr_http_on_header_cb on_header,
                                   wr_http_on_body_cb on_body,
                                   void *cb_ctx,
                                   wr_http_resp_t *resp) {
    (void)on_header;
    r2_p0_mock_t *st = (r2_p0_mock_t *)raw;
    if (st == NULL || req == NULL || req->url == NULL || resp == NULL) {
        return WR_ERR_HTTP;
    }
    resp->status_code = 200;

    pthread_mutex_lock(&st->mu);
    if (st->cancelled && !st->ignore_cancel) {
        pthread_mutex_unlock(&st->mu);
        return WR_ERR_ABORTED;
    }

    if (strstr(req->url, "/wxticket") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"timeStamp\":\"1735600000\",\"signature\":\"sig_r2\"}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "open.weixin.qq.com/connect/sdk/qrconnect") != NULL) {
        const char *b64 = st->qr_b64;
        pthread_mutex_unlock(&st->mu);
        byte_vec_t body;
        memset(&body, 0, sizeof(body));
        const char *hdr = "{\"errcode\":0,\"uuid\":\"uuid_r2_p0\",\"qrcode\":{\"qrcodebase64\":\"";
        bv_append(&body, hdr, strlen(hdr));
        bv_append(&body, b64, strlen(b64));
        bv_append(&body, "\"}}", 3u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "long.open.weixin.qq.com/connect/l/qrconnect") != NULL) {
        st->poll_calls++;
        if (st->pause_poll) {
            st->poll_entered = true;
            pthread_cond_broadcast(&st->cv);
            while (!st->release_poll && !(st->cancelled && !st->ignore_cancel)) {
                pthread_cond_wait(&st->cv, &st->mu);
            }
            if (st->cancelled && !st->ignore_cancel) {
                pthread_mutex_unlock(&st->mu);
                return WR_ERR_ABORTED;
            }
        }
        int step = st->poll_step++;
        pthread_mutex_unlock(&st->mu);
        const char *resp_json = "{\"wx_errcode\":408}";
        if (step == 0) {
            resp_json = "{\"wx_errcode\":408}";
        } else if (step == 1) {
            resp_json = "{\"wx_errcode\":404}";
        } else {
            resp_json = "{\"wx_errcode\":405,\"wx_code\":\"wx_code_r2_99001\"}";
        }
        (void)on_body((const uint8_t *)resp_json, strlen(resp_json), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/login") != NULL) {
        st->login_calls++;
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"vid\":\"99001\",\"accessToken\":\"tok_r2_1\","
                        "\"refreshToken\":\"ref_r2_1\",\"name\":\"R2User\"}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/sync?") != NULL) {
        st->shelf_ids_calls++;
        int mode = st->shelf_mode;
        pthread_mutex_unlock(&st->mu);

        if (mode == 7) {
            const char *empty_b = "{\"synckey\":200,\"bookCount\":0,\"bookIds\":[]}";
            (void)on_body((const uint8_t *)empty_b, strlen(empty_b), cb_ctx);
            return WR_OK;
        }

        byte_vec_t body;
        memset(&body, 0, sizeof(body));
        const char *pre = "{\"synckey\":100,\"bookCount\":24,\"bookIds\":[";
        bv_append(&body, pre, strlen(pre));
        for (int i = 1; i <= 20; i++) {
            char tok[32];
            snprintf(tok, sizeof(tok), "%s\"B%02d\"", (i > 1) ? "," : "", i);
            bv_append(&body, tok, strlen(tok));
        }
        /* Upstream duplicate B02 to confirm deduplication */
        bv_append(&body, ",\"B02\"", 6u);
        int b2_start = (mode == 0) ? 21 : 25;
        for (int i = 0; i < 4; i++) {
            char tok[32];
            snprintf(tok, sizeof(tok), ",\"B%02d\"", b2_start + i);
            bv_append(&body, tok, strlen(tok));
        }
        bv_append(&body, "]}", 2u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/syncbook") != NULL) {
        st->syncbook_calls++;
        int mode = st->shelf_mode;
        pthread_mutex_unlock(&st->mu);

        const char *rbody = (req->body != NULL) ? (const char *)req->body : "";
        bool is_batch2 = (strstr(rbody, "\"B21\"") != NULL || strstr(rbody, "\"B25\"") != NULL);

        if (is_batch2) {
            if (mode == 1) {
                const char *b = "{\"books\":[],\"bookProgress\":[]}";
                (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
                return WR_OK;
            }
            if (mode == 5) {
                resp->status_code = 503;
                return WR_ERR_HTTP;
            }
        }

        byte_vec_t body;
        memset(&body, 0, sizeof(body));
        bv_append(&body, "{\"books\":[", 10u);

        int ids[20];
        int count = 0;
        if (!is_batch2) {
            if (mode == 6) {
                /* Out-of-order complete batch 1 (B20..B01 reversed) */
                for (int id = 20; id >= 1; id--) ids[count++] = id;
            } else {
                for (int id = 1; id <= 20; id++) ids[count++] = id;
            }
        } else if (mode == 0) {
            for (int id = 21; id <= 24; id++) ids[count++] = id;
        } else if (mode == 2) {
            /* Missing 1 item: only B25..B27 */
            ids[0] = 25; ids[1] = 26; ids[2] = 27; count = 3;
        } else if (mode == 3) {
            /* Duplicate substituting for missing item: B25, B25, B26, B27 */
            ids[0] = 25; ids[1] = 25; ids[2] = 26; ids[3] = 27; count = 4;
        } else if (mode == 4) {
            /* Equal-count wrong ID: B25, B26, B27, B99 */
            ids[0] = 25; ids[1] = 26; ids[2] = 27; ids[3] = 99; count = 4;
        } else {
            /* Complete batch 2: B25..B28 */
            for (int id = 25; id <= 28; id++) ids[count++] = id;
        }

        for (int k = 0; k < count; k++) {
            int id = ids[k];
            char item[384];
            const char *cov = "https://static.reader.qq.com/r2_cover_ok.png";
            if (id == 2) {
                cov = "https://static.reader.qq.com/r2_cover_fail.png";
            } else if (id > 3) {
                cov = "";
            }
            snprintf(item, sizeof(item),
                     "%s{\"bookId\":\"B%02d\",\"title\":\"二轮书%02d\",\"author\":\"作者%02d\","
                     "\"format\":\"epub\",\"version\":1,\"chapterSize\":2,"
                     "\"readUpdateTime\":%d,\"cover\":\"%s\"}",
                     (k > 0) ? "," : "",
                     id, id, id, 1735600000 + (40 - id), cov);
            bv_append(&body, item, strlen(item));
        }
        bv_append(&body, "],\"bookProgress\":[]}", 20u);
        (void)on_body(body.data, body.len, cb_ctx);
        free(body.data);
        return WR_OK;
    }

    if (strstr(req->url, "r2_cover_ok.png") != NULL) {
        const uint8_t *d = st->cover_png.data;
        size_t l = st->cover_png.len;
        pthread_mutex_unlock(&st->mu);
        (void)on_body(d, l, cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "r2_cover_fail.png") != NULL) {
        pthread_mutex_unlock(&st->mu);
        resp->status_code = 500;
        return WR_OK;
    }

    if (strstr(req->url, "/book/chapterInfos") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"data\":[{\"bookId\":\"B02\",\"synckey\":1,\"updated\":["
                        "{\"chapterUid\":101,\"chapterIdx\":1,\"level\":1,\"title\":\"第一章\"}]}]}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/getProgress") != NULL
        || strstr(req->url, "/book/read") != NULL) {
        st->progress_calls++;
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"book\":null}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    pthread_mutex_unlock(&st->mu);
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t k_r2_p0_http = {
    r2_p0_http_create,
    r2_p0_http_request,
    r2_p0_http_set_cancelled,
    r2_p0_http_destroy
};

typedef struct {
    r2_p0_mock_t *st;
    uint32_t      delay_ms;
} r2_delay_release_arg_t;

static void *r2_delay_release_thread(void *raw) {
    r2_delay_release_arg_t *a = (r2_delay_release_arg_t *)raw;
    r2_p0_mock_t *st = a->st;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += (time_t)(a->delay_ms / 1000u);
    ts.tv_nsec += (long)((a->delay_ms % 1000u) * 1000000u);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&st->mu);
    while (!st->stop_helper) {
        int rc = pthread_cond_timedwait(&st->cv, &st->mu, &ts);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    st->release_poll = true;
    pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->mu);
    return NULL;
}

static void r2_p0_mock_init(r2_p0_mock_t *st) {
    memset(st, 0, sizeof(*st));
    pthread_mutex_init(&st->mu, NULL);
    pthread_cond_init(&st->cv, NULL);
    build_valid_gray_png(&st->qr_png, 0x0Du);
    build_valid_gray_png(&st->cover_png, 0x15u);
    st->qr_b64 = (char *)malloc(st->qr_png.len * 2u + 16u);
    if (st->qr_b64 != NULL) {
        b64_encode_small(st->qr_png.data, st->qr_png.len, st->qr_b64);
    }
    g_r2_p0 = st;
}

static void r2_p0_mock_destroy(r2_p0_mock_t *st) {
    g_r2_p0 = NULL;
    free(st->qr_b64);
    free(st->qr_png.data);
    free(st->cover_png.data);
    pthread_cond_destroy(&st->cv);
    pthread_mutex_destroy(&st->mu);
}

static void run_r2_p0_1_for_entry(bool use_dynamic) {
    r2_p0_mock_t st;
    r2_p0_mock_init(&st);
    CHECK(st.qr_b64 != NULL);

    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "r2_p01_dyn" : "r2_p01_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);

    /* ---- Subtest A: Cancellable backend, NO IBR_EVT_SUSPEND, 400 ms release ---- */
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    /* ABI V2 checks on BOTH static & dynamic descriptor */
    CHECK(de.prov->api_version == IBR_PROVIDER_API_V2);
    CHECK(de.prov->struct_size == (uint32_t)sizeof(ibr_provider_t));
    CHECK(de.prov->prepare_shutdown != NULL);
    {
        void *bad_ctx = NULL;
        ibr_host_t old_host;
        memset(&old_host, 0, sizeof(old_host));
        old_host.api_version = IBR_PROVIDER_API_V1;
        old_host.struct_size = (uint32_t)sizeof(ibr_host_t);
        old_host.pal         = &pal;
        CHECK(de.prov->init(&bad_ctx, &old_host) == IKB_ERR_UNSUPPORTED && bad_ctx == NULL);
    }

    de.set_http(&k_r2_p0_http);
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK && pctx != NULL);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    pthread_mutex_lock(&st.mu);
    st.pause_poll     = true;
    st.ignore_cancel  = false;
    st.poll_entered   = false;
    st.release_poll   = false;
    st.stop_helper    = false;
    st.cancelled_seen = false;
    st.poll_step      = 2; /* would confirm immediately if not cancelled! */
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    pthread_mutex_lock(&st.mu);
    while (!st.poll_entered) {
        pthread_cond_wait(&st.cv, &st.mu);
    }
    pthread_mutex_unlock(&st.mu);

    /* Helper thread will release confirmation after 400 ms */
    r2_delay_release_arg_t rarg = { &st, 400u };
    pthread_t rel_th;
    CHECK(pthread_create(&rel_th, NULL, r2_delay_release_thread, &rarg) == 0);

    /* Skip IBR_EVT_SUSPEND completely! Directly destroy (static) or remove+dlclose (dynamic)! */
    uint64_t t0 = monotonic_now_us();
    if (!use_dynamic) {
        ibr_shell_destroy(shell);
        shell = NULL;
        dual_entry_close(&de);
    } else {
        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        dual_entry_close(&de);
        pal.task.wait_idle(pal.task.ctx);
        CHECK(ibr_shell_step(shell, 0, NULL) == IKB_OK);
        ibr_shell_destroy(shell);
        shell = NULL;
    }
    uint64_t elapsed_ms = (monotonic_now_us() - t0) / 1000ull;

    pthread_mutex_lock(&st.mu);
    st.stop_helper = true;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    (void)pthread_join(rel_th, NULL);

    CHECK(st.cancelled_seen);
    CHECK(elapsed_ms < 250ull); /* Unblocked immediately BEFORE 400 ms release! */
    CHECK(st.login_calls == 0);
    CHECK(st.shelf_ids_calls == 0);
    CHECK(st.syncbook_calls == 0);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    /* Offline reopen MUST still be on AUTH_MODAL (0 session persisted!) */
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_r2_p0_http);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* ---- Subtest B: Cancel-ignoring stubborn backend returning WR_QR_CONFIRMED ---- */
    ibr_pal_posix_set_online(pal_p, true);
    pthread_mutex_lock(&st.mu);
    st.pause_poll     = true;
    st.ignore_cancel  = true; /* Ignores set_cancelled(true) and returns CONFIRMED! */
    st.poll_entered   = false;
    st.release_poll   = false;
    st.stop_helper    = false;
    st.cancelled_seen = false;
    st.poll_step      = 2;
    st.login_calls    = 0;
    st.shelf_ids_calls = 0;
    st.syncbook_calls  = 0;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    pthread_mutex_lock(&st.mu);
    while (!st.poll_entered) {
        pthread_cond_wait(&st.cv, &st.mu);
    }
    pthread_mutex_unlock(&st.mu);

    r2_delay_release_arg_t rarg_b = { &st, 60u };
    CHECK(pthread_create(&rel_th, NULL, r2_delay_release_thread, &rarg_b) == 0);

    if (!use_dynamic) {
        ibr_shell_destroy(shell);
        shell = NULL;
        dual_entry_close(&de);
    } else {
        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        dual_entry_close(&de);
        pal.task.wait_idle(pal.task.ctx);
        CHECK(ibr_shell_step(shell, 0, NULL) == IKB_OK);
        ibr_shell_destroy(shell);
        shell = NULL;
    }
    (void)pthread_join(rel_th, NULL);

    /* Late WR_QR_CONFIRMED MUST NOT trigger login, shelf sync, or session write! */
    CHECK(st.cancelled_seen);
    CHECK(st.login_calls == 0);
    CHECK(st.shelf_ids_calls == 0);
    CHECK(st.syncbook_calls == 0);

    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    /* ---- Subtest C: Re-mount & re-login -> 1 poll chain + 2 batches for 24 books,
     *                 then open book & direct destroy/remove -> 0 doc_on_close PUSH_SYNC ---- */
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_r2_p0_http);

    /* Verify wra_init resets st.cancelled to false even though backend stayed cancelled=true! */
    CHECK(st.cancelled == true);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(st.cancelled == false);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    pthread_mutex_lock(&st.mu);
    st.pause_poll      = false;
    st.ignore_cancel   = false;
    st.poll_step       = 0;
    st.poll_calls      = 0;
    st.login_calls     = 0;
    st.shelf_ids_calls = 0;
    st.syncbook_calls  = 0;
    st.shelf_mode      = 0;
    pthread_mutex_unlock(&st.mu);

    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* QR_START */
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u); /* strictly 1 poll chain */
    CHECK(ibr_pal_posix_step_io(pal_p)); /* WAITING */
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* SCANNED */
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* CONFIRMED + /login */
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u); /* SHELF_SYNC */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);

    CHECK(st.poll_calls == 3);
    CHECK(st.login_calls == 1);
    CHECK(st.shelf_ids_calls == 1);
    CHECK(st.syncbook_calls == 2); /* Strictly 2 batches for 24 books */
    ibr_view_desc_t vd;
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.item_count == 24u);

    /* Open B02 in reader, switch to real IO, then direct destroy/remove -> 0 PUSH_SYNC! */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "二轮书02"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    drain_manual_io_and_poll(pal_p, shell, 8);
    st.progress_calls = 0;

    if (!use_dynamic) {
        ibr_shell_destroy(shell);
        shell = NULL;
        dual_entry_close(&de);
    } else {
        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        dual_entry_close(&de);
        ibr_shell_destroy(shell);
        shell = NULL;
    }
    CHECK(st.progress_calls == 0);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    r2_p0_mock_destroy(&st);
    rm_rf(root_dir);
}

static void test_r2_p0_1_direct_destroy_remove_cancel_before_quiesce(void) {
    run_r2_p0_1_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_r2_p0_1_for_entry(true);
#endif
}

/* -------------------------------------------------------------------------
 * Test 13 (R2 P0-2): Shelf Batch ID-Set Completeness Verification
 *   - Batch 2 empty [], missing 1, duplicate substituting for missing,
 *     equal-count wrong ID, and HTTP 503 all fail atomically (0 partial writes,
 *     retryable UI status, online & offline restart preserve exact old 24 books)
 *   - Retry with out-of-order Batch 1 + duplicate bookIds + cover fail succeeds
 *   - Confirmed empty bookIds:[] publishes 0-book shelf cleanly
 * ------------------------------------------------------------------------- */
static bool verify_shelf_exact_ids_and_titles(const ibr_provider_t *prov, void *pctx,
                                              int b2_start) {
    ibr_view_desc_t vd;
    if (prov->describe_view(pctx, &vd) != IKB_OK || vd.kind != IBR_VIEW_LIST
        || vd.list.item_count != 24u || vd.list.get_item == NULL) {
        return false;
    }
    bool seen[32];
    memset(seen, 0, sizeof(seen));
    for (uint32_t i = 0u; i < vd.list.item_count; i++) {
        ibr_list_item_t it;
        if (!vd.list.get_item(pctx, i, &it) || it.title == NULL) {
            return false;
        }
        int matched = -1;
        for (int id = 1; id <= 20; id++) {
            char exp[32];
            snprintf(exp, sizeof(exp), "二轮书%02d", id);
            if (strcmp(it.title, exp) == 0) {
                matched = id;
                break;
            }
        }
        if (matched < 0) {
            for (int k = 0; k < 4; k++) {
                int id = b2_start + k;
                char exp[32];
                snprintf(exp, sizeof(exp), "二轮书%02d", id);
                if (strcmp(it.title, exp) == 0) {
                    matched = id;
                    break;
                }
            }
        }
        if (matched < 0 || seen[matched]) {
            return false;
        }
        seen[matched] = true;
    }
    for (int id = 1; id <= 20; id++) {
        if (!seen[id]) return false;
    }
    for (int k = 0; k < 4; k++) {
        if (!seen[b2_start + k]) return false;
    }
    return true;
}

static void run_r2_p0_2_for_entry(bool use_dynamic) {
    r2_p0_mock_t st;
    r2_p0_mock_init(&st);
    CHECK(st.qr_b64 != NULL);

    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "r2_p02_dyn" : "r2_p02_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.cache_dir = cache_dir;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_r2_p0_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Login and persist initial complete B01..B24 snapshot */
    st.shelf_mode = 0;
    st.poll_step  = 2;
    CHECK(de.prov->on_action(pctx, WRA_ACT_LOGIN_START) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 12);
    CHECK(verify_shelf_exact_ids_and_titles(de.prov, pctx, 21));

    /* Check disk snapshot via inspector client for account 99001 */
    wr_hal_t ihal;
    memset(&ihal, 0, sizeof(ihal));
    ihal.http_request = fix_http_req;
    ihal.now_ms       = fix_now_ms;
    ihal.random_bytes = fix_random;
    wr_client_t *ic = wr_client_create(&ihal, NULL);
    CHECK(ic != NULL);
    wr_session_t isess;
    memset(&isess, 0, sizeof(isess));
    snprintf(isess.vid, sizeof(isess.vid), "%s", "99001");
    snprintf(isess.access_token, sizeof(isess.access_token), "%s", "tok_r2_1");
    CHECK(wr_client_set_session(ic, &isess) == WR_OK);
    CHECK(wr_client_set_cache_dir(ic, cache_dir) == WR_OK);

    /* Modes 1..5: empty[], missing 1, dup substituting missing, wrong ID, HTTP 503 */
    const int bad_modes[5] = { 1, 2, 3, 4, 5 };
    for (int mi = 0; mi < 5; mi++) {
        st.shelf_mode = bad_modes[mi];
        CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
        drain_manual_io_and_poll(pal_p, shell, 8);

        /* UI status must indicate retryable failure and preserve exact B01..B24! */
        ibr_view_desc_t vd;
        CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
        CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "刷新失败") != NULL);
        CHECK(verify_shelf_exact_ids_and_titles(de.prov, pctx, 21));

        /* Zero partial writes: B25 meta.json MUST NOT exist on disk! */
        wr_book_t probe_b;
        CHECK(wr_store_load_book_meta(ic, "B25", &probe_b, NULL) != WR_OK);

        /* Offline restart MUST still display exact B01..B24! */
        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        ibr_pal_posix_set_online(pal_p, false);
        pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
        CHECK(verify_shelf_exact_ids_and_titles(de.prov, pctx, 21));
        ibr_pal_posix_set_online(pal_p, true);
    }

    /* Mode 6: Out-of-order Batch 1 (B20..B01) + dup B02 in bookIds + cover fail on B02
     *         + complete Batch 2 (B25..B28) -> MUST succeed atomically! */
    st.shelf_mode = 6;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(verify_shelf_exact_ids_and_titles(de.prov, pctx, 25));

    /* B02 (failed cover) MUST remain selectable! */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "二轮书02"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);

    /* Offline restart MUST show exact B01..B20 + B25..B28 */
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    ibr_pal_posix_set_online(pal_p, false);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(verify_shelf_exact_ids_and_titles(de.prov, pctx, 25));

    /* Mode 7: Confirmed empty bookIds:[] -> allowed to publish 0-book shelf! */
    ibr_pal_posix_set_online(pal_p, true);
    st.shelf_mode = 7;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    ibr_view_desc_t vd;
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.item_count == 0u);

    /* Offline restart after confirmed empty shelf MUST also show 0 books */
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    ibr_pal_posix_set_online(pal_p, false);
    pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.item_count == 0u);

    wr_client_destroy(ic);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    r2_p0_mock_destroy(&st);
    rm_rf(root_dir);
}

static void test_r2_p0_2_shelf_batch_id_set_completeness(void) {
    run_r2_p0_2_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_r2_p0_2_for_entry(true);
#endif
}

/* -------------------------------------------------------------------------
 * Test 14 (R2 P1-1): Isolate Sync Conflict Target From Active Reading Session
 *   - Book A delayed conflict arrives while reading Book B (both UID 101):
 *     NO modal popup on Book B, Book B doc_gen/page/anchor/fb/disk UNCHANGED,
 *     Book A stays pending=true, blocked=true, auto-POST=0
 *   - Return to Book A from shelf promotes deferred conflict -> Dismiss opens
 *     Book A locally (NEVER hijacks Book B), Use Cloud 650 & Keep Local 610
 *     mutate ONLY Book A and continue syncing cleanly
 *   - Switching account OR bumping book version invalidates stale conflict
 *     with 0 disk writes
 * ------------------------------------------------------------------------- */
typedef struct {
    pthread_mutex_t mu;
    bool            cancelled;
    int32_t         a_uid;
    int32_t         a_offset;
    int64_t         a_updated;
    int             a_posts;
    int32_t         b_uid;
    int32_t         b_offset;
    int64_t         b_updated;
    int             b_posts;
    int32_t         shelf_a_version;
} r2_p1_conflict_mock_t;

static r2_p1_conflict_mock_t *g_r2_p1_conf = NULL;

static void *r2_p1_conf_create(void) { return g_r2_p1_conf; }
static void  r2_p1_conf_destroy(void *raw) { (void)raw; }

static void r2_p1_conf_set_cancelled(void *raw, bool cancelled) {
    r2_p1_conflict_mock_t *st = (r2_p1_conflict_mock_t *)raw;
    if (st == NULL) return;
    pthread_mutex_lock(&st->mu);
    st->cancelled = cancelled;
    pthread_mutex_unlock(&st->mu);
}

static wr_err_t r2_p1_conf_http_req(void *raw, const wr_http_req_t *req,
                                    wr_http_on_header_cb on_hdr,
                                    wr_http_on_body_cb on_body,
                                    void *cb_ctx, wr_http_resp_t *resp) {
    (void)on_hdr;
    r2_p1_conflict_mock_t *st = (r2_p1_conflict_mock_t *)raw;
    resp->status_code = 200;

    pthread_mutex_lock(&st->mu);
    if (st->cancelled) {
        pthread_mutex_unlock(&st->mu);
        return WR_ERR_ABORTED;
    }

    if (strstr(req->url, "/book/getProgress") != NULL) {
        bool is_b = (strstr(req->url, "bookId=BOOK_B") != NULL);
        int32_t uid = is_b ? st->b_uid : st->a_uid;
        int32_t off = is_b ? st->b_offset : st->a_offset;
        int64_t upd = is_b ? st->b_updated : st->a_updated;
        pthread_mutex_unlock(&st->mu);

        char body[320];
        if (uid < 0) {
            snprintf(body, sizeof(body), "{\"book\":null}");
        } else {
            snprintf(body, sizeof(body),
                     "{\"book\":{\"bookId\":\"%s\",\"chapterUid\":%d,\"chapterIdx\":1,"
                     "\"chapterOffset\":%d,\"progress\":20,\"updateTime\":%lld}}",
                     is_b ? "BOOK_B" : "BOOK_A", (int)uid, (int)off, (long long)upd);
        }
        (void)on_body((const uint8_t *)body, strlen(body), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/feature") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"feature\":{\"guest_token\":\"tok_r2_conf\"}}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/read") != NULL) {
        const char *rb = (req->body != NULL) ? (const char *)req->body : "";
        bool is_b = (strstr(rb, "\"BOOK_B\"") != NULL);
        int32_t uid = 101, off = 0;
        (void)extract_json_int_field(rb, "chapterUid", &uid);
        (void)extract_json_int_field(rb, "chapterOffset", &off);
        if (is_b) {
            st->b_uid     = uid;
            st->b_offset  = off;
            st->b_updated += 10LL;
            st->b_posts++;
        } else {
            st->a_uid     = uid;
            st->a_offset  = off;
            st->a_updated += 10LL;
            st->a_posts++;
        }
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"succ\":1}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/sync?") != NULL) {
        pthread_mutex_unlock(&st->mu);
        const char *b = "{\"synckey\":300,\"bookCount\":2,\"bookIds\":[\"BOOK_A\",\"BOOK_B\"]}";
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/shelf/syncbook") != NULL) {
        int32_t aver = st->shelf_a_version;
        pthread_mutex_unlock(&st->mu);
        char b[768];
        snprintf(b, sizeof(b),
                 "{\"books\":["
                 "{\"bookId\":\"BOOK_A\",\"title\":\"甲书 · 加密商业测试\",\"author\":\"作者甲\","
                 "\"format\":\"epub\",\"version\":%d,\"chapterSize\":3,\"readUpdateTime\":1735600001},"
                 "{\"bookId\":\"BOOK_B\",\"title\":\"乙书 · 同UID明文测试\",\"author\":\"作者乙\","
                 "\"format\":\"epub\",\"version\":1,\"chapterSize\":2,\"readUpdateTime\":1735600000}"
                 "],\"bookProgress\":[]}",
                 (int)aver);
        (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        return WR_OK;
    }

    pthread_mutex_unlock(&st->mu);
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t k_r2_p1_conf_http = {
    r2_p1_conf_create,
    r2_p1_conf_http_req,
    r2_p1_conf_set_cancelled,
    r2_p1_conf_destroy
};

static void run_r2_p1_1_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "r2_p11_dyn" : "r2_p11_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;
    CHECK(build_tuned_600_610_chapter(ic, &book_a, &pal));
    delete_book_progress_files(ic, "BOOK_A", 1);
    delete_book_progress_files(ic, "BOOK_B", 1);

    r2_p1_conflict_mock_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    st.a_uid           = 101;
    st.a_offset        = 600;
    st.a_updated       = 1800000000LL;
    st.b_uid           = -1; /* no cloud progress for Book B */
    st.shelf_a_version = 1;
    g_r2_p1_conf       = &st;

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.cache_dir            = cache_dir;
    scfg.default_font_size_px = 28u;
    scfg.enable_prerender     = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_r2_p1_conf_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };

    /* ---- Part A: Delayed Book A conflict arrives while reading Book B (both UID 101) ---- */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    drain_manual_io_and_poll(pal_p, shell, 8); /* adopts verified cloud 600 */
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* local 600 -> 610 */

    /* Another device moves Book A to 650 */
    st.a_offset  = 650;
    st.a_updated = 1800000100LL;

    /* Exit Book A -> queues WRA_JOB_PUSH_SYNC(BOOK_A) paused in manual IO queue! */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Open Book B (UID 101) and turn 1 page so Book B has non-zero anchor & disk .wrp */
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "乙书"));
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    CHECK(strstr(sess->cur.view.text, "BookB_Bravo") != NULL);

    ibr_shell_stats_t sb_before;
    ibr_shell_get_stats(shell, &sb_before);
    uint64_t b_gen    = sb_before.active_doc_generation;
    uint32_t b_page   = sess->cur_page;
    uint32_t b_anchor = sess->anchor_offset;
    CHECK(b_gen > 0ull && b_page > 0u && b_anchor > 0u);

    rd_fb_t fb_b;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_b, NULL, NULL));
    size_t fb_len = (size_t)fb_b.stride * (size_t)fb_b.height;
    uint64_t b_fb_hash = fnv1a_bytes(fb_b.pixels, fb_len);

    wr_position_t b_pos_before;
    CHECK(wr_sync_load_position(ic, "BOOK_B", 1, &b_pos_before) == WR_OK);
    CHECK(b_pos_before.uid == 101 && b_pos_before.offset == b_anchor);

    /* Step Book A's paused PUSH_SYNC (and Book B's FETCH_CLOUD) and poll UI! */
    drain_manual_io_and_poll(pal_p, shell, 8);

    /* Assert Book B is 100% UNDISTURBED (no modal popup, same gen/page/anchor/fb/disk)! */
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    ibr_shell_stats_t sb_after;
    ibr_shell_get_stats(shell, &sb_after);
    CHECK(sb_after.active_doc_generation == b_gen);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    CHECK(strstr(sess->cur.view.text, "BookB_Bravo") != NULL);
    CHECK(sess->cur_page == b_page && sess->anchor_offset == b_anchor);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_b, NULL, NULL));
    CHECK(fnv1a_bytes(fb_b.pixels, fb_len) == b_fb_hash);

    wr_position_t b_pos_after;
    CHECK(wr_sync_load_position(ic, "BOOK_B", 1, &b_pos_after) == WR_OK);
    CHECK(b_pos_after.uid == b_pos_before.uid && b_pos_after.offset == b_pos_before.offset);

    /* Book A stays pending=true, blocked=true, auto-POST=0 */
    wr_sync_record_t rec_a;
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    CHECK(rec_a.pending && rec_a.blocked && rec_a.units == 610);
    CHECK(st.a_posts == 0);

    /* Exit Book B -> return to shelf -> select Book A -> deferred conflict promotes! */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Dismiss opens Book A locally at 610 (keeps pending=true, blocked=true, 0 POST) */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_DISMISS) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(610u >= pinfo.text_offset && 610u < pinfo.text_end_offset);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    CHECK(rec_a.pending && rec_a.blocked && st.a_posts == 0);

    /* Trigger WRA_ACT_SYNC_CLOUD inside Book A -> reopens modal -> choose USE_CLOUD (650) */
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(st.a_posts == 0 && ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(650u >= pinfo.text_offset && 650u < pinfo.text_end_offset);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    CHECK(!rec_a.pending && !rec_a.blocked && rec_a.base.chapter_offset == 650);

    /* Book B disk record unchanged; Book A next turn syncs cleanly */
    CHECK(wr_sync_load_position(ic, "BOOK_B", 1, &b_pos_after) == WR_OK);
    CHECK(b_pos_after.uid == b_pos_before.uid && b_pos_after.offset == b_pos_before.offset);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(st.a_posts == 1 && st.a_offset > 650);

    /* ---- Part B: Repeat cross-book deferred flow & resolve with KEEP_LOCAL (610) ---- */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    delete_book_progress_files(ic, "BOOK_A", 1);
    st.a_offset  = 600;
    st.a_updated = 1800000000LL;
    st.a_posts   = 0;

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* 600 -> 610 */
    st.a_offset  = 650;
    st.a_updated = 1800000200LL;
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK); /* paused PUSH_SYNC */

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "乙书"));
    drain_manual_io_and_poll(pal_p, shell, 8); /* Book A conflict deferred while reading B! */
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    CHECK(strstr(ibr_shell_reader_session(shell)->cur.view.text, "BookB_Bravo") != NULL);

    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_KEEP_LOCAL) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(st.a_posts == 1 && st.a_offset == 610);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    CHECK(!rec_a.pending && !rec_a.blocked && rec_a.base.chapter_offset == 610);
    CHECK(wr_sync_load_position(ic, "BOOK_B", 1, &b_pos_after) == WR_OK);
    CHECK(b_pos_after.uid == b_pos_before.uid && b_pos_after.offset == b_pos_before.offset);

    /* ---- Part C: Book version change (v1 -> v2) invalidates open v1 conflict! ---- */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    delete_book_progress_files(ic, "BOOK_A", 1);
    st.a_offset  = 600;
    st.a_updated = 1800000000LL;
    st.a_posts   = 0;

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* 600 -> 610 */
    st.a_offset  = 650;
    st.a_updated = 1800000300LL;
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Trigger shelf refresh that updates BOOK_A version from 1 -> 2 while modal is open! */
    st.shelf_a_version = 2;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);

    /* Re-invoke stale USE_CLOUD action -> MUST be ignored with 0 writes to v1 or v2 .wrq! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    CHECK(rec_a.pending && rec_a.blocked && rec_a.units == 610);
    wr_sync_record_t rec_v2;
    CHECK(wr_sync_load_record(ic, "BOOK_A", 2, &rec_v2) != WR_OK);

    /* ---- Part D: Account switch invalidates stale conflict with 0 writes! ---- */
    st.shelf_a_version = 1;
    CHECK(de.prov->on_action(pctx, WRA_ACT_REFRESH) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Switch active client session to a different account ("88002") */
    wr_hal_t alt_hal;
    memset(&alt_hal, 0, sizeof(alt_hal));
    alt_hal.http_request = fix_http_req;
    alt_hal.now_ms       = fix_now_ms;
    alt_hal.random_bytes = fix_random;
    wr_client_t *alt_c = wr_client_create(&alt_hal, NULL);
    CHECK(alt_c != NULL);
    wr_session_t alt_sess;
    memset(&alt_sess, 0, sizeof(alt_sess));
    snprintf(alt_sess.vid, sizeof(alt_sess.vid), "%s", "88002");
    snprintf(alt_sess.access_token, sizeof(alt_sess.access_token), "%s", "tok_88002");
    CHECK(wr_client_set_session(alt_c, &alt_sess) == WR_OK);
    CHECK(de.attach_client(pctx, alt_c, true) == IKB_OK);

    /* Old conflict from account 77001 MUST be cleared; actions MUST NOT touch 77001 or 88002! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    CHECK(rec_a.pending && rec_a.blocked && rec_a.units == 610);

    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);

    g_r2_p1_conf = NULL;
    pthread_mutex_destroy(&st.mu);
    rm_rf(root_dir);
}

static void test_r2_p1_1_cross_book_conflict_isolation(void) {
    run_r2_p1_1_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_r2_p1_1_for_entry(true);
#endif
}

/* -------------------------------------------------------------------------
 * Test 15 (R2 P1-2): Restore Persisted Unconverted WRQ2 Cloud Target on Reopen
 *   - First cloud resume (102 @ UTF-16 600 on .wrz-only Chinese chapter) ->
 *     102.ikc unpacks -> unload BEFORE UI poll -> offline & online reopen
 *     land on exact converted UTF-8 page (1187), persist WRQ1 + .wrp,
 *     preserve anchor across font resize, zero spurious pending, 1st turn syncs
 *   - Conflict -> USE_CLOUD onto unmaterialized 102 @ 600 -> unload before poll
 *     -> offline & online reopen land on exact converted UTF-8 page (1187)
 *   - User navigates to cached 103 before 102 finishes -> clears WRQ2 pending,
 *     late 102 completion and reopen never overwrite 103
 * ------------------------------------------------------------------------- */
static void run_r2_p1_2_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "r2_p12_dyn" : "r2_p12_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    char ikc_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_102, sizeof(ikc_102)) == WR_OK);

    /* Measure exact UTF-8 byte offset for Chinese chapter 102 @ UTF-16 600 */
    CHECK(wr_raw_chapter_unpack_to_ikc(ic, &book_a, 102) == WR_OK);
    uint32_t expected_u8 = 0u;
    CHECK(wr_ikb_chapter_utf16_to_utf8(ic, &book_a, 102, 600, &expected_u8) == WR_OK);
    CHECK(expected_u8 > 600u); /* Chinese sample: UTF-8 bytes strictly > UTF-16 code units! */

    p1_sync_mock_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    st.present        = true;
    st.chapter_uid    = 102;
    st.chapter_idx    = 2;
    st.chapter_offset = 600;
    st.percent        = 45;
    st.updated        = 1800005000LL;
    g_p1_sync         = &st;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.cache_dir            = cache_dir;
    scfg.default_font_size_px = 36u;
    scfg.enable_prerender     = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p1_sync_http);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Capture direct-cache-hit baseline page & framebuffer hash for (102, 600 -> expected_u8) */
    delete_book_progress_files(ic, "BOOK_A", 1);
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    drain_manual_io_and_poll(pal_p, shell, 8);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_page_info_t direct_pinfo;
    CHECK(rd_session_get_page_info(sess, &direct_pinfo) == IKB_OK);
    CHECK(expected_u8 >= direct_pinfo.text_offset && expected_u8 < direct_pinfo.text_end_offset);
    CHECK(direct_pinfo.page_index > 0u);

    rd_fb_t fb_dir;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_dir, NULL, NULL));
    size_t fb_len = (size_t)fb_dir.stride * (size_t)fb_dir.height;
    uint64_t direct_hash = fnv1a_bytes(fb_dir.pixels, fb_len);

    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    ibr_event_t ev_next = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);

    /* ---- Part A: First cloud resume (102 .wrz only @ 600) -> 102.ikc lands ->
     *              unload BEFORE next UI poll -> OFFLINE & ONLINE reopen! ---- */
    for (int mode = 0; mode < 2; mode++) {
        bool reopen_online = (mode == 1);
        CHECK(unlink(ikc_102) == 0);
        delete_book_progress_files(ic, "BOOK_A", 1);
        st.chapter_uid    = 102;
        st.chapter_offset = 600;
        st.post_count     = 0;

        ibr_pal_posix_set_online(pal_p, true);
        CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
        /* Step 1: FETCH_CLOUD_PROGRESS completes -> writes WRQ2 & opens placeholder 102 */
        CHECK(ibr_pal_posix_step_io(pal_p));
        CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
        CHECK(ibr_shell_reader_session(shell)->cur.missing
              && ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);

        /* Verify WRQ2 persisted on disk and wr_sync_load_position does NOT return bogus 600 */
        wr_sync_record_t wrq_pre;
        CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_pre) == WR_OK);
        CHECK(wr_sync_record_has_pending_cloud_target(&wrq_pre));
        CHECK(wrq_pre.local_unresolved && wrq_pre.base.chapter_uid == 102
              && wrq_pre.base.chapter_offset == 600);
        wr_position_t wrp_none;
        CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &wrp_none) != WR_OK);

        /* Step 2: Materialize 102.ikc on disk, DO NOT call ibr_shell_poll_providers! */
        CHECK(ibr_pal_posix_step_io(pal_p));
        CHECK(file_exists_reg(ikc_102));

        /* Unload provider BEFORE UI consumes CHAPTER_READY notification! */
        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        ibr_pal_posix_set_online(pal_p, reopen_online);
        pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

        /* Reopen Book A (offline on mode=0, online on mode=1) -> exact page containing expected_u8! */
        CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
        drain_manual_io_and_poll(pal_p, shell, 8);

        sess = ibr_shell_reader_session(shell);
        CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
        rd_page_info_t pinfo;
        CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
        CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);
        CHECK(pinfo.page_index == direct_pinfo.page_index);
        CHECK(pinfo.text_offset == direct_pinfo.text_offset
              && pinfo.text_end_offset == direct_pinfo.text_end_offset);

        rd_fb_t fb_reopen;
        CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_reopen, NULL, NULL));
        CHECK(fnv1a_bytes(fb_reopen.pixels, fb_len) == direct_hash);

        /* Persisted WRQ1 + .wrp: local.offset == expected_u8, base == 600, pending == false! */
        wr_position_t wrp_post;
        wr_sync_record_t wrq_post;
        CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &wrp_post) == WR_OK);
        CHECK(wrp_post.uid == 102 && wrp_post.offset == expected_u8);
        CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_post) == WR_OK);
        CHECK(!wrq_post.local_unresolved && !wrq_post.cloud_target_pending);
        CHECK(wrq_post.known && !wrq_post.pending && !wrq_post.blocked);
        CHECK(wrq_post.local.offset == expected_u8 && wrq_post.base.chapter_offset == 600);

        if (!reopen_online) {
            /* Change font size 28px -> 38px & reopen -> saved text offset expected_u8 preserved! */
            CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
            CHECK(ibr_shell_set_font_size(shell, 38u) == IKB_OK);
            CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
            sess = ibr_shell_reader_session(shell);
            CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
            CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
            CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);
            CHECK(ibr_shell_set_font_size(shell, 36u) == IKB_OK);
        } else {
            /* First user page turn queues cleanly with base=600 and syncs 1 POST! */
            CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
            CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_post) == WR_OK);
            CHECK(wrq_post.pending && !wrq_post.blocked && wrq_post.known
                  && wrq_post.base.chapter_offset == 600 && wrq_post.units > 600);
            CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
            drain_manual_io_and_poll(pal_p, shell, 8);
            CHECK(st.post_count == 1 && st.chapter_offset > 600);
        }

        CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
        drain_manual_io_and_poll(pal_p, shell, 8);
    }

    /* ---- Part B: Conflict -> USE_CLOUD onto unmaterialized 102 @ 600 ->
     *              102.ikc lands -> unload BEFORE poll -> OFFLINE & ONLINE reopen! ---- */
    for (int mode = 0; mode < 2; mode++) {
        bool reopen_online = (mode == 1);
        CHECK(unlink(ikc_102) == 0);
        delete_book_progress_files(ic, "BOOK_A", 1);
        st.chapter_uid    = 101;
        st.chapter_idx    = 1;
        st.chapter_offset = 0;
        st.updated        = 1800001000LL;
        st.post_count     = 0;

        ibr_pal_posix_set_online(pal_p, true);
        CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
        drain_manual_io_and_poll(pal_p, shell, 8);
        CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* local 101 moved forward */

        st.chapter_uid    = 102;
        st.chapter_idx    = 2;
        st.chapter_offset = 600;
        st.updated        = 1800002000LL;
        CHECK(de.prov->on_action(pctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
        drain_manual_io_and_poll(pal_p, shell, 8);
        CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

        /* Ensure 102.ikc is unmaterialized (immediate prefetch may have unpacked 102.wrz
         * while reading 101) so USE_CLOUD exercises the pending placeholder restore path. */
        (void)unlink(ikc_102);
        CHECK(de.prov->on_action(pctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
        CHECK(ibr_shell_reader_session(shell)->cur.missing
              && ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);

        /* Materialize 102.ikc, unload BEFORE poll! */
        CHECK(ibr_pal_posix_step_io(pal_p));
        CHECK(file_exists_reg(ikc_102));

        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        ibr_pal_posix_set_online(pal_p, reopen_online);
        pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

        CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
        drain_manual_io_and_poll(pal_p, shell, 8);

        sess = ibr_shell_reader_session(shell);
        CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
        rd_page_info_t pinfo;
        CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
        CHECK(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);

        wr_sync_record_t wrq_post;
        CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_post) == WR_OK);
        CHECK(!wrq_post.cloud_target_pending && !wrq_post.pending && !wrq_post.blocked
              && wrq_post.local.offset == expected_u8 && wrq_post.base.chapter_offset == 600);

        CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
        drain_manual_io_and_poll(pal_p, shell, 8);
    }

    /* ---- Part C: User navigates to cached 103 while WRQ2 is pending ->
     *              clears cloud_target_pending; late 102 completion & reopen keep 103! ---- */
    CHECK(unlink(ikc_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);
    st.chapter_uid    = 102;
    st.chapter_idx    = 2;
    st.chapter_offset = 600;
    st.updated        = 1800005000LL;
    ibr_pal_posix_set_online(pal_p, true);

    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_pal_posix_step_io(pal_p)); /* FETCH_CLOUD -> WRQ2 + placeholder 102 */
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_reader_session(shell)->cur.missing
          && ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);

    /* User navigates to cached 103 and advances 1 page BEFORE 102 finishes! */
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    uint32_t anchor_103 = sess->anchor_offset;
    CHECK(anchor_103 > 0u);

    wr_sync_record_t wrq_103;
    CHECK(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_103) == WR_OK);
    CHECK(!wrq_103.cloud_target_pending && !wrq_103.local_unresolved
          && wrq_103.pending && wrq_103.local.uid == 103);

    /* Drain late 102 completion -> stays on 103! */
    drain_manual_io_and_poll(pal_p, shell, 8);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.chapter_uid == 103u && sess->anchor_offset == anchor_103);

    /* Unload & reopen (both offline and online) -> MUST still open 103 containing anchor_103! */
    for (int rmode = 0; rmode < 2; rmode++) {
        CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
        ibr_pal_posix_set_online(pal_p, (rmode == 1));
        pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
        CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
        drain_manual_io_and_poll(pal_p, shell, 8);
        sess = ibr_shell_reader_session(shell);
        CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
        rd_page_info_t pi103;
        CHECK(rd_session_get_page_info(sess, &pi103) == IKB_OK);
        CHECK(anchor_103 >= pi103.text_offset && anchor_103 < pi103.text_end_offset);
        wr_position_t disk_103;
        CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &disk_103) == WR_OK);
        CHECK(disk_103.uid == 103 && disk_103.offset == anchor_103);
    }

    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);
    g_p1_sync = NULL;
    pthread_mutex_destroy(&st.mu);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_r2_p1_2_persisted_wrq2_reopen_online_and_offline(void) {
    run_r2_p1_2_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_r2_p1_2_for_entry(true);
#endif
}

/* -------------------------------------------------------------------------
 * Test 16 (R2 P1-3): Preserve Pending Restore Anchor Across Transient
 *                    Ready-Check / Conversion / Save / Host-Reload Failures
 * ------------------------------------------------------------------------- */
typedef struct {
    bool     deny_all;
    uint32_t deny_ordinal; /* if > 0, deny ONLY the N-th storage_begin call */
    uint32_t call_count;
    uint32_t denied_count;
    int      active_depth;
    uint32_t nested_violations;
    uint32_t end_without_begin;
} r2_seq_storage_t;

static bool r2_seq_storage_begin(void *raw, void **out_tok) {
    r2_seq_storage_t *st = (r2_seq_storage_t *)raw;
    *out_tok = NULL;
    st->call_count++;
    if (st->active_depth > 0) {
        st->nested_violations++;
        return false;
    }
    if (st->deny_all || (st->deny_ordinal > 0u && st->call_count == st->deny_ordinal)) {
        st->denied_count++;
        return false;
    }
    st->active_depth++;
    *out_tok = (void *)(uintptr_t)0x5E01u;
    return true;
}

static void r2_seq_storage_end(void *raw, void *tok) {
    r2_seq_storage_t *st = (r2_seq_storage_t *)raw;
    if (tok != (void *)(uintptr_t)0x5E01u || st->active_depth <= 0) {
        st->end_without_begin++;
        return;
    }
    st->active_depth--;
}

static void run_r2_p1_3_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "r2_p13_dyn" : "r2_p13_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    book_a.version = 1;
    book_a.format  = WR_FORMAT_EPUB;

    char ikc_102[640];
    CHECK(wr_ikc_chapter_path(ic, &book_a, 102, ikc_102, sizeof(ikc_102)) == WR_OK);
    CHECK(wr_raw_chapter_unpack_to_ikc(ic, &book_a, 102) == WR_OK);
    uint32_t expected_u8 = 0u;
    CHECK(wr_ikb_chapter_utf16_to_utf8(ic, &book_a, 102, 600, &expected_u8) == WR_OK);
    CHECK(expected_u8 > 600u);

    p1_sync_mock_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    st.present        = true;
    st.chapter_uid    = 102;
    st.chapter_idx    = 2;
    st.chapter_offset = 600;
    st.percent        = 45;
    st.updated        = 1800005000LL;
    g_p1_sync         = &st;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = true;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    r2_seq_storage_t sh;
    memset(&sh, 0, sizeof(sh));
    wra_platform_hooks_t hooks = { &sh, r2_seq_storage_begin, r2_seq_storage_end };

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.cache_dir            = cache_dir;
    scfg.default_font_size_px = 36u;
    scfg.enable_prerender     = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    de.set_http(&k_p1_sync_http);
    de.set_hooks(&hooks);

    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    ibr_event_t ev_sus  = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    ibr_event_t ev_res  = { IBR_EVT_RESUME,  IBR_KEY_NONE, 0, 0 };
    ibr_event_t ev_back = { IBR_EVT_KEY,     IBR_KEY_BACK, 0, 0 };
    ibr_event_t ev_next = { IBR_EVT_KEY,     IBR_KEY_NEXT, 0, 0 };

    /* Modes 0..4:
     *   0 = No-fault wake control (0 key presses needed!)
     *   1 = Deny 1st storage_begin on wake (ready check)
     *   2 = Deny 2nd storage_begin on wake (UTF-16 -> UTF-8 conversion: exact R2 repro!)
     *   3 = Deny 3rd storage_begin on wake (wr_sync_adopt_cloud save)
     *   4 = Inject 1 PAL I/O error on wake (host notify_chapter_ready_at reload failure)
     *   5 = Deny 1st storage_begin during normal wra_on_poll (conversion failure) */
    for (int mode = 0; mode <= 5; mode++) {
        CHECK(unlink(ikc_102) == 0);
        delete_book_progress_files(ic, "BOOK_A", 1);
        sh.deny_all     = false;
        sh.deny_ordinal = 0u;
        sh.call_count   = 0u;
        sh.denied_count = 0u;

        CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
        CHECK(ibr_pal_posix_step_io(pal_p)); /* FETCH_CLOUD -> placeholder 102 */
        CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
        CHECK(ibr_shell_reader_session(shell)->cur.missing
              && ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);

        /* Materialize 102.ikc on disk WITHOUT polling UI yet */
        CHECK(ibr_pal_posix_step_io(pal_p));
        CHECK(file_exists_reg(ikc_102));

        if (mode <= 4) {
            CHECK(ibr_shell_handle_event(shell, &ev_sus, NULL) == IKB_OK);
            sh.call_count   = 0u;
            sh.denied_count = 0u;
            if (mode == 1)      sh.deny_ordinal = 1u;
            else if (mode == 2) sh.deny_ordinal = 2u;
            else if (mode == 3) sh.deny_ordinal = 3u;
            else if (mode == 4) ibr_pal_posix_inject_io_error(pal_p, 1u);

            CHECK(ibr_shell_handle_event(shell, &ev_res, NULL) == IKB_OK);
        } else {
            /* Mode 5: normal poll conversion failure */
            sh.call_count   = 0u;
            sh.denied_count = 0u;
            sh.deny_ordinal = 1u;
            CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
        }

        if (mode == 0) {
            /* No-fault wake control: lands on expected_u8 immediately with ZERO key presses! */
            const rd_session_t *s0 = ibr_shell_reader_session(shell);
            CHECK(s0 != NULL && !s0->cur.missing && s0->cur.chapter_uid == 102u);
            rd_page_info_t pi0;
            CHECK(rd_session_get_page_info(s0, &pi0) == IKB_OK);
            CHECK(expected_u8 >= pi0.text_offset && expected_u8 < pi0.text_end_offset);
        } else {
            /* Failure injected: MUST keep placeholder intact (NO offset-0 fallback!),
             * queue 0 downloads, and NOT loop reloads! */
            if (mode != 4) {
                CHECK(sh.denied_count == 1u);
            }
            const rd_session_t *sf = ibr_shell_reader_session(shell);
            CHECK(sf != NULL && sf->cur.missing && sf->cur.chapter_uid == 102u);
            CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

            /* Recover storage & trigger ONE WRA_ACT_RETRY_RELOAD -> recovers exact expected_u8! */
            sh.deny_ordinal = 0u;
            CHECK(de.prov->on_action(pctx, WRA_ACT_RETRY_RELOAD) == IKB_OK);
            CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
            CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

            const rd_session_t *sr = ibr_shell_reader_session(shell);
            CHECK(sr != NULL && !sr->cur.missing && sr->cur.chapter_uid == 102u);
            rd_page_info_t pir;
            CHECK(rd_session_get_page_info(sr, &pir) == IKB_OK);
            CHECK(expected_u8 >= pir.text_offset && expected_u8 < pir.text_end_offset);
            CHECK(pir.page_index > 0u);

            /* Persisted disk position & reopen also match expected_u8! */
            wr_position_t disk_pos;
            CHECK(wr_sync_load_position(ic, "BOOK_A", 1, &disk_pos) == WR_OK);
            CHECK(disk_pos.uid == 102 && disk_pos.offset == expected_u8);
        }

        CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
        drain_manual_io_and_poll(pal_p, shell, 8);
    }

    /* Mode 6: After transient conversion failure, user actively navigates to 103 BEFORE retry
     * -> WRA_ACT_RETRY_RELOAD MUST NOT hijack user back to 102! */
    CHECK(unlink(ikc_102) == 0);
    delete_book_progress_files(ic, "BOOK_A", 1);
    sh.deny_ordinal = 0u;
    CHECK(shell_select_list_item_matching(shell, de.prov, pctx, "甲书"));
    CHECK(ibr_pal_posix_step_io(pal_p)); /* FETCH_CLOUD -> placeholder 102 */
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_pal_posix_step_io(pal_p)); /* 102.ikc lands */

    sh.call_count   = 0u;
    sh.denied_count = 0u;
    sh.deny_ordinal = 1u;
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(sh.denied_count == 1u);
    CHECK(ibr_shell_reader_session(shell)->cur.missing);

    sh.deny_ordinal = 0u;
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK); /* user turns to cached 103 */
    CHECK(ibr_shell_handle_event(shell, &ev_next, NULL) == IKB_OK);
    const rd_session_t *s103 = ibr_shell_reader_session(shell);
    CHECK(s103 != NULL && !s103->cur.missing && s103->cur.chapter_uid == 103u);
    uint32_t anchor_103 = s103->anchor_offset;
    CHECK(anchor_103 > 0u);

    CHECK(de.prov->on_action(pctx, WRA_ACT_RETRY_RELOAD) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    s103 = ibr_shell_reader_session(shell);
    CHECK(s103 != NULL && !s103->cur.missing && s103->cur.chapter_uid == 103u
          && s103->anchor_offset == anchor_103);

    CHECK(sh.nested_violations == 0u && sh.end_without_begin == 0u && sh.active_depth == 0);

    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);
    g_p1_sync = NULL;
    pthread_mutex_destroy(&st.mu);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_r2_p1_3_transient_failure_preserves_pending_anchor(void) {
    run_r2_p1_3_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_r2_p1_3_for_entry(true);
#endif
}

/* -------------------------------------------------------------------------
 * Test 17 (R2 P2-1): Corrupt `book.ikb` Preserves Verified Standalone `.ikc`
 *   - 7-chapter mixed sample with corrupt book.ikb header:
 *     101 "已就绪" (readable), 103 "缺图" (readable), 104 & 107 "损坏"
 *     (not ready, not "未缓存"), 就绪 2/7
 *   - Atomic replace with valid book.ikb restores 就绪 3/7 & 104 readable
 * ------------------------------------------------------------------------- */
static void run_r2_p2_1_for_entry(bool use_dynamic) {
    char root_dir[512], cache_dir[560];
    make_temp_dir(use_dynamic ? "r2_p21_dyn" : "r2_p21_stat", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    snprintf(book_a.title, sizeof(book_a.title), "%s", "甲书 · P2-1整书损坏隔离");
    snprintf(book_a.format_str, sizeof(book_a.format_str), "%s", "epub");
    book_a.format       = WR_FORMAT_EPUB;
    book_a.version      = 1;
    book_a.chapter_size = 7;

    wr_chapter_t mcat[7];
    memset(mcat, 0, sizeof(mcat));
    for (int i = 0; i < 7; i++) {
        mcat[i].chapter_uid = 101 + i;
        mcat[i].chapter_idx = i + 1;
        mcat[i].level       = 1;
        snprintf(mcat[i].title, sizeof(mcat[i].title), "隔离第 %d 章", i + 1);
    }
    mcat[5].paid = true;

    CHECK(wr_store_save_shelf(ic, &book_a, 1u) == WR_OK);
    CHECK(wr_store_save_catalog(ic, &book_a, mcat, 7u) == WR_OK);

    const char *txt104 = "Chapter 104 inside book.ikb slice for P2-1 verification.";
    CHECK(write_plain_ikc_for_chapter(ic, &book_a, 104, txt104, (uint32_t)strlen(txt104)));
    char wrz_102[640], wrz_102_hide[660], ikc_104[640], ikc_107[640], ikb_path[640];
    char ikb_good_bak[660], ikb_tmp[660];
    CHECK(wr_raw_chapter_path(ic, &book_a, 102, wrz_102, sizeof(wrz_102)) == WR_OK);
    snprintf(wrz_102_hide, sizeof(wrz_102_hide), "%s/hide_102.wrz", root_dir);
    CHECK(rename(wrz_102, wrz_102_hide) == 0);
    CHECK(wr_book_merge_to_ikb(ic, &book_a, NULL) == WR_OK);
    CHECK(rename(wrz_102_hide, wrz_102) == 0);
    CHECK(wr_ikc_chapter_path(ic, &book_a, 104, ikc_104, sizeof(ikc_104)) == WR_OK);
    CHECK(unlink(ikc_104) == 0);
    CHECK(wr_ikc_chapter_path(ic, &book_a, 107, ikc_107, sizeof(ikc_107)) == WR_OK);
    CHECK(write_raw_file(ikc_107, "BROKEN_IKC_107", 14u));

    /* Back up valid book.ikb, then corrupt book.ikb header on disk! */
    CHECK(wr_ikb_book_path(ic, &book_a, ikb_path, sizeof(ikb_path)) == WR_OK);
    size_t good_len = 0u;
    uint8_t *good_bytes = read_raw_file(ikb_path, &good_len);
    CHECK(good_bytes != NULL && good_len > 64u);
    snprintf(ikb_good_bak, sizeof(ikb_good_bak), "%s/book_good.ikb", root_dir);
    CHECK(write_raw_file(ikb_good_bak, good_bytes, good_len));

    /* Corrupt only the header of book.ikb */
    uint8_t *bad_bytes = (uint8_t *)malloc(good_len);
    CHECK(bad_bytes != NULL);
    memcpy(bad_bytes, good_bytes, good_len);
    bad_bytes[0] ^= 0xFFu;
    bad_bytes[1] ^= 0xFFu;
    CHECK(write_raw_file(ikb_path, bad_bytes, good_len));
    free(bad_bytes);

    /* Confirm single-chapter query for 101 is ready */
    wr_ikc_resolved_t r101;
    CHECK(wr_ikb_resolve_chapter(ic, &book_a, 101, &r101) == WR_OK
          && wr_ikc_resolved_is_ready(&r101));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    dual_entry_t de;
    CHECK(dual_entry_open(&de, use_dynamic));
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, de.prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Enter catalog with corrupt book.ikb -> 101 "已就绪", 103 "缺图", 就绪 2/7! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    ibr_view_desc_t vd;
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.item_count == 7u);
    CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "就绪 2/7") != NULL);

    ibr_list_item_t r0, r2, r3, r6;
    CHECK(vd.list.get_item(pctx, 0u, &r0) && r0.badge != NULL && strcmp(r0.badge, "已就绪") == 0);
    CHECK(vd.list.get_item(pctx, 2u, &r2) && r2.badge != NULL && strcmp(r2.badge, "缺图") == 0);
    CHECK(vd.list.get_item(pctx, 3u, &r3) && r3.badge != NULL && strcmp(r3.badge, "损坏") == 0);
    CHECK(vd.list.get_item(pctx, 6u, &r6) && r6.badge != NULL && strcmp(r6.badge, "损坏") == 0);
    /* No affected chapter may be misreported as "未缓存" */
    for (uint32_t i = 0u; i < 7u; i++) {
        ibr_list_item_t row;
        CHECK(vd.list.get_item(pctx, i, &row) && row.badge != NULL);
        CHECK(strcmp(row.badge, "未缓存") != 0);
    }

    /* Open 101 -> readable! */
    CHECK(de.prov->on_select_item(pctx, 0u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    CHECK(strstr(sess->cur.view.text, "BookA_Alpha") != NULL);

    /* Open 103 -> readable with missing-image flag! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 2u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);

    /* Open 104 & 107 -> fail cleanly with IKB_ERR_FORMAT, 0 background jobs queued! */
    CHECK(de.prov->on_action(pctx, WRA_ACT_TOC) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 3u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    {
        ibr_shell_stats_t sst;
        ibr_shell_get_stats(shell, &sst);
        CHECK(ibr_shell_reader_session(shell) == NULL && sst.last_reload_err == IKB_ERR_FORMAT);
    }
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(de.prov->on_select_item(pctx, 6u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    {
        ibr_shell_stats_t sst;
        ibr_shell_get_stats(shell, &sst);
        CHECK(ibr_shell_reader_session(shell) == NULL && sst.last_reload_err == IKB_ERR_FORMAT);
    }
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    /* Atomically replace corrupt book.ikb with valid book.ikb -> re-enter catalog -> 就绪 3/7! */
    snprintf(ikb_tmp, sizeof(ikb_tmp), "%s.restore_tmp", ikb_path);
    CHECK(write_raw_file(ikb_tmp, good_bytes, good_len));
    CHECK(rename(ikb_tmp, ikb_path) == 0);
    free(good_bytes);

    CHECK(de.prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    CHECK(de.prov->describe_view(pctx, &vd) == IKB_OK && vd.list.item_count == 7u);
    CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "就绪 3/7") != NULL);
    CHECK(vd.list.get_item(pctx, 3u, &r3) && r3.badge != NULL && strcmp(r3.badge, "已就绪") == 0);

    CHECK(de.prov->on_select_item(pctx, 3u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 104u);
    CHECK(strstr(sess->cur.view.text, "P2-1 verification") != NULL);

    drain_manual_io_and_poll(pal_p, shell, 8);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(ibr_shell_remove_provider(shell, de.prov) == IKB_OK);
    dual_entry_close(&de);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

static void test_r2_p2_1_corrupt_book_ikb_preserves_standalone_ikc(void) {
    run_r2_p2_1_for_entry(false);
    if (g_tests_failed > 0) return;
#ifdef WRA_PLUGIN_MODULE_PATH
    run_r2_p2_1_for_entry(true);
#endif
}

/* -------------------------------------------------------------------------
 * Test 18: Full-Book Batch Cache (`WRA_ACT_CACHE_ALL` / `WRA_ACT_CACHE_NEXT20`
 *          / `WRA_ACT_CACHE_CANCEL` / `WRA_ACT_BATCH_DONE`)
 * ------------------------------------------------------------------------- */
static void test_batch_full_book_cache_and_cancel(void) {
    char root_dir[512], cache_dir[560];
    make_temp_dir("batch_cache", root_dir, sizeof(root_dir));
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(populate_offline_weread_fixture(cache_dir));

    /* Trim BOOK_A catalog to chapters 101 (.ikc ready) and 102 (.wrz local raw)
     * so offline batch cache cleanly materializes 102 -> .ikc to 100%! */
    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);

    wr_book_t book_a;
    memset(&book_a, 0, sizeof(book_a));
    snprintf(book_a.book_id, sizeof(book_a.book_id), "%s", "BOOK_A");
    snprintf(book_a.title, sizeof(book_a.title), "%s", "甲书 · 全书缓存测试");
    snprintf(book_a.format_str, sizeof(book_a.format_str), "%s", "epub");
    book_a.format       = WR_FORMAT_EPUB;
    book_a.version      = 1;
    book_a.chapter_size = 2;

    wr_chapter_t cat2[2];
    memset(cat2, 0, sizeof(cat2));
    cat2[0].chapter_uid = 101;
    cat2[0].chapter_idx = 1;
    cat2[0].level       = 1;
    snprintf(cat2[0].title, sizeof(cat2[0].title), "%s", "第一章");
    cat2[1].chapter_uid = 102;
    cat2[1].chapter_idx = 2;
    cat2[1].level       = 1;
    snprintf(cat2[1].title, sizeof(cat2[1].title), "%s", "第二章");

    CHECK(wr_store_save_shelf(ic, &book_a, 1u) == WR_OK);
    CHECK(wr_store_save_catalog(ic, &book_a, cat2, 2u) == WR_OK);

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.network_online = false;
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.cache_dir        = cache_dir;
    scfg.enable_prerender = false;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    const ibr_provider_t *prov = weread_provider_get();
    void *pctx = NULL;
    CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Open catalog: 101 ready, 102待展开 -> 就绪 1/2 */
    CHECK(prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    ibr_view_desc_t vd;
    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "就绪 1/2") != NULL);

    /* 1) Trigger full-book cache and immediately cancel while queued in manual_io */
    CHECK(prov->on_action(pctx, WRA_ACT_CACHE_ALL) == IKB_OK);
    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.progress_permille == 0 && vd.modal.button_count == 1u);
    CHECK(vd.modal.buttons[0].action_id == WRA_ACT_CACHE_CANCEL);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    CHECK(prov->on_action(pctx, WRA_ACT_CACHE_CANCEL) == IKB_OK);
    drain_manual_io_and_poll(pal_p, shell, 4);
    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.title != NULL && strstr(vd.modal.title, "已停止") != NULL);

    /* 2) Trigger full-book cache again and let worker run to completion */
    CHECK(prov->on_action(pctx, WRA_ACT_CACHE_ALL) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    drain_manual_io_and_poll(pal_p, shell, 8);

    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.progress_permille == 1000);
    CHECK(vd.modal.title != NULL && strstr(vd.modal.title, "全书缓存完成") != NULL);
    CHECK(vd.modal.button_count == 3u && vd.modal.buttons[0].action_id == WRA_ACT_MERGE_IKB);

    /* 3) Return to catalog -> both chapters ready (就绪 2/2) */
    CHECK(prov->on_action(pctx, WRA_ACT_BATCH_DONE) == IKB_OK);
    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "就绪 2/2") != NULL);

    /* 4) Triggering WRA_ACT_CACHE_ALL again when already 2/2 queues 0 IO jobs */
    CHECK(prov->on_action(pctx, WRA_ACT_CACHE_ALL) == IKB_OK);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    CHECK(vd.modal.progress_permille == 1000);

    CHECK(ibr_shell_remove_provider(shell, prov) == IKB_OK);
    ibr_shell_destroy(shell);
    wr_client_destroy(ic);

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    rm_rf(root_dir);
}

/* -------------------------------------------------------------------------
 * Test 19: Large Catalog (3,000 chapters) Under Tight Large-Heap Budget +
 *          OOM Non-Truncation & User-Visible Error Status Feedback
 * ------------------------------------------------------------------------- */
typedef struct {
    char    *chapters_json;
    size_t   chapters_json_len;
    uint32_t chapter_info_calls;
} large_cat_http_t;

static large_cat_http_t g_large_cat_http;

static void *large_cat_http_create(void) { return &g_large_cat_http; }
static void  large_cat_http_set_cancelled(void *ctx, bool cancelled) { (void)ctx; (void)cancelled; }
static void  large_cat_http_destroy(void *ctx) { (void)ctx; }

static wr_err_t large_cat_http_request(void *backend_ctx, const wr_http_req_t *req,
                                       wr_http_on_header_cb on_header,
                                       wr_http_on_body_cb on_body,
                                       void *cb_ctx, wr_http_resp_t *resp) {
    (void)on_header;
    large_cat_http_t *st = (large_cat_http_t *)backend_ctx;
    resp->status_code = 200;
    if (strstr(req->url, "/book/chapterInfos") != NULL) {
        st->chapter_info_calls++;
        if (on_body != NULL && st->chapters_json != NULL) {
            if (!on_body((const uint8_t *)st->chapters_json, st->chapters_json_len, cb_ctx)) {
                return WR_ERR_ABORTED;
            }
        }
        return WR_OK;
    }
    if (strstr(req->url, "/book/getProgress") != NULL || strstr(req->url, "/book/read") != NULL) {
        const char *b = "{\"book\":null}";
        if (on_body != NULL) {
            (void)on_body((const uint8_t *)b, strlen(b), cb_ctx);
        }
        return WR_OK;
    }
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t k_large_cat_http = {
    large_cat_http_create,
    large_cat_http_request,
    large_cat_http_set_cancelled,
    large_cat_http_destroy
};

static char *build_large_chapters_json(const char *book_id, uint32_t count, size_t *out_len) {
    size_t cap = (size_t)count * 128u + 256u;
    char *buf = (char *)malloc(cap);
    if (buf == NULL) return NULL;
    size_t off = (size_t)snprintf(buf, cap, "{\"data\":[{\"bookId\":\"%s\",\"synckey\":9,\"updated\":[",
                                  book_id);
    for (uint32_t i = 0u; i < count; i++) {
        int n = snprintf(buf + off, cap - off,
                         "%s{\"chapterUid\":%u,\"chapterIdx\":%u,\"level\":1,"
                         "\"wordCount\":2800,\"paid\":%s,\"title\":\"第%u章 末日家园测试章节\"}",
                         (i > 0u) ? "," : "",
                         (unsigned)(i + 1u),
                         (unsigned)(i + 1u),
                         (i >= 50u) ? "true" : "false",
                         (unsigned)(i + 1u));
        if (n <= 0 || (size_t)n >= cap - off) {
            free(buf);
            return NULL;
        }
        off += (size_t)n;
    }
    int tail = snprintf(buf + off, cap - off, "]}]}");
    if (tail <= 0 || (size_t)tail >= cap - off) {
        free(buf);
        return NULL;
    }
    off += (size_t)tail;
    *out_len = off;
    return buf;
}

static void test_large_catalog_tight_memory_and_oom_feedback(void) {
    enum { N = 3000u };
    memset(&g_large_cat_http, 0, sizeof(g_large_cat_http));
    g_large_cat_http.chapters_json = build_large_chapters_json("LARGE_3000", N,
                                                               &g_large_cat_http.chapters_json_len);
    CHECK(g_large_cat_http.chapters_json != NULL);

    /* Phase A: 3,000-chapter book under a strict 1.5 MiB large-heap budget */
    {
        char root_dir[512], cache_dir[560];
        make_temp_dir("large_cat_ok", root_dir, sizeof(root_dir));
        snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
        CHECK(mkdir(cache_dir, 0755) == 0);
        CHECK(populate_offline_weread_fixture(cache_dir));

        wr_hal_t ihal;
        wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
        CHECK(ic != NULL);

        wr_book_t big;
        memset(&big, 0, sizeof(big));
        snprintf(big.book_id, sizeof(big.book_id), "%s", "LARGE_3000");
        snprintf(big.title, sizeof(big.title), "%s", "末日家园");
        snprintf(big.format_str, sizeof(big.format_str), "%s", "txt");
        big.format       = WR_FORMAT_TXT;
        big.version      = 3;
        big.chapter_size = (int32_t)N;
        CHECK(wr_store_save_shelf(ic, &big, 1u) == WR_OK);

        weread_provider_set_http_backend(&k_large_cat_http);

        ibr_pal_posix_cfg_t pcfg;
        ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
        pcfg.network_online    = true;
        pcfg.manual_io_mode    = true;
        pcfg.large_quota_bytes = 1536u * 1024u; /* 1.5 MiB hard cap (old code needed > 7.5 MiB!) */
        ibr_pal_posix_t *pal_p = NULL;
        ibr_pal_t pal;
        CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

        ibr_shell_cfg_t scfg;
        ibr_shell_cfg_default(&scfg);
        scfg.pal              = &pal;
        scfg.cache_dir        = cache_dir;
        scfg.enable_prerender = false;
        ibr_shell_t *shell = NULL;
        CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

        const ibr_provider_t *prov = weread_provider_get();
        void *pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

        /* First tap: fetches 3000 chapters over HTTP, stream-saves toc.jsonl, opens reader */
        CHECK(prov->on_select_item(pctx, 0u) == IKB_OK);
        CHECK(g_large_cat_http.chapter_info_calls == 1u);

        char toc_path[512];
        struct stat st;
        CHECK(wr_store_toc_path(ic, &big, toc_path, sizeof(toc_path)) == WR_OK);
        CHECK(stat(toc_path, &st) == 0 && st.st_size > 0);

        /* Verify peak large allocation stayed well under 1.2 MiB */
        ibr_pal_mem_stats_t mst;
        ibr_pal_posix_mem_stats(pal_p, &mst);
        printf("    [LargeCat-3K] large_peak_bytes=%zu KiB\n", mst.large_peak_bytes / 1024u);
        CHECK(mst.large_peak_bytes < 1200u * 1024u);
        CHECK(mst.large_oom_count == 0u);

        /* Return to catalog: verify all 3,000 items & 0 extra network chapterInfos calls */
        CHECK(prov->on_action(pctx, WRA_ACT_CACHE_MGR) == IKB_OK);
        CHECK(g_large_cat_http.chapter_info_calls == 1u);
        ibr_view_desc_t vd;
        CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
        CHECK(vd.list.item_count == N);
        ibr_list_item_t last_item;
        CHECK(vd.list.get_item(pctx, N - 1u, &last_item));
        CHECK(last_item.title != NULL && strstr(last_item.title, "第3000章") != NULL);

        /* Close & reopen a fresh provider from local toc.jsonl (offline) -> still < 1.2 MiB */
        CHECK(ibr_shell_remove_provider(shell, prov) == IKB_OK);
        ibr_shell_destroy(shell);
        ibr_pal_posix_mem_stats(pal_p, &mst);
        CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
        ibr_pal_posix_destroy(pal_p);

        pcfg.network_online = false;
        CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);
        scfg.pal = &pal;
        CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
        pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
        CHECK(prov->on_select_item(pctx, 0u) == IKB_OK);
        CHECK(g_large_cat_http.chapter_info_calls == 1u);

        CHECK(ibr_shell_remove_provider(shell, prov) == IKB_OK);
        ibr_shell_destroy(shell);
        wr_client_destroy(ic);
        ibr_pal_posix_mem_stats(pal_p, &mst);
        CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
        CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
        ibr_pal_posix_destroy(pal_p);
        weread_provider_set_http_backend(NULL);
        rm_rf(root_dir);
    }

    /* Phase B: Starved large_quota (48 KiB) -> OOM must NOT return IKB_OK with truncated catalog
     * and MUST populate status_text with a clear error message. */
    {
        char root_dir[512], cache_dir[560];
        make_temp_dir("large_cat_oom", root_dir, sizeof(root_dir));
        snprintf(cache_dir, sizeof(cache_dir), "%s/cache", root_dir);
        CHECK(mkdir(cache_dir, 0755) == 0);
        CHECK(populate_offline_weread_fixture(cache_dir));

        wr_hal_t ihal;
        wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
        CHECK(ic != NULL);

        wr_book_t big;
        memset(&big, 0, sizeof(big));
        snprintf(big.book_id, sizeof(big.book_id), "%s", "LARGE_3000");
        snprintf(big.title, sizeof(big.title), "%s", "末日家园");
        snprintf(big.format_str, sizeof(big.format_str), "%s", "txt");
        big.format       = WR_FORMAT_TXT;
        big.version      = 3;
        big.chapter_size = (int32_t)N;
        CHECK(wr_store_save_shelf(ic, &big, 1u) == WR_OK);

        weread_provider_set_http_backend(&k_large_cat_http);

        ibr_pal_posix_cfg_t pcfg;
        ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
        pcfg.network_online    = true;
        pcfg.manual_io_mode    = true;
        /* Leave enough headroom for the S31 framebuffer + shelf, but not enough for 3,000 chapters */
        pcfg.large_quota_bytes = 640u * 1024u;
        ibr_pal_posix_t *pal_p = NULL;
        ibr_pal_t pal;
        CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

        ibr_shell_cfg_t scfg;
        ibr_shell_cfg_default(&scfg);
        scfg.pal              = &pal;
        scfg.cache_dir        = cache_dir;
        scfg.enable_prerender = false;
        ibr_shell_t *shell = NULL;
        CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

        const ibr_provider_t *prov = weread_provider_get();
        void *pctx = NULL;
        CHECK(ibr_shell_add_provider(shell, prov, &pctx) == IKB_OK);
        CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

        CHECK(prov->on_select_item(pctx, 0u) == IKB_ERR_NOMEM);
        ibr_view_desc_t vd;
        CHECK(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
        CHECK(vd.list.status_text != NULL && strstr(vd.list.status_text, "内存不足") != NULL);

        CHECK(ibr_shell_remove_provider(shell, prov) == IKB_OK);
        ibr_shell_destroy(shell);
        wr_client_destroy(ic);
        ibr_pal_mem_stats_t mst;
        ibr_pal_posix_mem_stats(pal_p, &mst);
        CHECK(mst.fast_live_bytes == 0u && mst.large_live_bytes == 0u);
        CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
        ibr_pal_posix_destroy(pal_p);
        weread_provider_set_http_backend(NULL);
        rm_rf(root_dir);
    }

    free(g_large_cat_http.chapters_json);
    g_large_cat_http.chapters_json = NULL;
}

int main(void) {
    printf("Running weread-app Provider & rd_source_weread Dual-Entry Acceptance Suite...\n");
    RUN_TEST(test_auth_modal_and_corrupt_file_non_looping);
    RUN_TEST(test_static_and_dynamic_dual_entry_parity);
    RUN_TEST(test_cloud_utf16_resume_attach_client_and_s3_profile);
    RUN_TEST(test_in_reader_merge_slice_reload_and_corrupt_prefetch_guard);
    RUN_TEST(test_p0_online_login_batched_shelf_and_cancellation);
    RUN_TEST(test_p1_nonblocking_slow_network_page_turns);
    RUN_TEST(test_p1_verified_cloud_resume_and_conflict_resolution);
    RUN_TEST(test_p1_late_materialization_never_undoes_navigation);
    RUN_TEST(test_p2_wake_recheck_active_placeholder_chapter);
    RUN_TEST(test_p2_thousand_chapter_batch_catalog_and_mixed_states);
    RUN_TEST(test_qa_regressions_pending_turn_repair_and_storage_hooks);
    RUN_TEST(test_r2_p0_1_direct_destroy_remove_cancel_before_quiesce);
    RUN_TEST(test_r2_p0_2_shelf_batch_id_set_completeness);
    RUN_TEST(test_r2_p1_1_cross_book_conflict_isolation);
    RUN_TEST(test_r2_p1_2_persisted_wrq2_reopen_online_and_offline);
    RUN_TEST(test_r2_p1_3_transient_failure_preserves_pending_anchor);
    RUN_TEST(test_r2_p2_1_corrupt_book_ikb_preserves_standalone_ikc);
    RUN_TEST(test_batch_full_book_cache_and_cancel);
    RUN_TEST(test_large_catalog_tight_memory_and_oom_feedback);

    if (g_tests_failed > 0) {
        fprintf(stderr, "FAILED: %d / %d test groups failed\n", g_tests_failed, g_tests_run);
        return 1;
    }
    printf("PASS: ALL %d TEST GROUPS PASSED (static provider + dynamic dlopen plugin parity)\n",
           g_tests_run);
    return 0;
}
