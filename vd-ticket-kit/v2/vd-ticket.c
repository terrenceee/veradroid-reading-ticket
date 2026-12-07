// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vd-ticket.c (V2.1) — 100% Standalone Kindle PW4 Local Reading Ticket Renderer.
 * - Reads active WeRead book (WRBook + WRReader) strictly read-only via embedded SQLite3.
 * - Uses WeRead's local Source Han Sans TTF via mmap + stb_truetype (zero extra font RAM).
 * - Adaptive single-line title sizing (prevents truncation & S-size stroke breaks).
 * - Decodes cached official book cover JPG via stb_image + bilinear resize + 16-level Bayer dither.
 * - Auto-prunes old cached covers via WRBook.lastRead (protects active + recent N books; cleans 0B/corrupt JPGs).
 * - Overlays optional shared config from /mnt/base-us/system/veradroid/data/media/0/Screensaver/vd-ticket.conf.
 * - Fixes UTC+8 timezone offset (TZ_OFFSET_H=8) and filters out `forced wake` pseudo-sessions.
 * - Row-streaming PNG encoder to /dev/shm/veradroid/ticket.png with statvfs 16 MB guard & IEND check.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <libgen.h>

#include "third_party/sqlite3.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "third_party/stb_image.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "third_party/stb_truetype.h"

#define SCR_W 1072
#define SCR_H 1448

typedef struct {
    int enabled;
    char style[16];       /* ticket | card */
    char bg[16];          /* reading | bing | black */
    char size[8];         /* L | M | S */
    char pos[16];         /* tl|tc|tr|ml|center|mr|bl|bc|br|top|bottom|custom */
    int pos_x, pos_y;
    int bg_opacity;       /* 0..255, default 200 */
    char alpha_mode[16];  /* blend | bayer */
    int tz_offset_h;      /* default 8 (UTC+8) */
    int cache_keep;       /* always protect top N recent books, default 20 */
    int cache_days;       /* prune older than N days (0=off), default 30 */
    char device[64];      /* default Kindle Paperwhite 4 */
    char font_path[256];
    char weread_dir[256];
    char shared_dir[256]; /* Android /sdcard/Screensaver on host */
    int debug_sess, debug_today, debug_batt;
} Config;

typedef struct {
    char book_id[64];
    long long update_time;
} BookRec;

typedef struct {
    char book_id[64];
    int reading_time;
} BookRtEntry;

typedef struct {
    char book_id[64];
    char title[256];
    char author[128];
    char cover_url[512];
    char quote[512];
    char chapter_title[128];
    int chapter_idx;
    int chapter_offset;
    int total_chapters;
    int progress_pct; /* -1 if unavailable, else 0..100 */
    long long weread_wake_utc; /* seconds UTC from WRReader.Setting Last_Wake_Time, or 0 */
    long long last_turn_utc;   /* max WRBook.book.lastRead.updateTime in seconds UTC, or 0 */
    int book_total_sec; /* cumulative book readingTime in seconds from WRReader.BookExtra */
    BookRtEntry book_rts[64];
    int book_rt_cnt;
} BookInfo;

/* ---- CRC32 ---- */
static uint32_t crc_table[256];
static void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        crc_table[i] = c;
    }
}
static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    uint32_t c = crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) c = crc_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFU;
}
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v);
}
static void write_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    put_be32(hdr, len); memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len > 0) fwrite(data, 1, len, f);
    uint32_t crc = crc32_update(0, (const uint8_t *)type, 4);
    if (len > 0) crc = crc32_update(crc, data, len);
    uint8_t cbuf[4]; put_be32(cbuf, crc);
    fwrite(cbuf, 1, 4, f);
}

/* ---- UTF-8 Decoder ---- */
static int utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)(*p);
    if (!*s) return 0;
    int cp = 0;
    if (s[0] < 0x80) { cp = s[0]; *p += 1; }
    else if ((s[0] & 0xE0) == 0xC0 && s[1]) { cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); *p += 2; }
    else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) { cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); *p += 3; }
    else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); *p += 4; }
    else { cp = '?'; *p += 1; }
    return cp;
}

/* ---- TrueType Text Renderer ---- */
static float measure_ttf_width(stbtt_fontinfo *font, const char *utf8, float px_size) {
    if (!font || !utf8 || !utf8[0]) return 0.0f;
    float scale = stbtt_ScaleForPixelHeight(font, px_size);
    float tw = 0.0f;
    const char *q = utf8;
    while (*q) {
        int cp = utf8_next(&q);
        int adv, lsb;
        stbtt_GetCodepointHMetrics(font, cp, &adv, &lsb);
        tw += adv * scale;
    }
    return tw;
}

static void draw_ttf_line(uint8_t *buf, int bw, int bh, stbtt_fontinfo *font, const char *utf8,
                          int x0, int y0, float px_size, uint8_t color, int max_w, int bold, int align_right) {
    if (!font || !utf8 || !utf8[0]) return;
    float scale = stbtt_ScaleForPixelHeight(font, px_size);
    int ascent, descent, lineGap;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &lineGap);
    int baseline = y0 + (int)(ascent * scale);

    /* Measure width if right-aligned */
    int start_x = x0;
    if (align_right && max_w > 0) {
        const char *q = utf8;
        float tw = 0;
        while (*q) {
            int cp = utf8_next(&q);
            int adv, lsb;
            stbtt_GetCodepointHMetrics(font, cp, &adv, &lsb);
            tw += adv * scale;
        }
        start_x = x0 + max_w - (int)tw;
        if (start_x < x0) start_x = x0;
    }

    float fx = (float)start_x;
    const char *p = utf8;
    while (*p) {
        int cp = utf8_next(&p);
        int adv, lsb;
        stbtt_GetCodepointHMetrics(font, cp, &adv, &lsb);
        if (max_w > 0 && !align_right && (fx + adv * scale - start_x) > (float)max_w) break;

        int gw, gh, xoff, yoff;
        unsigned char *bm = stbtt_GetCodepointBitmap(font, scale, scale, cp, &gw, &gh, &xoff, &yoff);
        if (bm) {
            for (int gy = 0; gy < gh; gy++) {
                int dy = baseline + yoff + gy;
                if (dy < 0 || dy >= bh) continue;
                for (int gx = 0; gx < gw; gx++) {
                    int dx = (int)fx + xoff + gx;
                    if (dx < 0 || dx >= bw) continue;
                    unsigned char a = bm[gy * gw + gx];
                    if (a == 0) continue;
                    int dst = buf[dy * bw + dx];
                    int blended = (color * a + dst * (255 - a)) / 255;
                    buf[dy * bw + dx] = (uint8_t)blended;
                    if (bold && dx + 1 < bw) {
                        int dst2 = buf[dy * bw + dx + 1];
                        int b2 = (color * a + dst2 * (255 - a)) / 255;
                        if (b2 < dst2) buf[dy * bw + dx + 1] = (uint8_t)b2;
                    }
                }
            }
            stbtt_FreeBitmap(bm, NULL);
        }
        fx += adv * scale;
    }
}

static void draw_ttf_fit_line(uint8_t *buf, int bw, int bh, stbtt_fontinfo *font, const char *utf8,
                              int x0, int y0, float max_px, float min_px, uint8_t color, int max_w, int bold) {
    if (!font || !utf8 || !utf8[0]) return;
    float sz = max_px;
    while (sz > min_px && measure_ttf_width(font, utf8, sz) > (float)max_w) {
        sz -= 2.0f;
    }
    if (sz < min_px) sz = min_px;
    draw_ttf_line(buf, bw, bh, font, utf8, x0, y0, sz, color, max_w, bold, 0);
}

static void draw_ttf_wrap(uint8_t *buf, int bw, int bh, stbtt_fontinfo *font, const char *utf8,
                          int x0, int y0, float px_size, uint8_t color, int max_w, int max_lines, int line_h) {
    if (!font || !utf8 || !utf8[0]) return;
    float scale = stbtt_ScaleForPixelHeight(font, px_size);
    const char *p = utf8;
    int line = 0;
    while (*p && line < max_lines) {
        char lbuf[256];
        int li = 0;
        float lw = 0;
        while (*p && li < 240) {
            const char *prev = p;
            int cp = utf8_next(&p);
            if (cp == '\n' || cp == '\r') break;
            int adv, lsb;
            stbtt_GetCodepointHMetrics(font, cp, &adv, &lsb);
            if (lw + adv * scale > (float)max_w && li > 0) {
                p = prev;
                break;
            }
            int clen = (int)(p - prev);
            if (li + clen >= 245) { p = prev; break; }
            memcpy(lbuf + li, prev, (size_t)clen);
            li += clen;
            lw += adv * scale;
        }
        lbuf[li] = 0;
        draw_ttf_line(buf, bw, bh, font, lbuf, x0, y0 + line * line_h, px_size, color, max_w, 0, 0);
        line++;
    }
}

/* ---- Code128-B ---- */
static const char *C128[107] = {
    "212222","222122","222221","121223","121322","131222","122213","122312","132212","221213",
    "221312","231212","112232","122132","122231","113222","123122","123221","223211","221132",
    "221231","213212","223112","312131","311222","321122","321221","312212","322112","322211",
    "212123","212321","232121","111323","131123","131321","112313","132113","132311","211313",
    "231113","231311","112133","112331","132131","113123","113321","133121","313121","211331",
    "231131","213113","213311","213131","311123","311321","331121","312113","312311","332111",
    "314111","221411","431111","111224","111422","121124","121421","141122","141221","112214",
    "112412","122114","122411","142112","142211","241211","221114","413111","241112","134111",
    "111242","121142","121241","114212","124112","124211","411212","421112","421211","212141",
    "214121","412121","111143","111341","131141","114113","114311","411113","411311","113141",
    "114131","311141","411131","211412","211214","211232","2331112"
};

static void draw_code128(uint8_t *card, int cw, int ch, const char *text, int bar_y, int bar_h) {
    int codes[64], n = 0;
    codes[n++] = 104;
    int checksum = 104;
    for (int i = 0; text[i] && n < 60; i++) {
        int v = (unsigned char)text[i] - 32;
        if (v < 0 || v >= 95) continue;
        codes[n++] = v;
        checksum += v * (n - 1);
    }
    codes[n++] = checksum % 103;
    codes[n++] = 106;

    int total_mod = 0;
    for (int i = 0; i < n; i++)
        for (const char *p = C128[codes[i]]; *p; p++) total_mod += (*p - '0');

    int mod_w = 3;
    while (mod_w > 1 && total_mod * mod_w + 20 * mod_w > cw - 20) mod_w--;
    int draw_w = total_mod * mod_w;
    int start_x = (cw - draw_w) / 2;

    int cur_x = start_x;
    for (int i = 0; i < n; i++) {
        int is_bar = 1;
        for (const char *p = C128[codes[i]]; *p; p++) {
            int w = (*p - '0') * mod_w;
            if (is_bar) {
                for (int y = bar_y; y < bar_y + bar_h; y++) {
                    if (y < 0 || y >= ch) continue;
                    for (int x = cur_x; x < cur_x + w; x++)
                        if (x >= 0 && x < cw) card[y * cw + x] = 0;
                }
            }
            cur_x += w;
            is_bar = !is_bar;
        }
    }
}

