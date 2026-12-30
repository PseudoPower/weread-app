#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

    ibr_host_t host;
    memset(&host, 0, sizeof(host));
    host.pal = &pal;

    const ibr_provider_t *prov = weread_provider_get();
    CHECK(prov != NULL && strcmp(prov->id, "weread") == 0);
    CHECK(prov->api_version == IBR_PROVIDER_API_V1);

    void *ctx = NULL;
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
     * SCENARIO 1: Select BookA, Turn Pages, Exit, Reopen (Pixel Identity)
     *             & Font-Size Resize (28px -> 38px) Anchor Invariance
     * ===================================================================== */
    CHECK(shell_select_list_item_matching(shell, prov, pctx, "甲书"));
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->active && !sess->cur.missing);
    CHECK(sess->cur.chapter_uid == 101u);
    uint32_t pages_at_28px = sess->cur.layout.page_count;
    CHECK(pages_at_28px >= 4u);

    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_KEY;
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

    wr_hal_t ihal;
    wr_client_t *ic = open_inspector_client(cache_dir, &ihal);
    CHECK(ic != NULL);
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

int main(void) {
    printf("Running weread-app Provider & rd_source_weread Dual-Entry Acceptance Suite...\n");
    RUN_TEST(test_auth_modal_and_corrupt_file_non_looping);
    RUN_TEST(test_static_and_dynamic_dual_entry_parity);
    RUN_TEST(test_cloud_utf16_resume_attach_client_and_s3_profile);
    RUN_TEST(test_in_reader_merge_slice_reload_and_corrupt_prefetch_guard);

    if (g_tests_failed > 0) {
        fprintf(stderr, "FAILED: %d / %d test groups failed\n", g_tests_failed, g_tests_run);
        return 1;
    }
    printf("PASS: ALL %d TEST GROUPS PASSED (static provider + dynamic dlopen plugin parity)\n",
           g_tests_run);
    return 0;
}
