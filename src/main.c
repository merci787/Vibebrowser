#include <psp2/ctrl.h>
#include <psp2/ime_dialog.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/rtc.h>
#include <psp2/sysmodule.h>
#include <psp2/common_dialog.h>

#include <vita2d.h>
#include <curl/curl.h>

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DATA_DIR             "ux0:data/vibebrowser"
#define CACHE_DIR            DATA_DIR "/cache"
#define URL_PATH             DATA_DIR "/url.txt"
#define DL_DIR               "ux0:downloads"

#define MAX_HISTORY          64
#define MAX_LINKS            256
#define MAX_BLOCKS           2048
#define MAX_IMAGES           200
#define MAX_TEX_PIXELS       2500000
#define CACHE_AGE_SEC        3600
#define TEX_BUDGET_BYTES     (128UL * 1024 * 1024)
#define IMG_LOAD_PER_FRAME   4
#define IMG_PRELOAD_AHEAD    1088
#define MAX_DOWNLOAD_SIZE    (3500UL * 1024 * 1024)

enum { OV_NONE = 0, OV_LINKS = 1, OV_HELP = 2 };
enum { BLK_TEXT = 0, BLK_IMG_PENDING = 1, BLK_IMG_READY = 2, BLK_IMG_FAILED = 3 };

typedef struct { char *data; size_t len; } Buffer;
typedef struct { char *url; char *label; } Link;

typedef struct {
    int kind;
    char *text;
    char *img_url;
    vita2d_texture *tex;
    int img_actual_w, img_actual_h;
    int placeholder_h;
    int last_used;
    int y_start, y_end;
} Block;

static char  g_url[1024] = {0};
static Block g_blocks[MAX_BLOCKS];
static int   g_block_count = 0;
static Link  g_links[MAX_LINKS];
static int   g_link_count = 0;
static int   g_scroll = 0;
static int   g_content_height = 0;
static float g_scale = 0.85f;
static int   g_overlay = OV_NONE;
static int   g_ov_sel = 0;
static int   g_ov_scroll = 0;
static int   g_force_refresh = 0;

static char *g_hist[MAX_HISTORY];
static int   g_hist_pos = -1;
static int   g_hist_len = 0;

static unsigned int g_prev_btns = 0;
static unsigned int g_frame_counter = 0;
static size_t       g_tex_bytes = 0;
static vita2d_pgf  *g_font = NULL;

static volatile int g_dl_cancel = 0;
static volatile size_t g_dl_bytes = 0;
static volatile size_t g_dl_total = 0;

static char g_toast[256] = {0};
static unsigned int g_toast_until = 0;

static unsigned long hash_url(const char *s) {
    unsigned long h = 5381;
    while (*s) h = ((h << 5) + h) + (unsigned char)*s++;
    return h;
}

static char *strcasestr2(const char *h, const char *n) {
    if (!*n) return (char *)h;
    for (const char *p = h; *p; p++) {
        const char *a = p, *b = n;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
        if (!*b) return (char *)p;
    }
    return NULL;
}

static int starts_ci(const char *s, const char *pfx) {
    while (*pfx) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*pfx)) return 0;
        s++; pfx++;
    }
    return 1;
}

static size_t tex_bytes(vita2d_texture *t) {
    return (size_t)vita2d_texture_get_width(t) *
           vita2d_texture_get_height(t) * 4;
}

static void set_toast(const char *msg, int frames) {
    snprintf(g_toast, sizeof(g_toast), "%s", msg);
    g_toast_until = g_frame_counter + frames;
}

static size_t write_cb(void *ptr, size_t sz, size_t nm, void *ud) {
    size_t total = sz * nm;
    Buffer *b = ud;
    char *n = realloc(b->data, b->len + total + 1);
    if (!n) return 0;
    b->data = n;
    memcpy(b->data + b->len, ptr, total);
    b->len += total;
    b->data[b->len] = 0;
    return total;
}

static int fetch(const char *url, Buffer *out) {
    out->data = NULL; out->len = 0;
    CURL *c = curl_easy_init();
    if (!c) return -1;
    
    // Используем нормальный браузерный User-Agent, чтобы сайты не блокировали
    curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
    
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8");
    headers = curl_slist_append(headers, "Accept-Language: ru-RU,ru;q=0.8,en-US;q=0.5,en;q=0.3");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);

    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    CURLcode r = curl_easy_perform(c);
    
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    
    if (r != CURLE_OK) {
        free(out->data); out->data = NULL; out->len = 0;
        return -1;
    }
    if (!out->data) out->data = strdup("");
    return 0;
}

static int cache_age_seconds(const char *path) {
    struct SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return -1;
    SceRtcTick ft, nt;
    if (sceRtcGetTick(&st.st_mtime, &ft) < 0) return -1;
    sceRtcGetCurrentTick(&nt);
    if (nt.tick < ft.tick) return 0;
    return (int)((nt.tick - ft.tick) / 1000000UL);
}

static void ensure_dirs(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    sceIoMkdir(CACHE_DIR, 0777);
}

static int is_yadisk_public(const char *url) {
    return strstr(url, "disk.yandex.") != NULL &&
           (strstr(url, "/d/") != NULL || strstr(url, "/i/") != NULL);
}

static char *yadisk_api_url(const char *public_key) {
    char encoded[2048] = {0};
    size_t oi = 0;
    for (size_t i = 0; public_key[i] && oi < sizeof(encoded) - 4; i++) {
        unsigned char c = (unsigned char)public_key[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded[oi++] = (char)c;
        } else if (c == '/') {
            encoded[oi++] = '%'; encoded[oi++] = '2'; encoded[oi++] = 'F';
        } else if (c == ':') {
            encoded[oi++] = '%'; encoded[oi++] = '3'; encoded[oi++] = 'A';
        } else {
            snprintf(encoded + oi, 4, "%%%02X", c);
            oi += 3;
        }
    }
    const char *base = "https://cloud-api.yandex.net/v1/disk/public/resources/download?public_key=";
    char *url = malloc(strlen(base) + strlen(encoded) + 1);
    if (!url) return NULL;
    sprintf(url, "%s%s", base, encoded);
    return url;
}