static void build_card_mask(uint8_t *mask, uint8_t *card, int cw, int ch, int radius) {
    memset(mask, 255, (size_t)cw * (size_t)ch);
    memset(card, 255, (size_t)cw * (size_t)ch);
    int r2 = radius * radius;
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            int dx = 0, dy = 0;
            if (x < radius && y < radius) { dx = radius - x; dy = radius - y; }
            else if (x >= cw - radius && y < radius) { dx = x - (cw - 1 - radius); dy = radius - y; }
            else if (x < radius && y >= ch - radius) { dx = radius - x; dy = y - (ch - 1 - radius); }
            else if (x >= cw - radius && y >= ch - radius) { dx = x - (cw - 1 - radius); dy = y - (ch - 1 - radius); }
            if (dx * dx + dy * dy > r2) mask[y * cw + x] = 0;
        }
    }
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            if (!mask[y * cw + x]) continue;
            int edge = (x < 2 || x >= cw - 2 || y < 2 || y >= ch - 2);
            if (!edge) {
                if (!mask[(y-1)*cw + x] || !mask[(y+1)*cw + x] || !mask[y*cw + x - 1] || !mask[y*cw + x + 1] ||
                    !mask[(y-2)*cw + x] || !mask[(y+2)*cw + x] || !mask[y*cw + x - 2] || !mask[y*cw + x + 2]) edge = 1;
            }
            if (edge) card[y * cw + x] = 48;
        }
    }
}

/* ---- Ticket Shape + Cover Blit ---- */
static void build_ticket_mask(uint8_t *mask, uint8_t *card, int cw, int ch, int notch_y, int n_top, int r_top, int r_side) {
    memset(mask, 255, (size_t)cw * (size_t)ch);
    memset(card, 255, (size_t)cw * (size_t)ch);
    float step = (float)cw / (float)n_top;
    int r_top2 = r_top * r_top;
    int r_side2 = r_side * r_side;

    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            int out = 0;
            /* Top/bottom scalloped notches */
            if (y < r_top + 2 || y >= ch - r_top - 2) {
                int by = (y < r_top + 2) ? 0 : (ch - 1);
                int dy = y - by;
                for (int i = 0; i < n_top; i++) {
                    int cx = (int)(step * (i + 0.5f));
                    int dx = x - cx;
                    if (dx * dx + dy * dy < r_top2) { out = 1; break; }
                }
            }
            /* Left/right side notches */
            if (!out && abs(y - notch_y) < r_side + 2) {
                int dy = y - notch_y;
                if (x < r_side + 2 && x * x + dy * dy < r_side2) out = 1;
                int rx = cw - 1 - x;
                if (rx < r_side + 2 && rx * rx + dy * dy < r_side2) out = 1;
            }
            if (out) mask[y * cw + x] = 0;
        }
    }

    /* Crisp 2px dark border along mask boundary */
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            if (!mask[y * cw + x]) continue;
            int edge = (x < 2 || x >= cw - 2 || y < 2 || y >= ch - 2);
            if (!edge) {
                if (!mask[(y-1)*cw + x] || !mask[(y+1)*cw + x] || !mask[y*cw + x - 1] || !mask[y*cw + x + 1] ||
                    !mask[(y-2)*cw + x] || !mask[(y+2)*cw + x] || !mask[y*cw + x - 2] || !mask[y*cw + x + 2]) edge = 1;
            }
            if (edge) card[y * cw + x] = 48;
        }
    }
}

static void draw_dashed_hline(uint8_t *card, int cw, int ch, int x0, int x1, int y, uint8_t gray, int dash, int gap) {
    if (y < 0 || y >= ch - 1) return;
    int period = dash + gap;
    for (int x = x0; x < x1 && x < cw; x++) {
        if (x >= 0 && ((x - x0) % period) < dash) {
            card[y * cw + x] = gray;
            card[(y + 1) * cw + x] = gray;
        }
    }
}

static void draw_solid_hline(uint8_t *card, int cw, int ch, int x0, int x1, int y, uint8_t gray) {
    if (y < 0 || y >= ch) return;
    for (int x = x0; x < x1 && x < cw; x++)
        if (x >= 0) card[y * cw + x] = gray;
}

static int draw_cover_jpg(uint8_t *card, int cw, int ch, const char *jpg_path, int dst_x, int dst_y, int dst_w, int dst_h) {
    int iw, ih, chn;
    unsigned char *img = stbi_load(jpg_path, &iw, &ih, &chn, 1);
    if (!img || iw <= 0 || ih <= 0) { if (img) stbi_image_free(img); return 0; }

    /* Fit cover cleanly into dst_w x dst_h preserving aspect ratio */
    float sx = (float)dst_w / (float)iw;
    float sy = (float)dst_h / (float)ih;
    float sc = sx < sy ? sx : sy;
    int rw = (int)(iw * sc), rh = (int)(ih * sc);
    int ox = dst_x + (dst_w - rw) / 2;
    int oy = dst_y + (dst_h - rh) / 2;

    static const int bayer4[4][4] = {{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
    for (int y = 0; y < rh; y++) {
        int dy = oy + y;
        if (dy < 0 || dy >= ch) continue;
        float fy = ((float)y + 0.5f) * (float)ih / (float)rh - 0.5f;
        int y0 = (int)floorf(fy); if (y0 < 0) y0 = 0;
        int y1 = y0 + 1; if (y1 >= ih) y1 = ih - 1;
        float wy = fy - (float)y0; if (wy < 0) wy = 0;

        for (int x = 0; x < rw; x++) {
            int dx = ox + x;
            if (dx < 0 || dx >= cw) continue;
            float fx = ((float)x + 0.5f) * (float)iw / (float)rw - 0.5f;
            int x0 = (int)floorf(fx); if (x0 < 0) x0 = 0;
            int x1 = x0 + 1; if (x1 >= iw) x1 = iw - 1;
            float wx = fx - (float)x0; if (wx < 0) wx = 0;

            float v00 = img[y0 * iw + x0], v10 = img[y0 * iw + x1];
            float v01 = img[y1 * iw + x0], v11 = img[y1 * iw + x1];
            float v = (v00 * (1 - wx) + v10 * wx) * (1 - wy) + (v01 * (1 - wx) + v11 * wx) * wy;
            int adj = (int)v + bayer4[dy & 3][dx & 3] - 8;
            if (adj < 0) adj = 0; if (adj > 255) adj = 255;
            card[dy * cw + dx] = (uint8_t)((adj / 17) * 17);
        }
    }
    /* Crisp 1px border around cover */
    draw_solid_hline(card, cw, ch, ox, ox + rw, oy, 80);
    draw_solid_hline(card, cw, ch, ox, ox + rw, oy + rh - 1, 80);
    for (int y = oy; y < oy + rh && y < ch; y++) {
        if (y >= 0 && ox >= 0 && ox < cw) card[y * cw + ox] = 80;
        if (y >= 0 && ox + rw - 1 >= 0 && ox + rw - 1 < cw) card[y * cw + ox + rw - 1] = 80;
    }

    stbi_image_free(img);
    return 1;
}

/* ---- WeRead SQLite Read-Only Query ---- */
static int find_active_weread_db(const char *weread_dir, char *out_dbdir, size_t out_sz) {
    char base[384];
    snprintf(base, sizeof(base), "%s/databases", weread_dir);
    DIR *dp = opendir(base);
    if (!dp) return 0;
    struct dirent *de;
    time_t best_t = 0;
    int found = 0;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char cand[512], wal[540], db[540];
        snprintf(cand, sizeof(cand), "%s/%s", base, de->d_name);
        snprintf(db, sizeof(db), "%s/WRBook", cand);
        snprintf(wal, sizeof(wal), "%s/WRBook-wal", cand);
        struct stat st;
        time_t t = 0;
        if (stat(wal, &st) == 0) t = st.st_mtime;
        else if (stat(db, &st) == 0) t = st.st_mtime;
        else continue;
        if (!found || t > best_t) {
            best_t = t;
            strncpy(out_dbdir, cand, out_sz - 1);
            out_dbdir[out_sz - 1] = 0;
            found = 1;
        }
    }
    closedir(dp);
    return found;
}

static long long extract_json_int(const char *json, const char *key) {
    if (!json || !key) return -1;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    return strtoll(p, NULL, 10);
}

static long long extract_update_time(const char *json) {
    long long v = extract_json_int(json, "updateTime");
    return v > 0 ? v : 0;
}

static int cmp_bookrec_desc(const void *a, const void *b) {
    long long ta = ((const BookRec *)a)->update_time;
    long long tb = ((const BookRec *)b)->update_time;
    return (tb > ta) - (tb < ta);
}

typedef struct {
    sqlite3 *db;
    char tmp_base[256]; /* non-empty if opened from a disposable tmpfs copy */
} SafeDb;

static int copy_file_fast(const char *src, const char *dst) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return 0;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out_fd < 0) { close(in_fd); return 0; }
    char buf[65536];
    ssize_t n;
    int ok = 1;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w <= 0) { ok = 0; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (n < 0) ok = 0;
    close(in_fd);
    close(out_fd);
    if (!ok) remove(dst);
    return ok;
}

static void close_safe_db(SafeDb *sdb) {
    if (!sdb) return;
    if (sdb->db) { sqlite3_close(sdb->db); sdb->db = NULL; }
    if (sdb->tmp_base[0]) {
        char p[280];
        remove(sdb->tmp_base);
        snprintf(p, sizeof(p), "%s-wal", sdb->tmp_base); remove(p);
        snprintf(p, sizeof(p), "%s-shm", sdb->tmp_base); remove(p);
        sdb->tmp_base[0] = 0;
    }
}

/* WAL-safe read-only opener: tries direct RO first; if WAL -shm is locked by frozen Android,
 * copies db + -wal to tmpfs (without -shm) so SQLite replays WAL cleanly without modifying source. */
