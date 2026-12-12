// File manager over esp_http_server for the whole card (the stock fileman.html features: list, upload with
// overwrite or a new name, download, new folder, rename, move, delete folders with their content).
//
// esp_http_server runs every handler in one task, so requests are serialised.
// That lets us share static buffers and one temp-file name without locks.
#include "file_server.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "path_util.h"
#include "sd_card.h"
#include "wifi_net.h"

static const char *TAG = "fs_http";

#define IO_BUF_SIZE      (32 * 1024)
#define BUF_INTERNAL_SPARE (24 * 1024)  // internal RAM to leave beside an internal I/O buffer, else PSRAM
#define FS_PATH_MAX      (sizeof(FS_ROOT) + 512)
#define WEB_PATH_MAX     512
#define QUERY_MAX        2048           // keep == CONFIG_HTTPD_MAX_URI_LEN
#define FREE_MARGIN      (256 * 1024)   // keep some room for FAT/directory growth
#define RECV_TIMEOUT_MAX 5              // consecutive 10 s socket timeouts before we give up
#define DRAIN_MAX        (256 * 1024)   // body bytes read and dropped after an early reject
#define SLOW_AFTER_US    (30 * 1000000LL)
#define SLOW_MIN_BPS     (4 * 1024)     // abort uploads slower than this after SLOW_AFTER_US
#define TMP_NAME         PATH_TMP_PREFIX "up.tmp"
#define BAK_PREFIX       PATH_TMP_PREFIX "o-"   // ".wt-o-<name>": old file during overwrite
#define QUAR_PREFIX      PATH_TMP_PREFIX "x-"   // ".wt-x-<n>": possibly cross-linked, never deleted
#define MAX_DEPTH        8                      // folder levels below the root for new folders and uploads
#define RM_DEPTH         16                     // folder levels a delete goes down
#define DRAIN_DEADLINE_US (5 * 1000000LL)
#define CSRF_HEADER      "X-WT"

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static httpd_handle_t s_server;
static volatile int64_t s_last_activity_us;
static char *s_buf;   // IO_BUF_SIZE, internal DMA-capable RAM when there is room (SD DMAs from it), else PSRAM
// Request-scoped scratch, safe because the httpd task runs one handler at a time.
static char s_query[QUERY_MAX];
static char s_raw[WEB_PATH_MAX * 3];
static char s_web[WEB_PATH_MAX];
static char s_walk[FS_PATH_MAX];   // boot-time tree walk
static char s_orig[FS_PATH_MAX];
static char s_self[FS_PATH_MAX];
static char s_target[FS_PATH_MAX];   // these are never live across a recursive call

// ---------------------------------------------------------------- helpers

static esp_err_t send_err(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static bool load_query(httpd_req_t *req)
{
    const size_t qlen = httpd_req_get_url_query_len(req);
    return qlen > 0 && qlen < sizeof(s_query) && httpd_req_get_url_query_str(req, s_query, sizeof(s_query)) == ESP_OK;
}

// /wifi.txt holds a Wi-Fi password in plain text, and the page may be served to a whole home network
// (Transfer > Wi-Fi) without a login: it is not listed, read, written, moved or deleted over the web.
#define PRIVATE_NAME "wifi.txt"
static bool is_private(const char *fs)
{
    return strcasecmp(fs, FS_ROOT "/" PRIVATE_NAME) == 0;
}

// Fetch query key `key`, URL-decode it once, map it under FS_ROOT. False for a private file.
static bool get_fs_param(httpd_req_t *req, const char *key, char *fs, size_t fs_len, bool *is_root)
{
    if (!load_query(req) || httpd_query_key_value(s_query, key, s_raw, sizeof(s_raw)) != ESP_OK) {
        return false;
    }
    if (!path_url_decode(s_raw, s_web, sizeof(s_web))) {
        return false;
    }
    return path_web_to_fs(FS_ROOT, s_web, fs, fs_len, is_root) && !is_private(fs);
}

static bool get_path_param(httpd_req_t *req, char *fs, size_t fs_len, bool *is_root)
{
    return get_fs_param(req, "path", fs, fs_len, is_root);
}

static bool query_flag(httpd_req_t *req, const char *key)
{
    char val[8];
    return load_query(req) && httpd_query_key_value(s_query, key, val, sizeof(val)) == ESP_OK && strcmp(val, "1") == 0;
}

// DNS-rebinding guard (Host must be our IP) and, for state-changing requests,
// a CSRF guard: a custom header forces a CORS preflight that we never approve.
int64_t file_server_last_activity_us(void)
{
    return s_last_activity_us;
}

// Captive portal (hotspot only): a phone checks for Internet by fetching a page of its maker
// (connectivitycheck.gstatic.com/generate_204, captive.apple.com/hotspot-detect.html, www.msftconnecttest.com/
// connecttest.txt, ...). The hotspot's DNS sends every name here; this answer tells the phone to open the file
// page. It never reads or writes the card, and it does not count as use (the idle off still comes).
static esp_err_t send_portal(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "http://192.168.4.1/");
}