static char *extract_json_field(const char *json, const char *field) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\":\"", field);
    const char *p = strstr(json, pattern);
    if (!p) return NULL;
    p += strlen(pattern);
    const char *e = strchr(p, '"');
    if (!e) return NULL;
    size_t len = e - p;
    char *out = malloc(len + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '\\' && i + 1 < len) {
            i++;
            if (p[i] == 'n') out[j++] = '\n';
            else if (p[i] == 't') out[j++] = '\t';
            else if (p[i] == '"') out[j++] = '"';
            else if (p[i] == '\\') out[j++] = '\\';
            else if (p[i] == '/') out[j++] = '/';
            else out[j++] = p[i];
        } else {
            out[j++] = p[i];
        }
    }
    out[j] = 0;
    return out;
}

static char *url_filename(const char *url) {
    const char *last = strrchr(url, '/');
    if (!last || !*(last + 1)) return NULL;
    const char *end = last + 1;
    while (*end && *end != '?' && *end != '#') end++;
    size_t len = end - (last + 1);
    if (len == 0 || len > 200) return NULL;
    char *out = malloc(len + 1);
    memcpy(out, last + 1, len);
    out[len] = 0;
    for (size_t i = 0; i < len; i++)
        if (out[i] == '%') out[i] = '_';
    return out;
}

static int progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow) {
    (void)clientp; (void)ultotal; (void)ulnow;
    if (g_dl_cancel) return 1;
    if (dlnow > 0) {
        g_dl_total = (size_t)dltotal;
        g_dl_bytes = (size_t)dlnow;
        if (g_dl_bytes > MAX_DOWNLOAD_SIZE) { g_dl_cancel = 1; return 1; }
    }
    return 0;
}

static size_t download_write_cb(void *ptr, size_t sz, size_t nm, void *ud) {
    if (g_dl_cancel) return 0;
    FILE *f = (FILE *)ud;
    return fwrite(ptr, 1, sz * nm, f);
}

static void draw_download_ui(const char *filename) {
    int sw = 960;
    int sh = 544;

    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, sw, sh, RGBA8(18, 18, 26, 255));

    vita2d_pgf_draw_text(g_font, 40, 80, 0xFFFFDD88, 1.0f, "Скачивание...");

    char line[512];
    snprintf(line, sizeof(line), "%s", filename);
    if (strlen(line) > 70) { line[67] = '.'; line[68] = '.'; line[69] = '.'; line[70] = 0; }
    vita2d_pgf_draw_text(g_font, 40, 130, 0xFFEEEEEE, 0.85f, line);

    double mb_now = g_dl_bytes / 1048576.0;
    if (g_dl_total > 0) {
        double mb_all = g_dl_total / 1048576.0;
        double pct = 100.0 * g_dl_bytes / g_dl_total;
        snprintf(line, sizeof(line), "%.1f / %.1f МБ  (%.0f%%)", mb_now, mb_all, pct);
    } else {
        snprintf(line, sizeof(line), "%.1f МБ", mb_now);
    }
    vita2d_pgf_draw_text(g_font, 40, sh / 2 - 20, 0xFFDDDDDD, 0.9f, line);

    int bar_w = sw - 80;
    int bar_h = 32;
    int bar_y = sh / 2 + 20;
    vita2d_draw_rectangle(40, bar_y, bar_w, bar_h, RGBA8(50, 50, 70, 255));
    if (g_dl_total > 0) {
        int fill = (int)((double)bar_w * g_dl_bytes / g_dl_total);
        if (fill < 0) fill = 0;
        if (fill > bar_w) fill = bar_w;
        vita2d_draw_rectangle(40, bar_y, fill, bar_h, RGBA8(80, 200, 100, 255));
    } else {
        vita2d_draw_rectangle(40, bar_y, (int)(bar_w * ((g_frame_counter * 7) % 100) / 100.0),
                              bar_h, RGBA8(80, 140, 220, 200));
    }

    vita2d_pgf_draw_text(g_font, 40, sh - 55, 0xFF888888, 0.7f, "Circle — отмена");
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static void show_waiting(const char *msg) {
    int sw = 960;
    int sh = 544;
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, sw, sh, RGBA8(18, 18, 26, 255));
    vita2d_pgf_draw_text(g_font, 40, sh / 2 - 20, 0xFFFFDD88, 1.0f, msg);
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static int do_download(const char *url, const char *dest_path, const char *filename) {
    FILE *f = fopen(dest_path, "wb");
    if (!f) return -2;

    CURL *c = curl_easy_init();
    if (!c) { fclose(f); return -1; }

    g_dl_cancel = 0;
    g_dl_bytes = 0;
    g_dl_total = 0;

    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, download_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 120L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode res = CURLE_OK;
    CURLM *multi = curl_multi_init();
    if (multi) {
        curl_multi_add_handle(multi, c);
        int running = 1;
        curl_multi_perform(multi, &running);
        unsigned int prev = 0;

        while (running) {
            SceCtrlData pad;
            sceCtrlPeekBufferPositive(0, &pad, 1);
            unsigned int prs = pad.buttons & ~prev;
            if (prs & SCE_CTRL_CIRCLE) { g_dl_cancel = 1; break; }
            prev = pad.buttons;

            curl_multi_perform(multi, &running);
            draw_download_ui(filename);
            sceKernelDelayThread(15000);
        }

        int msgs_left;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(multi, &msgs_left))) {
            if (msg->msg == CURLMSG_DONE) res = msg->data.result;
        }
        curl_multi_remove_handle(multi, c);
        curl_multi_cleanup(multi);
    } else {
        res = curl_easy_perform(c);
    }

    curl_easy_cleanup(c);
    fclose(f);

    if (g_dl_cancel || res != CURLE_OK) {
        sceIoRemove(dest_path);
        return -1;
    }
    return 0;
}