static int open_sqlite_safe_ro(const char *path, const char *probe_sql, SafeDb *sdb) {
    memset(sdb, 0, sizeof(*sdb));
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(db, 600);
        if (!probe_sql || sqlite3_prepare_v2(db, probe_sql, -1, &st, NULL) == SQLITE_OK) {
            if (st) sqlite3_finalize(st);
            sdb->db = db;
            return SQLITE_OK;
        }
        if (st) { sqlite3_finalize(st); st = NULL; }
    }
    if (db) { sqlite3_close(db); db = NULL; }

    /* WAL-preserving tmpfs copy fallback (never touches WeRead's real DB files) */
    const char *tdir = (access("/dev/shm/veradroid", W_OK) == 0) ? "/dev/shm/veradroid" : "/tmp";
    struct statvfs svfs;
    int has_space = 1;
    if (statvfs(tdir, &svfs) == 0) {
        unsigned long long free_mb = ((unsigned long long)svfs.f_bavail * (unsigned long long)svfs.f_frsize) / (1024ULL * 1024ULL);
        if (free_mb < 16ULL) has_space = 0;
    }
    if (has_space) {
        static int copy_seq = 0;
        snprintf(sdb->tmp_base, sizeof(sdb->tmp_base), "%s/.vdt_ro_%d_%d.db", tdir, (int)getpid(), ++copy_seq);
        if (copy_file_fast(path, sdb->tmp_base)) {
            char src_wal[600], dst_wal[280];
            snprintf(src_wal, sizeof(src_wal), "%s-wal", path);
            snprintf(dst_wal, sizeof(dst_wal), "%s-wal", sdb->tmp_base);
            if (access(src_wal, R_OK) == 0) copy_file_fast(src_wal, dst_wal);
            rc = sqlite3_open_v2(sdb->tmp_base, &db, SQLITE_OPEN_READWRITE, NULL);
            if (rc == SQLITE_OK) {
                sqlite3_busy_timeout(db, 600);
                if (!probe_sql || sqlite3_prepare_v2(db, probe_sql, -1, &st, NULL) == SQLITE_OK) {
                    if (st) sqlite3_finalize(st);
                    sdb->db = db;
                    return SQLITE_OK;
                }
                if (st) { sqlite3_finalize(st); st = NULL; }
                sqlite3_close(db); db = NULL;
            }
        }
        close_safe_db(sdb);
    }

    /* Last resort if tmpfs copy failed (e.g., critically low RAM) */
    char uri[640];
    snprintf(uri, sizeof(uri), "file:%s?immutable=1", path);
    rc = sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(db, 600);
        if (!probe_sql || sqlite3_prepare_v2(db, probe_sql, -1, &st, NULL) == SQLITE_OK) {
            if (st) sqlite3_finalize(st);
            sdb->db = db;
            return SQLITE_OK;
        }
        if (st) sqlite3_finalize(st);
        sqlite3_close(db);
        rc = SQLITE_ERROR;
    }
    return rc;
}

static int read_weread_book(const char *weread_dir, BookInfo *info, time_t now_ts,
                            BookRec *recs, int max_recs, int *out_rec_cnt, char *err_buf, size_t err_sz) {
    memset(info, 0, sizeof(*info));
    info->progress_pct = -1;
    if (out_rec_cnt) *out_rec_cnt = 0;
    if (err_buf && err_sz) err_buf[0] = 0;
    char dbdir[512];
    if (!find_active_weread_db(weread_dir, dbdir, sizeof(dbdir))) {
        if (err_buf) snprintf(err_buf, err_sz, "no_dbdir:%s", weread_dir);
        return 0;
    }

    char p_book[560], p_reader[560];
    snprintf(p_book, sizeof(p_book), "%s/WRBook", dbdir);
    snprintf(p_reader, sizeof(p_reader), "%s/WRReader", dbdir);

    SafeDb sdb;
    int rc = open_sqlite_safe_ro(p_book, "SELECT bookId, lastRead FROM book WHERE lastRead IS NOT NULL", &sdb);
    if (rc != SQLITE_OK) {
        if (err_buf) snprintf(err_buf, err_sz, "open_book_rc=%d:%s", rc, p_book);
        return 0;
    }
    sqlite3 *db = sdb.db;

    sqlite3_stmt *st = NULL;
    long long best_ut = -1;
    int rcnt = 0;
    rc = sqlite3_prepare_v2(db, "SELECT bookId, lastRead FROM book WHERE lastRead IS NOT NULL", -1, &st, NULL);
    if (rc == SQLITE_OK && st) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *bid = (const char *)sqlite3_column_text(st, 0);
            const char *lr  = (const char *)sqlite3_column_text(st, 1);
            if (!bid || !bid[0]) continue;
            long long ut = extract_update_time(lr);
            if (recs && rcnt < max_recs) {
                strncpy(recs[rcnt].book_id, bid, sizeof(recs[rcnt].book_id) - 1);
                recs[rcnt].book_id[sizeof(recs[rcnt].book_id) - 1] = 0;
                recs[rcnt].update_time = ut;
                rcnt++;
            }
            if (ut > best_ut) {
                best_ut = ut;
                strncpy(info->book_id, bid, sizeof(info->book_id) - 1);
                long long ci = extract_json_int(lr, "chapterIdx");
                long long co = extract_json_int(lr, "chapterOffset");
                info->chapter_idx = (ci > 0) ? (int)ci : 0;
                info->chapter_offset = (co >= 0) ? (int)co : 0;
            }
        }
        sqlite3_finalize(st);
    } else if (err_buf) {
        snprintf(err_buf, err_sz, "prep_book_rc=%d", rc);
    }
    close_safe_db(&sdb);
    if (best_ut > 1000000000000LL) info->last_turn_utc = best_ut / 1000LL;
    else if (best_ut > 1700000000LL) info->last_turn_utc = best_ut;
    if (recs && rcnt > 1) qsort(recs, (size_t)rcnt, sizeof(BookRec), cmp_bookrec_desc);
    if (out_rec_cnt) *out_rec_cnt = rcnt;
    if (!info->book_id[0]) {
        if (err_buf && !err_buf[0]) snprintf(err_buf, err_sz, "empty_book_id:rcnt=%d", rcnt);
        return 0;
    }

    /* Query WRReader for title, author, cover URL, highlights, and readingTime baselines */
    rc = open_sqlite_safe_ro(p_reader, "SELECT title, author, cover FROM Book WHERE bookId=? LIMIT 1", &sdb);
    if (rc != SQLITE_OK) {
        if (err_buf) snprintf(err_buf, err_sz, "open_reader_rc=%d:%s", rc, p_reader);
        return 0;
    }
    db = sdb.db;

    st = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT title, author, cover FROM Book WHERE bookId=? LIMIT 1", -1, &st, NULL);
    if (rc == SQLITE_OK && st) {
        sqlite3_bind_text(st, 1, info->book_id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(st, 0);
            const char *a = (const char *)sqlite3_column_text(st, 1);
            const char *c = (const char *)sqlite3_column_text(st, 2);
            if (t) strncpy(info->title, t, sizeof(info->title) - 1);
            if (a) strncpy(info->author, a, sizeof(info->author) - 1);
            if (c) strncpy(info->cover_url, c, sizeof(info->cover_url) - 1);
        }
        sqlite3_finalize(st);
    }

    /* Prefer user's own Bookmark highlights; rotate by 5-min bucket */
    char quotes[10][512];
    int qcnt = 0;
    if (sqlite3_prepare_v2(db, "SELECT markText FROM Bookmark WHERE bookId=? AND markText IS NOT NULL AND length(markText)>6 ORDER BY createTime DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, info->book_id, -1, SQLITE_STATIC);
        while (sqlite3_step(st) == SQLITE_ROW && qcnt < 10) {
            const char *m = (const char *)sqlite3_column_text(st, 0);
            if (m && m[0]) { strncpy(quotes[qcnt], m, 511); quotes[qcnt][511] = 0; qcnt++; }
        }
        sqlite3_finalize(st);
    }
    if (qcnt == 0) {
        if (sqlite3_prepare_v2(db, "SELECT markText FROM BestMarkContent WHERE bookId=? AND markText IS NOT NULL AND length(markText)>6 ORDER BY totalCount DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, info->book_id, -1, SQLITE_STATIC);
            while (sqlite3_step(st) == SQLITE_ROW && qcnt < 10) {
                const char *m = (const char *)sqlite3_column_text(st, 0);
                if (m && m[0]) { strncpy(quotes[qcnt], m, 511); quotes[qcnt][511] = 0; qcnt++; }
            }
            sqlite3_finalize(st);
        }
    }
    if (qcnt > 0) {
        int pick = (int)((now_ts / 300) % qcnt);
        strncpy(info->quote, quotes[pick], sizeof(info->quote) - 1);
    }

    /* Compute real word-weighted reading progress & current chapter title from WRReader.Chapter */
    if (info->chapter_idx > 0 && sqlite3_prepare_v2(db,
            "SELECT COUNT(*), COALESCE(SUM(wordCount),0), "
            "COALESCE(SUM(CASE WHEN chapterIdx < ? THEN wordCount ELSE 0 END),0), "
            "COALESCE(SUM(CASE WHEN chapterIdx = ? THEN wordCount ELSE 0 END),0) "
            "FROM Chapter WHERE bookId=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, info->chapter_idx);
        sqlite3_bind_int(st, 2, info->chapter_idx);
        sqlite3_bind_text(st, 3, info->book_id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            int total_ch = sqlite3_column_int(st, 0);
            long long total_wc = sqlite3_column_int64(st, 1);
            long long prev_wc = sqlite3_column_int64(st, 2);
            long long cur_wc = sqlite3_column_int64(st, 3);
            info->total_chapters = total_ch;
            if (total_wc > 0) {
                long long cur_off = info->chapter_offset;
                if (cur_wc > 0 && cur_off > cur_wc) cur_off = cur_wc;
                if (cur_off < 0) cur_off = 0;
                long long done = prev_wc + cur_off;
                int pct = (int)((done * 100LL) / total_wc);
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                info->progress_pct = pct;
            } else if (total_ch > 0) {
                int pct = (info->chapter_idx * 100) / total_ch;
                if (pct > 100) pct = 100;
                info->progress_pct = pct;
            }
        }
        sqlite3_finalize(st);
    }
    if (info->chapter_idx > 0 && sqlite3_prepare_v2(db,
            "SELECT title FROM Chapter WHERE bookId=? AND chapterIdx=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, info->book_id, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 2, info->chapter_idx);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *ct = (const char *)sqlite3_column_text(st, 0);
            if (ct) strncpy(info->chapter_title, ct, sizeof(info->chapter_title) - 1);
        }
        sqlite3_finalize(st);
    }

    /* Read WeRead Last_Wake_Time (ms UTC) and BookExtra.readingTime (cumulative book seconds) */
    if (sqlite3_prepare_v2(db, "SELECT val FROM Setting WHERE key='Last_Wake_Time' LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *wv = (const char *)sqlite3_column_text(st, 0);
            if (wv && wv[0]) {
                long long ms = strtoll(wv, NULL, 10);
                if (ms > 1000000000000LL) info->weread_wake_utc = ms / 1000LL;
                else if (ms > 1700000000LL) info->weread_wake_utc = ms;
            }
        }
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "SELECT bookId, readingTime FROM BookExtra WHERE readingTime > 0", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *bid = (const char *)sqlite3_column_text(st, 0);
            int rt = sqlite3_column_int(st, 1);
            if (!bid || !bid[0] || rt <= 0) continue;
            if (strcmp(bid, info->book_id) == 0) info->book_total_sec = rt;
            /* Keep per-book readingTime for active/recent books (up to 64) */
            int in_recs = (strcmp(bid, info->book_id) == 0);
            if (!in_recs && recs) {
                int lim = rcnt < 64 ? rcnt : 64;
                for (int k = 0; k < lim; k++) {
                    if (strcmp(recs[k].book_id, bid) == 0) { in_recs = 1; break; }
                }
            }
            if (in_recs && info->book_rt_cnt < 64) {
                strncpy(info->book_rts[info->book_rt_cnt].book_id, bid, sizeof(info->book_rts[0].book_id) - 1);
                info->book_rts[info->book_rt_cnt].book_id[sizeof(info->book_rts[0].book_id) - 1] = 0;
                info->book_rts[info->book_rt_cnt].reading_time = rt;
                info->book_rt_cnt++;
            }
        }
        sqlite3_finalize(st);
    }

    close_safe_db(&sdb);
    return info->title[0] != 0;
}

/* ---- Config & Sleep Log (with forced-wake filter + UTC+8 fix) ---- */
static void trim_cr(char *s) {
    size_t l = strlen(s);
    while (l > 0 && (s[l-1] == '\n' || s[l-1] == '\r' || s[l-1] == ' ' || s[l-1] == '\t')) s[--l] = 0;
}

static void init_config_defaults(Config *cfg, const char *sys_root) {
    cfg->enabled = 1;
    strcpy(cfg->style, "card");
    strcpy(cfg->bg, "reading");
    strcpy(cfg->size, "M");
    strcpy(cfg->pos, "br");
    cfg->pos_x = -1; cfg->pos_y = -1;
    cfg->bg_opacity = 200;
    strcpy(cfg->alpha_mode, "blend");
    cfg->tz_offset_h = 8;
    cfg->cache_keep = 20;
    cfg->cache_days = 30;
    strcpy(cfg->device, "Kindle Paperwhite 4");
    snprintf(cfg->font_path, sizeof(cfg->font_path), "%s/data/data/com.tencent.weread.eink/files/source_han_sans_cn_regular.ttf", sys_root);
    snprintf(cfg->weread_dir, sizeof(cfg->weread_dir), "%s/data/data/com.tencent.weread.eink", sys_root);
    snprintf(cfg->shared_dir, sizeof(cfg->shared_dir), "%s/data/media/0/Screensaver", sys_root);
    cfg->debug_sess = -1; cfg->debug_today = -1; cfg->debug_batt = -1;
}

static void overlay_config(const char *path, Config *cfg) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[384];
    while (fgets(line, sizeof(line), f)) {
        trim_cr(line);
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        if (!strcmp(k, "ENABLED")) cfg->enabled = atoi(v);
        else if (!strcmp(k, "STYLE")) strncpy(cfg->style, v, sizeof(cfg->style)-1);
        else if (!strcmp(k, "BG")) strncpy(cfg->bg, v, sizeof(cfg->bg)-1);
        else if (!strcmp(k, "SIZE")) strncpy(cfg->size, v, sizeof(cfg->size)-1);
        else if (!strcmp(k, "POS")) strncpy(cfg->pos, v, sizeof(cfg->pos)-1);
        else if (!strcmp(k, "POS_X")) cfg->pos_x = atoi(v);
        else if (!strcmp(k, "POS_Y")) cfg->pos_y = atoi(v);
        else if (!strcmp(k, "BG_OPACITY")) { cfg->bg_opacity = atoi(v); if (cfg->bg_opacity < 0) cfg->bg_opacity = 0; if (cfg->bg_opacity > 255) cfg->bg_opacity = 255; }
        else if (!strcmp(k, "ALPHA_MODE")) strncpy(cfg->alpha_mode, v, sizeof(cfg->alpha_mode)-1);
        else if (!strcmp(k, "TZ_OFFSET_H")) cfg->tz_offset_h = atoi(v);
        else if (!strcmp(k, "CACHE_KEEP")) { cfg->cache_keep = atoi(v); if (cfg->cache_keep < 1) cfg->cache_keep = 1; }
        else if (!strcmp(k, "CACHE_DAYS")) { cfg->cache_days = atoi(v); if (cfg->cache_days < 0) cfg->cache_days = 0; }
        else if (!strcmp(k, "DEVICE")) strncpy(cfg->device, v, sizeof(cfg->device)-1);
        else if (!strcmp(k, "FONT")) strncpy(cfg->font_path, v, sizeof(cfg->font_path)-1);
        else if (!strcmp(k, "WEREAD_DIR")) strncpy(cfg->weread_dir, v, sizeof(cfg->weread_dir)-1);
        else if (!strcmp(k, "SHARED_DIR")) strncpy(cfg->shared_dir, v, sizeof(cfg->shared_dir)-1);
        else if (!strcmp(k, "DEBUG_DURATION")) cfg->debug_sess = atoi(v);
        else if (!strcmp(k, "DEBUG_TODAY")) cfg->debug_today = atoi(v);
        else if (!strcmp(k, "DEBUG_BATT")) cfg->debug_batt = atoi(v);
    }
    fclose(f);
}