static esp_err_t h_not_found(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    if (wifi_net_hotspot_on() && (req->method == HTTP_GET || req->method == HTTP_HEAD)) {
        return send_portal(req);
    }
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
}

// The Host must name this device (against DNS rebinding): another name gets the captive portal answer for a
// GET on the hotspot, else 403. Mutating requests also need the CSRF header.
static bool guard(httpd_req_t *req, bool mutating)
{
    char host[64];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || !wifi_net_host_allowed(host)) {
        if (!mutating && wifi_net_hotspot_on() && req->method == HTTP_GET) {
            send_portal(req);
        } else {
            send_err(req, "403 Forbidden", "bad Host");
        }
        return false;
    }
    s_last_activity_us = esp_timer_get_time();
    if (mutating) {
        char v[4];
        if (httpd_req_get_hdr_value_str(req, CSRF_HEADER, v, sizeof(v)) != ESP_OK || strcmp(v, "1") != 0) {
            send_err(req, "403 Forbidden", "missing " CSRF_HEADER ": 1 header");
            return false;
        }
    }
    return true;
}

static bool require_sd(httpd_req_t *req)
{
    if (!sd_card_is_mounted()) {
        send_err(req, "503 Service Unavailable", "SD card not mounted");
        return false;
    }
    return true;
}

// Read and drop up to DRAIN_MAX bytes of the remaining body, so closing the socket
// does not RST away the error reply we just sent (small and medium uploads).
static void drain_body(httpd_req_t *req, size_t remaining)
{
    size_t left = remaining < DRAIN_MAX ? remaining : DRAIN_MAX;
    const int64_t deadline = esp_timer_get_time() + DRAIN_DEADLINE_US;   // a trickler cannot hold us
    while (left && esp_timer_get_time() < deadline) {
        const int r = httpd_req_recv(req, s_buf, left < IO_BUF_SIZE ? left : IO_BUF_SIZE);
        if (r <= 0) break;
        left -= (size_t)r;
    }
}

// Reply, drain a bit, then close the connection (returning ESP_FAIL skips httpd's purge).
static esp_err_t reject_upload(httpd_req_t *req, size_t remaining, const char *status, const char *msg)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    send_err(req, status, msg);
    drain_body(req, remaining);
    return ESP_FAIL;
}

// Append s to a chunked JSON response, escaping for a JSON string body.
static esp_err_t json_str(httpd_req_t *req, const char *s)
{
    char tmp[64];
    size_t n = 0;
    tmp[n++] = '"';
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (n > sizeof(tmp) - 8) {
            if (httpd_resp_send_chunk(req, tmp, n) != ESP_OK) return ESP_FAIL;
            n = 0;
        }
        if (*p == '"' || *p == '\\') {
            tmp[n++] = '\\';
            tmp[n++] = (char)*p;
        } else if (*p < 0x20) {
            n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "\\u%04x", *p);
        } else {
            tmp[n++] = (char)*p;
        }
    }
    tmp[n++] = '"';
    return httpd_resp_send_chunk(req, tmp, n);
}