static void start_download_flow(const char *url) {
    ensure_dirs();
    sceIoMkdir("ux0:downloads", 0777);

    char *real_url = NULL;
    char *filename = NULL;

    if (is_yadisk_public(url)) {
        show_waiting("Получение ссылки с Яндекс.Диска...");
        char *api = yadisk_api_url(url);
        if (!api) { set_toast("Ошибка: неверный URL", 180); return; }
        Buffer resp = {0};
        if (fetch(api, &resp) < 0) {
            free(api);
            set_toast("Ошибка: API недоступен", 180);
            return;
        }
        free(api);
        real_url = extract_json_field(resp.data ? resp.data : "", "href");
        filename = extract_json_field(resp.data ? resp.data : "", "name");
        free(resp.data);
        if (!real_url) {
            set_toast("Ошибка: файл не найден", 180);
            free(filename);
            return;
        }
    } else {
        real_url = strdup(url);
        filename = url_filename(url);
    }

    if (!filename || !*filename) { free(filename); filename = strdup("download.bin"); }

    char dest[512];
    snprintf(dest, sizeof(dest), DL_DIR "/%s", filename);

    int n = 1;
    struct SceIoStat st;
    while (sceIoGetstat(dest, &st) >= 0 && n < 1000) {
        snprintf(dest, sizeof(dest), DL_DIR "/%d_%s", n++, filename);
    }

    int result = do_download(real_url, dest, filename);

    char toast[320];
    if (result == 0) {
        double mb = g_dl_bytes / 1048576.0;
        snprintf(toast, sizeof(toast), "OK: %s (%.1f МБ)", filename, mb);
        set_toast(toast, 300);
    } else if (result == -2) {
        set_toast("Ошибка: не удалось создать файл", 240);
    } else {
        set_toast("Скачивание отменено", 180);
    }

    free(real_url);
    free(filename);
}

static char *resolve_url(const char *base, const char *u) {
    if (!u || !*u) return strdup(base);
    if (starts_ci(u, "http://") || starts_ci(u, "https://")) return strdup(u);
    if (starts_ci(u, "javascript:") || starts_ci(u, "mailto:") ||
        starts_ci(u, "tel:") || starts_ci(u, "data:")) return NULL;
    if (u[0] == '/' && u[1] == '/') {
        const char *s = starts_ci(base, "https:") ? "https:" : "http:";
        char *r = malloc(strlen(s) + strlen(u) + 1);
        sprintf(r, "%s%s", s, u);
        return r;
    }
    if (u[0] == '#') {
        char *r = strdup(base), *h = strchr(r, '#');
        if (h) *h = 0;
        char *res = malloc(strlen(r) + strlen(u) + 1);
        sprintf(res, "%s%s", r, u);
        free(r); return res;
    }
    const char *pe = strstr(base, "://");
    if (!pe) return strdup(u);
    const char *he = strchr(pe + 3, '/');
    size_t host_len = he ? (size_t)(he - base) : strlen(base);
    if (u[0] == '/') {
        char *r = malloc(host_len + strlen(u) + 1);
        memcpy(r, base, host_len);
        strcpy(r + host_len, u);
        return r;
    }
    char *tmp = strdup(base);
    char *h1 = strchr(tmp, '#'); if (h1) *h1 = 0;
    char *q = strchr(tmp, '?'); if (q) *q = 0;
    char *sl = strrchr(tmp, '/');
    if (sl && (size_t)(sl - tmp) >= host_len) *(sl + 1) = 0;
    char *r = malloc(strlen(tmp) + strlen(u) + 2);
    sprintf(r, "%s%s", tmp, u);
    free(tmp);
    return r;
}

static void free_links(void) {
    for (int i = 0; i < g_link_count; i++) { free(g_links[i].url); free(g_links[i].label); }
    g_link_count = 0;
}

static void extract_links(const char *html, const char *base) {
    free_links();
    const char *p = html;
    while ((p = strcasestr2(p, "<a ")) && g_link_count < MAX_LINKS) {
        const char *href = strcasestr2(p, "href=");
        if (!href || href - p > 1000) { p++; continue; }
        href += 5;
        char q = *href;
        if (q != '"' && q != '\'') { p++; continue; }
        href++;
        const char *he = strchr(href, q);
        if (!he) { p++; continue; }
        size_t ul = he - href;
        if (ul > 2000) { p++; continue; }
        char *raw = malloc(ul + 1);
        memcpy(raw, href, ul); raw[ul] = 0;
        char *res = resolve_url(base, raw);
        free(raw);
        if (!res) { p = he + 1; continue; }

        const char *ls = strchr(he, '>');
        if (!ls) { free(res); p = he + 1; continue; }
        ls++;
        const char *le = strcasestr2(ls, "</a>");
        char *label = NULL;
        if (le && le > ls) {
            size_t ll = le - ls; if (ll > 200) ll = 200;
            label = malloc(ll + 1);
            size_t j = 0; int t = 0;
            for (size_t i = 0; i < ll; i++) {
                if (ls[i] == '<') t = 1;
                else if (ls[i] == '>') t = 0;
                else if (!t) label[j++] = ls[i];
            }
            label[j] = 0;
            while (j > 0 && (label[j-1] == ' ' || label[j-1] == '\n')) label[--j] = 0;
        }
        if (!label || !*label) { free(label); label = strdup(res); }

        int dup = 0;
        for (int k = 0; k < g_link_count; k++)
            if (strcmp(g_links[k].url, res) == 0) { dup = 1; break; }
        if (dup) { free(res); free(label); }
        else { g_links[g_link_count].url = res; g_links[g_link_count].label = label; g_link_count++; }

        p = le ? le + 4 : he + 1;
    }
}