/* Prune cache/*.jpg using WRBook.lastRead (never deletes active book or top keep_n; removes 0B & stale .tmp) */
static void prune_cover_cache(const char *dir, const char *active_bid, const BookRec *recs, int rcnt,
                              int keep_n, int max_days, time_t now_utc, int purge_others) {
    if (!active_bid || !active_bid[0]) return;
    if (!purge_others && rcnt <= 0) return; /* DB failed -> skip automatic prune */

    char cdir[540];
    snprintf(cdir, sizeof(cdir), "%s/cache", dir);
    DIR *dp = opendir(cdir);
    if (!dp) return;

    long long cutoff = (max_days > 0) ? ((long long)now_utc - (long long)max_days * 86400LL) : 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.') continue;
        size_t nl = strlen(name);
        char fpath[600];
        snprintf(fpath, sizeof(fpath), "%s/%s", cdir, name);
        struct stat st;
        if (stat(fpath, &st) != 0) continue;

        /* Clean stale .tmp files (>60s old) */
        if (nl > 4 && strcmp(name + nl - 4, ".tmp") == 0) {
            if (now_utc - st.st_mtime > 60) remove(fpath);
            continue;
        }
        /* Only touch *.jpg */
        if (nl <= 4 || strcmp(name + nl - 4, ".jpg") != 0) continue;

        /* Always delete 0-byte corrupt files */
        if (st.st_size <= 0) { remove(fpath); continue; }

        char bid[64];
        size_t bl = nl - 4;
        if (bl >= sizeof(bid)) bl = sizeof(bid) - 1;
        memcpy(bid, name, bl);
        bid[bl] = 0;

        /* Active book is NEVER deleted */
        if (strcmp(bid, active_bid) == 0) continue;

        if (purge_others) {
            remove(fpath);
            continue;
        }

        /* Check if in top keep_n recent books */
        int protected = 0;
        long long ut = 0;
        for (int i = 0; i < rcnt; i++) {
            if (strcmp(recs[i].book_id, bid) == 0) {
                ut = recs[i].update_time;
                if (i < keep_n) protected = 1;
                break;
            }
        }
        if (protected) continue;
        if (max_days > 0 && (ut <= 0 || ut < cutoff)) {
            remove(fpath);
        }
    }
    closedir(dp);
}

enum { EV_STOP = 1, EV_SAVER = 2, EV_FORCED = 3, EV_START = 4, EV_WAKE = 5 };

typedef struct {
    time_t ts;
    double up;
    int type;
    int seq;
} LogEv;

static int cmp_logev(const void *a, const void *b) {
    const LogEv *ea = (const LogEv *)a;
    const LogEv *eb = (const LogEv *)b;
    if (ea->ts != eb->ts) return (ea->ts < eb->ts) ? -1 : 1;
    if (ea->type != eb->type) return (ea->type < eb->type) ? -1 : 1;
    return (ea->seq < eb->seq) ? -1 : (ea->seq > eb->seq ? 1 : 0);
}

static double parse_up_field(const char *line) {
    const char *p = strstr(line, "up=");
    if (!p) return -1.0;
    char *end = NULL;
    double v = strtod(p + 3, &end);
    if (end == p + 3 || v < 0.0) return -1.0;
    return v;
}

static double read_proc_uptime(void) {
    FILE *f = fopen("/proc/uptime", "r");
    if (!f) return -1.0;
    double up = -1.0;
    if (fscanf(f, "%lf", &up) != 1 || up < 0.0) up = -1.0;
    fclose(f);
    return up;
}

static void collect_log_events(const char *path, int kind, time_t min_ts, time_t max_ts,
                               LogEv *evs, int max_evs, int *cnt, int *seq) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        int Y, M, D, h, m, s;
        if (sscanf(line, "[%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6) continue;
        int etype = 0;
        if (kind == 0) { /* sleep.log */
            if (strstr(line, "powerd unresponsive") || strstr(line, "forced wake")) etype = EV_FORCED;
            else if (strstr(line, "wake active")) etype = EV_WAKE;
            else if (strstr(line, "saver on")) etype = EV_SAVER;
        } else if (kind == 1) { /* start.log */
            if (strstr(line, "started (")) etype = EV_START;
        } else if (kind == 2) { /* last-stop.log */
            if (strstr(line, "after stop")) etype = EV_STOP;
        }
        if (!etype) continue;

        struct tm tm_l; memset(&tm_l, 0, sizeof(tm_l));
        tm_l.tm_year = Y - 1900; tm_l.tm_mon = M - 1; tm_l.tm_mday = D;
        tm_l.tm_hour = h; tm_l.tm_min = m; tm_l.tm_sec = s;
        time_t ts = timegm(&tm_l); /* timestamps in VeraDroid logs are local wall clock */
        if (ts < min_ts || ts > max_ts) continue;

        if (*cnt < max_evs) {
            evs[*cnt].ts = ts;
            evs[*cnt].up = parse_up_field(line);
            evs[*cnt].type = etype;
            evs[*cnt].seq = (*seq)++;
            (*cnt)++;
        }
    }
    fclose(f);
}