static void log_heap(const char *when)
{
    ESP_LOGI(TAG, "heap %s: internal free %u (min %u), psram free %u", when,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// Number of path components below FS_ROOT ("/sdcard/books/a/b" -> 2).
static int depth_of(const char *fs)
{
    int d = 0;
    for (const char *p = fs + strlen(FS_ROOT); *p; ++p) {
        if (*p == '/') d++;
    }
    return d;
}

// Split "/sdcard/books/a/b.epub" into dir "/sdcard/books/a" and name "b.epub".
static bool split_path(const char *fs, char *dir, size_t dir_len, const char **name)
{
    const char *slash = strrchr(fs, '/');
    if (!slash) return false;
    const size_t n = (size_t)(slash - fs);
    if (n + 1 > dir_len) return false;
    memcpy(dir, fs, n);
    dir[n] = '\0';
    *name = slash + 1;
    return true;
}

static void recover_here(const char *dir);

// mkdir -p below the root: every missing folder of `dir` (a path under FS_ROOT), within MAX_DEPTH.
static bool make_dirs(const char *dir)
{
    char part[FS_PATH_MAX];
    const size_t n = strlen(dir);
    if (n >= sizeof(part)) return false;
    memcpy(part, dir, n + 1);
    for (char *p = part + strlen(FS_ROOT) + 1; ; ++p) {
        if (*p == '/' || *p == '\0') {
            const char end = *p;
            *p = '\0';
            struct stat st;
            if (stat(part, &st) != 0) {
                if (mkdir(part, 0775) != 0) return false;
                ESP_LOGI(TAG, "mkdir %s", part);
            } else if (!S_ISDIR(st.st_mode)) {
                return false;
            }
            if (end == '\0') break;
            *p = '/';
        }
    }
    return true;
}

// ---------------------------------------------------------------- handlers

static esp_err_t h_index(httpd_req_t *req)
{
    if (!guard(req, false)) return ESP_OK;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start);
}

static esp_err_t h_info(httpd_req_t *req)
{
    if (!guard(req, false) || !require_sd(req)) return ESP_OK;
    uint64_t total = 0, free_b = 0;
    if (!sd_card_space(&total, &free_b)) {
        return send_err(req, "500 Internal Server Error", "cannot read card size");
    }
    char body[96];
    snprintf(body, sizeof(body), "{\"total\":%llu,\"free\":%llu,\"margin\":%u}", (unsigned long long)total,
             (unsigned long long)free_b, (unsigned)FREE_MARGIN);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t h_list(httpd_req_t *req)
{
    if (!guard(req, false) || !require_sd(req)) return ESP_OK;
    char dir_path[FS_PATH_MAX];
    bool is_root = false;
    if (!get_path_param(req, dir_path, sizeof(dir_path), &is_root)) {
        return send_err(req, "400 Bad Request", "bad path");
    }
    recover_here(dir_path);
    DIR *d = opendir(dir_path);
    if (!d) {
        return send_err(req, "404 Not Found", "no such folder");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send_chunk(req, "[", 1);
    bool first = true;
    char full[FS_PATH_MAX];
    struct dirent *ent;
    while (err == ESP_OK && (ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 || path_is_hidden_name(ent->d_name)) {
            continue;
        }
        if ((size_t)snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= sizeof(full) || is_private(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0) {
            continue;
        }
        const bool is_dir = S_ISDIR(st.st_mode);
        if (!first) err = httpd_resp_send_chunk(req, ",", 1);
        first = false;
        if (err == ESP_OK) err = httpd_resp_send_chunk(req, "{\"name\":", HTTPD_RESP_USE_STRLEN);
        if (err == ESP_OK) err = json_str(req, ent->d_name);
        if (err == ESP_OK) {
            char tail[64];
            snprintf(tail, sizeof(tail), ",\"dir\":%s,\"size\":%lld}", is_dir ? "true" : "false",
                     is_dir ? 0LL : (long long)st.st_size);
            err = httpd_resp_send_chunk(req, tail, HTTPD_RESP_USE_STRLEN);
        }
    }
    closedir(d);
    if (err != ESP_OK) {
        return ESP_FAIL;   // client went away; httpd closes the socket
    }
    httpd_resp_send_chunk(req, "]", 1);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// Content-Disposition with an ASCII fallback and RFC 5987 UTF-8 name.
static void make_disposition(const char *name, char *out, size_t out_len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = (size_t)snprintf(out, out_len, "attachment; filename=\"");
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 2 < out_len; ++p) {
        out[o++] = (*p < 0x80) ? (char)*p : '_';   // quotes/control chars already rejected
    }
    o += (size_t)snprintf(out + o, o < out_len ? out_len - o : 0, "\"; filename*=UTF-8''");
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 4 < out_len; ++p) {
        const bool plain = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                           *p == '.' || *p == '-' || *p == '_';
        if (plain) {
            out[o++] = (char)*p;
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o < out_len ? o : out_len - 1] = '\0';
}

static esp_err_t h_download(httpd_req_t *req)
{
    if (!guard(req, false) || !require_sd(req)) return ESP_OK;
    char path[FS_PATH_MAX];
    bool is_root = false;
    if (!get_path_param(req, path, sizeof(path), &is_root) || is_root) {
        return send_err(req, "400 Bad Request", "bad path");
    }
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
        return send_err(req, "404 Not Found", "no such file");
    }
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return send_err(req, "500 Internal Server Error", "open failed");
    }
    const char *name = strrchr(path, '/') + 1;
    char disp[1100];   // 255-byte name: 255 fallback + 3*255 encoded + fixed text
    make_disposition(name, disp, sizeof(disp));
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);

    const int64_t t0 = esp_timer_get_time();
    long long sent = 0;
    esp_err_t err = ESP_OK;
    for (;;) {
        const ssize_t n = read(fd, s_buf, IO_BUF_SIZE);
        if (n < 0) {
            ESP_LOGE(TAG, "read %s: errno %d", path, errno);
            err = ESP_FAIL;
            break;
        }
        if (n == 0) break;
        if (httpd_resp_send_chunk(req, s_buf, (size_t)n) != ESP_OK) {
            ESP_LOGW(TAG, "download aborted by client after %lld bytes", sent);
            err = ESP_FAIL;
            break;
        }
        sent += n;
        s_last_activity_us = esp_timer_get_time();
    }
    close(fd);
    if (err != ESP_OK) {
        return ESP_FAIL;   // headers already sent: just drop the connection
    }
    const int64_t us = esp_timer_get_time() - t0;
    ESP_LOGI(TAG, "download %s: %lld bytes in %lld ms (%lld KB/s)", name, sent, us / 1000,
             us > 0 ? (sent * 1000000LL / us) / 1024 : 0);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// PUT /up?path=/dir/name.epub[&overwrite=1], raw body = file content.
static esp_err_t h_upload(httpd_req_t *req)
{
    const size_t total = req->content_len;   // httpd rejects > SIZE_MAX with 413; chunked unsupported
    if (!guard(req, true)) {
        drain_body(req, total);
        return ESP_FAIL;
    }
    if (!sd_card_is_mounted()) {
        return reject_upload(req, total, "503 Service Unavailable", "SD card not mounted");
    }
    char path[FS_PATH_MAX];
    char dir[FS_PATH_MAX];
    char tmp[FS_PATH_MAX];
    char bak[FS_PATH_MAX];
    const char *name = NULL;
    bool is_root = false;
    if (!get_path_param(req, path, sizeof(path), &is_root) || is_root || !split_path(path, dir, sizeof(dir), &name)) {
        return reject_upload(req, total, "400 Bad Request", "bad path");
    }
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s/" TMP_NAME, dir) >= sizeof(tmp)) {
        return reject_upload(req, total, "400 Bad Request", "path too long");
    }
    if (depth_of(path) > MAX_DEPTH + 1) {
        return reject_upload(req, total, "400 Bad Request", "folders nested too deep");
    }
    if (total == 0) {
        return reject_upload(req, 0, "411 Length Required", "Content-Length required (empty files not allowed)");
    }

    struct stat st;
    if (stat(dir, &st) != 0 && query_flag(req, "mkdirs") && !make_dirs(dir)) {
        return reject_upload(req, total, "500 Internal Server Error", "cannot create the folder");
    }
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return reject_upload(req, total, "404 Not Found", "folder does not exist");
    }
    recover_here(dir); // a temp or backup left there by a cut power is settled before a new upload
    const bool overwrite = query_flag(req, "overwrite");
    const bool exists = stat(path, &st) == 0;
    if (exists) {
        if (S_ISDIR(st.st_mode)) {
            return reject_upload(req, total, "409 Conflict", "a folder with that name exists");
        }
        if (!overwrite) {
            return reject_upload(req, total, "409 Conflict", "file exists (add &overwrite=1)");
        }
        // The backup name must itself be a valid FAT long name.
        if (strlen(name) + strlen(BAK_PREFIX) > 255 ||
            (size_t)snprintf(bak, sizeof(bak), "%s/" BAK_PREFIX "%s", dir, name) >= sizeof(bak)) {
            return reject_upload(req, total, "409 Conflict", "name too long to overwrite; delete it first");
        }
    }
    uint64_t card_total = 0, card_free = 0;
    if (!sd_card_space(&card_total, &card_free)) {
        return reject_upload(req, total, "500 Internal Server Error", "cannot read free space");
    }
    if ((uint64_t)total + FREE_MARGIN > card_free) {
        ESP_LOGW(TAG, "upload %u bytes rejected: only %llu free", (unsigned)total, (unsigned long long)card_free);
        return reject_upload(req, total, "507 Insufficient Storage", "not enough free space on SD card");
    }

    log_heap("before upload");
    // O_TRUNC: a stale temp from a crash or power loss is simply overwritten.
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s: errno %d", tmp, errno);
        return reject_upload(req, total, "500 Internal Server Error", "cannot create temp file");
    }

    const int64_t t0 = esp_timer_get_time();
    int64_t t_log = t0;
    size_t got = 0;
    int timeouts = 0;
    const char *fail_status = NULL;
    const char *fail_msg = NULL;
    while (got < total) {
        const size_t want = (total - got) < IO_BUF_SIZE ? (total - got) : IO_BUF_SIZE;
        // Fill the whole buffer before writing: fewer, larger SD writes.
        size_t fill = 0;
        while (fill < want) {
            // Rate check per recv, not per buffer: one byte every 9 s must not hold the task.
            const int64_t el = esp_timer_get_time() - t0;
            if (el > SLOW_AFTER_US && (int64_t)(got + fill) * 1000000LL / el < SLOW_MIN_BPS) {
                fail_status = "408 Request Timeout";
                fail_msg = "upload too slow";
                break;
            }
            const int r = httpd_req_recv(req, s_buf + fill, want - fill);
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts > RECV_TIMEOUT_MAX) break;
                continue;
            }
            if (r <= 0) {
                break;
            }
            timeouts = 0;
            fill += (size_t)r;
            s_last_activity_us = esp_timer_get_time();
        }
        if (fail_msg) break;
        if (fill < want) {
            fail_msg = "connection lost";   // no reply possible
            break;
        }
        size_t off = 0;
        while (off < fill) {
            const ssize_t w = write(fd, s_buf + off, fill - off);
            if (w <= 0) {
                const int e = errno;
                ESP_LOGE(TAG, "write failed at %u: errno %d", (unsigned)(got + off), e);
                fail_status = (e == ENOSPC) ? "507 Insufficient Storage" : "500 Internal Server Error";
                fail_msg = (e == ENOSPC) ? "SD card full" : "SD write error";
                break;
            }
            off += (size_t)w;
        }
        if (fail_msg) break;
        got += fill;
        const int64_t now = esp_timer_get_time();
        if (now - t_log > 2000000) {
            t_log = now;
            ESP_LOGI(TAG, "upload %u/%u bytes (%u%%), %lld KB/s", (unsigned)got, (unsigned)total,
                     (unsigned)((uint64_t)got * 100 / total), ((long long)got * 1000000LL / (now - t0)) / 1024);
        }
    }
    // Total silence is bounded by RECV_TIMEOUT_MAX x recv_wait_timeout; trickling by SLOW_MIN_BPS.

    if (!fail_msg && fsync(fd) != 0) {
        fail_status = (errno == ENOSPC) ? "507 Insufficient Storage" : "500 Internal Server Error";
        fail_msg = "SD flush failed";
    }
    if (close(fd) != 0 && !fail_msg) {
        fail_status = "500 Internal Server Error";
        fail_msg = "SD close failed";
    }
    if (!fail_msg) {
        // FAT rename() does not replace. Keep the old file as ".wt-o-<name>" until the
        // new one is in place, so no failure (or power cut) loses both copies.
        // A bak left by an earlier failed unlink would block rename(); path exists, so it is stale.
        if (exists && stat(bak, &st) == 0 && unlink(bak) != 0) {
            fail_status = "500 Internal Server Error";
            fail_msg = "stale backup cannot be removed";
        } else if (exists && rename(path, bak) != 0) {
            fail_status = "500 Internal Server Error";
            fail_msg = "cannot move old file aside";
        } else if (rename(tmp, path) != 0) {
            ESP_LOGE(TAG, "rename %s -> %s: errno %d", tmp, path, errno);
            if (exists && rename(bak, path) != 0) {
                ESP_LOGE(TAG, "restore of %s failed; old copy left as %s", path, bak);
            }
            fail_status = "500 Internal Server Error";
            fail_msg = "rename failed";
        } else if (exists && unlink(bak) != 0) {
            ESP_LOGW(TAG, "could not remove %s (cleaned at next boot)", bak);
        }
    }
    if (fail_msg) {
        unlink(tmp);   // the old file (if any) is still at path or bak at this point
        ESP_LOGW(TAG, "upload %s aborted: %s (%u/%u bytes)", path, fail_msg, (unsigned)got, (unsigned)total);
        log_heap("after failed upload");
        if (fail_status) {
            return reject_upload(req, total - got, fail_status, fail_msg);
        }
        return ESP_FAIL;   // socket is gone; httpd closes it
    }

    const int64_t us = esp_timer_get_time() - t0;
    ESP_LOGI(TAG, "upload %s OK: %u bytes in %lld ms = %lld KB/s", path, (unsigned)total, us / 1000,
             us > 0 ? ((long long)total * 1000000LL / us) / 1024 : 0);
    log_heap("after upload");
    return send_ok(req);
}