static void free_blocks(void) {
    for (int i = 0; i < g_block_count; i++) {
        Block *b = &g_blocks[i];
        free(b->text);
        free(b->img_url);
        if (b->tex) vita2d_free_texture(b->tex);
    }
    g_block_count = 0;
    g_tex_bytes = 0;
}

static void add_text_block(const char *txt, size_t len) {
    if (g_block_count >= MAX_BLOCKS || len == 0) return;
    Block *b = &g_blocks[g_block_count++];
    memset(b, 0, sizeof(*b));
    b->kind = BLK_TEXT;
    b->text = malloc(len + 1);
    memcpy(b->text, txt, len);
    b->text[len] = 0;
}

static void add_img_block(const char *url) {
    if (g_block_count >= MAX_BLOCKS) return;
    Block *b = &g_blocks[g_block_count++];
    memset(b, 0, sizeof(*b));
    b->kind = BLK_IMG_PENDING;
    b->img_url = strdup(url);
    b->placeholder_h = 150;
}

static vita2d_texture *load_texture_from_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char m[8];
    int n = fread(m, 1, 8, f);
    fclose(f);
    if (n >= 8 && memcmp(m, "\x89PNG\r\n\x1a\n", 8) == 0)
        return vita2d_load_PNG_file(path);
    if (n >= 3 && m[0] == 0xFF && m[1] == 0xD8 && m[2] == 0xFF)
        return vita2d_load_JPEG_file(path);
    return NULL;
}

static vita2d_texture *get_image(const char *url) {
    if (!url || !*url) return NULL;
    ensure_dirs();
    unsigned long h = hash_url(url);
    char path[256];
    snprintf(path, sizeof(path), CACHE_DIR "/i_%lx.bin", h);

    struct SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) {
        Buffer b = {0};
        
        // Скачиваем картинку с запросом только PNG/JPEG
        CURL *c = curl_easy_init();
        if (!c) return NULL;
        
        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, "Accept: image/png,image/jpeg,image/*;q=0.8");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
        
        CURLcode r = curl_easy_perform(c);
        curl_slist_free_all(headers);
        curl_easy_cleanup(c);
        
        if (r != CURLE_OK || b.len < 100) { 
            free(b.data); 
            return NULL; 
        }
        
        FILE *f = fopen(path, "wb");
        if (!f) { free(b.data); return NULL; }
        fwrite(b.data, 1, b.len, f);
        fclose(f);
        free(b.data);
    }
    vita2d_texture *t = load_texture_from_file(path);
    if (t) {
        int w = vita2d_texture_get_width(t);
        int hh = vita2d_texture_get_height(t);
        if ((long)w * hh > MAX_TEX_PIXELS) {
            vita2d_free_texture(t);
            return NULL;
        }
    }
    return t;
}

static int evict_lru_offscreen(int scroll, int sh) {
    int best = -1;
    int best_use = INT_MAX;
    for (int i = 0; i < g_block_count; i++) {
        Block *b = &g_blocks[i];
        if (b->kind != BLK_IMG_READY || !b->tex) continue;
        if (b->y_end > scroll && b->y_start < scroll + sh) continue;
        if (b->last_used < best_use) { best_use = b->last_used; best = i; }
    }
    if (best < 0) return 0;
    Block *b = &g_blocks[best];
    g_tex_bytes -= tex_bytes(b->tex);
    vita2d_free_texture(b->tex);
    b->tex = NULL;
    b->kind = BLK_IMG_PENDING;
    return 1;
}

static void load_images_for_viewport(int scroll, int sh) {
    int loaded = 0;
    for (int i = 0; i < g_block_count && loaded < IMG_LOAD_PER_FRAME; i++) {
        Block *b = &g_blocks[i];
        if (b->kind != BLK_IMG_PENDING) continue;

        int near = 1;
        if (b->y_end > 0) {
            near = (b->y_end >= scroll - IMG_PRELOAD_AHEAD &&
                    b->y_start <= scroll + sh + IMG_PRELOAD_AHEAD);
        }
        if (!near) continue;

        vita2d_texture *t = get_image(b->img_url);
        if (!t) { b->kind = BLK_IMG_FAILED; loaded++; continue; }

        size_t tb = tex_bytes(t);
        while (g_tex_bytes + tb > TEX_BUDGET_BYTES) {
            if (!evict_lru_offscreen(scroll, sh)) {
                vita2d_free_texture(t);
                return;
            }
        }
        b->kind = BLK_IMG_READY;
        b->tex = t;
        b->img_actual_w = vita2d_texture_get_width(t);
        b->img_actual_h = vita2d_texture_get_height(t);
        b->last_used = g_frame_counter;
        g_tex_bytes += tb;
        loaded++;
    }
}