static void find_current_active_start(const char *sleep_log, int tz_offset_h, time_t now_utc, double now_up,
                                      time_t *out_active_start_utc, double *out_active_up) {
    *out_active_start_utc = 0;
    *out_active_up = -1.0;
    if (!sleep_log || !sleep_log[0]) return;

    time_t now_loc = now_utc + (time_t)tz_offset_h * 3600;
    char sleep1[560], start_log[560], stop_log[560];
    snprintf(sleep1, sizeof(sleep1), "%s.1", sleep_log);
    start_log[0] = 0; stop_log[0] = 0;
    char tmp_dir[540];
    strncpy(tmp_dir, sleep_log, sizeof(tmp_dir) - 1);
    tmp_dir[sizeof(tmp_dir) - 1] = 0;
    char *logs_dir = dirname(tmp_dir);
    if (logs_dir && logs_dir[0]) {
        snprintf(start_log, sizeof(start_log), "%s/start.log", logs_dir);
        char tmp_vd[540];
        strncpy(tmp_vd, logs_dir, sizeof(tmp_vd) - 1);
        tmp_vd[sizeof(tmp_vd) - 1] = 0;
        char *vd_dir = dirname(tmp_vd);
        if (vd_dir && vd_dir[0]) snprintf(stop_log, sizeof(stop_log), "%s/last-stop.log", vd_dir);
    }

    LogEv evs[2048];
    int ev_cnt = 0, ev_seq = 0;
    time_t min_ts = now_loc - 172800; /* 48h window */
    time_t max_ts = now_loc + 60;

    collect_log_events(sleep1, 0, min_ts, max_ts, evs, 2048, &ev_cnt, &ev_seq);
    collect_log_events(sleep_log, 0, min_ts, max_ts, evs, 2048, &ev_cnt, &ev_seq);
    if (start_log[0]) collect_log_events(start_log, 1, min_ts, max_ts, evs, 2048, &ev_cnt, &ev_seq);
    if (stop_log[0]) collect_log_events(stop_log, 2, min_ts, max_ts, evs, 2048, &ev_cnt, &ev_seq);

    if (ev_cnt > 1) qsort(evs, (size_t)ev_cnt, sizeof(LogEv), cmp_logev);

    time_t active_start_loc = 0;
    double active_up = -1.0;
    int ignore_next_wake = 0;

    for (int i = 0; i < ev_cnt; i++) {
        LogEv *e = &evs[i];
        if (e->type == EV_FORCED) {
            ignore_next_wake = 1;
        } else if (e->type == EV_START) {
            active_start_loc = e->ts;
            active_up = e->up;
            ignore_next_wake = 0;
        } else if (e->type == EV_WAKE) {
            if (ignore_next_wake) {
                ignore_next_wake = 0;
                active_start_loc = 0;
                active_up = -1.0;
            } else {
                active_start_loc = e->ts;
                active_up = e->up;
            }
        } else if (e->type == EV_SAVER || e->type == EV_STOP) {
            active_start_loc = 0;
            active_up = -1.0;
            ignore_next_wake = 0;
        }
    }

    if (active_start_loc > 0) {
        if (now_up > 0.0 && active_up > 0.0 && now_up + 2.0 < active_up) {
            return; /* Kindle rebooted since last logged wake/start */
        }
        *out_active_start_utc = active_start_loc - (time_t)tz_offset_h * 3600;
        *out_active_up = active_up;
    }
}

typedef struct {
    char date[16];
    long local_today_sec;
    long last_display_today_sec;
    long long last_lock_utc;
    long long last_turn_utc;
    long last_sess_sec;
    BookRtEntry rts[64];
    int rt_cnt;
} ReadingLedger;

static void load_reading_ledger(const char *path, ReadingLedger *lg) {
    memset(lg, 0, sizeof(*lg));
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        trim_cr(line);
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        if (!strcmp(k, "DATE")) strncpy(lg->date, v, sizeof(lg->date) - 1);
        else if (!strcmp(k, "LOCAL_TODAY_SEC")) lg->local_today_sec = strtol(v, NULL, 10);
        else if (!strcmp(k, "LAST_DISPLAY_TODAY_SEC")) lg->last_display_today_sec = strtol(v, NULL, 10);
        else if (!strcmp(k, "LAST_LOCK_UTC")) lg->last_lock_utc = strtoll(v, NULL, 10);
        else if (!strcmp(k, "LAST_TURN_UTC")) lg->last_turn_utc = strtoll(v, NULL, 10);
        else if (!strcmp(k, "LAST_SESS_SEC")) lg->last_sess_sec = strtol(v, NULL, 10);
        else if (strncmp(k, "RT_", 3) == 0 && k[3] && lg->rt_cnt < 64) {
            strncpy(lg->rts[lg->rt_cnt].book_id, k + 3, sizeof(lg->rts[0].book_id) - 1);
            lg->rts[lg->rt_cnt].book_id[sizeof(lg->rts[0].book_id) - 1] = 0;
            lg->rts[lg->rt_cnt].reading_time = atoi(v);
            lg->rt_cnt++;
        }
    }
    fclose(f);
}

static void save_reading_ledger(const char *path, const ReadingLedger *lg) {
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "DATE=%s\n", lg->date);
    fprintf(f, "LOCAL_TODAY_SEC=%ld\n", lg->local_today_sec);
    fprintf(f, "LAST_DISPLAY_TODAY_SEC=%ld\n", lg->last_display_today_sec);
    fprintf(f, "LAST_LOCK_UTC=%lld\n", lg->last_lock_utc);
    fprintf(f, "LAST_TURN_UTC=%lld\n", lg->last_turn_utc);
    fprintf(f, "LAST_SESS_SEC=%ld\n", lg->last_sess_sec);
    for (int i = 0; i < lg->rt_cnt && i < 64; i++) {
        if (lg->rts[i].book_id[0] && lg->rts[i].reading_time > 0) {
            fprintf(f, "RT_%s=%d\n", lg->rts[i].book_id, lg->rts[i].reading_time);
        }
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, path);
}

/* Lock-screen local reading ledger:
 * - Gated by real WeRead activity (WRBook.lastRead.updateTime advance OR BookExtra.readingTime delta).
 * - Excludes boot/desktop time via Last_Wake_Time and excludes unattended idle via last_turn + 180s cap. */
static void compute_reading_stats(const char *state_dir, const char *sleep_log, int tz_offset_h,
                                  const BookInfo *book, time_t now_utc, double now_up,
                                  int *sess_min, int *today_min) {
    *sess_min = 0;
    *today_min = 0;

    time_t now_loc = now_utc + (time_t)tz_offset_h * 3600;
    struct tm tnow;
    gmtime_r(&now_loc, &tnow);
    char today_ymd[16];
    snprintf(today_ymd, sizeof(today_ymd), "%04d-%02d-%02d", tnow.tm_year + 1900, tnow.tm_mon + 1, tnow.tm_mday);
    struct tm tmid = tnow;
    tmid.tm_hour = 0; tmid.tm_min = 0; tmid.tm_sec = 0;
    time_t today_mid_utc = timegm(&tmid) - (time_t)tz_offset_h * 3600;

    char ledger_path[560];
    snprintf(ledger_path, sizeof(ledger_path), "%s/reading_ledger.dat", state_dir);

    ReadingLedger lg;
    load_reading_ledger(ledger_path, &lg);

    /* Roll over daily counters at local midnight while preserving LAST_TURN_UTC and RT_* baselines */
    if (strcmp(lg.date, today_ymd) != 0) {
        strncpy(lg.date, today_ymd, sizeof(lg.date) - 1);
        lg.date[sizeof(lg.date) - 1] = 0;
        lg.local_today_sec = 0;
        lg.last_display_today_sec = 0;
        lg.last_sess_sec = 0;
    }

    /* Deduplicate repeated hook invocations within 5s */
    if (lg.last_lock_utc > 0 && (long long)now_utc >= lg.last_lock_utc && ((long long)now_utc - lg.last_lock_utc) < 5) {
        *sess_min = (int)(lg.last_sess_sec / 60);
        *today_min = (int)(lg.last_display_today_sec / 60);
        return;
    }

    /* Find current open wake/start anchor (never replays historical Android screen-on sessions) */
    time_t active_start_utc = 0;
    double active_up = -1.0;
    find_current_active_start(sleep_log, tz_offset_h, now_utc, now_up, &active_start_utc, &active_up);

    /* Compute per-book BookExtra.readingTime positive delta against saved baselines */
    long rt_delta_sec = 0;
    for (int i = 0; i < book->book_rt_cnt; i++) {
        int found = 0;
        for (int j = 0; j < lg.rt_cnt; j++) {
            if (strcmp(lg.rts[j].book_id, book->book_rts[i].book_id) == 0) {
                found = 1;
                if (lg.rts[j].reading_time > 0 && book->book_rts[i].reading_time > lg.rts[j].reading_time) {
                    rt_delta_sec += (long)(book->book_rts[i].reading_time - lg.rts[j].reading_time);
                }
                lg.rts[j].reading_time = book->book_rts[i].reading_time;
                break;
            }
        }
        if (!found && lg.rt_cnt < 64) {
            lg.rts[lg.rt_cnt++] = book->book_rts[i];
        }
    }

    /* True-reading gate: require actual page-turn/book update OR BookExtra.readingTime increment */
    int turn_advanced = 0;
    if (book->last_turn_utc > 0) {
        if (lg.last_turn_utc > 0) {
            if (book->last_turn_utc > lg.last_turn_utc) {
                if (active_start_utc <= 0 || book->last_turn_utc >= (long long)active_start_utc - 5) {
                    turn_advanced = 1;
                }
            }
        } else {
            /* First ledger run: accept only if last page turn happened during the current wake session */
            if (active_start_utc > 0 &&
                book->last_turn_utc >= (long long)active_start_utc - 5 &&
                book->last_turn_utc <= (long long)now_utc + 60) {
                turn_advanced = 1;
            }
        }
    }

    int did_read = (turn_advanced || rt_delta_sec > 0);
    long sess_sec = 0;
    long today_add_sec = 0;

    if (did_read) {
        time_t eff_start_utc = active_start_utc;
        if (book->weread_wake_utc > 0 &&
            book->weread_wake_utc > (long long)eff_start_utc &&
            book->weread_wake_utc <= (long long)now_utc) {
            eff_start_utc = (time_t)book->weread_wake_utc;
        }
        if (eff_start_utc <= 0 && book->weread_wake_utc > 0 &&
            (long long)now_utc >= book->weread_wake_utc &&
            ((long long)now_utc - book->weread_wake_utc) < 7200) {
            eff_start_utc = (time_t)book->weread_wake_utc;
        }

        long wall_sec = (eff_start_utc > 0 && now_utc > eff_start_utc) ? (long)(now_utc - eff_start_utc) : 0;
        if (now_up > 0.0 && active_up > 0.0) {
            long up_cur = (long)(now_up - active_up + 0.5);
            if (up_cur >= 0 && up_cur < wall_sec - 120) wall_sec = up_cur;
        }
        if (wall_sec < 0 || wall_sec >= 14400) wall_sec = 0;

        /* Idle cap: if last page turn happened well before auto-sleep, allow at most 180s trailing read time */
        if (turn_advanced && eff_start_utc > 0 &&
            book->last_turn_utc >= (long long)eff_start_utc &&
            book->last_turn_utc <= (long long)now_utc) {
            long active_cap = (long)(book->last_turn_utc - (long long)eff_start_utc) + 180;
            if (active_cap < 0) active_cap = 0;
            if (wall_sec > active_cap) wall_sec = active_cap;
        }

        /* Clamp BookExtra.readingTime delta to wall_sec + 30 to neutralize multi-device phone sync spikes */
        long clamped_rt = rt_delta_sec;
        if (wall_sec > 0 && clamped_rt > wall_sec + 30) clamped_rt = wall_sec;
        if (wall_sec == 0 && clamped_rt > 3600) clamped_rt = 0;

        sess_sec = turn_advanced ? wall_sec : clamped_rt;
        if (sess_sec < 0) sess_sec = 0;

        /* Cross-midnight clamp for today's ledger increment */
        if (sess_sec > 0) {
            time_t seg_start = (eff_start_utc > 0 && eff_start_utc < today_mid_utc) ? today_mid_utc : eff_start_utc;
            if (eff_start_utc > 0 && now_utc > seg_start) {
                long tpart = (long)(now_utc - seg_start);
                today_add_sec = (tpart < sess_sec) ? tpart : sess_sec;
            } else {
                today_add_sec = sess_sec;
            }
            if (today_add_sec < 0) today_add_sec = 0;
        }
    }

    lg.local_today_sec += today_add_sec;
    long display_today = (lg.local_today_sec > lg.last_display_today_sec) ? lg.local_today_sec : lg.last_display_today_sec;

    lg.last_lock_utc = (long long)now_utc;
    if (book->last_turn_utc > lg.last_turn_utc) lg.last_turn_utc = book->last_turn_utc;
    lg.last_sess_sec = sess_sec;
    lg.last_display_today_sec = display_today;
    save_reading_ledger(ledger_path, &lg);

    *sess_min = (int)(sess_sec / 60);
    *today_min = (int)(display_today / 60);
}