static esp_err_t h_mkdir(httpd_req_t *req)
{
    if (!guard(req, true) || !require_sd(req)) return ESP_OK;
    char path[FS_PATH_MAX];
    bool is_root = false;
    if (!get_path_param(req, path, sizeof(path), &is_root) || is_root) {
        return send_err(req, "400 Bad Request", "bad path");
    }
    if (depth_of(path) > MAX_DEPTH) {
        return send_err(req, "400 Bad Request", "folders nested too deep");
    }
    if (mkdir(path, 0775) != 0) {
        if (errno == EEXIST) return send_err(req, "409 Conflict", "already exists");
        if (errno == ENOENT) return send_err(req, "404 Not Found", "parent folder does not exist");
        if (errno == ENOSPC) return send_err(req, "507 Insufficient Storage", "SD card full");
        return send_err(req, "500 Internal Server Error", "mkdir failed");
    }
    ESP_LOGI(TAG, "mkdir %s", path);
    return send_ok(req);
}

// Delete the tree in s_walk (its first len bytes name it). Returns how many entries were left: quarantined
// ".wt-x-*" files (maybe cross-linked, see below), anything deeper than RM_DEPTH, and failures.
static int rm_tree(size_t len, int depth)
{
    s_walk[len] = '\0';
    if (depth > RM_DEPTH) return 1;
    DIR *d = opendir(s_walk);
    if (!d) return 1;
    int left = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        const size_t n = strlen(ent->d_name);
        if (len + 1 + n + 1 > sizeof(s_walk)) {
            left++;
            continue;
        }
        s_walk[len] = '/';
        memcpy(s_walk + len + 1, ent->d_name, n + 1);
        if (strncasecmp(ent->d_name, QUAR_PREFIX, strlen(QUAR_PREFIX)) == 0) {
            left++;
        } else if (ent->d_type == DT_DIR) {
            left += rm_tree(len + 1 + n, depth + 1);
        } else if (unlink(s_walk) != 0) {
            left++;
        }
        s_walk[len] = '\0';
        s_last_activity_us = esp_timer_get_time();
    }
    closedir(d);
    if (rmdir(s_walk) != 0) left++;
    return left;
}