static void parse_page(const char *html, const char *base) {
    free_blocks();

    size_t n = strlen(html);
    char textbuf[8192];
    size_t ti = 0;
    int in_tag = 0, skip_script = 0, skip_style = 0;
    
    // Увеличили буфер тега, чтобы не обрезались длинные ссылки на картинки
    char tag[1024]; size_t tagi = 0; 
    int img_count = 0;

    for (size_t i = 0; i < n; i++) {
        char c = html[i];

        if (skip_script) {
            if (c == '<' && starts_ci(html + i, "</script")) { skip_script = 0; in_tag = 1; tagi = 0; }
            continue;
        }
        if (skip_style) {
            if (c == '<' && starts_ci(html + i, "</style")) { skip_style = 0; in_tag = 1; tagi = 0; }
            continue;
        }

        if (in_tag) {
            if (c == '>') {
                tag[tagi] = 0;

                if (starts_ci(tag, "script")) skip_script = 1;
                else if (starts_ci(tag, "style")) skip_style = 1;
                else if (starts_ci(tag, "img")) {
                    char *src = strcasestr2(tag, "src=");
                    if (src && img_count < MAX_IMAGES) {
                        src += 4;
                        char q = *src;
                        if (q == '"' || q == '\'') {
                            src++;
                            char *qe = strchr(src, q);
                            if (qe) {
                                if (ti > 0) { add_text_block(textbuf, ti); ti = 0; }
                                size_t ul = qe - src;
                                char *raw = malloc(ul + 1);
                                memcpy(raw, src, ul); raw[ul] = 0;
                                char *r = resolve_url(base, raw);
                                free(raw);
                                if (r) { add_img_block(r); img_count++; free(r); }
                                if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '\n';
                            }
                        }
                    }
                } else if (starts_ci(tag, "br")) {
                    if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '\n';
                } else if (starts_ci(tag, "p") || starts_ci(tag, "/p") ||
                           starts_ci(tag, "div") || starts_ci(tag, "/div") ||
                           starts_ci(tag, "h1") || starts_ci(tag, "h2") || starts_ci(tag, "h3") ||
                           starts_ci(tag, "li") || starts_ci(tag, "tr")) {
                    if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '\n';
                } else {
                    if (ti < sizeof(textbuf) - 1) textbuf[ti++] = ' ';
                }

                if (ti >= sizeof(textbuf) - 256) { add_text_block(textbuf, ti); ti = 0; }

                in_tag = 0; tagi = 0;
            } else if (tagi < sizeof(tag) - 1) {
                tag[tagi++] = c;
            }
            continue;
        }

        if (c == '<') { in_tag = 1; tagi = 0; continue; }
        if (c == '&') {
            const char *e = html + i;
            if (starts_ci(e, "\x26" "amp;"))  { if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '&'; i += 4; continue; }
            if (starts_ci(e, "\x26" "lt;"))   { if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '<'; i += 3; continue; }
            if (starts_ci(e, "\x26" "gt;"))   { if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '>'; i += 3; continue; }
            if (starts_ci(e, "\x26" "quot;")) { if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '"'; i += 5; continue; }
            if (starts_ci(e, "\x26" "#39;"))  { if (ti < sizeof(textbuf) - 1) textbuf[ti++] = '\''; i += 4; continue; }
            if (starts_ci(e, "\x26" "nbsp;")) { if (ti < sizeof(textbuf) - 1) textbuf[ti++] = ' '; i += 5; continue; }
        }
        if (c == '\r') continue;
        if (c == '\n') {
            if (ti > 0 && textbuf[ti-1] != ' ' && textbuf[ti-1] != '\n')
                if (ti < sizeof(textbuf) - 1) textbuf[ti++] = ' ';
            continue;
        }
        if (ti < sizeof(textbuf) - 1) textbuf[ti++] = c;
    }

    if (ti > 0) add_text_block(textbuf, ti);
    extract_links(html, base);
}

static void save_url(const char *u) {
    ensure_dirs();
    FILE *f = fopen(URL_PATH, "w");
    if (f) { fprintf(f, "%s\n", u); fclose(f); }
}

static void load_url_from_disk(char *buf, size_t sz) {
    ensure_dirs();
    FILE *f = fopen(URL_PATH, "r");
    if (!f) { snprintf(buf, sz, "https://example.com"); save_url(buf); return; }
    if (!fgets(buf, sz, f)) snprintf(buf, sz, "https://example.com");
    fclose(f);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r' || buf[n-1] == ' ')) buf[--n] = 0;
    if (!n) snprintf(buf, sz, "https://example.com");
}

static int load_page(const char *url) {
    free_blocks();
    free_links();
    snprintf(g_url, sizeof(g_url), "%s", url);

    // Предупреждение для Гугла и прочих JS-сайтов
    if (strstr(url, "google.") || strstr(url, "youtube.") || strstr(url, "vk.com") || strstr(url, "yandex.ru")) {
        add_text_block(
            "Внимание! Этот сайт требует JavaScript.\n"
            "Наш браузер текстовый, он не поддерживает скрипты.\n\n"
            "Попробуйте открыть текстовый поисковик:\n"
            "https://html.duckduckgo.com/html/\n"
            "или https://lite.duckduckgo.com/lite/\n\n"
            "Также отлично работают:\n"
            "- ru.wikipedia.org\n"
            "- lenta.ru\n"
            "- 4pda.to\n"
            "- habr.com",
            350);
        save_url(url);
        return 0;
    }

    unsigned long h = hash_url(url);
    char cache_path[256];
    snprintf(cache_path, sizeof(cache_path), CACHE_DIR "/p_%lx.html", h);

    char *html = NULL;
    size_t html_len = 0;

    int use_cache = 0;
    if (!g_force_refresh) {
        int age = cache_age_seconds(cache_path);
        if (age >= 0 && age < CACHE_AGE_SEC) use_cache = 1;
    }
    g_force_refresh = 0;

    if (use_cache) {
        FILE *f = fopen(cache_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0) {
                html = malloc(sz + 1);
                if (html) { fread(html, 1, sz, f); html[sz] = 0; html_len = sz; }
            }
            fclose(f);
        }
    }

    if (!html) {
        show_waiting("Загрузка...");
        Buffer page = {0};
        if (fetch(url, &page) < 0) {
            add_text_block(
                "Не удалось загрузить страницу.\n\n"
                "Проверьте адрес и Wi-Fi.\n"
                "Square — повтор, Select — смена адреса.\n",
                98);
            save_url(url);
            return -1;
        }
        html = page.data;
        html_len = page.len;

        ensure_dirs();
        FILE *f = fopen(cache_path, "wb");
        if (f) { fwrite(html, 1, html_len, f); fclose(f); }
    }

    parse_page(html ? html : "", url);
    free(html);
    save_url(url);
    return 0;
}