static int read_battery(void) {
    const char *paths[] = {
        "/sys/class/power_supply/max77796-battery/capacity",
        "/sys/class/power_supply/bd71827_bat/capacity",
        "/sys/class/power_supply/battery/capacity",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (f) { int b = -1; if (fscanf(f, "%d", &b) == 1) { fclose(f); return b; } fclose(f); }
    }
    return -1;
}

static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int verify_png(const char *path, uint8_t expected_ct) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t hdr[33];
    if (fread(hdr, 1, 33, f) != 33) { fclose(f); return 0; }
    static const uint8_t sig[8] = {137,80,78,71,13,10,26,10};
    if (memcmp(hdr, sig, 8) != 0) { fclose(f); return 0; }
    if (hdr[25] != expected_ct) { fclose(f); return 0; }
    if (fseek(f, -12, SEEK_END) != 0) { fclose(f); return 0; }
    uint8_t tail[12];
    if (fread(tail, 1, 12, f) != 12) { fclose(f); return 0; }
    fclose(f);
    return memcmp(tail + 4, "IEND", 4) == 0;
}

int main(int argc, char **argv) {
    const char *dir = "/mnt/base-us/veradroid/state/ticket";
    const char *sleep_log = "/mnt/base-us/veradroid/logs/sleep.log";
    const char *out_png = "/dev/shm/veradroid/ticket.png";
    const char *sys_root = "/mnt/base-us/system/veradroid";
    int cli_batt = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) sleep_log = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out_png = argv[++i];
        else if (!strcmp(argv[i], "-r") && i + 1 < argc) sys_root = argv[++i];
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) cli_batt = atoi(argv[++i]);
    }

    crc32_init();

    char pbuf[512];
    Config cfg;
    init_config_defaults(&cfg, sys_root);
    snprintf(pbuf, sizeof(pbuf), "%s/config.conf", dir);
    overlay_config(pbuf, &cfg);
    /* Optional overlay written atomically by Android Settings APK in shared /sdcard/Screensaver */
    if (cfg.shared_dir[0]) {
        snprintf(pbuf, sizeof(pbuf), "%s/vd-ticket.conf", cfg.shared_dir);
        overlay_config(pbuf, &cfg);
    }
    if (!cfg.enabled) return 2;

    /* Guard tmpfs free space (< 16 MB -> bail cleanly before writing) */
    char out_dir_buf[512];
    strncpy(out_dir_buf, out_png, sizeof(out_dir_buf) - 1);
    out_dir_buf[sizeof(out_dir_buf) - 1] = 0;
    struct statvfs svfs;
    if (statvfs(dirname(out_dir_buf), &svfs) == 0) {
        unsigned long long free_mb = ((unsigned long long)svfs.f_bavail * (unsigned long long)svfs.f_frsize) / (1024ULL * 1024ULL);
        if (free_mb < 16ULL) return 10;
    }

    int is_card = (!strcmp(cfg.style, "card"));
    int is_receipt = (!strcmp(cfg.style, "receipt"));

    /* Dimensions per STYLE + SIZE=L|M|S */
    int cw = 640, ch = 980, notch_y = 500, n_top = 7, r_top = 18, r_side = 22;
    int cover_w = 310, cover_h = 372, pad_x = 38, quote_lines = 2;
    float title_sz = 36.0f, sub_sz = 21.0f, body_sz = 22.0f;
    if (is_receipt) {
        cw = 900; ch = 1280; notch_y = 752; n_top = 15; r_top = 14; r_side = 22;
        cover_w = 216; cover_h = 304; pad_x = 58; quote_lines = 2;
        title_sz = 38.0f; sub_sz = 22.0f; body_sz = 21.0f;
        if (!strcmp(cfg.size, "M")) {
            cw = 780; ch = 1120; notch_y = 660; n_top = 13; r_top = 13; r_side = 20;
            cover_w = 186; cover_h = 262; pad_x = 48;
            title_sz = 34.0f; sub_sz = 20.0f; body_sz = 20.0f;
        } else if (!strcmp(cfg.size, "S")) {
            cw = 680; ch = 980; notch_y = 576; n_top = 11; r_top = 12; r_side = 18;
            cover_w = 160; cover_h = 224; pad_x = 40;
            title_sz = 28.0f; sub_sz = 19.0f; body_sz = 19.0f;
        }
    } else if (is_card) {
        cw = 860; ch = 430; cover_w = 210; cover_h = 294; pad_x = 30; quote_lines = 3;
        title_sz = 34.0f; sub_sz = 20.0f; body_sz = 20.0f;
        if (!strcmp(cfg.size, "L")) {
            cw = 960; ch = 500; cover_w = 248; cover_h = 348; pad_x = 36; quote_lines = 3;
            title_sz = 38.0f; sub_sz = 22.0f; body_sz = 22.0f;
        } else if (!strcmp(cfg.size, "S")) {
            cw = 720; ch = 350; cover_w = 166; cover_h = 232; pad_x = 24; quote_lines = 2;
            title_sz = 28.0f; sub_sz = 18.0f; body_sz = 19.0f;
        }
    } else {
        if (!strcmp(cfg.size, "L")) {
            cw = 740; ch = 1180; notch_y = 630; n_top = 7; r_top = 20; r_side = 24;
            cover_w = 380; cover_h = 460; pad_x = 46; quote_lines = 3;
            title_sz = 42.0f; sub_sz = 23.0f; body_sz = 24.0f;
        } else if (!strcmp(cfg.size, "S")) {
            cw = 560; ch = 860; notch_y = 410; n_top = 5; r_top = 15; r_side = 18;
            cover_w = 240; cover_h = 290; pad_x = 28; quote_lines = 2;
            title_sz = 30.0f; sub_sz = 19.0f; body_sz = 20.0f;
        }
    }

    size_t card_sz = (size_t)cw * (size_t)ch;
    uint8_t *card = (uint8_t *)malloc(card_sz);
    uint8_t *mask = (uint8_t *)malloc(card_sz);
    if (!card || !mask) { free(card); free(mask); return 4; }

    if (is_card) build_card_mask(mask, card, cw, ch, 22);
    else build_ticket_mask(mask, card, cw, ch, notch_y, n_top, r_top, r_side);

    /* mmap TrueType font (read-only, zero heap copy!) */
    int font_fd = open(cfg.font_path, O_RDONLY);
    void *font_mem = NULL;
    size_t font_sz = 0;
    stbtt_fontinfo font;
    int has_font = 0;
    if (font_fd >= 0) {
        struct stat fst;
        if (fstat(font_fd, &fst) == 0 && fst.st_size > 1024) {
            font_sz = (size_t)fst.st_size;
            font_mem = mmap(NULL, font_sz, PROT_READ, MAP_PRIVATE, font_fd, 0);
            if (font_mem != MAP_FAILED && stbtt_InitFont(&font, (const unsigned char *)font_mem, 0)) {
                has_font = 1;
            }
        }
        close(font_fd);
    }

    /* Read live WeRead book metadata & highlights (read-only SQLite) */
    time_t now_utc = time(NULL);
    time_t now_loc = now_utc + (time_t)cfg.tz_offset_h * 3600;
    struct tm tnow;
    gmtime_r(&now_loc, &tnow);

    BookInfo book;
    BookRec recs[512];
    int rcnt = 0;
    char db_err[256];
    db_err[0] = 0;
    char err_path[540];
    snprintf(err_path, sizeof(err_path), "%s/last_err.txt", dir);
    if (!read_weread_book(cfg.weread_dir, &book, now_utc, recs, 512, &rcnt, db_err, sizeof(db_err))) {
        strcpy(book.title, "微信读书");
        strcpy(book.author, "");
        strcpy(book.quote, "阅读是随身携带的避难所。");
        FILE *fe = fopen(err_path, "w");
        if (fe) { fprintf(fe, "%s\n", db_err[0] ? db_err : "unknown"); fclose(fe); }
    } else {
        remove(err_path);
    }

    /* Check one-shot manual prune flag from Settings APK, plus routine lastRead pruning */
    int purge_others = 0;
    if (cfg.shared_dir[0]) {
        char pflag[540];
        snprintf(pflag, sizeof(pflag), "%s/vd-ticket.prune", cfg.shared_dir);
        if (access(pflag, F_OK) == 0) {
            purge_others = 1;
            remove(pflag);
        }
    }
    prune_cover_cache(dir, book.book_id, recs, rcnt, cfg.cache_keep, cfg.cache_days, now_utc, purge_others);

    /* Live stats (gated local reading ledger + idle cap + optional WeRead Skill cloud calibration + battery) */
    int sess_min = 0, today_min = 0;
    compute_reading_stats(dir, sleep_log, cfg.tz_offset_h, &book, now_utc, read_proc_uptime(), &sess_min, &today_min);
    if (cfg.debug_sess >= 0) sess_min = cfg.debug_sess;
    if (cfg.debug_today >= 0) today_min = cfg.debug_today;
    int batt = (cfg.debug_batt >= 0) ? cfg.debug_batt : (cli_batt >= 0 ? cli_batt : read_battery());

    char date_str[24], batt_str[16], sess_str[32], today_str[32], bar_str[24];
    snprintf(date_str, sizeof(date_str), "%04d/%02d/%02d", tnow.tm_year + 1900, tnow.tm_mon + 1, tnow.tm_mday);
    if (batt >= 0 && batt <= 100) snprintf(batt_str, sizeof(batt_str), "%d%%", batt);
    else strcpy(batt_str, "--%");
    if (sess_min >= 60) snprintf(sess_str, sizeof(sess_str), "%d 小时 %d 分", sess_min / 60, sess_min % 60);
    else snprintf(sess_str, sizeof(sess_str), "%d 分钟", sess_min);
    if (today_min >= 60) snprintf(today_str, sizeof(today_str), "%d 小时 %d 分", today_min / 60, today_min % 60);
    else snprintf(today_str, sizeof(today_str), "%d 分钟", today_min);
    snprintf(bar_str, sizeof(bar_str), "%02d%02d%02d-%02d-%02d",
             (tnow.tm_year + 1900) % 100, tnow.tm_mon + 1, tnow.tm_mday,
             sess_min > 99 ? 99 : sess_min, today_min > 99 ? 99 : today_min);

    /* Cover coordinates depend on STYLE */
    int cover_x = is_receipt ? (cw - pad_x - cover_w) : (is_card ? pad_x : (cw - cover_w) / 2);
    int cover_y = is_receipt ? (int)(ch * 0.205f) : (is_card ? ((ch - cover_h) / 2) : ((!strcmp(cfg.size, "S")) ? 28 : 40));
    int drew_cover = 0;
    if (book.book_id[0]) {
        snprintf(pbuf, sizeof(pbuf), "%s/cache/%s.jpg", dir, book.book_id);
        drew_cover = draw_cover_jpg(card, cw, ch, pbuf, cover_x, cover_y, cover_w, cover_h);
        if (!drew_cover) {
            if (access(pbuf, F_OK) == 0) remove(pbuf);
            if (book.cover_url[0]) {
                char pend[540];
                snprintf(pend, sizeof(pend), "%s/pending_cover.txt", dir);
                FILE *fp = fopen(pend, "w");
                if (fp) { fprintf(fp, "%s\t%s\n", book.book_id, book.cover_url); fclose(fp); }
            }
        }
    }
    if (!drew_cover) {
        for (int y = cover_y; y < cover_y + cover_h && y < ch; y++)
            for (int x = cover_x; x < cover_x + cover_w && x < cw; x++)
                card[y * cw + x] = 36;
        if (has_font) {
            draw_ttf_wrap(card, cw, ch, &font, book.title, cover_x + 18, cover_y + cover_h / 3, is_card ? 22.0f : 28.0f, 245, cover_w - 36, 3, is_card ? 28 : 36);
        }
    }

    if (is_receipt) {
        /* Editorial READ RECEIPT layout inspired by Moon's receipt aesthetic */
        int inner_w = cw - pad_x * 2;
        int y = r_top + 28;
        char date_dot[24], no_str[24], foot_str[64];
        snprintf(date_dot, sizeof(date_dot), "%04d.%02d.%02d", tnow.tm_year + 1900, tnow.tm_mon + 1, tnow.tm_mday);
        snprintf(no_str, sizeof(no_str), "NO.%04d%02d%02d", tnow.tm_year + 1900, tnow.tm_mon + 1, tnow.tm_mday);
        snprintf(foot_str, sizeof(foot_str), "阅读记录 · READING LOG · %04d%02d%02d", tnow.tm_year + 1900, tnow.tm_mon + 1, tnow.tm_mday);

        /* Brand badge + VERA READING */
        int bx0 = pad_x, by0 = y, bsz = 24;
        for (int yy = by0; yy < by0 + bsz && yy < ch; yy++)
            for (int xx = bx0; xx < bx0 + bsz && xx < cw; xx++)
                card[yy * cw + xx] = 72;
        for (int yy = by0 + 5; yy < by0 + bsz - 5 && yy < ch; yy++)
            for (int xx = bx0 + 5; xx < bx0 + bsz - 5 && xx < cw; xx++) {
                int dx = xx - (bx0 + bsz / 2), dy = yy - (by0 + bsz / 2);
                if (dx * dx + dy * dy <= 36) card[yy * cw + xx] = 245;
            }
        if (has_font) {
            draw_ttf_line(card, cw, ch, &font, "V E R A   R E A D I N G", pad_x + 34, y + 3, 18.0f, 96, inner_w - 40, 0, 0);
            y += 38;
            float hdr_sz = (!strcmp(cfg.size, "S")) ? 40.0f : ((!strcmp(cfg.size, "M")) ? 46.0f : 52.0f);
            draw_ttf_line(card, cw, ch, &font, "READ RECEIPT", pad_x, y, hdr_sz, 0, inner_w - 180, 1, 0);
            draw_ttf_line(card, cw, ch, &font, no_str, pad_x, y + (int)(hdr_sz * 0.42f), 20.0f, 108, inner_w, 0, 1);
            y += (int)hdr_sz + 14;

            char sub_line[64];
            snprintf(sub_line, sizeof(sub_line), "今日阅读轨迹  ·  %s", date_dot);
            draw_ttf_line(card, cw, ch, &font, sub_line, pad_x, y, 20.0f, 108, inner_w - 90, 0, 0);
            draw_ttf_line(card, cw, ch, &font, batt_str, pad_x, y, 20.0f, 108, inner_w, 0, 1);
            y += 34;
            draw_solid_hline(card, cw, ch, pad_x, pad_x + inner_w, y, 205);

            /* Current reading block (left text + right cover) */
            int lw = cover_x - pad_x - 28;
            int ly = cover_y + 6;
            draw_ttf_line(card, cw, ch, &font, "当前阅读", pad_x, ly, 20.0f, 110, lw, 0, 0);
            ly += 36;
            draw_ttf_fit_line(card, cw, ch, &font, book.title, pad_x, ly, title_sz, 20.0f, 0, lw, 1);
            ly += (int)title_sz + 18;
            if (book.author[0]) {
                draw_ttf_line(card, cw, ch, &font, book.author, pad_x, ly, sub_sz, 88, lw, 0, 0);
            }

            /* Reading progress block below cover */
            int py = cover_y + cover_h + 36;
            char pct_str[16];
            if (book.progress_pct >= 0) snprintf(pct_str, sizeof(pct_str), "%d%%", book.progress_pct);
            else strcpy(pct_str, "--%");
            draw_ttf_line(card, cw, ch, &font, "阅读进度", pad_x, py + 8, 22.0f, 64, 160, 0, 0);
            draw_ttf_line(card, cw, ch, &font, pct_str, pad_x, py, 34.0f, 0, inner_w, 1, 1);
            py += 44;

            /* 7px progress bar */
            int bar_h_px = 7;
            int fill_w = (book.progress_pct >= 0) ? (inner_w * book.progress_pct) / 100 : 0;
            for (int yy = py; yy < py + bar_h_px && yy < ch; yy++) {
                for (int xx = pad_x; xx < pad_x + inner_w && xx < cw; xx++) {
                    card[yy * cw + xx] = (xx - pad_x < fill_w) ? 32 : 216;
                }
            }
            py += 20;

            char ch_left[48];
            if (book.chapter_idx > 0 && book.total_chapters > 0)
                snprintf(ch_left, sizeof(ch_left), "第 %d / %d 章", book.chapter_idx, book.total_chapters);
            else
                strcpy(ch_left, "微信读书");
            draw_ttf_line(card, cw, ch, &font, ch_left, pad_x, py, 20.0f, 96, inner_w / 2, 0, 0);
            if (book.chapter_title[0]) {
                draw_ttf_line(card, cw, ch, &font, book.chapter_title, pad_x + inner_w / 2 - 40, py, 20.0f, 96, inner_w / 2 + 40, 0, 1);
            }
        }

        /* Tear dashed line at notch_y */
        draw_dashed_hline(card, cw, ch, 26, cw - 26, notch_y, 160, 10, 7);

        /* Today summary section */
        int sy = notch_y + 34;
        if (has_font) {
            draw_ttf_line(card, cw, ch, &font, "今日摘要  SUMMARY", pad_x, sy, 23.0f, 24, inner_w, 1, 0);
            sy += 48;

            int mid_x = pad_x + inner_w / 2;
            /* Thin vertical divider between the two summary metrics */
            for (int yy = sy; yy < sy + 92 && yy < ch; yy++) {
                if (mid_x >= 0 && mid_x < cw) card[yy * cw + mid_x] = 205;
            }
            float big_sz = (!strcmp(cfg.size, "S")) ? 32.0f : ((!strcmp(cfg.size, "M")) ? 38.0f : 44.0f);
            draw_ttf_line(card, cw, ch, &font, "本次阅读", pad_x, sy, 20.0f, 100, inner_w / 2 - 16, 0, 0);
            draw_ttf_line(card, cw, ch, &font, sess_str, pad_x, sy + 34, big_sz, 0, inner_w / 2 - 16, 1, 0);

            draw_ttf_line(card, cw, ch, &font, "本机阅读时长", mid_x + 28, sy, 20.0f, 100, inner_w / 2 - 28, 0, 0);
            draw_ttf_line(card, cw, ch, &font, today_str, mid_x + 28, sy + 34, big_sz, 0, inner_w / 2 - 28, 1, 0);
        }

        /* Bottom dashed divider + wide barcode + centered footer */
        int bdiv_y = ch - 196;
        draw_dashed_hline(card, cw, ch, pad_x, pad_x + inner_w, bdiv_y, 175, 8, 6);
        draw_code128(card, cw, ch, bar_str, ch - 160, 66);
        if (has_font) {
            float fw = measure_ttf_width(&font, foot_str, 19.0f);
            int fx = (cw - (int)fw) / 2;
            if (fx < pad_x) fx = pad_x;
            draw_ttf_line(card, cw, ch, &font, foot_str, fx, ch - 76, 19.0f, 108, inner_w, 0, 0);
        }
    } else if (is_card) {
        /* Moon-style Current Reading Card (clean horizontal layout) */
        int rx = cover_x + cover_w + pad_x;
        int rw = cw - rx - pad_x;
        int ry = cover_y + 4;
        if (has_font) {
            char meta_right[48];
            snprintf(meta_right, sizeof(meta_right), "%s  %s", date_str, batt_str);
            draw_ttf_line(card, cw, ch, &font, "正在阅读", rx, ry, 20.0f, 40, 140, 1, 0);
            draw_ttf_line(card, cw, ch, &font, meta_right, rx, ry, 20.0f, 40, rw, 0, 1);
            ry += 34;

            draw_ttf_fit_line(card, cw, ch, &font, book.title, rx, ry, title_sz, 18.0f, 0, rw, 1);
            ry += (int)title_sz + 10;

            if (book.author[0]) {
                draw_ttf_line(card, cw, ch, &font, book.author, rx, ry, sub_sz, 64, rw, 0, 0);
                ry += (int)sub_sz + 14;
            } else {
                ry += 8;
            }
            draw_solid_hline(card, cw, ch, rx, rx + rw, ry, 195);
            ry += 16;

            char stats_line[96];
            snprintf(stats_line, sizeof(stats_line), "本次 %s   ·   本机 %s", sess_str, today_str);
            draw_ttf_line(card, cw, ch, &font, stats_line, rx, ry, 20.0f, 20, rw, 1, 0);
            ry += 34;

            if (book.quote[0]) {
                int qh = quote_lines * ((int)body_sz + 8);
                int max_qh = (cover_y + cover_h) - ry - 6;
                if (qh > max_qh && max_qh > 20) qh = max_qh;
                /* Subtle vertical accent bar for highlight quote */
                for (int y = ry + 2; y < ry + qh && y < ch - 12; y++) {
                    for (int x = rx; x < rx + 4 && x < cw; x++) card[y * cw + x] = 96;
                }
                draw_ttf_wrap(card, cw, ch, &font, book.quote, rx + 14, ry, body_sz, 36, rw - 14, quote_lines, (int)body_sz + 8);
            }
        }
    } else {
        int inner_w = cw - pad_x * 2;
        if (has_font) {
            int ty = cover_y + cover_h + ((!strcmp(cfg.size, "S")) ? 16 : 22);
            draw_ttf_fit_line(card, cw, ch, &font, book.title, pad_x, ty, title_sz, 18.0f, 0, inner_w, 1);
        }
        draw_dashed_hline(card, cw, ch, 26, cw - 26, notch_y, 136, 9, 7);

        int cur_y = notch_y + ((!strcmp(cfg.size, "S")) ? 16 : 20);
        if (has_font && book.author[0]) {
            draw_ttf_line(card, cw, ch, &font, book.author, pad_x, cur_y, sub_sz, 48, inner_w, 0, 0);
            cur_y += (int)sub_sz + 14;
        }
        draw_solid_hline(card, cw, ch, pad_x, pad_x + inner_w, cur_y, 200);
        cur_y += 14;

        int col1 = pad_x, col2 = pad_x + inner_w / 2 + 12;
        if (has_font) {
            draw_ttf_line(card, cw, ch, &font, "日期:", col1, cur_y, 19.0f, 30, 120, 1, 0);
            draw_ttf_line(card, cw, ch, &font, "电量:", col2, cur_y, 19.0f, 30, 120, 1, 0);
            cur_y += 24;
            draw_ttf_line(card, cw, ch, &font, date_str, col1, cur_y, 21.0f, 0, inner_w / 2, 0, 0);
            draw_ttf_line(card, cw, ch, &font, batt_str, col2, cur_y, 21.0f, 0, inner_w / 2, 0, 0);
            cur_y += 34;

            draw_ttf_line(card, cw, ch, &font, "本次阅读:", col1, cur_y, 19.0f, 30, 160, 1, 0);
            draw_ttf_line(card, cw, ch, &font, "本机今日:", col2, cur_y, 19.0f, 30, 160, 1, 0);
            cur_y += 24;
            draw_ttf_line(card, cw, ch, &font, sess_str, col1, cur_y, 21.0f, 0, inner_w / 2, 1, 0);
            draw_ttf_line(card, cw, ch, &font, today_str, col2, cur_y, 21.0f, 0, inner_w / 2, 1, 0);
            cur_y += 38;

            if (book.quote[0]) {
                draw_ttf_line(card, cw, ch, &font, "书摘:", col1, cur_y, 19.0f, 30, 120, 1, 0);
                cur_y += 26;
                draw_ttf_wrap(card, cw, ch, &font, book.quote, col1, cur_y, body_sz, 24, inner_w, quote_lines, (int)body_sz + 8);
            }
        }

        int bar_y = ch - 134, bar_h = 48;
        draw_code128(card, cw, ch, bar_str, bar_y, bar_h);

        int foot_y = ch - 76;
        draw_dashed_hline(card, cw, ch, pad_x, pad_x + inner_w, foot_y, 140, 7, 5);
        if (has_font) {
            draw_ttf_line(card, cw, ch, &font, "The Book", pad_x, foot_y + 14, 18.0f, 70, inner_w / 2, 0, 0);
            draw_ttf_line(card, cw, ch, &font, cfg.device, pad_x, foot_y + 14, 18.0f, 50, inner_w, 0, 1);
        }
    }

    if (font_mem && font_mem != MAP_FAILED) munmap(font_mem, font_sz);

    /* Clamp position (supports full 9-grid: tl/tc/tr/ml/center/mr/bl/bc/br + top/bottom/custom) */
    int ox = (SCR_W - cw) / 2, oy = (SCR_H - ch) / 2, margin = 48;
    if (!strcmp(cfg.pos, "tl"))                                  { ox = margin; oy = margin; }
    else if (!strcmp(cfg.pos, "tc") || !strcmp(cfg.pos, "top"))  { ox = (SCR_W - cw) / 2; oy = margin; }
    else if (!strcmp(cfg.pos, "tr"))                             { ox = SCR_W - cw - margin; oy = margin; }
    else if (!strcmp(cfg.pos, "ml"))                             { ox = margin; oy = (SCR_H - ch) / 2; }
    else if (!strcmp(cfg.pos, "mr"))                             { ox = SCR_W - cw - margin; oy = (SCR_H - ch) / 2; }
    else if (!strcmp(cfg.pos, "bl"))                             { ox = margin; oy = SCR_H - ch - margin; }
    else if (!strcmp(cfg.pos, "bc") || !strcmp(cfg.pos, "bottom")) { ox = (SCR_W - cw) / 2; oy = SCR_H - ch - margin; }
    else if (!strcmp(cfg.pos, "br"))                             { ox = SCR_W - cw - margin; oy = SCR_H - ch - margin; }
    else if (!strcmp(cfg.pos, "custom") && cfg.pos_x >= 0 && cfg.pos_y >= 0) { ox = cfg.pos_x; oy = cfg.pos_y; }
    ox = clamp_int(ox, 0, SCR_W - cw);
    oy = clamp_int(oy, 0, SCR_H - ch);

    /* Output PNG (row-streaming, Color Type 0 for bing|black, Color Type 6 for reading) */
    int is_reading = (!strcmp(cfg.bg, "reading"));
    uint8_t color_type = is_reading ? 6 : 0;
    int bpp = is_reading ? 4 : 1;
    int use_bayer = (!strcmp(cfg.alpha_mode, "bayer"));

    FILE *fbg = NULL;
    if (!strcmp(cfg.bg, "bing")) {
        snprintf(pbuf, sizeof(pbuf), "%s/bing.raw", dir);
        fbg = fopen(pbuf, "rb");
    }

    FILE *fo = fopen(out_png, "wb");
    if (!fo) { if (fbg) fclose(fbg); free(card); free(mask); return 7; }

    static const uint8_t png_sig[8] = {137,80,78,71,13,10,26,10};
    fwrite(png_sig, 1, 8, fo);
    uint8_t ihdr[13];
    put_be32(ihdr, SCR_W); put_be32(ihdr + 4, SCR_H);
    ihdr[8] = 8; ihdr[9] = color_type; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    write_chunk(fo, "IHDR", ihdr, 13);

    uint32_t row_bytes = 1 + (uint32_t)SCR_W * (uint32_t)bpp;
    uint32_t idat_len = 2 + (uint32_t)SCR_H * (5 + row_bytes) + 4;
    uint8_t idat_hdr[8];
    put_be32(idat_hdr, idat_len); memcpy(idat_hdr + 4, "IDAT", 4);
    fwrite(idat_hdr, 1, 8, fo);

    uint32_t idat_crc = crc32_update(0, (const uint8_t *)"IDAT", 4);
    uint8_t zhdr[2] = {0x78, 0x01};
    fwrite(zhdr, 1, 2, fo);
    idat_crc = crc32_update(idat_crc, zhdr, 2);

    uint32_t adler_s1 = 1, adler_s2 = 0;
    uint8_t bg_row[SCR_W];
    uint8_t out_row[1 + SCR_W * 4];
    static const uint8_t bayer4[4][4] = {{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
    int bayer_thresh = (cfg.bg_opacity * 16) / 255;

    for (int y = 0; y < SCR_H; y++) {
        if (!is_reading) {
            if (fbg) { if (fread(bg_row, 1, SCR_W, fbg) != SCR_W) memset(bg_row, 24, SCR_W); }
            else memset(bg_row, 18, SCR_W);
        }
        out_row[0] = 0;
        int cy = y - oy;
        int in_y = (cy >= 0 && cy < ch);

        for (int x = 0; x < SCR_W; x++) {
            int cx = x - ox;
            int in_card = (in_y && cx >= 0 && cx < cw && mask[cy * cw + cx] > 127);
            if (!is_reading) {
                out_row[1 + x] = in_card ? card[cy * cw + cx] : bg_row[x];
            } else {
                uint8_t *p = out_row + 1 + x * 4;
                if (in_card) {
                    uint8_t g = card[cy * cw + cx];
                    p[0] = g; p[1] = g; p[2] = g; p[3] = 255;
                } else if (use_bayer) {
                    int opaque = (bayer4[y & 3][x & 3] < bayer_thresh);
                    p[0] = 235; p[1] = 235; p[2] = 235; p[3] = opaque ? 255 : 0;
                } else {
                    p[0] = 240; p[1] = 240; p[2] = 240; p[3] = (uint8_t)cfg.bg_opacity;
                }
            }
        }

        uint8_t bhdr[5];
        bhdr[0] = (y == SCR_H - 1) ? 0x01 : 0x00;
        uint16_t blen = (uint16_t)row_bytes;
        uint16_t nlen = (uint16_t)(~blen);
        bhdr[1] = blen & 0xFF; bhdr[2] = blen >> 8;
        bhdr[3] = nlen & 0xFF; bhdr[4] = nlen >> 8;
        fwrite(bhdr, 1, 5, fo);
        fwrite(out_row, 1, row_bytes, fo);
        idat_crc = crc32_update(idat_crc, bhdr, 5);
        idat_crc = crc32_update(idat_crc, out_row, row_bytes);

        for (uint32_t i = 0; i < row_bytes; i++) {
            adler_s1 += out_row[i];
            if (adler_s1 >= 65521U) adler_s1 -= 65521U;
            adler_s2 += adler_s1;
            if (adler_s2 >= 65521U) adler_s2 -= 65521U;
        }
    }

    uint8_t adler_buf[4]; put_be32(adler_buf, (adler_s2 << 16) | adler_s1);
    fwrite(adler_buf, 1, 4, fo);
    idat_crc = crc32_update(idat_crc, adler_buf, 4);
    uint8_t crc_buf[4]; put_be32(crc_buf, idat_crc);
    fwrite(crc_buf, 1, 4, fo);
    write_chunk(fo, "IEND", NULL, 0);

    fclose(fo);
    if (fbg) fclose(fbg);
    free(card); free(mask);

    if (!verify_png(out_png, color_type)) {
        remove(out_png);
        return 8;
    }
    return 0;
}