static esp_err_t h_delete(httpd_req_t *req)
{
    if (!guard(req, true) || !require_sd(req)) return ESP_OK;
    char path[FS_PATH_MAX];
    bool is_root = false;
    if (!get_path_param(req, path, sizeof(path), &is_root) || is_root) {
        return send_err(req, "400 Bad Request", "bad path (root cannot be deleted)");
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        return send_err(req, "404 Not Found", "not found");
    }
    if (S_ISDIR(st.st_mode)) {
        memcpy(s_walk, path, strlen(path) + 1);
        const int left = rm_tree(strlen(path), 0);
        if (left > 0) {
            ESP_LOGW(TAG, "delete %s: %d entries left", path, left);
            return send_err(req, "500 Internal Server Error", "some items could not be deleted");
        }
    } else if (unlink(path) != 0) {
        return send_err(req, "500 Internal Server Error", "delete failed");
    }
    ESP_LOGI(TAG, "deleted %s", path);
    return send_ok(req);
}

// GET /api/stat?path=: is the name taken (upload conflicts, a free name for "keep both").
static esp_err_t h_stat(httpd_req_t *req)
{
    if (!guard(req, false) || !require_sd(req)) return ESP_OK;
    char path[FS_PATH_MAX];
    bool is_root = false;
    if (!get_path_param(req, path, sizeof(path), &is_root)) {
        return send_err(req, "400 Bad Request", "bad path");
    }
    struct stat st;
    char body[96];
    if (stat(path, &st) != 0) {
        snprintf(body, sizeof(body), "{\"exists\":false}");
    } else {
        snprintf(body, sizeof(body), "{\"exists\":true,\"dir\":%s,\"size\":%lld}", S_ISDIR(st.st_mode) ? "true" : "false",
                 S_ISDIR(st.st_mode) ? 0LL : (long long)st.st_size);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

// POST /api/mv?from=&to=: rename in place, or move into another folder (to = the full new path).
static esp_err_t h_move(httpd_req_t *req)
{
    if (!guard(req, true) || !require_sd(req)) return ESP_OK;
    char from[FS_PATH_MAX], to[FS_PATH_MAX], dir[FS_PATH_MAX];
    const char *name = NULL;
    bool from_root = false, to_root = false;
    if (!get_fs_param(req, "from", from, sizeof(from), &from_root) || from_root ||
            !get_fs_param(req, "to", to, sizeof(to), &to_root) || to_root || !split_path(to, dir, sizeof(dir), &name)) {
        return send_err(req, "400 Bad Request", "bad path");
    }
    struct stat st;
    if (stat(from, &st) != 0) {
        return send_err(req, "404 Not Found", "not found");
    }
    const bool is_dir = S_ISDIR(st.st_mode);
    const size_t from_len = strlen(from);
    if (is_dir && strncasecmp(to, from, from_len) == 0 && (to[from_len] == '/' || to[from_len] == '\0') &&
            strcasecmp(to, from) != 0) {
        return send_err(req, "400 Bad Request", "cannot move a folder into itself");
    }
    if (strcmp(to, from) == 0) {
        return send_ok(req);
    }
    // FAT names ignore case: only a case change of the same entry may hit an "existing" name.
    if (stat(to, &st) == 0 && strcasecmp(to, from) != 0) {
        return send_err(req, "409 Conflict", "an item with that name exists");
    }
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return send_err(req, "404 Not Found", "folder does not exist");
    }
    if (depth_of(to) > MAX_DEPTH + 1) {
        return send_err(req, "400 Bad Request", "folders nested too deep");
    }
    if (rename(from, to) != 0) {
        ESP_LOGE(TAG, "rename %s -> %s: errno %d", from, to, errno);
        return send_err(req, "500 Internal Server Error", "rename failed");
    }
    ESP_LOGI(TAG, "moved %s -> %s", from, to);
    return send_ok(req);
}

// ---------------------------------------------------------------- boot recovery

// A power cut inside FatFs f_rename() can leave the new and old directory entries
// both pointing at the same clusters (ff.c warns about this). Unlinking either one
// would then free a live file's data. So before deleting a leftover, look for a
// visible sibling with the same size and mtime (rename copies the entry as is);
// if there is one, move the leftover to ".wt-x-<n>" and never delete it.
static bool has_twin(size_t len, const char *self, const struct stat *ref)
{
    s_walk[len] = '\0';
    DIR *d = opendir(s_walk);
    if (!d) return true;   // unsure: be safe
    bool twin = false;
    struct dirent *ent;
    while (!twin && (ent = readdir(d)) != NULL) {
        if (ent->d_type == DT_DIR || path_is_hidden_name(ent->d_name) || strcmp(ent->d_name, self) == 0) continue;
        struct stat st;
        if ((size_t)snprintf(s_orig, sizeof(s_orig), "%s/%s", s_walk, ent->d_name) < sizeof(s_orig) &&
            stat(s_orig, &st) == 0 && st.st_size == ref->st_size && st.st_mtime == ref->st_mtime) {
            twin = true;
        }
    }
    closedir(d);
    return twin;
}

// s_walk = "<dir>/<leftover>", len = length of "<dir>". Delete it unless it may share clusters.
static void drop_leftover(size_t len, const char *name)
{
    static unsigned s_quar_n;
    struct stat st;
    char *self = s_self;
    snprintf(self, sizeof(s_self), "%s", s_walk);
    if (stat(self, &st) != 0) return;
    if (!has_twin(len, name, &st)) {
        ESP_LOGW(TAG, "removing leftover %s", self);
        unlink(self);
        return;
    }
    for (int tries = 0; tries < 100; ++tries) {
        snprintf(s_orig, sizeof(s_orig), "%.*s/" QUAR_PREFIX "%u", (int)len, self, s_quar_n++);
        struct stat q;
        if (stat(s_orig, &q) != 0) {
            ESP_LOGE(TAG, "%s may be cross-linked with a sibling; kept as %s (run chkdsk on a PC)", self, s_orig);
            rename(self, s_orig);
            return;
        }
    }
}

// Walk the tree in s_walk (one shared buffer, small frames). Overwrite does:
//   A rename(name -> .wt-o-name)  B rename(.wt-up.tmp -> name)  C unlink(.wt-o-name)
// Cut after A: bak + tmp, no name -> restore bak. Cut after B: bak + name -> drop bak.
// A bak without tmp and without name is stale (C failed, user deleted name) -> drop it.
static void recover_dir(size_t len, int depth)
{
    if (depth > MAX_DEPTH) return;   // each level keeps one DIR open
    struct stat st;
    snprintf(s_orig, sizeof(s_orig), "%.*s/" TMP_NAME, (int)len, s_walk);
    const bool tmp_present = stat(s_orig, &st) == 0;
    s_walk[len] = '\0';
    DIR *d = opendir(s_walk);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        const size_t n = strlen(ent->d_name);
        if (len + 1 + n + 1 > sizeof(s_walk)) continue;
        s_walk[len] = '/';
        memcpy(s_walk + len + 1, ent->d_name, n + 1);
        if (ent->d_type == DT_DIR) {
            if (!path_is_hidden_name(ent->d_name)) recover_dir(len + 1 + n, depth + 1);
        } else if (strncasecmp(ent->d_name, BAK_PREFIX, strlen(BAK_PREFIX)) == 0) {
            snprintf(s_target, sizeof(s_target), "%.*s/%s", (int)len, s_walk, ent->d_name + strlen(BAK_PREFIX));
            if (tmp_present && stat(s_target, &st) != 0) {
                ESP_LOGW(TAG, "restoring %s", s_target);
                rename(s_walk, s_target);
            } else {
                drop_leftover(len, ent->d_name);
            }
        }
        s_walk[len] = '\0';
    }
    closedir(d);
    // Temp last, after any bak in this folder was restored.
    if (tmp_present) {
        snprintf(s_walk + len, sizeof(s_walk) - len, "/" TMP_NAME);
        drop_leftover(len, TMP_NAME);
        s_walk[len] = '\0';
    }
}