static void hist_push(const char *u) {
    for (int i = g_hist_pos + 1; i < g_hist_len; i++) { free(g_hist[i]); g_hist[i] = NULL; }
    g_hist_len = g_hist_pos + 1;
    if (g_hist_len >= MAX_HISTORY) {
        free(g_hist[0]);
        memmove(&g_hist[0], &g_hist[1], sizeof(char *) * (MAX_HISTORY - 1));
        g_hist[MAX_HISTORY - 1] = NULL;
        g_hist_len = MAX_HISTORY - 1;
    }
    g_hist[g_hist_len] = strdup(u);
    g_hist_pos = g_hist_len;
    g_hist_len++;
}

static void navigate(const char *u, int push) {
    if (push) hist_push(u);
    load_page(u);
    g_scroll = 0;
}

static void navigate_history(int delta) {
    int np = g_hist_pos + delta;
    if (np < 0 || np >= g_hist_len) return;
    g_hist_pos = np;
    load_page(g_hist[np]);
    g_scroll = 0;
}

static int open_ime(char *result, size_t rsz) {
    SceImeDialogParam param;
    sceImeDialogParamInit(&param);

    uint16_t out[1024] = {0};
    
    param.type = SCE_IME_TYPE_BASIC_LATIN; 
    param.supportedLanguages = SCE_IME_LANGUAGE_ENGLISH;
    param.languagesForced = SCE_TRUE;
    param.initialText = (uint16_t*)L"";
    param.maxTextLength = 1023;
    param.title = (uint16_t*)L"URL:";
    param.inputTextBuffer = out;

    if (sceImeDialogInit(&param) < 0) return -1;

    while (sceImeDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) {
        vita2d_start_drawing();
        vita2d_clear_screen();
        vita2d_end_drawing();
        vita2d_common_dialog_update();
        vita2d_swap_buffers();
        sceKernelDelayThread(10000);
    }

    SceImeDialogResult res;
    sceImeDialogGetResult(&res);
    sceImeDialogTerm();

    if (res.button == SCE_IME_DIALOG_BUTTON_ENTER) {
        size_t i;
        for (i = 0; out[i] && i < rsz - 1; i++) {
            result[i] = (char)out[i];
        }
        result[i] = 0;
        return 0;
    }

    return -1;
}

static void draw_bar(const char *u, int sw, int sh) {
    vita2d_draw_rectangle(0, 0, sw, 60, RGBA8(30, 30, 40, 240));
    vita2d_draw_rectangle(0, 60, sw, 2, RGBA8(80, 160, 220, 255));
    char line[1024];
    snprintf(line, sizeof(line), "%s", u);
    if (strlen(line) > 78) { line[75] = '.'; line[76] = '.'; line[77] = '.'; line[78] = 0; }
    vita2d_pgf_draw_text(g_font, 10, 30, 0xFFFFFFFF, 0.75f, line);

    int rdy = 0, pnd = 0;
    for (int i = 0; i < g_block_count; i++) {
        if (g_blocks[i].kind == BLK_IMG_READY) rdy++;
        else if (g_blocks[i].kind == BLK_IMG_PENDING) pnd++;
    }
    char info[160];
    snprintf(info, sizeof(info), "B:%d L:%d | Img %d/%d (p%d) | %.0fMB",
             g_block_count, g_link_count, rdy, rdy + pnd, pnd,
             g_tex_bytes / 1048576.0);
    vita2d_pgf_draw_text(g_font, 10, 52, 0xFFAAAAAA, 0.6f, info);

    if (g_toast[0] && g_frame_counter < g_toast_until) {
        int tw = vita2d_pgf_text_width(g_font, 0.75f, g_toast);
        int x = (sw - tw) / 2;
        if (x < 10) x = 10;
        vita2d_draw_rectangle(0, sh - 50, sw, 50, RGBA8(0, 0, 0, 220));
        vita2d_pgf_draw_text(g_font, x, sh - 20, 0xFFCCFFCC, 0.75f, g_toast);
    }
}