// Settle the leftovers of one folder (not its subfolders): run when a folder is listed or uploaded into, as
// the whole card is too big to walk at every start.
static void recover_here(const char *dir)
{
    const size_t len = strlen(dir);
    if (len + 1 > sizeof(s_walk)) return;
    memcpy(s_walk, dir, len + 1);
    recover_dir(len, MAX_DEPTH); // MAX_DEPTH: the subfolders are left alone
}

// ---------------------------------------------------------------- start

bool file_server_start(void)
{
    if (s_server) return true;
    s_last_activity_us = esp_timer_get_time();

    // The server task's 12 KB internal stack comes first, the 32 KB I/O buffer after it: with the buffer first,
    // low internal RAM left no room for the stack and the server failed (82 KB free before Wi-Fi).
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.stack_size = 12288;
    cfg.max_uri_handlers = 12;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;   // seconds per recv; RECV_TIMEOUT_MAX of these aborts an upload
    cfg.send_wait_timeout = 10;
    const esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s, internal free %u, largest %u", esp_err_to_name(err),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        s_server = NULL;
        return false;
    }

    // Internal DMA RAM lets the card DMA straight from the buffer; take it only when enough internal RAM is
    // left beside it, else PSRAM (the card driver then copies through its own small DMA buffer).
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= IO_BUF_SIZE + BUF_INTERNAL_SPARE) {
        s_buf = heap_caps_malloc(IO_BUF_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_CACHE_ALIGNED);
    }
    if (!s_buf) {
        ESP_LOGW(TAG, "I/O buffer in PSRAM: internal free %u, largest %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        s_buf = heap_caps_malloc(IO_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_CACHE_ALIGNED);
    }
    if (!s_buf) {
        ESP_LOGE(TAG, "no memory for I/O buffer");
        httpd_stop(s_server);
        s_server = NULL;
        return false;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_index},
        {.uri = "/api/info", .method = HTTP_GET, .handler = h_info},
        {.uri = "/api/list", .method = HTTP_GET, .handler = h_list},
        {.uri = "/dl", .method = HTTP_GET, .handler = h_download},
        {.uri = "/up", .method = HTTP_PUT, .handler = h_upload},
        {.uri = "/api/mkdir", .method = HTTP_POST, .handler = h_mkdir},
        {.uri = "/api/rm", .method = HTTP_POST, .handler = h_delete},
        {.uri = "/api/mv", .method = HTTP_POST, .handler = h_move},
        {.uri = "/api/stat", .method = HTTP_GET, .handler = h_stat},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        if (httpd_register_uri_handler(s_server, &routes[i]) != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed", routes[i].uri);
            httpd_stop(s_server);
            s_server = NULL;
            heap_caps_free(s_buf);
            s_buf = NULL;
            return false;
        }
    }
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, h_not_found);
    ESP_LOGI(TAG, "file server on port 80, root %s", FS_ROOT);
    return true;
}

// httpd_stop() waits for the running request, so the I/O buffer is free afterwards.
void file_server_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    heap_caps_free(s_buf);
    s_buf = NULL;
}