static void render_blocks(int scroll, float sc, int sw, int sh) {
    int y = 70 - scroll;
    int lh = (int)(22 * sc);
    if (lh < 14) lh = 14;
    int maxw = sw - 20;
    int top = 66, bot = sh;

    for (int i = 0; i < g_block_count; i++) {
        Block *b = &g_blocks[i];

        if (b->kind == BLK_TEXT) {
            const char *p = b->text;
            char line[512]; int li = 0;

            while (*p) {
                if (*p == '\n') {
                    line[li] = 0;
                    if (y + lh >= top && y <= bot)
                        vita2d_pgf_draw_text(g_font, 10, y, 0xFFEEEEEE, sc, line);
                    y += lh; li = 0; p++;
                    continue;
                }
                if (*p == ' ') {
                    p++;
                    if (li > 0 && li < (int)sizeof(line) - 2) line[li++] = ' ';
                    continue;
                }
                const char *ws = p;
                while (*p && *p != ' ' && *p != '\n') p++;
                int wl = p - ws;

                char tmp[512]; int tl = wl < 500 ? wl : 500;
                memcpy(tmp, ws, tl); tmp[tl] = 0;
                int curw = li > 0 ? vita2d_pgf_text_width(g_font, sc, line) : 0;
                int ww = vita2d_pgf_text_width(g_font, sc, tmp);

                if (curw + ww > maxw && li > 0) {
                    line[li] = 0;
                    if (y + lh >= top && y <= bot)
                        vita2d_pgf_draw_text(g_font, 10, y, 0xFFEEEEEE, sc, line);
                    y += lh; li = 0;
                }
                while (wl > 0) {
                    int space = (int)sizeof(line) - 1 - li;
                    if (space <= 0) break;
                    int take = wl < space ? wl : space;
                    memcpy(line + li, ws, take);
                    li += take;
                    line[li] = 0;
                    ws += take; wl -= take;
                    if (vita2d_pgf_text_width(g_font, sc, line) > maxw && li > take) {
                        line[li - take] = 0;
                        if (y + lh >= top && y <= bot)
                            vita2d_pgf_draw_text(g_font, 10, y, 0xFFEEEEEE, sc, line);
                        y += lh;
                        memmove(line, line + li - take, take);
                        li = take; line[li] = 0;
                    }
                }
            }
            if (li > 0) {
                line[li] = 0;
                if (y + lh >= top && y <= bot)
                    vita2d_pgf_draw_text(g_font, 10, y, 0xFFEEEEEE, sc, line);
                y += lh;
            }
        } else if (b->kind == BLK_IMG_READY && b->tex) {
            int dw = b->img_actual_w, dh = b->img_actual_h;
            if (dw > maxw) { dh = (int)((long)dh * maxw / dw); dw = maxw; }
            b->y_start = y; b->y_end = y + dh;
            if (y + dh >= top && y <= bot) {
                vita2d_draw_texture_scale(b->tex, 10, y,
                    (float)dw / b->img_actual_w, (float)dh / b->img_actual_h);
                b->last_used = g_frame_counter;
            }
            y += dh + 10;
        } else if (b->kind == BLK_IMG_PENDING) {
            int ph = b->placeholder_h;
            b->y_start = y; b->y_end = y + ph;
            if (y + ph >= top && y <= bot) {
                vita2d_draw_rectangle(10, y, maxw, ph, RGBA8(50, 50, 70, 255));
                vita2d_pgf_draw_text(g_font, 20, y + ph / 2, 0xFF888888, 0.7f, "[loading image...]");
            }
            y += ph + 10;
        } else if (b->kind == BLK_IMG_FAILED) {
            b->y_start = y; b->y_end = y + 40;
            if (y + 40 >= top && y <= bot) {
                vita2d_draw_rectangle(10, y, maxw, 40, RGBA8(60, 30, 30, 255));
                vita2d_pgf_draw_text(g_font, 20, y + 26, 0xFFAA8888, 0.7f, "[image failed]");
            }
            y += 50;
        }
    }
    g_content_height = y + scroll;
}

static void draw_links_overlay(int sw, int sh) {
    vita2d_draw_rectangle(0, 0, sw, sh, RGBA8(0, 0, 0, 200));
    vita2d_draw_rectangle(30, 30, sw - 60, sh - 60, RGBA8(30, 30, 45, 255));
    vita2d_pgf_draw_text(g_font, 40, 60, 0xFFFFDD88, 0.9f, "Ссылки на странице");

    int row_h = 26;
    int rows_visible = (sh - 160) / row_h;
    if (g_ov_sel < g_ov_scroll) g_ov_scroll = g_ov_sel;
    if (g_ov_sel >= g_ov_scroll + rows_visible) g_ov_scroll = g_ov_sel - rows_visible + 1;

    for (int i = 0; i < rows_visible && g_ov_scroll + i < g_link_count; i++) {
        int idx = g_ov_scroll + i;
        int y = 95 + i * row_h;
        uint32_t col = idx == g_ov_sel ? 0xFFFFA040 : 0xFFCCCCCC;
        if (idx == g_ov_sel)
            vita2d_draw_rectangle(40, y - 18, sw - 80, row_h - 2, RGBA8(60, 60, 90, 200));
        char line[128];
        snprintf(line, sizeof(line), "%2d. %s", idx + 1, g_links[idx].label);
        if (strlen(line) > 82) { line[79] = '.'; line[80] = '.'; line[81] = '.'; line[82] = 0; }
        vita2d_pgf_draw_text(g_font, 46, y, col, 0.72f, line);
    }

    vita2d_pgf_draw_text(g_font, 40, sh - 45, 0xFF999999, 0.62f,
                         "D-pad выбор | X открыть | Square скачать | O закрыть");
}

static void draw_help_overlay(int sw, int sh) {
    vita2d_draw_rectangle(0, 0, sw, sh, RGBA8(0, 0, 0, 210));
    vita2d_draw_rectangle(30, 30, sw - 60, sh - 60, RGBA8(30, 30, 45, 255));
    vita2d_pgf_draw_text(g_font, 45, 60, 0xFFFFDD88, 0.95f, "VibeBrowser — управление");

    const char *lines[] = {
        "Крестовина / Стик ............. скролл",
        "Select ....................... ввод URL",
        "R2 + Select .................. ввести URL и СКАЧАТЬ",
        "L / R ........................ назад / вперёд",
        "L2 / R2 (тачпад сзади) ....... размер шрифта",
        "Triangle ..................... список ссылок",
        "Square (в списке) ............ скачать выбранную ссылку",
        "Square ....................... перезагрузить",
        "L2 + Square .................. принудительный рефреш",
        "Circle ....................... эта справка",
        "Start ........................ выход",
        "",
        "Скачивание: Яндекс.Диск (disk.yandex.ru/d/... или /i/...)",
        "и прямые ссылки на файлы. Файлы идут в ux0:downloads/",
        "Лимит 3.5 ГБ. При совпадении имени — авто-нумерация.",
    };
    for (int i = 0; i < (int)(sizeof(lines) / sizeof(*lines)); i++)
        vita2d_pgf_draw_text(g_font, 50, 100 + i * 24, 0xFFE0E0E0, 0.65f, lines[i]);

    vita2d_pgf_draw_text(g_font, 50, sh - 45, 0xFF888888, 0.6f,
                         "Circle — закрыть");
}

int main(void) {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    sceSysmoduleLoadModule(SCE_SYSMODULE_IME);

    static char net_mem[128 * 1024];
    SceNetInitParam net_param;
    net_param.memory = net_mem;
    net_param.size = sizeof(net_mem);
    net_param.flags = 0;
    sceNetInit(&net_param);

    sceNetCtlInit();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    vita2d_init();
    vita2d_set_clear_color(RGBA8(18, 18, 26, 255));
    g_font = vita2d_load_default_pgf();

    ensure_dirs();
    load_url_from_disk(g_url, sizeof(g_url));
    hist_push(g_url);
    hist_push(g_url);
    g_hist_pos = g_hist_len - 1;
    load_page(g_url);

    SceCtrlData pad;
    int sw = 960;
    int sh = 544;

    for (;;) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        unsigned int btn = pad.buttons;
        unsigned int prs = btn & ~g_prev_btns;

        g_frame_counter++;
        load_images_for_viewport(g_scroll, sh);

        if (g_overlay == OV_NONE) {
            if (btn & SCE_CTRL_DOWN)  g_scroll += 14;
            if (btn & SCE_CTRL_UP)    g_scroll -= 14;
            if (btn & SCE_CTRL_LEFT)  g_scroll -= 120;
            if (btn & SCE_CTRL_RIGHT) g_scroll += 120;
            if (pad.ly > 180) g_scroll += ((pad.ly - 128) * 20) / 100;
            if (pad.ly <  76) g_scroll += ((pad.ly - 128) * 20) / 100;

            if (g_scroll < 0) g_scroll = 0;
            int max_scroll = g_content_height - (sh - 70);
            if (max_scroll < 0) max_scroll = 0;
            if (g_scroll > max_scroll) g_scroll = max_scroll;

            if (prs & SCE_CTRL_START) break;

            if (prs & SCE_CTRL_SQUARE) {
                if (btn & SCE_CTRL_L2) g_force_refresh = 1;
                int saved = g_scroll;
                load_page(g_url);
                g_scroll = saved;
            }
            if (prs & SCE_CTRL_CIRCLE) g_overlay = OV_HELP;
            if ((prs & SCE_CTRL_TRIANGLE) && g_link_count > 0) {
                g_overlay = OV_LINKS; g_ov_sel = 0; g_ov_scroll = 0;
            }
            if (prs & SCE_CTRL_LTRIGGER) navigate_history(-1);
            if (prs & SCE_CTRL_RTRIGGER) navigate_history(1);
            if (btn & SCE_CTRL_L2) { g_scale -= 0.03f; if (g_scale < 0.5f) g_scale = 0.5f; }
            if (btn & SCE_CTRL_R2) { g_scale += 0.03f; if (g_scale > 2.0f) g_scale = 2.0f; }

            if (prs & SCE_CTRL_SELECT) {
                int for_download = (btn & SCE_CTRL_R2) != 0;
                char nu[1024] = {0};
                if (for_download) snprintf(nu, sizeof(nu), "https://");
                else snprintf(nu, sizeof(nu), "%s", g_url);

                if (open_ime(nu, sizeof(nu)) == 0 && nu[0]) {
                    if (for_download) {
                        start_download_flow(nu);
                    } else {
                        if (!starts_ci(nu, "http://") && !starts_ci(nu, "https://")) {
                            char t[1030]; snprintf(t, sizeof(t), "http://%s", nu);
                            navigate(t, 1);
                        } else {
                            navigate(nu, 1);
                        }
                    }
                }
                sceCtrlPeekBufferPositive(0, &pad, 1);
                g_prev_btns = pad.buttons;
                continue;
            }
        } else if (g_overlay == OV_LINKS) {
            if (prs & (SCE_CTRL_CIRCLE | SCE_CTRL_TRIANGLE)) g_overlay = OV_NONE;
            if (prs & SCE_CTRL_DOWN) { if (g_ov_sel < g_link_count - 1) g_ov_sel++; }
            if (prs & SCE_CTRL_UP)   { if (g_ov_sel > 0) g_ov_sel--; }
            if (prs & SCE_CTRL_LTRIGGER) { g_ov_sel -= 10; if (g_ov_sel < 0) g_ov_sel = 0; }
            if (prs & SCE_CTRL_RTRIGGER) { g_ov_sel += 10; if (g_ov_sel >= g_link_count) g_ov_sel = g_link_count - 1; }
            if (prs & SCE_CTRL_CROSS) {
                char *u = strdup(g_links[g_ov_sel].url);
                g_overlay = OV_NONE;
                navigate(u, 1);
                free(u);
            }
            if (prs & SCE_CTRL_SQUARE) {
                char *u = strdup(g_links[g_ov_sel].url);
                g_overlay = OV_NONE;
                start_download_flow(u);
                free(u);
            }
        } else if (g_overlay == OV_HELP) {
            if (prs & (SCE_CTRL_CIRCLE | SCE_CTRL_START)) g_overlay = OV_NONE;
        }

        g_prev_btns = btn;

        vita2d_start_drawing();
        vita2d_clear_screen();
        draw_bar(g_url, sw, sh);
        render_blocks(g_scroll, g_scale, sw, sh);
        if (g_overlay == OV_LINKS) draw_links_overlay(sw, sh);
        if (g_overlay == OV_HELP)  draw_help_overlay(sw, sh);
        vita2d_end_drawing();
        vita2d_swap_buffers();
    }

    free_blocks();
    free_links();
    for (int i = 0; i < g_hist_len; i++) free(g_hist[i]);
    vita2d_free_pgf(g_font);
    vita2d_fini();
    curl_global_cleanup();
    sceNetCtlTerm();
    sceNetTerm();
    sceKernelExitProcess(0);
    return 0;
}
