#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>        /* gmtime_r(), strftime() for Last-Modified */
#include <unistd.h>      /* unlink(), rmdir() for the delete handlers */
#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_task_wdt.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_vfs_fat.h"
#include <dirent.h>
#include "users.h"

/* Public API of this component (used by current_image_handler below
 * and by main.c). Including our own header ensures the prototype is
 * in scope before we call any of these functions from inside this TU. */
#include "wifi_manager.h"

/* manager.html embedded at build time (see CMakeLists.txt). The header is
 * regenerated whenever components/wifi_manager/manager.html changes. */
#include "manager_html.embed.h"

/* favicon.png embedded at build time by embed_binary.py. The header is
 * regenerated whenever favicon.png in the project root changes. */
#include "favicon_png.embed.h"

/* Touch toggle plumbing. The web UI's "Touch" checkbox flips the
 * touch_bsp_set_enabled() flag; this TU owns the persistence to NVS so
 * the choice survives reboots. */
#include "touch_bsp.h"

/* Thumbnail helper for the web UI. Generates a 160-px PNG next to the
 * original so the album grid loads fast on slow SD cards. The actual
 * decode + resize + re-encode lives in thumb.c; we just call it after
 * the upload worker writes the full image. */
#include "thumb.h"

/* "Set display" signal owned by main.c via wifi_manager_consume_display_pending
 * / wifi_manager_get_pending_image. The upload worker writes the SD path
 * of the freshly-uploaded photo here and sets s_update_display_pending;
 * main.c's wifi_info_timer_cb polls that flag and calls show_photo() to
 * render the image on the panel. */
static char s_next_image[160];
static bool s_update_display_pending;
static uint32_t s_display_version = 0;
static portMUX_TYPE s_display_mux = portMUX_INITIALIZER_UNLOCKED;

static const char *TAG = "wifi_mgr";

// Storage keys for NVS
#define NVS_KEY_SSID "wifi_ssid"
#define NVS_KEY_PASS "wifi_pass"

/* NVS keys for the user-toggled options exposed in the web UI. They live
 * in the same "storage" namespace as the WiFi creds. */
#define NVS_KEY_TOUCH_ENABLED "touch_enabled"

static bool s_connected = false;

/* Cached SSID + IP for the WiFi-info screen and the /status endpoint.
 * Populated from WIFI_EVENT_STA_CONNECTED (SSID) and IP_EVENT_STA_GOT_IP
 * (IP). Reading esp_netif_get_ip_info() on demand (the previous approach)
 * can return 0.0.0.0 right after the IP_EVENT fires because lwIP hasn't
 * fully populated the netif yet - caching the value inside the IP event
 * handler side-steps that race entirely. */
static char s_ssid[33] = {0};
static char s_ip[16] = "0.0.0.0";

/* Resolve the IP address that should be displayed right now, taking
 * the wifi mode into account:
 *   - APSTA / AP   : 192.168.4.1 (the DHCP server default; never
 *                    observed via IP_EVENT_STA_GOT_IP)
 *   - STA (cached) : the address from the last IP_EVENT_STA_GOT_IP
 *   - STA (not yet): "0.0.0.0" (which is also the initial state)
 * Used by both /status and the wifi_manager_get_ip() public getter so
 * they always agree on what the panel should show. */
static void resolve_display_ip(char *out, size_t out_len)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP) {
        snprintf(out, out_len, "192.168.4.1");
    } else {
        strlcpy(out, s_ip, out_len);
    }
}

/* Set when the SSID changes (initial connect OR a different network).
 * main.c polls it from the LVGL timer task and shows the wifi-info
 * screen on a rising edge. Volatile so the LVGL task sees fresh writes
 * from the wifi event task without a memory barrier. */
static volatile bool s_ssid_changed = false;
static char s_last_ssid[33] = {0};

/* Forward declarations for the STA -> AP fallback machinery; full
 * definitions live below event_handler. */
static void sta_connect_fallback_to_ap_after(uint64_t us);
static void cancel_sta_fallback(void);

/* Definitions in their own block further down. */
typedef struct {
    char    path[160];
    uint8_t *data;
    size_t   len;
} upload_job_t;
static QueueHandle_t s_upload_queue;
static void upload_worker_task(void *arg);

/* Captured by start_webserver() so mkdir_handler can add a route for a
 * freshly-created folder without a reboot. */
static httpd_handle_t s_httpd;
static void register_one_album_route(httpd_handle_t server, const char *folder);
static void unregister_one_album_route(httpd_handle_t server, const char *folder);
static esp_err_t delete_image_handler(httpd_req_t *req);
static esp_err_t delete_folder_handler(httpd_req_t *req);

/* Auth gate for protected endpoints. Returns ESP_OK if the request's
 * session cookie has access level >= `required`; otherwise sends a
 * 401 (no cookie / bad cookie) or 403 (cookie present but level too
 * low) and returns the error. Handler should propagate the return
 * value. The auth check is O(sessions) which is tiny (≤32 sessions)
 * and doesn't touch the SD card or any heavy resources.
 *
 * Levels (see users.h):
 *   ACCESS_WEARER  - browse-only (default for unauthenticated)
 *   ACCESS_USER    - can push to panel via /set_display
 *   ACCESS_ADMIN   - upload, delete, wifi management, user management */
static esp_err_t check_auth_level(httpd_req_t *req, access_level_t required,
                                  access_level_t *out_level)
{
    access_level_t have = ACCESS_WEARER;
    if (!users_get_session(req, &have, NULL, 0)) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED,
                                   "login required");
    }
    if (out_level) *out_level = have;
    if (have >= required) return ESP_OK;
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                               "insufficient privileges");
}

static esp_err_t check_auth(httpd_req_t *req, access_level_t required)
{
    return check_auth_level(req, required, NULL);
}

/* Album listing cache. Built once at boot (after SD mount, before
 * any station can connect) and refreshed whenever the contents of
 * an album change (mkdir, upload, delete_image, delete_folder).
 * The projects_handler serves the cached JSON straight from RAM
 * with no FATFS calls, which avoids the v6.0.2 softAP panic that
 * triggers when opendir/readdir runs on the httpd worker task.
 *
 * The cache is a small array of {folder, json} entries with a
 * fixed maximum; the firmware typically has 3-5 albums so 16 is
 * plenty. Lookup is O(n) linear, fine at this scale. */
#define ALBUM_CACHE_MAX 16
typedef struct {
    char     folder[32];
    char    *json;  /* heap-allocated, owned by the cache */
} album_cache_entry_t;
static album_cache_entry_t s_album_cache[ALBUM_CACHE_MAX];
static int s_album_cache_count = 0;
static SemaphoreHandle_t s_album_cache_mutex = NULL;

static void album_cache_clear_locked(void);
char *album_cache_lookup(const char *folder);
static char *album_cache_list_albums_json(void);
void wifi_manager_refresh_album_cache(void);

/* Forward declarations. Definitions live below but handlers need
 * the folder-name whitelist and JSON helper before their definitions. */
static bool is_safe_folder_name(const char *name);
static bool is_reserved_route_name(const char *name);
static bool json_get_string(const char *buf, int len,
                            const char *key, char *out, size_t out_size);

// Helper for wifi_config
static wifi_config_t wifi_config_t_sta(const char* s, const char* p) {
    wifi_config_t cfg = {0};
    if (s) {
        size_t len = strlen(s);
        if (len >= sizeof(cfg.sta.ssid)) len = sizeof(cfg.sta.ssid) - 1;
        memcpy(cfg.sta.ssid, s, len);
        cfg.sta.ssid[len] = 0;
    }
    if (p) {
        size_t len = strlen(p);
        if (len >= sizeof(cfg.sta.password)) len = sizeof(cfg.sta.password) - 1;
        memcpy(cfg.sta.password, p, len);
        cfg.sta.password[len] = 0;
    }
    return cfg;
}

// --- Web Server Handlers ---

/* Serve /<folder> or /<folder>?file=... for ANY folder on the SD card.
 *
 * The route is registered as a wildcard ("/") with a higher match-score
 * trick that won't work, so instead we register this handler on each
 * concrete folder name after the SD card is mounted (see below). The
 * handler also defends itself against arbitrary URIs by only accepting
 * names that look like folder names and refusing path traversal.
 *
 * Two kinds of request:
 *   - /<folder>            -> JSON array of .png filenames in that folder
 *   - /<folder>?file=<f>   -> serves the single file with the right MIME type
 */
static esp_err_t projects_handler(httpd_req_t *req) {
    access_level_t user_level = ACCESS_WEARER;
    esp_err_t auth_err = check_auth_level(req, ACCESS_WEARER, &user_level);
    if (auth_err != ESP_OK) return auth_err;

    const char *uri = req->uri;
    ESP_LOGI(TAG, "projects_handler called, uri=%s", uri);

    /* Extract the folder name from the first path segment. The URI is
     * always "/<folder>" or "/<folder>?file=..." because that's the only
     * shape this handler is registered for. */
    const char *folder = uri + 1;
    const char *end = folder;
    while (*end && *end != '/' && *end != '?') end++;
    size_t folder_len = (size_t)(end - folder);

    if (folder_len == 0 || folder_len >= 32) {
        ESP_LOGW(TAG, "projects_handler: bad folder length %u", (unsigned)folder_len);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "URI not found");
    }

    /* Reject path-traversal attempts (e.g. folder name containing ".."). */
    char clean_folder[32];
    memcpy(clean_folder, folder, folder_len);
    clean_folder[folder_len] = '\0';
    if (strstr(clean_folder, "..") != NULL) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad folder name");
    }

    /* Verify the folder actually exists on the SD card before serving. */
    char folder_path[64];
    snprintf(folder_path, sizeof(folder_path), "/sd/%s", clean_folder);
    struct stat st;
    if (stat(folder_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Folder not found");
    }

    /* Check if there is a query string for a specific file */
    char query_str[256];
    char file_val[64] = {0};
    bool file_found = false;

    if (httpd_req_get_url_query_str(req, query_str, sizeof(query_str)) == ESP_OK) {
        ESP_LOGI(TAG, "Query string: %s", query_str);
        char *file_ptr = strstr(query_str, "file=");
        if (file_ptr) {
            file_ptr += 5; // skip "file="
            size_t len = strlen(file_ptr);
            // URL decode %20 -> space, etc
            size_t j = 0;
            for (size_t i = 0; i < len && j < sizeof(file_val) - 1; i++, j++) {
                if (file_ptr[i] == '%' && i + 2 < len) {
                    // Decode URL encoded char
                    char hex[3] = {file_ptr[i+1], file_ptr[i+2], 0};
                    file_val[j] = (char)strtol(hex, NULL, 16);
                    i += 2;
                } else if (file_ptr[i] == '+') {
                    file_val[j] = ' ';
                } else {
                    file_val[j] = file_ptr[i];
                }
            }
            file_val[j] = '\0';
            char *amp = strchr(file_val, '&');
            if (amp) *amp = '\0';
            file_found = strlen(file_val) > 0;
            ESP_LOGI(TAG, "Extracted filename: %s", file_val);
        }
    }

    if (file_found) {
        /* Reject path traversal in the filename too. */
        if (!is_safe_folder_name(file_val) || strchr(file_val, '/') != NULL) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad filename");
        }

        // Serve specific image file
        char path[128];
        snprintf(path, sizeof(path), "/sd/%s/%s", clean_folder, file_val);

        /* Wearers (level 0) may only view the currently displayed image. */
        if (user_level == ACCESS_WEARER) {
            char cur_path[160];
            wifi_manager_get_current_image(cur_path, sizeof(cur_path));
            if (cur_path[0] == '\0' || strcmp(path, cur_path) != 0) {
                return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                           "insufficient privileges");
            }
        }

        ESP_LOGI(TAG, "Opening file: %s", path);

        /* stat() BEFORE fopen() so If-Modified-Since hits return 304 without
         * opening or reading the file from SD. */
        struct stat fst;
        if (stat(path, &fst) != 0 || !S_ISREG(fst.st_mode)) {
            ESP_LOGE(TAG, "Failed to stat %s", path);
            return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found on SD");
        }
        time_t mtime = fst.st_mtime;
        char date_str[40] = {0};
        if (mtime > 0) {
            struct tm tm_utc;
            gmtime_r(&mtime, &tm_utc);
            strftime(date_str, sizeof(date_str),
                     "%a, %d %b %Y %H:%M:%S GMT", &tm_utc);
            httpd_resp_set_hdr(req, "Last-Modified", date_str);

            char ims[48] = {0};
            if (httpd_req_get_hdr_value_str(req, "If-Modified-Since", ims, sizeof(ims)) == ESP_OK &&
                strcmp(ims, date_str) == 0) {
                httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=10");
                httpd_resp_set_status(req, "304 Not Modified");
                return httpd_resp_send(req, NULL, 0);
            }
        }

        FILE* f = fopen(path, "rb");
        if (f == NULL) {
            ESP_LOGE(TAG, "Failed to open %s", path);
            return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found on SD");
        }

        // Detect MIME type based on extension
        const char *ext = strrchr(file_val, '.');
        if (ext && (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0)) {
            httpd_resp_set_type(req, "image/jpeg");
        } else if (ext && strcmp(ext, ".png") == 0) {
            httpd_resp_set_type(req, "image/png");
        } else if (ext && strcmp(ext, ".gif") == 0) {
            httpd_resp_set_type(req, "image/gif");
        } else {
            httpd_resp_set_type(req, "application/octet-stream");
        }

        httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=10");

        /* Allocate the 16 KB read buffer on the heap (PSRAM-backed) instead of
         * the httpd worker stack. */
        char *buffer = malloc(16384);
        if (!buffer) {
            fclose(f);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        }
        size_t read_len;
        while ((read_len = fread(buffer, 1, 16384, f)) > 0) {
            if (httpd_resp_send_chunk(req, buffer, read_len) != ESP_OK) {
                free(buffer);
                fclose(f);
                return ESP_FAIL;
            }
        }
        free(buffer);
        fclose(f);
        httpd_resp_send_chunk(req, NULL, 0);
        ESP_LOGI(TAG, "Successfully served image: %s", file_val);
        return ESP_OK;
    }

    /* Wearers (level 0) cannot list album contents. */
    if (user_level < ACCESS_USER) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                   "insufficient privileges");
    }

    // No file requested, list images in folder. We return only the
    // original image names, not the cached "<name>.thumb.png" files.
    //
    // The earlier version of this handler called opendir/readdir on
    // the httpd worker task, and within 3-4 ms the wifi softAP driver
    // would panic in cnx_node_search (memcmp with a corrupted linked-
    // list node). It happens on every album, with and without the
    // realloc, with and without the backfill. The trigger is running
    // this handler while a station is connected - the v6.0.2 wifi
    // firmware's data structures get torn apart by something we do
    // during the directory scan, and the next packet the softAP
    // processes walks off the end of the list.
    //
    // Workaround: cache the album listing at boot, right after the
    // SD card mounts, and serve the cached JSON from this handler.
    // No FATFS calls on the httpd worker task. The cache is refreshed
    // by main.c calling refresh_album_cache() when an album is
    // created, a file is uploaded, or a file is deleted.
    char *cached = album_cache_lookup(clean_folder);
    if (!cached) {
        /* Album not in cache - either no SD card mounted, or the
         * album was created after boot. Return an empty list rather
         * than 404: the web UI's "loading" state handles empty
         * gracefully and the next page reload (after the cache
         * refresh) will show the real contents. */
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "[]", HTTPD_RESP_USE_STRLEN);
    }
    ESP_LOGI(TAG, "Serving %s list (cached): %s", clean_folder, cached);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, cached, HTTPD_RESP_USE_STRLEN);
    free(cached);
    return err;
}

/* Serve a thumbnail for a photo: GET /<folder>/thumb/<file>.
 *
 * The web UI grid loads these instead of the full image, so the page
 * comes up fast even when the SD card is slow. Thumbs are 160-px PNGs
 * generated at upload time (and on boot backfill, see thumb_backfill).
 *
 * URI shape is always /<folder>/thumb/<file> because this handler is
 * registered per-folder with a "/<folder>/<wildcard>" wildcard. We still defend
 * against path traversal in <folder> and <file>.
 *
 * If the .thumb.png doesn't exist (boot backfill hasn't run, or the
 * file was uploaded before the thumb code shipped) we fall back to
 * serving the full original image - so the UI degrades gracefully
 * instead of 404-ing on every tile. */
static esp_err_t thumb_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_USER);
    if (auth_err != ESP_OK) return auth_err;

    const char *uri = req->uri;

    /* /<folder>/thumb/<file>  - skip the leading '/' */
    const char *folder = uri + 1;
    const char *slash  = strchr(folder, '/');
    if (!slash) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Bad URI");
    size_t folder_len = (size_t)(slash - folder);
    if (folder_len == 0 || folder_len >= 32) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Bad folder");
    }

    /* After the first slash we expect "thumb/<file>". Anything else is
     * a 404 from this handler's perspective. */
    const char *thumb_seg = slash + 1;
    if (strncmp(thumb_seg, "thumb/", 6) != 0) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not a thumb");
    }
    const char *file = thumb_seg + 6;
    /* Strip query string - we don't accept one, but be lenient. */
    const char *q = strchr(file, '?');
    size_t file_len = q ? (size_t)(q - file) : strlen(file);
    if (file_len == 0 || file_len >= 64) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Bad file");
    }
    if (strstr(file, "..") != NULL || strchr(file, '/') != NULL) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad filename");
    }

    char clean_folder[32], clean_file[64];
    memcpy(clean_folder, folder, folder_len); clean_folder[folder_len] = '\0';
    memcpy(clean_file,   file,   file_len);   clean_file[file_len]     = '\0';

    /* Prefer the cached thumb. On miss, serve the original - the user
     * still gets a working image, just slower to load. */
    char thumb_path[160];
    snprintf(thumb_path, sizeof(thumb_path), "/sd/%s/%s.thumb.png",
             clean_folder, clean_file);
    char orig_path[160];
    snprintf(orig_path,  sizeof(orig_path),  "/sd/%s/%s",
             clean_folder, clean_file);

    struct stat fst;
    const char *serve_path = NULL;
    if (stat(thumb_path, &fst) == 0 && S_ISREG(fst.st_mode)) {
        serve_path = thumb_path;
        ESP_LOGI(TAG, "thumb_handler: %s -> thumb (%lld bytes)", req->uri, (long long)fst.st_size);
    } else if (stat(orig_path, &fst) == 0 && S_ISREG(fst.st_mode)) {
        serve_path = orig_path;
        ESP_LOGW(TAG, "thumb_handler: %s -> original (%lld bytes, no thumb cached)",
                 req->uri, (long long)fst.st_size);
    } else {
        ESP_LOGE(TAG, "thumb_handler: %s -> neither thumb nor original exists", req->uri);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
    }

    off_t file_size = fst.st_size;
    time_t mtime    = fst.st_mtime;
    httpd_resp_set_type(req, "image/png");

    /* Do NOT set Content-Length here. httpd_resp_send_chunk uses
     * Transfer-Encoding: chunked (the httpd_txrx.c code path at line
     * 363 writes "Transfer-Encoding: chunked\r\n" verbatim before
     * iterating resp_hdrs[]). Per RFC 7230 §3.3.3, when both
     * Transfer-Encoding: chunked AND Content-Length are present, the
     * response "ought to be handled as an error" because it can
     * indicate request smuggling or response splitting. Chrome takes
     * that seriously: it discards the response entirely and shows the
     * broken-image icon for <img>, which is exactly what the user was
     * seeing - all bytes were sent on the wire, the browser just
     * threw them away on parse. The chunked stream is self-framing
     * (each chunk carries its own length), so Content-Length is
     * redundant and harmful here. JSON responses use httpd_resp_send
     * (which sets Content-Length and works correctly); only the
     * chunked path needed this fix. */

    if (mtime > 0) {
        struct tm tm_utc;
        gmtime_r(&mtime, &tm_utc);
        char date_str[40];
        strftime(date_str, sizeof(date_str),
                 "%a, %d %b %Y %H:%M:%S GMT", &tm_utc);
        httpd_resp_set_hdr(req, "Last-Modified", date_str);

        char ims[48] = {0};
        if (httpd_req_get_hdr_value_str(req, "If-Modified-Since", ims, sizeof(ims)) == ESP_OK &&
            strcmp(ims, date_str) == 0) {
            httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=300");
            httpd_resp_set_status(req, "304 Not Modified");
            return httpd_resp_send(req, NULL, 0);
        }
    }
    /* Cache longer than the projects_handler because thumbs change
     * only when the source image changes. imgNonce still busts the
     * browser cache on every album reload. */
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=300");

    FILE *f = fopen(serve_path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "thumb_handler: fopen(%s) failed", serve_path);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Open failed");
    }
    /* Read the whole file into a heap buffer and send it with
     * httpd_resp_send (Content-Length + body in one shot).
     *
     * The previous version used httpd_resp_send_chunk, which writes
     * headers + many 16 KB chunks. That path kept failing with
     * ECONNRESET (errno 104) at the first chunk, ~60-200 ms after the
     * handler entered. The browser was RSTing the socket before any
     * bytes went out, while the SD card was still being stat'd /
     * opened. The exact trigger isn't 100% pinned down, but switching
     * to a single-shot Content-Length response eliminates the
     * chunked-encoding failure mode entirely and gets the bytes out
     * the door in one write.
     *
     * The original 466x466 PNGs are ~120-340 KB so they fit
     * comfortably in PSRAM (we have 8 MB). 16 KB stack buffer was
     * also a thing - allocating the file body on the heap keeps the
     * httpd worker stack small. */
    size_t cap = (size_t)file_size;
    if (cap == 0 || cap > 2 * 1024 * 1024) {
        /* Defensive: refuse anything over 2 MB so a pathological file
         * can't OOM us. Real gallery images are well under this. */
        ESP_LOGE(TAG, "thumb_handler: file size %lld out of range", (long long)file_size);
        fclose(f);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File too large");
    }
    char *body = malloc(cap);
    if (!body) {
        ESP_LOGE(TAG, "thumb_handler: malloc(%u) failed", (unsigned)cap);
        fclose(f);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    size_t total_read = 0;
    while (total_read < cap) {
        size_t n = fread(body + total_read, 1, cap - total_read, f);
        if (n == 0) break;
        total_read += n;
    }
    fclose(f);
    if (total_read != (size_t)file_size) {
        ESP_LOGE(TAG, "thumb_handler: short read %u/%lld",
                 (unsigned)total_read, (long long)file_size);
        free(body);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Read error");
    }
    esp_err_t send_err = httpd_resp_send(req, body, total_read);
    free(body);
    if (send_err != ESP_OK) {
        ESP_LOGW(TAG, "thumb_handler: resp_send failed (%s)", esp_err_to_name(send_err));
        return send_err;
    }
    ESP_LOGI(TAG, "thumb_handler: %s done, %u bytes (single-shot)",
             req->uri, (unsigned)total_read);
    return ESP_OK;
}

/* POST /set_display -> body { image, album }. The web UI's Browse tab
 * calls this when the user clicks "Send selected to display" - it stashes
 * the chosen image path in s_next_image and sets s_update_display_pending
 * so the LVGL-side polling timer in main.c can pick it up and render the
 * photo on the panel via show_photo(). The upload worker does the same
 * thing automatically right after a successful upload, so the user's
 * freshly-uploaded image shows up on the panel without any button press. */
static esp_err_t set_display_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_USER);
    if (auth_err != ESP_OK) return auth_err;

    char buf[128];
    int len = req->content_len;
    if (len <= 0 || len >= sizeof(buf)) return ESP_FAIL;

    int read_len = httpd_req_recv(req, buf, len);
    if (read_len <= 0) return ESP_FAIL;
    buf[read_len] = '\0';

    char image_name[64] = {0};
    char album[32] = {0};

    /* Parse JSON: {"image":"filename","album":"folder"} */
    json_get_string(buf, read_len, "image", image_name, sizeof(image_name));
    json_get_string(buf, read_len, "album", album, sizeof(album));

    if (image_name[0] == '\0' || album[0] == '\0') {
        ESP_LOGE(TAG, "set_display: missing image or album in JSON");
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "missing image or album");
    }

    if (!is_safe_folder_name(album) || is_reserved_route_name(album) ||
        !is_safe_folder_name(image_name) || strchr(image_name, '/') != NULL) {
        ESP_LOGW(TAG, "set_display: rejected invalid path album='%s' image='%s'",
                 album, image_name);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "invalid image or album");
    }

    /* Build the full SD path. The consumer (a future gallery-style main.c
     * polling timer) splits the path back into folder + filename and
     * resolves the album by name from its runtime-discovered list. */
    char full_path[128];
    snprintf(full_path, sizeof(full_path), "/sd/%s/%s", album, image_name);

    ESP_LOGI(TAG, "Setting display image to: %s", full_path);

    taskENTER_CRITICAL(&s_display_mux);
    strlcpy(s_next_image, full_path, sizeof(s_next_image));
    s_update_display_pending = true;
    s_display_version++;
    taskEXIT_CRITICAL(&s_display_mux);

    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------ upload
 *
 * The upload handler runs on the httpd worker task (priority 5). Writing the
 * decoded PNG to a slow SD card can take several hundred ms, and the file
 * also has to be flushed + closed before the device is asked to display it.
 * Holding the httpd worker that long was tripping the task watchdog and
 * rebooting the device, so the handler now only does the lightweight work
 * (parse JSON, base64-decode) and queues the resulting bytes to a low-
 * priority worker task via s_upload_queue. The worker owns the buffer and
 * does the fwrite, fclose, and the cross-task signal to the LVGL timer.
 */
static void upload_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        upload_job_t job;
        if (xQueueReceive(s_upload_queue, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        FILE *f = fopen(job.path, "wb");
        if (f) {
            size_t written = fwrite(job.data, 1, job.len, f);
            fclose(f);
            ESP_LOGI(TAG, "Uploaded: %s (%d/%d bytes)",
                     job.path, (int)written, (int)job.len);
        } else {
            ESP_LOGE(TAG, "Failed to write: %s", job.path);
            free(job.data);
            continue;
        }

        vTaskDelay(1);  /* yield briefly so IDLE/WiFi tasks stay fed */

        /* Generate a thumb for the just-uploaded image. */
        const char *base = strrchr(job.path, '/');
        base = base ? base + 1 : job.path;
        if (strstr(base, ".thumb.") != NULL) {
            ESP_LOGW(TAG, "Skipping thumb generation for %s (already a thumb)", job.path);
        } else {
            char thumb_path[176];
            snprintf(thumb_path, sizeof(thumb_path), "%s.thumb.png", job.path);
            if (thumb_generate_for_png(job.data, job.len,
                                        thumb_path, sizeof(thumb_path)) == ESP_OK) {
                ESP_LOGI(TAG, "Thumb generated: %s", thumb_path);
            } else {
                ESP_LOGW(TAG, "Thumb generation skipped for %s", job.path);
            }
        }

        free(job.data);
        vTaskDelay(1);

        /* Refresh the in-memory album cache so projects_handler
         * serves the new file on the next request. Leave the panel
         * display unchanged until the user explicitly sends an image
         * via POST /set_display. */
        wifi_manager_refresh_album_cache();
    }
}

static esp_err_t upload_handler(httpd_req_t *req) {
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    int len = req->content_len;
    ESP_LOGI(TAG, "Upload handler: content_len=%d", len);
    if (len <= 0 || len > 1024*1024) {
        ESP_LOGE(TAG, "Upload: invalid len %d", len);
        httpd_resp_send(req, "{\"error\":\"invalid size\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    static const uint8_t png_magic[8] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
    };

    /* Fast path: raw binary PNG upload (Content-Type: image/png or
     * application/octet-stream) with ?album=<folder>&filename=<name>.
     * Avoids 33% Base64 bandwidth overhead, eliminates CPU Base64 decode,
     * and halves peak RAM usage (one buffer instead of JSON + decoded). */
    char ctype[64] = {0};
    bool is_binary = (httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype)) == ESP_OK &&
                      (strstr(ctype, "image/png") != NULL ||
                       strstr(ctype, "application/octet-stream") != NULL));
    if (is_binary) {
        char query[192] = {0};
        char album[32] = {0};
        char filename[64] = {0};
        if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
            httpd_query_key_value(query, "filename", filename, sizeof(filename)) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing filename");
        }
        httpd_query_key_value(query, "album", album, sizeof(album));

        const char *folder = (album[0] != '\0') ? album : "family";
        if (!is_safe_folder_name(folder) || is_reserved_route_name(folder) ||
            !is_safe_folder_name(filename) || strchr(filename, '/') != NULL) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid album or filename");
        }

        uint8_t *raw = malloc((size_t)len);
        if (!raw) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
        }
        int total_read = 0;
        while (total_read < len) {
            int chunk = httpd_req_recv(req, (char *)raw + total_read, len - total_read);
            if (chunk <= 0) {
                free(raw);
                return ESP_FAIL;
            }
            total_read += chunk;
        }
        if (total_read < (int)sizeof(png_magic) ||
            memcmp(raw, png_magic, sizeof(png_magic)) != 0) {
            free(raw);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a PNG");
        }

        upload_job_t job;
        snprintf(job.path, sizeof(job.path), "/sd/%s/%s", folder, filename);
        job.data = raw;
        job.len  = (size_t)total_read;
        if (xQueueSend(s_upload_queue, &job, 0) != pdTRUE) {
            free(job.data);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "busy");
        }
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    }

    // Legacy JSON + Base64 path
    char *buf = malloc(len + 1);
    if (!buf) {
        ESP_LOGE(TAG, "Upload: malloc failed");
        httpd_resp_send(req, "{\"error\":\"memory\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    // Receive ALL data in chunks
    int total_read = 0;
    while (total_read < len) {
        int remaining = len - total_read;
        int chunk = httpd_req_recv(req, buf + total_read, remaining);
        if (chunk <= 0) {
            ESP_LOGE(TAG, "Upload: recv failed at %d/%d", total_read, len);
            free(buf);
            return ESP_FAIL;
        }
        total_read += chunk;
        ESP_LOGI(TAG, "Upload: received %d/%d bytes", total_read, len);
    }
    buf[total_read] = '\0';
    ESP_LOGI(TAG, "Upload: total received %d bytes", total_read);

    char filename[64] = {0};
    char album[32] = {0};
    
    // Parse JSON: {"filename":"name.png","album":"family","data":"base64..."}
    json_get_string(buf, total_read, "filename", filename, sizeof(filename));
    json_get_string(buf, total_read, "album", album, sizeof(album));
    
    char *data_start = strstr(buf, "\"data\":\"");
    ESP_LOGI(TAG, "Upload: filename=%s, album=%s", filename, album);
    
    if (!filename[0] || !data_start) {
        ESP_LOGE(TAG, "Upload: missing fields");
        free(buf);
        httpd_resp_send(req, "{\"error\":\"missing fields\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }
    
    // Build file path
    const char *folder = (album[0] != '\0') ? album : "family";
    if (!is_safe_folder_name(folder) || is_reserved_route_name(folder) ||
        !is_safe_folder_name(filename) || strchr(filename, '/') != NULL) {
        ESP_LOGW(TAG, "Upload: rejected invalid album='%s' filename='%s'",
                 folder, filename);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "invalid album or filename");
    }

    char filepath[128];
    snprintf(filepath, sizeof(filepath), "/sd/%s/%s", folder, filename);
    
    ESP_LOGI(TAG, "Upload request: %s", filepath);
    
    // Find base64 data
    data_start += 8; // skip "\"data\":\""
    char *data_end = strstr(data_start, "\"");
    if (data_end) *data_end = '\0';
    size_t b64_len = strlen(data_start);
    ESP_LOGI(TAG, "Upload: base64 data length=%d", (int)b64_len);
    
    // Estimate decoded size (base64 is ~4/3 of original)
    size_t estimated_len = (b64_len * 3) / 4 + 1;
    uint8_t *decoded = malloc(estimated_len);
    if (!decoded) {
        ESP_LOGE(TAG, "Upload: decoded malloc failed");
        free(buf);
        httpd_resp_send(req, "{\"error\":\"memory\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }
    
    // Decode base64
    static const uint8_t b64_table[256] = {
        ['A'] = 0, ['B'] = 1, ['C'] = 2, ['D'] = 3, ['E'] = 4, ['F'] = 5, ['G'] = 6, ['H'] = 7,
        ['I'] = 8, ['J'] = 9, ['K'] = 10, ['L'] = 11, ['M'] = 12, ['N'] = 13, ['O'] = 14, ['P'] = 15,
        ['Q'] = 16, ['R'] = 17, ['S'] = 18, ['T'] = 19, ['U'] = 20, ['V'] = 21, ['W'] = 22, ['X'] = 23,
        ['Y'] = 24, ['Z'] = 25, ['a'] = 26, ['b'] = 27, ['c'] = 28, ['d'] = 29, ['e'] = 30, ['f'] = 31,
        ['g'] = 32, ['h'] = 33, ['i'] = 34, ['j'] = 35, ['k'] = 36, ['l'] = 37, ['m'] = 38, ['n'] = 39,
        ['o'] = 40, ['p'] = 41, ['q'] = 42, ['r'] = 43, ['s'] = 44, ['t'] = 45, ['u'] = 46, ['v'] = 47,
        ['w'] = 48, ['x'] = 49, ['y'] = 50, ['z'] = 51, ['0'] = 52, ['1'] = 53, ['2'] = 54, ['3'] = 55,
        ['4'] = 56, ['5'] = 57, ['6'] = 58, ['7'] = 59, ['8'] = 60, ['9'] = 61, ['+'] = 62, ['/'] = 63,
    };
    
    size_t decoded_len = 0;
    const char *p = data_start;
    
    while (*p && decoded_len < estimated_len) {
        // Skip whitespace
        if (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
            p++;
            continue;
        }
        if (*p == '=' || *p == '"') break;
        
        // Get 4 valid chars
        uint8_t vals[4] = {0};
        int vals_len = 0;
        
        for (int i = 0; i < 4 && *p && *p != '"' && *p != '='; i++) {
            if (*p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') {
                uint8_t v = b64_table[(uint8_t)*p];
                if (v || *p == 'A') {
                    vals[vals_len++] = v;
                }
                p++;
            } else {
                p++;
            }
        }
        
        if (vals_len >= 2) decoded[decoded_len++] = (vals[0] << 2) | (vals[1] >> 4);
        if (vals_len >= 3) decoded[decoded_len++] = ((vals[1] & 0x0F) << 4) | (vals[2] >> 2);
        if (vals_len >= 4) decoded[decoded_len++] = ((vals[2] & 0x03) << 6) | vals[3];
    }
    
    ESP_LOGI(TAG, "Upload: decoded %d bytes", (int)decoded_len);

    /* PNG only. Verify magic signature (png_magic defined above). */
    if (decoded_len < (int)sizeof(png_magic) ||
        memcmp(decoded, png_magic, sizeof(png_magic)) != 0) {
        ESP_LOGE(TAG, "Upload: not a PNG (bad magic bytes)");
        free(decoded);
        free(buf);
        httpd_resp_send(req, "{\"error\":\"not a PNG\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    // Hand the decoded bytes to the upload worker. The worker owns the
    // `decoded` buffer from here, does the fwrite/fclose, and signals
    // the LVGL timer when the file is on disk. Keeping the SD write off
    // the httpd worker prevents a slow card from tripping the task
    // watchdog and rebooting the device mid-upload.
    upload_job_t job;
    strncpy(job.path, filepath, sizeof(job.path) - 1);
    job.path[sizeof(job.path) - 1] = '\0';
    job.data = decoded;
    job.len  = decoded_len;
    free(buf);

    if (xQueueSend(s_upload_queue, &job, 0) != pdTRUE) {
        ESP_LOGE(TAG, "Upload: queue full, dropping %s", job.path);
        free(job.data);
        return httpd_resp_send(req, "{\"error\":\"busy\"}", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

/* GET /favicon.png -> the favicon PNG, served with image/png. The HTML's
 * <link rel="icon" type="image/png" href="/favicon.png"> points here so
 * browsers stop hammering /favicon.ico (which we don't register, hence
 * the 404 they used to log on every page load). Built-in PNG is baked
 * into .rodata by embed_binary.py; user can override at /sd/favicon.png
 * the same way they can override manager.html. */
static esp_err_t favicon_handler(httpd_req_t *req)
{
    const uint8_t *buf      = favicon_png;
    size_t         buf_len  = favicon_png_len;
    bool           from_sd  = false;
    char          *heap_buf = NULL;

    FILE *f = fopen("/sd/favicon.png", "rb");
    if (f != NULL) {
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            if (sz > 0 && sz <= (long)(8 * 1024)) {
                rewind(f);
                heap_buf = malloc((size_t)sz);
                if (heap_buf != NULL) {
                    if (fread(heap_buf, 1, (size_t)sz, f) == (size_t)sz) {
                        buf     = (const uint8_t *)heap_buf;
                        buf_len = (size_t)sz;
                        from_sd = true;
                    } else {
                        free(heap_buf);
                        heap_buf = NULL;
                    }
                }
            }
        }
        fclose(f);
    }

    /* Send a long-lived cache header so the browser doesn't refetch the
     * 1.8 KB icon on every page navigation. Without this, every click
     * back to the home page re-downloads the icon. 1 day is fine because
     * the embedded bytes are part of the firmware image - any change
     * requires a flash + browser restart anyway. */
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    httpd_resp_set_type(req, "image/png");
    esp_err_t err = httpd_resp_send(req, (const char *)buf, buf_len);

    if (heap_buf) free(heap_buf);

    if (err == ESP_OK) {
        ESP_LOGD(TAG, "Served favicon (%u bytes, %s)",
                 (unsigned)buf_len, from_sd ? "SD override" : "built-in");
    }
    return err;
}

static esp_err_t config_page_handler(httpd_req_t *req) {
    /* Single-pass auth check: force a login before the UI is served. */
    access_level_t got = ACCESS_WEARER;
    if (!users_get_session(req, &got, NULL, 0)) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "Request for manager.html (session level=%d)", (int)got);

    /* Optional override: if the user has dropped an uncompressed manager.html
     * onto the SD card root, serve that instead of the gzipped built-in copy. */
    const uint8_t *buf      = manager_html_gz;
    size_t         buf_len  = manager_html_gz_len;
    bool           from_sd  = false;
    char          *heap_buf = NULL;

    FILE *f = fopen("/sd/manager.html", "rb");
    if (f != NULL) {
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            if (sz > 0 && sz <= (long)(64 * 1024)) {
                rewind(f);
                heap_buf = malloc((size_t)sz);
                if (heap_buf != NULL) {
                    if (fread(heap_buf, 1, (size_t)sz, f) == (size_t)sz) {
                        buf      = (const uint8_t *)heap_buf;
                        buf_len  = (size_t)sz;
                        from_sd  = true;
                    } else {
                        free(heap_buf);
                        heap_buf = NULL;
                    }
                }
            }
        }
        fclose(f);
    }

    if (!from_sd) {
        /* ETag revalidation: avoids re-sending ~14 KB on repeat page visits
         * while still requiring authentication on every request. */
        char inm[32] = {0};
        if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK &&
            strcmp(inm, manager_html_etag) == 0) {
            httpd_resp_set_hdr(req, "ETag", manager_html_etag);
            httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
            httpd_resp_set_status(req, "304 Not Modified");
            return httpd_resp_send(req, NULL, 0);
        }
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
        httpd_resp_set_hdr(req, "ETag", manager_html_etag);
        httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
        httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    }

    httpd_resp_set_type(req, "text/html");
    esp_err_t err = httpd_resp_send(req, (const char *)buf, buf_len);

    if (heap_buf) free(heap_buf);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Served manager.html (%u bytes, %s)",
                 (unsigned)buf_len, from_sd ? "SD override" : "built-in gzip");
    }
    return err;
}

static esp_err_t save_config_handler(httpd_req_t *req) {
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    char buf[128];
    int len = req->content_len;
    if (len <= 0 || len >= sizeof(buf)) return ESP_FAIL;

    int read_len = httpd_req_recv(req, buf, len);
    if (read_len <= 0) return ESP_FAIL;
    buf[read_len] = '\0';

    char ssid[32] = {0}, pass[64] = {0};
    char *s_ptr = strstr(buf, "ssid=");
    if (s_ptr) {
        sscanf(s_ptr, "ssid=%31[^&]", ssid);
    }
    char *p_ptr = strstr(buf, "pass=");
    if (p_ptr) {
        sscanf(p_ptr, "pass=%63[^&\r\n]", pass);
    }

    ESP_LOGI(TAG, "Received WiFi config: SSID=%s (pass_len=%u)", ssid, (unsigned)strlen(pass));

    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_str(handle, NVS_KEY_SSID, ssid);
        nvs_set_str(handle, NVS_KEY_PASS, pass);
        nvs_commit(handle);
        nvs_close(handle);
    }

    const char* response = "<html><body><h2>Saved!</h2><p>The device will now attempt to connect and reboot.</p></body></html>";
    return httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
}

/* ============================================================
 * WiFi tab handlers (/scan, /status, /connect)
 * ============================================================
 *
 * The WiFi tab on the web UI gives the user a way to enter WiFi
 * credentials without going through the AP fallback flow. The three
 * endpoints are:
 *   GET  /scan    -> JSON array [{ ssid, rssi, auth }, ...]
 *   GET  /status  -> JSON { mode, connected, ssid, ip }
 *   POST /connect -> JSON body { ssid, pass } - saves to NVS and
 *                     triggers a STA reconnect from any mode.
 *
 * /scan and /connect both run in STA-only mode (we set the WiFi mode
 * to STA before scanning so we get real AP responses, not the AP-mode
 * own softAP beacon). After the scan completes we leave the mode
 * unchanged: STA-only is the default and /status reports it.
 */

/* Parse the "ssid" and "pass" fields from a JSON body. Designed to be
 * forgiving: it scans for the keys with simple string searches rather
 * than a full JSON parser, because the body is tiny and well-formed.
 * Returns true on success; on failure, out buffers are zeroed. */
static bool parse_wifi_creds_json(const char *body, int body_len,
                                  char *out_ssid, size_t ssid_cap,
                                  char *out_pass, size_t pass_cap)
{
    if (body == NULL || body_len <= 0 || out_ssid == NULL || out_pass == NULL) {
        return false;
    }
    out_ssid[0] = '\0';
    out_pass[0] = '\0';

    /* Find "ssid":"..." */
    const char *s = strstr(body, "\"ssid\"");
    if (!s) return false;
    s = strchr(s, ':');
    if (!s) return false;
    while (*s && (*s == ':' || *s == ' ' || *s == '\t')) s++;
    if (*s != '"') return false;
    s++;
    const char *s_end = strchr(s, '"');
    if (!s_end) return false;
    size_t s_len = (size_t)(s_end - s);
    if (s_len == 0 || s_len >= ssid_cap) return false;
    memcpy(out_ssid, s, s_len);
    out_ssid[s_len] = '\0';

    /* Optional "pass":"..." - open networks omit it. */
    const char *p = strstr(body, "\"pass\"");
    if (!p) {
        out_pass[0] = '\0';
        return true;
    }
    p = strchr(p, ':');
    if (!p) {
        out_pass[0] = '\0';
        return true;
    }
    while (*p && (*p == ':' || *p == ' ' || *p == '\t')) p++;
    if (*p != '"') {
        out_pass[0] = '\0';
        return true;
    }
    p++;
    const char *p_end = strchr(p, '"');
    if (!p_end) return false;
    size_t p_len = (size_t)(p_end - p);
    if (p_len >= pass_cap) return false;
    memcpy(out_pass, p, p_len);
    out_pass[p_len] = '\0';
    return true;
}

/* Apply credentials to NVS and bring up STA mode. Idempotent: if we're
 * already in STA with the same creds, this is a no-op. If we were in
 * AP mode, we tear down AP and bring up STA. */
static void wifi_apply_credentials_and_reconnect(const char *ssid, const char *pass)
{
    ESP_LOGI(TAG, "Applying WiFi credentials: SSID=%s", ssid);

    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_str(handle, NVS_KEY_SSID, ssid);
        nvs_set_str(handle, NVS_KEY_PASS, pass);
        nvs_commit(handle);
        nvs_close(handle);
    } else {
        ESP_LOGE(TAG, "wifi_apply_credentials: nvs_open failed");
        return;
    }

    /* If we're currently in AP mode, stop and switch to STA. Doing this
     * from inside the httpd task means the AP clients (including whoever
     * is hitting /connect right now) get disconnected. That's expected
     * and matches what the legacy AP-fallback flow does on reboot. */
    wifi_mode_t mode = WIFI_MODE_NULL;
    bool changed_mode = false;
    if (esp_wifi_get_mode(&mode) == ESP_OK && mode != WIFI_MODE_STA) {
        ESP_LOGI(TAG, "Switching from %s to STA mode",
                 (mode == WIFI_MODE_AP) ? "AP" : "APSTA");
        esp_wifi_stop();
        /* Tear down the softAP netif so esp_netif_get_handle_from_ifkey("sta")
         * is the only STA handle. create_default_wifi_sta below re-creates it. */
        esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("ap");
        if (ap_netif) esp_netif_destroy(ap_netif);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        changed_mode = true;
    }

    /* Ensure the STA netif exists. wifi_manager_init() creates it once
     * at boot when creds are present, but in AP-fallback startup it
     * never does - so the first /connect from AP mode has to create it. */
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("sta");
    if (sta_netif == NULL) {
        ESP_LOGI(TAG, "Creating default STA netif on demand");
        sta_netif = esp_netif_create_default_wifi_sta();
        if (sta_netif == NULL) {
            ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta failed");
        }
    }

    /* (Re)push credentials. */
    wifi_config_t sta_config = wifi_config_t_sta(ssid, pass);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));

    /* Reset the 25 s fallback timer so the AP fallback doesn't trip while
     * we're still associating. We can't read the existing handle safely
     * from here, so we reset state by clearing s_connected; event_handler
     * will re-arm the timer on WIFI_EVENT_STA_DISCONNECTED / STA_START. */
    s_connected = false;

    /* If we tore down AP, the radio is stopped and we need to start it
     * again. If we were already in STA, the radio is running and we just
     * need to reconnect with the new config. */
    if (changed_mode) {
        ESP_ERROR_CHECK(esp_wifi_start());
    } else {
        esp_wifi_disconnect();
        esp_wifi_connect();
    }
}

/* Erase saved credentials from NVS and switch the device back into AP
 * (captive portal) mode. The user can re-configure from there or pull
 * the SD card. The flow:
 *   1. Erase wifi_ssid and wifi_pass from NVS so the next boot starts
 *      in AP mode (matching the no-credentials path in wifi_manager_init).
 *   2. Stop any active STA association.
 *   3. Tear down the STA netif so it stops being routed.
 *   4. Re-create the AP netif (was only created at boot for the no-creds
 *      path - if we got here from a working STA connection there is no
 *      AP netif yet).
 *   5. Restart WiFi in AP-only mode.
 *   6. Restart the httpd only if it isn't already running. start_webserver()
 *      is idempotent enough that calling it again is safe - the existing
 *      handlers are already registered, but httpd_start will fail if a
 *      server is already running, so we just don't call it in that case.
 *
 * Side effect for the user: any client currently connected via STA loses
 * their connection. That's the whole point of "Forget" - the device is
 * no longer reachable on its old IP. The browser tab that initiated
 * /disconnect will lose the response too, so we make sure to send the
 * HTTP response BEFORE we tear down the WiFi link. */
static void wifi_clear_credentials_and_switch_to_ap(void)
{
    ESP_LOGI(TAG, "Clearing WiFi credentials and switching to AP mode");

    /* (1) NVS - drop the keys so the next boot uses the no-creds path. */
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, NVS_KEY_SSID);
        nvs_erase_key(handle, NVS_KEY_PASS);
        nvs_commit(handle);
        nvs_close(handle);
    } else {
        ESP_LOGE(TAG, "wifi_clear_credentials: nvs_open failed");
    }

    /* (2) Stop any in-flight STA association. OK to call from APSTA
     *     too - it just disconnects the STA side and keeps the AP up. */
    esp_wifi_disconnect();

    /* (3) Tear down the STA netif. Without this esp_netif_get_handle_from_ifkey
     *     would still report a valid STA handle after a mode flip, and
     *     esp_wifi_set_config(WIFI_IF_STA, ...) would silently no-op
     *     on a non-existent STA. */
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("sta");
    if (sta_netif) {
        esp_netif_destroy(sta_netif);
    }

    /* (4) Make sure an AP netif exists. The boot-from-creds path never
     *     creates one; the boot-without-creds path creates it via
     *     esp_netif_create_default_wifi_ap() in wifi_manager_init. */
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("ap");
    if (ap_netif == NULL) {
        ESP_LOGI(TAG, "Creating default AP netif on demand");
        ap_netif = esp_netif_create_default_wifi_ap();
    }

    /* (5) Configure and start AP mode. The SSID/password/channel here
     *     mirror the static config in wifi_manager_init() so the user's
     *     experience is identical regardless of whether they boot into
     *     AP mode or get pushed there by /disconnect. */
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = "ESP32-Gallery-Config",
            .ssid_len = strlen("ESP32-Gallery-Config"),
            .channel = 1,
            .password = "elephanttrunk",
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    /* Stop WiFi so esp_wifi_set_mode() can flip from STA -> AP cleanly.
     * ESP-IDF refuses the mode change while running otherwise. There's
     * no public getter for "is WiFi running" in IDF v6 - esp_wifi_stop
     * is the closest thing and returns ESP_ERR_WIFI_NOT_STARTED if it's
     * already stopped, which we treat as success. */
    esp_err_t stop_err = esp_wifi_stop();
    if (stop_err != ESP_OK && stop_err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGE(TAG, "esp_wifi_stop: %s", esp_err_to_name(stop_err));
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "AP mode up: SSID=ESP32-Gallery-Config, password=elephanttrunk");

    /* (6) httpd was started when STA got its IP earlier. If the user
     *     disconnects from STA, the existing httpd stays up on the new
     *     AP interface because both share the same L2 netif stack.
     *     No need to restart. */
    s_connected = false;
}

/* POST /disconnect -> { ok: true }. Body is empty / ignored. The actual
 * NVS erase and WiFi mode flip happens AFTER the response is sent - we
 * schedule the teardown on the LVGL task queue (or just inline it; the
 * httpd socket buffer flushes before we drop the STA netif). */
static esp_err_t wifi_disconnect_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    ESP_LOGI(TAG, "POST /disconnect");

    /* Send the response BEFORE the WiFi teardown. httpd_resp_send is
     * synchronous - by the time it returns, the bytes are queued for
     * transmit on the current socket. The subsequent WiFi work happens
     * after the client has the data in flight. */
    httpd_resp_set_type(req, "application/json");
    const char *ok = "{\"ok\":true}";
    esp_err_t err = httpd_resp_send(req, ok, HTTPD_RESP_USE_STRLEN);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_disconnect: resp_send failed: %s", esp_err_to_name(err));
        return err;
    }

    wifi_clear_credentials_and_switch_to_ap();
    return ESP_OK;
}

/* POST /touch_toggle -> { enabled: true|false }
 *
 * Body: optional JSON {"enabled": true|false}. If the body is empty or
 * missing the "enabled" key, the toggle is flipped (so the web UI can
 * wire a single button to a single endpoint).
 *
 * We persist the new state to NVS so the choice survives a reboot.
 * Reading the touch state on every /status hit (touch_state field)
 * lets the UI render the checkbox in sync with the firmware. */
static esp_err_t touch_toggle_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    ESP_LOGI(TAG, "POST /touch_toggle");

    /* Read body (if any). The handler accepts a JSON body but also
     * works with an empty body - in that case we toggle. */
    char buf[128] = {0};
    int len = req->content_len;
    if (len > 0 && len < (int)sizeof(buf)) {
        int n = httpd_req_recv(req, buf, len);
        if (n < 0) n = 0;
        buf[n] = '\0';
    } else {
        len = 0;
    }

    /* Default to "flip". If the body says enabled=true/false, use that
     * instead. */
    bool desired = !touch_bsp_is_enabled();
    if (len > 0) {
        const char *p = strstr(buf, "\"enabled\"");
        if (p) {
            p = strchr(p, ':');
            if (p) {
                while (*p && (*p == ':' || *p == ' ' || *p == '\t')) p++;
                if (strncmp(p, "true", 4) == 0) {
                    desired = true;
                } else if (strncmp(p, "false", 5) == 0) {
                    desired = false;
                }
            }
        }
    }

    touch_bsp_set_enabled(desired);

    /* Persist. We use a uint8_t because nvs_set_bool exists but only
     * from IDF 5.0 onwards and we want to stay portable to the older
     * nvs_set_u8 API which has been around forever. */
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u8(handle, NVS_KEY_TOUCH_ENABLED, desired ? 1 : 0);
        nvs_commit(handle);
        nvs_close(handle);
    } else {
        ESP_LOGW(TAG, "touch_toggle: nvs_open failed - state not persisted");
    }

    char body[64];
    int n = snprintf(body, sizeof(body),
        "{\"enabled\":%s}", desired ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* GET /status -> JSON describing the current WiFi state. */
static esp_err_t wifi_status_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_WEARER);
    if (auth_err != ESP_OK) return auth_err;

    ESP_LOGD(TAG, "GET /status");

    /* Identify mode. */
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    const char *mode_str = (mode == WIFI_MODE_STA) ? "sta" :
                           (mode == WIFI_MODE_AP)  ? "ap"  :
                           (mode == WIFI_MODE_APSTA) ? "apsta" : "null";

    /* Use the cached SSID + IP rather than re-querying the driver. The
     * cache is populated from WIFI_EVENT_STA_CONNECTED and
     * IP_EVENT_STA_GOT_IP, which avoids the 0.0.0.0 race we saw when
     * the IP event fires before lwIP has fully populated the netif.
     * AP mode is special-cased (no IP_EVENT_STA_GOT_IP fires there). */
    char ip_str[16];
    resolve_display_ip(ip_str, sizeof(ip_str));

    /* Build the response. */
    char body[200];
    int n = snprintf(body, sizeof(body),
        "{\"mode\":\"%s\",\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\","
        "\"touch_enabled\":%s}",
        mode_str,
        s_connected ? "true" : "false",
        s_ssid,
        ip_str,
        touch_bsp_is_enabled() ? "true" : "false");
    if (n <= 0 || n >= (int)sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "status encode");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* GET /scan -> JSON array of { ssid, rssi, auth }. Blocking scan, ~3-5s. */
static esp_err_t wifi_scan_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    ESP_LOGI(TAG, "GET /scan (blocking)");

    /* esp_wifi_scan_start requires STA capability - in pure AP mode it
     * returns ESP_FAIL because the radio is locked to the AP's channel.
     * Switch to APSTA so we can keep the AP up (the client holding THIS
     * http response stays connected) while the STA side runs the scan.
     * After the scan we drop back to whatever mode we had before. */
    wifi_mode_t prev_mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&prev_mode);
    if (prev_mode == WIFI_MODE_AP) {
        ESP_LOGI(TAG, "Temporarily switching AP->APSTA for scan");
        /* APSTA needs both AP and STA netifs. Ensure the STA netif
         * exists (it might not, on a board that started up AP-only). */
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("sta");
        if (sta_netif == NULL) esp_netif_create_default_wifi_sta();
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        /* Roll back the mode so the captive portal stays up. */
        if (prev_mode == WIFI_MODE_AP) {
            esp_wifi_set_mode(WIFI_MODE_AP);
        }
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count == 0) {
        /* No APs visible at all - return an empty array, not an error. */
        httpd_resp_set_type(req, "application/json");
        esp_err_t send_err = httpd_resp_send(req, "[]", HTTPD_RESP_USE_STRLEN);
        if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
        return send_err;
    }

    wifi_ap_record_t *ap_records = calloc(ap_count, sizeof(*ap_records));
    if (!ap_records) {
        if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    if (esp_wifi_scan_get_ap_records(&ap_count, ap_records) != ESP_OK) {
        free(ap_records);
        if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan records");
    }

    /* Build JSON in a growable heap buffer. Estimate ~80 bytes per
     * record and start there; realloc if we need more. */
    size_t cap = (size_t)ap_count * 80 + 16;
    char *json = malloc(cap);
    if (!json) {
        free(ap_records);
        if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    size_t len = 0;
    len += (size_t)snprintf(json + len, cap - len, "[");

    for (uint16_t i = 0; i < ap_count; i++) {
        /* ssid is NOT guaranteed to be NUL-terminated by the driver;
         * the buffer is exactly 32 bytes and may be entirely filled. */
        char ssid_buf[33];
        size_t j;
        for (j = 0; j < sizeof(ap_records[i].ssid); j++) {
            if (ap_records[i].ssid[j] == 0) break;
            ssid_buf[j] = ap_records[i].ssid[j];
        }
        ssid_buf[j] = '\0';

        /* Skip our own softAP if the scan picked it up (it does, even
         * in AP mode). */
        if (strcmp(ssid_buf, "ESP32-Gallery-Config") == 0) continue;

        /* Skip records with empty SSID unless the user explicitly asked
         * for show_hidden. We do pass show_hidden=true today; still,
         * rendering an "(hidden)" placeholder keeps the UI readable. */
        const char *ssid_out = (ssid_buf[0] == '\0') ? "(hidden)" : ssid_buf;

        /* Grow if needed: each entry can be up to ~120 bytes. */
        size_t need = len + 160;
        if (need > cap) {
            cap *= 2;
            char *nb = realloc(json, cap);
            if (!nb) {
                free(json); free(ap_records);
                if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
            }
            json = nb;
        }
        int n = snprintf(json + len, cap - len,
            "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%d}",
            (len == 1) ? "" : ",",
            ssid_out,
            ap_records[i].rssi,
            ap_records[i].authmode);
        if (n <= 0 || (size_t)n >= cap - len) {
            free(json); free(ap_records);
            if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json encode");
        }
        len += (size_t)n;
    }
    free(ap_records);

    if (len + 2 > cap) {
        char *nb = realloc(json, cap + 2);
        if (nb) json = nb;
    }
    json[len++] = ']';
    json[len] = '\0';

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, (ssize_t)len);
    free(json);

    /* Drop back to AP-only so the captive portal stays up for the next
     * client. The STA side of APSTA would otherwise try to associate
     * with whatever was last in NVS, which is confusing. */
    if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_AP);
    }
    return ESP_OK;
}

/* POST /connect { ssid, pass } -> { ok } or error string. */
static esp_err_t wifi_connect_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    ESP_LOGI(TAG, "POST /connect");

    int len = req->content_len;
    if (len <= 0 || len >= 512) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body size");
    }
    char buf[512];
    int read_len = httpd_req_recv(req, buf, len);
    if (read_len <= 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
    }
    buf[read_len] = '\0';

    char ssid[33] = {0};
    char pass[65] = {0};
    if (!parse_wifi_creds_json(buf, read_len, ssid, sizeof(ssid), pass, sizeof(pass))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad JSON");
    }
    if (ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
    }
    ESP_LOGI(TAG, "/connect: ssid='%s' pass_len=%u", ssid, (unsigned)strlen(pass));

    wifi_apply_credentials_and_reconnect(ssid, pass);

    httpd_resp_set_type(req, "application/json");
    const char *ok = "{\"ok\":true}";
    return httpd_resp_send(req, ok, HTTPD_RESP_USE_STRLEN);
}

/* List the album folders currently visible at /sd/, as JSON. Served
 * directly from the in-memory album cache (zero SD card I/O per request). */
static esp_err_t albums_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_USER);
    if (auth_err != ESP_OK) return auth_err;

    ESP_LOGI(TAG, "GET /albums (cached)");
    char *json = album_cache_list_albums_json();
    if (!json) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

/* Create a new folder at /sd/<name>. Used by the Import tab when the user
 * wants to make a fresh album. Validates the name on the server side to
 * reject anything that could escape the SD root or break FAT 8.3/UTF-8. */
static esp_err_t mkdir_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    int len = req->content_len;
    if (len <= 0 || len > 256) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid size");
    }
    char *buf = malloc(len + 1);
    if (!buf) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    int total = 0;
    while (total < len) {
        int r = httpd_req_recv(req, buf + total, len - total);
        if (r <= 0) { free(buf); return ESP_FAIL; }
        total += r;
    }
    buf[total] = '\0';

    char folder[32] = {0};
    if (!json_get_string(buf, total, "folder", folder, sizeof(folder))) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "folder name missing");
    }

    /* Validate the folder name. */
    size_t flen = strlen(folder);
    if (flen == 0 || flen >= sizeof(folder) ||
        !is_safe_folder_name(folder) || is_reserved_route_name(folder)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "invalid or reserved folder name");
    }

    char path[96];
    snprintf(path, sizeof(path), "/sd/%s", folder);

    struct stat st;
    if (stat(path, &st) == 0) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "folder already exists");
    }

    /* FAT doesn't expose mkdir, so call mkdir() directly - esp_vfs_fat
     * wires this through. */
    int err = mkdir(path, 0777);
    free(buf);
    if (err != 0) {
        ESP_LOGE(TAG, "mkdir(%s) failed: errno=%d", path, errno);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "mkdir failed");
    }
    ESP_LOGI(TAG, "created album folder: %s", path);

    /* Add a /<folder> GET handler so the new folder is browsable via the
     * web UI immediately - no reboot needed. */
    if (s_httpd) {
        register_one_album_route(s_httpd, folder);
    }
    /* Refresh the in-memory album cache so projects_handler serves
     * the new folder's empty file list on the next request. */
    wifi_manager_refresh_album_cache();
    return httpd_resp_send(req,
                           "{\"status\":\"ok\"}",
                           HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------ delete
 *
 * POST /delete_image  body {"album":"<folder>","file":"<name>"}
 *   Removes a single PNG (or any other file) from /sd/<folder>/<file>.
 *   No recycle bin — the file is unlink()ed immediately. The web UI
 *   asks the user to confirm in the browser before posting, so a
 *   stray click is recoverable.
 *
 * POST /delete_folder body {"album":"<folder>"}
 *   Recursively removes /sd/<folder>. Works on non-empty folders
 *   because the user explicitly asked for "removal of folders" -
 *   they want to nuke a whole album without manually emptying it
 *   first.
 *
 * Both handlers share the same validation rules as the rest of the
 * web UI:
 *   - folder name must pass is_safe_folder_name() (whitelist
 *     [A-Za-z0-9_.-]) and not be in the reserved-routes list
 *   - file name (for /delete_image) must pass the same whitelist
 *     AND not contain '/' or '..' (the existing projects_handler
 *     uses the same check)
 *   - reserved route names are rejected so the user can't delete
 *     'status', 'albums', etc. by mistake (not strictly required
 *     because the SD mount is /sd, not /, but defence in depth)
 *
 * After a delete, the corresponding /<folder> GET handler is
 * unregistered so the web UI's cached album routes don't point at a
 * missing folder. main.c's panel-side state doesn't depend on the
 * album list (the panel only renders pushed photos) so no panel
 * refresh is needed. */

static void unregister_one_album_route(httpd_handle_t server, const char *folder);

/* Recursive remove - rmdir() refuses non-empty directories on FAT,
 * so we walk the tree and unlink files first. The folder name itself
 * was validated by the caller (whitelist + reserved-list check). */
static int recursive_remove(const char *path)
{
    DIR *d = opendir(path);
    if (d == NULL) {
        return -1;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        /* Skip "." and "..". On FAT these can appear in the listing;
         * skipping them avoids an infinite loop or escape. */
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[160];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        struct stat st;
        if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (recursive_remove(child) != 0) {
                closedir(d);
                return -1;
            }
        } else {
            if (unlink(child) != 0) {
                ESP_LOGE(TAG, "unlink(%s) failed: errno=%d", child, errno);
                closedir(d);
                return -1;
            }
        }
    }
    closedir(d);
    if (rmdir(path) != 0) {
        ESP_LOGE(TAG, "rmdir(%s) failed: errno=%d", path, errno);
        return -1;
    }
    return 0;
}

/* Shared JSON-extract helper. Returns true if a string field named
 * `key` was found in the body and copied into `out` (truncated if
 * necessary). The caller has already validated that `len` is sane. */
static bool json_get_string(const char *buf, int len,
                            const char *key, char *out, size_t out_size)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
    char *p = strstr(buf, pattern);
    if (p == NULL) return false;
    p += strlen(pattern);
    /* Find the closing quote - no JSON escape handling, our values
     * are user-typed folder/file names that won't contain quotes or
     * backslashes in practice. */
    char *end = strchr(p, '"');
    if (end == NULL) return false;
    size_t vlen = (size_t)(end - p);
    if (vlen >= out_size) vlen = out_size - 1;
    memcpy(out, p, vlen);
    out[vlen] = '\0';
    return true;
}

/* Read the request body into a freshly-allocated buffer of size len+1
 * (NUL-terminated). Returns NULL on recv error / partial read. */
static char *recv_full_body(httpd_req_t *req, int len)
{
    char *buf = malloc((size_t)len + 1);
    if (buf == NULL) return NULL;
    int total = 0;
    while (total < len) {
        int r = httpd_req_recv(req, buf + total, len - total);
        if (r <= 0) { free(buf); return NULL; }
        total += r;
    }
    buf[total] = '\0';
    return buf;
}

static esp_err_t delete_image_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    int len = req->content_len;
    if (len <= 0 || len > 256) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body size");
    }
    char *buf = recv_full_body(req, len);
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv failed");
    }

    char album[64] = {0};
    char file[64] = {0};
    if (!json_get_string(buf, len, "album", album, sizeof(album)) ||
        !json_get_string(buf, len, "file",  file,  sizeof(file))) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "missing album or file");
    }

    /* Validate album name with the same whitelist the rest of the UI
     * uses (is_safe_folder_name). Reject reserved route names so the
     * user can't accidentally remove the WebUI's own data. */
    if (!is_safe_folder_name(album) || is_reserved_route_name(album)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "invalid album name");
    }
    /* Filename uses the same whitelist plus a no-slash / no-dotdot
     * check. */
    if (!is_safe_folder_name(file) || strchr(file, '/') != NULL) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "invalid file name");
    }

    char path[160];
    snprintf(path, sizeof(path), "/sd/%s/%s", album, file);

    /* Confirm the file actually exists - a typo in the UI shouldn't
     * silently succeed. */
    struct stat st;
    if (stat(path, &st) != 0) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "file not found");
    }
    if (S_ISDIR(st.st_mode)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "target is a folder, not a file");
    }

    int err = unlink(path);
    free(buf);
    if (err != 0) {
        ESP_LOGE(TAG, "delete_image unlink(%s) failed: errno=%d", path, errno);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "unlink failed");
    }
    /* Remove the paired thumbnail if present so no orphan files accumulate. */
    char thumb_path[176];
    snprintf(thumb_path, sizeof(thumb_path), "%s.thumb.png", path);
    unlink(thumb_path);

    ESP_LOGI(TAG, "deleted image: %s", path);
    wifi_manager_refresh_album_cache();
    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t delete_folder_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_ADMIN);
    if (auth_err != ESP_OK) return auth_err;

    int len = req->content_len;
    if (len <= 0 || len > 256) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body size");
    }
    char *buf = recv_full_body(req, len);
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv failed");
    }

    char album[64] = {0};
    if (!json_get_string(buf, len, "album", album, sizeof(album))) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "missing album name");
    }

    if (!is_safe_folder_name(album) || is_reserved_route_name(album)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "invalid album name");
    }

    char path[96];
    snprintf(path, sizeof(path), "/sd/%s", album);

    struct stat st;
    if (stat(path, &st) != 0) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "folder not found");
    }
    if (!S_ISDIR(st.st_mode)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                    "target is not a folder");
    }

    int err = recursive_remove(path);
    free(buf);
    if (err != 0) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "recursive remove failed");
    }

    /* Drop the /<folder> GET handler so the album routes cached in
     * the httpd URI table don't point at a missing folder. */
    if (s_httpd) {
        unregister_one_album_route(s_httpd, album);
    }
    ESP_LOGI(TAG, "deleted folder: %s", path);
    wifi_manager_refresh_album_cache();
    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

/* Unregister both album routes that were installed by
 * register_one_album_route(): the listing route and the thumb wildcard.
 * Both URIs were heap-allocated there, so we rebuild the strings and
 * hand them back to esp-idf. */
static void unregister_one_album_route(httpd_handle_t server, const char *folder)
{
    char *uri = malloc(strlen(folder) + 2);
    if (uri == NULL) return;
    snprintf(uri, strlen(folder) + 2, "/%s", folder);
    if (httpd_unregister_uri(server, uri) != ESP_OK) {
        ESP_LOGD(TAG, "no URI handler to remove for /%s", folder);
    }
    free(uri);

    char *uri_thumb = malloc(strlen(folder) + 4);
    if (uri_thumb == NULL) return;
    snprintf(uri_thumb, strlen(folder) + 4, "/%s/*", folder);
    httpd_unregister_uri(server, uri_thumb);
    free(uri_thumb);
}

/* Reserved top-level route names that must NOT be shadowed by an album
 * folder of the same name. The early versions of the UI hardcoded
 * /family and /projects as static routes — those have since been
 * replaced by dynamic registration, so the names are no longer
 * reserved. */
static bool is_reserved_route_name(const char *name)
{
    static const char *const reserved[] = {
        "albums", "mkdir", "upload", "save", "set_display",
        "scan", "status", "connect", "disconnect", "touch_toggle",
        "delete_image", "delete_folder",
        "login", "logout", "users", "users_me", "change_password",
        "current_image", "favicon.png",
        NULL,
    };
    for (int i = 0; reserved[i] != NULL; i++) {
        if (strcmp(name, reserved[i]) == 0) return true;
    }
    return false;
}

/* True iff the folder/file name is safe to use as a URI path. Anything
 * outside [A-Za-z0-9_.-], leading '.' (dotfiles like .users), or ".."
 * is rejected. */
static bool is_safe_folder_name(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.') return false;
    if (strstr(name, "..") != NULL) return false;
    for (const char *p = name; *p; p++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

/* Register a /<folder> GET handler for every subdirectory of /sd. The
 * handler (projects_handler) validates the folder itself, so it's safe to
 * register broadly at startup. URI strings are heap-allocated here but
 * esp-idf keeps them in the server's URI table for the server's lifetime,
 * so we don't free them.
 *
 * Two routes per album:
 *   - /<folder>      -> projects_handler (file list or ?file= full image)
 *   - /<folder>/<wildcard>  -> thumb_handler (/<folder>/thumb/<name> tiles)
 *
 * The wildcard is registered so a single handler can serve all per-image
 * thumb URLs without a separate registration per file. With thumb_handler
 * we use /<folder>/thumb/<file> as the contract; anything else under
 * /<folder>/ falls through to a 404.
 *
 * This is called twice on the typical boot:
 *   1. once from start_webserver() (which may run before the SD card is
 *      mounted — that's fine, opendir will return NULL and we silently
 *      return; the table has empty album slots),
 *   2. once from main.c after mount_storage_fs() to actually populate it.
 *
 * The function is idempotent: duplicates return ESP_FAIL from
 * httpd_register_uri_handler and the heap copy is freed. */
static void register_album_routes(httpd_handle_t server)
{
    DIR *d = opendir("/sd");
    if (!d) {
        /* SD card not mounted yet. This is normal on first boot — the
         * caller will retry after mount_storage_fs() in main.c. Don't
         * spam the log; just emit a debug line. */
        ESP_LOGD(TAG, "register_album_routes: /sd not mounted yet");
        return;
    }
    struct dirent *ent;
    int registered = 0;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        size_t name_len = strlen(ent->d_name);
        if (name_len == 0 || name_len >= 32) continue;
        char probe[96];
        snprintf(probe, sizeof(probe), "/sd/%s", ent->d_name);
        struct stat st;
        if (stat(probe, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        /* Reject names that would create unsafe URIs or shadow a reserved
         * API route. The character whitelist matches mkdir_handler's
         * validation so a folder that the user can create is always one
         * the web UI can address. Anything outside [A-Za-z0-9_.-] is a
         * system folder (e.g. "System Volume Information") or something
         * we explicitly don't want to expose. */
        if (!is_safe_folder_name(ent->d_name)) {
            ESP_LOGW(TAG, "skipping non-whitelisted folder: %s", ent->d_name);
            continue;
        }
        if (is_reserved_route_name(ent->d_name)) {
            ESP_LOGW(TAG, "skipping reserved-name folder: %s", ent->d_name);
            continue;
        }

        /* "/<folder>" - the JSON listing / full-image endpoint. */
        char *uri_list = malloc(name_len + 2);
        if (!uri_list) break;
        uri_list[0] = '/';
        memcpy(uri_list + 1, ent->d_name, name_len + 1);

        httpd_uri_t ur_list = {
            .uri      = uri_list,
            .method   = HTTP_GET,
            .handler  = projects_handler,
            .user_ctx = NULL,
        };
        if (httpd_register_uri_handler(server, &ur_list) != ESP_OK) {
            free(uri_list);  /* duplicate, or handler slot exhausted */
            continue;
        }

        /* "/<folder>/<wildcard>" - the thumb endpoint. Wildcard matches anything
         * under the folder; thumb_handler itself rejects anything
         * not shaped like /<folder>/thumb/<file>. Anything else returns 404. */
        char *uri_thumb = malloc(name_len + 4);  /* holds "/<folder>/<wildcard>" + NUL */
        if (!uri_thumb) {
            /* Best-effort: keep the listing route even if thumb fails.
             * The browser will fall back to the full image. */
            ESP_LOGW(TAG, "OOM registering thumb route for %s", ent->d_name);
        } else {
            uri_thumb[0] = '/';
            memcpy(uri_thumb + 1, ent->d_name, name_len);
            uri_thumb[name_len + 1] = '/';
            uri_thumb[name_len + 2] = '*';
            uri_thumb[name_len + 3] = '\0';

            httpd_uri_t ur_thumb = {
                .uri      = uri_thumb,
                .method   = HTTP_GET,
                .handler  = thumb_handler,
                .user_ctx = NULL,
            };
            if (httpd_register_uri_handler(server, &ur_thumb) == ESP_OK) {
                ESP_LOGI(TAG, "registered album route: %s (+ thumb)", uri_list);
                registered++;
            } else {
                ESP_LOGW(TAG, "thumb route failed for %s, listing still works", ent->d_name);
                free(uri_thumb);
            }
        }
    }
    closedir(d);
    if (registered > 0) {
        ESP_LOGI(TAG, "Album routes registered this pass: %d", registered);
    }
}

/* Public entry point for main.c. Called after mount_storage_fs() so
 * album routes are populated even when the WiFi STA got an IP before
 * the SD card was mounted. Safe to call multiple times. */
void wifi_manager_register_album_routes(void)
{
    if (s_httpd == NULL) {
        ESP_LOGW(TAG, "wifi_manager_register_album_routes: httpd not up yet");
        return;
    }
    register_album_routes(s_httpd);
}

/* Add a single /<folder> GET handler. Called by mkdir_handler so a
 * freshly-created folder is browsable immediately, without a reboot.
 * Registers both the listing route (/<folder>) and the thumb wildcard
 * route (/<folder>/<wildcard>). */
static void register_one_album_route(httpd_handle_t server, const char *folder)
{
    size_t name_len = strlen(folder);
    if (name_len == 0 || name_len >= 32) return;
    if (!is_safe_folder_name(folder)) return;
    if (is_reserved_route_name(folder)) return;

    char *uri = malloc(name_len + 2);
    if (!uri) return;
    uri[0] = '/';
    memcpy(uri + 1, folder, name_len + 1);
    httpd_uri_t ur = {
        .uri      = uri,
        .method   = HTTP_GET,
        .handler  = projects_handler,
        .user_ctx = NULL,
    };
    if (httpd_register_uri_handler(server, &ur) != ESP_OK) {
        ESP_LOGW(TAG, "failed to register new album route: %s", uri);
        free(uri);   /* duplicate */
        return;
    }
    ESP_LOGI(TAG, "registered new album route: %s", uri);

    char *uri_thumb = malloc(name_len + 4);
    if (!uri_thumb) return;
    uri_thumb[0] = '/';
    memcpy(uri_thumb + 1, folder, name_len);
    uri_thumb[name_len + 1] = '/';
    uri_thumb[name_len + 2] = '*';
    uri_thumb[name_len + 3] = '\0';
    httpd_uri_t ur_t = {
        .uri      = uri_thumb,
        .method   = HTTP_GET,
        .handler  = thumb_handler,
        .user_ctx = NULL,
    };
    if (httpd_register_uri_handler(server, &ur_t) != ESP_OK) {
        ESP_LOGW(TAG, "failed to register thumb route for %s", folder);
        free(uri_thumb);
    }
}

/* ---------------------------------------------------------------- auth
 *
 * Login / logout / user management HTTP handlers. The cookie is a
 * 64-hex-char random token mapped server-side to the user's access
 * level. Token format: cookie name "session", value is the hex
 * string. Cookie has no Max-Age / Expires (session cookie, dies on
 * browser close) and Path=/ (visible to all routes).
 */

/* GET /login - serve a minimal login HTML page. The page is built
 * inline (no SD-card or embedded file lookup) so it works even when
 * the SD card is missing or corrupted. The web UI's manager.html
 * handles its own login redirect once loaded; this page is for users
 * who browse directly to /login or whose session expired.
 *
 * The POST handler returns one of:
 *   - 200 + small JS page that sets document.cookie (success path)
 *   - 200 + login form with ?err= query string (failure path)
 *
 * We deliberately don't use Set-Cookie + 302-redirect, which would be
 * the more "correct" HTTP-only approach. The problem with that path
 * in practice: HttpOnly Set-Cookie cookies can't be read/verified
 * from the JS side, and the combination of HttpOnly Set-Cookie +
 * 302 + page-load JS cookies probes produced a "login leads nowhere"
 * loop on some browsers. By doing the cookie-set in JS, we get full
 * control and the redirect happens AFTER the cookie is persisted.
 *
 * Errors arrive via query string (?err=bad) so the user sees a
 * message on the next page render without us having to render it
 * from a POST body. */
static const char LOGIN_HTML[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<title>Login</title>"
"<style>"
"body{font-family:sans-serif;background:#1e1e1e;color:#eee;display:flex;"
"justify-content:center;align-items:center;height:100vh;margin:0}"
".box{background:#2a2a2a;padding:32px;border-radius:8px;width:280px}"
"h1{margin:0 0 16px 0;color:#FFB6C1;font-size:18px;text-align:center}"
"input{display:block;width:100%;padding:8px;margin-bottom:12px;"
"background:#1e1e1e;color:#eee;border:1px solid #444;border-radius:4px;"
"box-sizing:border-box}"
"button{width:100%;padding:10px;background:#FFB6C1;color:#1e1e1e;"
"border:0;border-radius:4px;font-weight:bold;cursor:pointer}"
".err{color:#ff6b6b;font-size:13px;margin-bottom:12px;text-align:center;font-weight:bold}"
".hint{color:#888;font-size:11px;margin-top:8px;text-align:center}"
"</style></head><body>"
"<form class='box' method='POST' action='/login'>"
"<h1>ESP32 Gallery</h1>"
"__ERR__"
"<input name='u' placeholder='Username' required autofocus>"
"<input name='p' type='password' placeholder='Password' required>"
"<button type='submit'>Sign in</button>"
"<div class='hint'>Default: admin / admin (change after first login)</div>"
"</form></body></html>";

/* Tiny "set cookie and redirect" page. The server emits this inline
 * on successful login - the JS sets document.cookie, then navigates
 * to /. This guarantees the cookie is in place BEFORE the browser
 * issues the next request. */
static const char LOGIN_OK_HTML_FORMAT[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<title>Signing in…</title></head><body>"
"<p style='font-family:sans-serif;color:#888'>Signing in…</p>"
"<script>"
"document.cookie='session=%s; Path=/; SameSite=Lax';"
"window.location.replace('/');"
"</script></body></html>";

static esp_err_t login_page_handler(httpd_req_t *req)
{
    /* If the user is already logged in (any level, including wearer),
     * redirect to / instead of showing the login form. */
    if (users_is_authenticated(req)) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    /* Inject the error banner if ?err=<reason> is set. The login_handler
     * redirects with ?err= on bad credentials so the user gets a
     * visible message without us having to render from a POST body. */
    char page[2048];
    char err_block[128] = {0};
    /* Query string: req->uri already contains it; we only need the
     * part after '?'. httpd has no built-in parser, so scan for it. */
    const char *qs = strchr(req->uri, '?');
    if (qs && strstr(qs, "err=")) {
        snprintf(err_block, sizeof(err_block),
                 "<div class='err'>%s</div>",
                 strstr(qs, "err=bad") ? "Invalid username or password." :
                 strstr(qs, "err=missing") ? "Please enter username and password." :
                 "Login failed.");
    }
    /* Substitute __ERR__ with the banner (or empty string). */
    const char *p = strstr(LOGIN_HTML, "__ERR__");
    if (p) {
        size_t prefix_len = (size_t)(p - LOGIN_HTML);
        size_t suffix_off = prefix_len + 7;  /* strlen("__ERR__") */
        size_t suffix_len = strlen(LOGIN_HTML + suffix_off);
        size_t total = prefix_len + strlen(err_block) + suffix_len;
        if (total >= sizeof(page)) total = sizeof(page) - 1;
        memcpy(page, LOGIN_HTML, prefix_len);
        memcpy(page + prefix_len, err_block, strlen(err_block));
        memcpy(page + prefix_len + strlen(err_block),
               LOGIN_HTML + suffix_off, suffix_len);
        page[total] = '\0';
    } else {
        strncpy(page, LOGIN_HTML, sizeof(page) - 1);
        page[sizeof(page) - 1] = '\0';
    }
    /* No-store: the login page is unique per visit (it can carry an
     * error banner from ?err=bad, and we never want a stale form
     * served to the user). */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

/* POST /login with JSON body {"u":"...", "p":"..."}. Sets a session
 * cookie and returns the token + access level on success. */
static esp_err_t login_handler(httpd_req_t *req)
{
    char buf[512];
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login?err=missing");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    int got = httpd_req_recv(req, buf, len);
    if (got <= 0) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login?err=missing");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    buf[got] = '\0';

    char user[64] = {0}, pass[128] = {0};

    /* Decide whether the body is JSON ({"u":"...","p":"..."}) or
     * form-encoded (u=...&p=...). JSON comes from programmatic
     * clients (future API); form-encoded is what the no-JS login
     * page sends. */
    char cthdr[64] = {0};
    const char *ctype = "";
    if (httpd_req_get_hdr_value_str(req, "Content-Type", cthdr, sizeof(cthdr) - 1) == ESP_OK) {
        ctype = cthdr;
    }
    if (strstr(ctype, "application/json")) {
        const char *pu = strstr(buf, "\"u\":\"");
        const char *pp = strstr(buf, "\"p\":\"");
        if (pu) {
            pu += 5;
            size_t i = 0;
            while (*pu && *pu != '"' && i < sizeof(user) - 1) user[i++] = *pu++;
        }
        if (pp) {
            pp += 5;
            size_t i = 0;
            while (*pp && *pp != '"' && i < sizeof(pass) - 1) pass[i++] = *pp++;
        }
    } else {
        /* application/x-www-form-urlencoded: u=name&p=pass. Decode
         * '+' -> space and %XX -> char. Minimal - just enough for
         * username/password which can only contain a small subset
         * of characters anyway. */
        const char *pu = strstr(buf, "u=");
        const char *pp = strstr(buf, "&p=");
        if (!pp) pp = strstr(buf, "p=");  /* tolerate u at end without & */
        if (pu) {
            pu += 2;
            size_t i = 0;
            while (*pu && *pu != '&' && i < sizeof(user) - 1) {
                if (*pu == '+') { user[i++] = ' '; pu++; }
                else if (*pu == '%' && pu[1] && pu[2]) {
                    char hex[3] = { pu[1], pu[2], 0 };
                    user[i++] = (char)strtol(hex, NULL, 16);
                    pu += 3;
                } else {
                    user[i++] = *pu++;
                }
            }
        }
        if (pp) {
            pp += (*pp == '&') ? 3 : 2;  /* skip &p= or p= */
            size_t i = 0;
            while (*pp && *pp != '&' && i < sizeof(pass) - 1) {
                if (*pp == '+') { pass[i++] = ' '; pp++; }
                else if (*pp == '%' && pp[1] && pp[2]) {
                    char hex[3] = { pp[1], pp[2], 0 };
                    pass[i++] = (char)strtol(hex, NULL, 16);
                    pp += 3;
                } else {
                    pass[i++] = *pp++;
                }
            }
        }
    }
    if (!user[0] || !pass[0]) {
        ESP_LOGW(TAG, "login: missing u or p");
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login?err=missing");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    char *token = users_login(user, pass);
    if (!token) {
        /* Bad credentials. Redirect back to /login with an error
         * query string. The login_page_handler injects a visible
         * "Invalid username or password" banner. */
        ESP_LOGW(TAG, "login FAILED for user='%s'", user);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login?err=bad");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    /* Success: serve a tiny page that sets the cookie via JS and
     * then redirects to /. We don't use Set-Cookie + 302-redirect
     * because the HttpOnly cookie can't be inspected from JS and
     * some browser combinations refused to follow the redirect
     * with the cookie in place. The JS-set + JS-redirect sequence
     * happens entirely on the client side, so the cookie is
     * guaranteed to be present before the next request goes out. */
    char page[512];
    int n = snprintf(page, sizeof(page), LOGIN_OK_HTML_FORMAT, token);
    free(token);
    if (n <= 0 || n >= (int)sizeof(page)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "fmt");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "login OK user='%s' -> JS-set cookie + redirect /", user);
    /* CRITICAL: prevent the browser from caching this response. Without
     * this, a second login attempt within the browser's cache window
     * (Chrome is aggressive: ~10 s for back/forward, even with no
     * explicit Cache-Control header) replays the OLD login-ok page
     * with the OLD token in `document.cookie='...'`, re-setting the
     * cookie to a value the server has already replaced. The next GET
     * / then carries the stale cookie, users_session_level() can't
     * find the matching session in s_sessions (which now has the new
     * token), and the user is bounced back to /login with no visible
     * error. Disabling caching entirely is fine - this page is unique
     * per login. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page, n);
}

/* GET /users_me - returns {level:N, username:"..."} for the current
 * session, or {level:0, username:""} if not logged in. Always 200
 * (never 401) so the web UI can use it as a "who am I" probe on
 * initial load and decide whether to show the login form. */
static esp_err_t users_me_handler(httpd_req_t *req)
{
    access_level_t level = ACCESS_WEARER;
    char uname[USER_NAME_MAX + 1] = {0};
    users_get_session(req, &level, uname, sizeof(uname));
    char buf[160];
    int n = snprintf(buf, sizeof(buf),
                     "{\"level\":%d,\"username\":\"%s\"}",
                     (int)level, uname);
    if (n <= 0 || n >= (int)sizeof(buf)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "fmt");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

/* GET /current_image -> JSON { "path": "/sd/<album>/<file>", "album": "...", "file": "..." }
 * or { "path": "" } if no image is currently displayed. Open to any
 * authed user (wearers included) - the panel's current image isn't
 * sensitive and the wearer view needs this to render its single-image
 * UI. The handler just reads s_next_image; main.c owns the state. */
static esp_err_t current_image_handler(httpd_req_t *req)
{
    esp_err_t auth_err = check_auth(req, ACCESS_WEARER);
    if (auth_err != ESP_OK) return auth_err;

    char path[160];
    uint32_t ver = 0;
    taskENTER_CRITICAL(&s_display_mux);
    strlcpy(path, s_next_image, sizeof(path));
    ver = s_display_version;
    taskEXIT_CRITICAL(&s_display_mux);

    /* Split "/sd/<album>/<file>" into album + file for the UI's
     * convenience. */
    char album[32] = {0};
    const char *file  = "";
    if (path[0] == '/' && strncmp(path, "/sd/", 4) == 0) {
        const char *a_start = path + 4;
        const char *slash = strchr(a_start, '/');
        if (slash) {
            size_t a_len = (size_t)(slash - a_start);
            if (a_len >= sizeof(album)) a_len = sizeof(album) - 1;
            memcpy(album, a_start, a_len);
            album[a_len] = '\0';
            file = slash + 1;
        }
    }

    char body[256];
    int len = snprintf(body, sizeof(body),
                        "{\"path\":\"%s\",\"album\":\"%s\",\"file\":\"%s\",\"v\":%lu}",
                        path[0] ? path : "",
                        album, file, (unsigned long)ver);
    if (len <= 0 || len >= (int)sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "fmt");
    }
    httpd_resp_set_type(req, "application/json");
    /* Cache-bust: the wearer view polls this every 5 s and the browser
     * would otherwise be free to cache the response. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, len);
}

/* POST /logout - invalidate the session cookie. The browser-side JS
 * also clears document.cookie; the server-side call is the
 * authoritative kill switch. */
static esp_err_t logout_handler(httpd_req_t *req)
{
    char cookie[256] = {0};
    if (httpd_req_get_hdr_value_len(req, "Cookie") > 0 &&
        httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie) - 1) == ESP_OK) {
        const char *p = strstr(cookie, "session=");
        if (p) {
            p += 8;
            char token[USER_TOKEN_HEX] = {0};
            size_t i = 0;
            while (*p && *p != ';' && *p != ' ' && i < sizeof(token) - 1) {
                token[i++] = *p++;
            }
            if (token[0]) {
                users_logout(token);
            }
        }
    }
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* GET /users - admin-only. Returns JSON array of {u, l} for every user. */
static esp_err_t users_list_handler(httpd_req_t *req)
{
    esp_err_t err = check_auth(req, ACCESS_ADMIN);
    if (err != ESP_OK) return err;

    char *buf = malloc(2048);
    if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    int n = users_list_json(buf, 2048);
    if (n <= 0) {
        free(buf);
        return httpd_resp_send(req, "[]", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t send_err = httpd_resp_send(req, buf, n);
    free(buf);
    return send_err;
}

/* POST /users with JSON {"u":"...", "p":"...", "l":0|1|2} - admin only. */
static esp_err_t users_add_handler(httpd_req_t *req)
{
    esp_err_t err = check_auth(req, ACCESS_ADMIN);
    if (err != ESP_OK) return err;

    char buf[512];
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad length");
    }
    int got = httpd_req_recv(req, buf, len);
    if (got <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv");
    buf[got] = '\0';

    char user[64] = {0}, pass[128] = {0};
    int level = 0;
    const char *pu = strstr(buf, "\"u\":\"");
    const char *pp = strstr(buf, "\"p\":\"");
    const char *pl = strstr(buf, "\"l\":");
    if (pu) {
        pu += 5;
        size_t i = 0;
        while (*pu && *pu != '"' && i < sizeof(user) - 1) user[i++] = *pu++;
    }
    if (pp) {
        pp += 5;
        size_t i = 0;
        while (*pp && *pp != '"' && i < sizeof(pass) - 1) pass[i++] = *pp++;
    }
    if (pl) {
        pl += 4;
        while (*pl >= '0' && *pl <= '9') {
            level = level * 10 + (*pl - '0');
            pl++;
        }
    }
    if (!user[0] || !pass[0]) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing u/p");
    }
    esp_err_t add_err = users_add(user, pass, (access_level_t)level);
    if (add_err == ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }
    const char *reason =
        add_err == ESP_ERR_INVALID_STATE ? "user already exists" :
        add_err == ESP_ERR_NOT_SUPPORTED ? "too many users" :
        add_err == ESP_ERR_INVALID_ARG ? "bad input" : "failed";
    char body[80];
    snprintf(body, sizeof(body), "{\"ok\":false,\"reason\":\"%s\"}", reason);
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* DELETE /users?u=<name> - admin only. */
static esp_err_t users_delete_handler(httpd_req_t *req)
{
    esp_err_t err = check_auth(req, ACCESS_ADMIN);
    if (err != ESP_OK) return err;

    /* Parse ?u=<name> from query string. */
    char query[128] = {0};
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, query, sizeof(query) - 1) == ESP_OK) {
        char user[64] = {0};
        if (httpd_query_key_value(query, "u", user, sizeof(user) - 1) == ESP_OK) {
            esp_err_t del_err = users_delete(user);
            if (del_err == ESP_OK) {
                return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
            }
            const char *reason =
                del_err == ESP_ERR_NOT_FOUND ? "no such user" :
                del_err == ESP_ERR_INVALID_STATE ? "can't delete last admin" :
                "failed";
            char body[80];
            snprintf(body, sizeof(body), "{\"ok\":false,\"reason\":\"%s\"}", reason);
            return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
        }
    }
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ?u=");
}

/* POST /change_password with JSON {"p":"new"} - any authed user, but
 * can only change their own password (we don't trust a client-side
 * "user" field to avoid privilege escalation). Admins can call this
 * to change someone else's by passing {"u":"someone","p":"new"}. */
static esp_err_t change_password_handler(httpd_req_t *req)
{
    access_level_t lvl = ACCESS_WEARER;
    char session_user[USER_NAME_MAX + 1] = {0};
    if (!users_get_session(req, &lvl, session_user, sizeof(session_user))) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED,
                                   "login required");
    }

    char buf[256];
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(buf)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad length");
    }
    int got = httpd_req_recv(req, buf, len);
    if (got <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv");
    buf[got] = '\0';

    char pass[128] = {0}, target[64] = {0};
    const char *pp = strstr(buf, "\"p\":\"");
    const char *pt = strstr(buf, "\"u\":\"");
    if (pp) {
        pp += 5;
        size_t i = 0;
        while (*pp && *pp != '"' && i < sizeof(pass) - 1) pass[i++] = *pp++;
    }
    if (pt) {
        pt += 5;
        size_t i = 0;
        while (*pt && *pt != '"' && i < sizeof(target) - 1) target[i++] = *pt++;
    }
    if (!pass[0]) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing p");
    }

    /* Non-admins can only change their own password. */
    const char *who = target[0] ? target : session_user;
    if (!who[0]) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no user");
    }
    if (target[0] && lvl != ACCESS_ADMIN) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                   "admin only");
    }

    esp_err_t err = users_change_password(who, pass);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "change failed");
    }
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

static void start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /* Both projects_handler and thumb_handler allocate their read buffers on
     * the heap (PSRAM), so 12 KB internal DRAM stack gives generous headroom
     * while reclaiming 20 KB vs the old 32 KB stack. */
    config.stack_size = 12288;

    /* The default uri_match_fn is NULL which makes httpd use
     * httpd_uri_match_simple() - a strcmp on the registered URI string.
     * That breaks the per-folder thumb wildcard routes because
     * the template is taken literally and never matches an actual
     * subpath. Switching to httpd_uri_match_wildcard() makes a trailing
     * star match any trailing path while still matching exact URIs
     * (the function falls back to a prefix strncmp when the template
     * has no wildcard characters). All non-wildcard routes (/,
     * /albums, /upload, /status, etc.) match exactly the same way
     * they did before. */
    config.uri_match_fn = httpd_uri_match_wildcard;

    /* The default max_open_sockets is 7 and LWIP_MAX_SOCKETS is 10
     * (3 sockets are used by the httpd internally for listening +
     * control channels). With the default config the gallery page
     * triggers 1 + 3 + 3 + 7 = 14 sockets in flight simultaneously
     * (manager.html + 3x /albums retries + 3x per-folder JSON + 7
     * per-thumbnail <img> fetches). Chrome opens ~6 sockets per host,
     * so the 8th-and-later connections land in the listen backlog
     * with no httpd slot. When the browser gives up waiting for a
     * response it RSTs the connection, and our worker logs
     * "error in send : 104" (ECONNRESET) the moment it tries to write
     * the response headers (the "send_chunk failed after 0/N bytes"
     * line).
     *
     * Both knobs bumped: LWIP_MAX_SOCKETS=20 (in sdkconfig.defaults)
     * frees up room for max_open_sockets=16 client slots, and
     * lru_purge_enable lets the httpd evict the oldest idle slot when
     * a new connection needs one. With both in place every thumb
     * fetch gets its own slot without having to wait for an old one
     * to be freed. */
    config.max_open_sockets = 16;
    config.lru_purge_enable = true;

    /* Default max_uri_handlers is 8, which is enough for the 12 reserved
     * routes (/`, /set_display, /upload, /save, /albums, /mkdir,
     * /delete_image, /delete_folder, /scan, /status, /connect,
     * /touch_toggle), but leaves no room for any actual /<folder>
     * routes. Since each album now registers two routes (the listing
     * /<folder> and the /<folder>/<wildcard> thumb wildcard), the budget is
     * 12 reserved + 2 * max_albums. 52 covers 20 albums - the same
     * ceiling as before, doubled. */
    config.max_uri_handlers = 52;
    httpd_handle_t server = NULL;

    if (httpd_start(&server, &config) == ESP_OK) {
        s_httpd = server;
        httpd_uri_t uri_get = { .uri = "/", .method = HTTP_GET, .handler = config_page_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_get);
        httpd_uri_t uri_favicon = { .uri = "/favicon.png", .method = HTTP_GET, .handler = favicon_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_favicon);
        httpd_uri_t uri_set_disp = { .uri = "/set_display", .method = HTTP_POST, .handler = set_display_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_set_disp);
        httpd_uri_t uri_upload = { .uri = "/upload", .method = HTTP_POST, .handler = upload_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_upload);
        httpd_uri_t uri_post = { .uri = "/save", .method = HTTP_POST, .handler = save_config_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_post);
        httpd_uri_t uri_albums = { .uri = "/albums", .method = HTTP_GET, .handler = albums_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_albums);
        httpd_uri_t uri_mkdir = { .uri = "/mkdir", .method = HTTP_POST, .handler = mkdir_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_mkdir);
        httpd_uri_t uri_delete_image = { .uri = "/delete_image", .method = HTTP_POST, .handler = delete_image_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_delete_image);
        httpd_uri_t uri_delete_folder = { .uri = "/delete_folder", .method = HTTP_POST, .handler = delete_folder_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_delete_folder);

        /* WiFi tab endpoints. */
        httpd_uri_t uri_wifi_status = { .uri = "/status", .method = HTTP_GET, .handler = wifi_status_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_wifi_status);
        httpd_uri_t uri_wifi_scan = { .uri = "/scan", .method = HTTP_GET, .handler = wifi_scan_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_wifi_scan);
        httpd_uri_t uri_wifi_connect = { .uri = "/connect", .method = HTTP_POST, .handler = wifi_connect_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_wifi_connect);
        httpd_uri_t uri_wifi_disconnect = { .uri = "/disconnect", .method = HTTP_POST, .handler = wifi_disconnect_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_wifi_disconnect);
        httpd_uri_t uri_touch_toggle = { .uri = "/touch_toggle", .method = HTTP_POST, .handler = touch_toggle_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_touch_toggle);

        /* Auth endpoints. /login is special: POST is JSON (returns
         * Set-Cookie), GET serves the login HTML page. /logout is
         * POST-only. None of them require an existing session. */
        httpd_uri_t uri_login_get = { .uri = "/login", .method = HTTP_GET, .handler = login_page_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_login_get);
        httpd_uri_t uri_login_post = { .uri = "/login", .method = HTTP_POST, .handler = login_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_login_post);
        httpd_uri_t uri_logout = { .uri = "/logout", .method = HTTP_POST, .handler = logout_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_logout);
        /* User management (admin only). */
        httpd_uri_t uri_users_list = { .uri = "/users", .method = HTTP_GET, .handler = users_list_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_users_list);
        httpd_uri_t uri_users_add = { .uri = "/users", .method = HTTP_POST, .handler = users_add_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_users_add);
        httpd_uri_t uri_users_delete = { .uri = "/users", .method = HTTP_DELETE, .handler = users_delete_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_users_delete);
        /* Change own password (any auth level). */
        httpd_uri_t uri_change_pw = { .uri = "/change_password", .method = HTTP_POST, .handler = change_password_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_change_pw);
        /* "Who am I" probe - returns the current session's level +
         * username (or level=0 if not logged in). Always 200. */
        httpd_uri_t uri_users_me = { .uri = "/users_me", .method = HTTP_GET, .handler = users_me_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_users_me);
        /* Panel's currently-displayed image. Open to any authed user
         * (wearer view polls it). */
        httpd_uri_t uri_current_image = { .uri = "/current_image", .method = HTTP_GET, .handler = current_image_handler, .user_ctx = NULL };
        httpd_register_uri_handler(server, &uri_current_image);

        /* Register one /<folder> GET handler per subdirectory on /sd so the
         * web UI can list every album found on the card. */
        register_album_routes(server);

        ESP_LOGI(TAG, "Web server started.");
    } else {
        s_httpd = NULL;
    }
}

// --- WiFi State Machine ---

static void event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Disconnected. Retrying...");
        s_connected = false;
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        /* Cache the SSID of the network we just joined. The driver's
         * ssid[] buffer is exactly 32 bytes and not necessarily NUL
         * terminated, so we copy with an explicit length. The ssid_len
         * field tells us how many bytes are actually in use. */
        const wifi_event_sta_connected_t *e = (const wifi_event_sta_connected_t *)event_data;
        size_t n = e->ssid_len;
        if (n >= sizeof(s_ssid)) n = sizeof(s_ssid) - 1;
        memcpy(s_ssid, e->ssid, n);
        s_ssid[n] = '\0';
        ESP_LOGI(TAG, "Joined SSID '%s'", s_ssid);
        /* Flag the change so the LVGL task can show the wifi-info
         * screen. Comparing to s_last_ssid handles the case where the
         * firmware reconnects to the same AP after a transient drop -
         * we don't want to flash the screen every reconnect. */
        if (strcmp(s_ssid, s_last_ssid) != 0) {
            strlcpy(s_last_ssid, s_ssid, sizeof(s_last_ssid));
            s_ssid_changed = true;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP " IPSTR " - starting web server",
                 IP2STR(&e->ip_info.ip));
        /* Cache the IP for the /status endpoint and the wifi-info
         * screen. We use the IP from the event data (always fresh and
         * race-free) rather than re-querying esp_netif_get_ip_info()
         * which can race the lwIP state machine on slow DHCP renews. */
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_connected = true;
        cancel_sta_fallback();
        start_webserver();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        s_connected = false;
        snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
    }
}

static esp_timer_handle_t s_sta_fallback_timer = NULL;

/* If STA mode doesn't acquire an IP within `us`, fall back to AP mode so
 * the user can reconfigure via the captive portal. Cancelled if STA
 * succeeds. */
static void sta_fallback_to_ap_cb(void *arg)
{
    (void)arg;
    if (s_connected) return;  /* already connected - cancel was lost in race */
    ESP_LOGE(TAG, "STA did not connect within timeout - falling back to AP mode");
    /* Erase the bad credentials so the user gets AP on the *next* reboot too,
     * not just this one. */
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, NVS_KEY_SSID);
        nvs_erase_key(handle, NVS_KEY_PASS);
        nvs_commit(handle);
        nvs_close(handle);
    }
    esp_wifi_stop();
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("sta");
    if (sta_netif) {
        esp_netif_destroy(sta_netif);
    }
    if (esp_netif_get_handle_from_ifkey("ap") == NULL) {
        esp_netif_create_default_wifi_ap();
    }
    esp_wifi_set_mode(WIFI_MODE_AP);
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = "ESP32-Gallery-Config",
            .ssid_len = strlen("ESP32-Gallery-Config"),
            .channel = 1,
            .password = "elephanttrunk",
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "AP fallback up: SSID=ESP32-Gallery-Config, password=elephanttrunk");
    start_webserver();
}

static void sta_connect_fallback_to_ap_after(uint64_t us)
{
    if (s_sta_fallback_timer != NULL) {
        esp_timer_stop(s_sta_fallback_timer);
        esp_timer_delete(s_sta_fallback_timer);
        s_sta_fallback_timer = NULL;
    }
    const esp_timer_create_args_t args = {
        .callback = &sta_fallback_to_ap_cb,
        .name = "sta_fallback",
    };
    ESP_ERROR_CHECK(esp_timer_create(&args, &s_sta_fallback_timer));
    ESP_ERROR_CHECK(esp_timer_start_once(s_sta_fallback_timer, us));
}

/* Called from IP_EVENT_STA_GOT_IP - cancel the fallback since STA worked. */
static void cancel_sta_fallback(void)
{
    if (s_sta_fallback_timer != NULL) {
        esp_timer_stop(s_sta_fallback_timer);
        esp_timer_delete(s_sta_fallback_timer);
        s_sta_fallback_timer = NULL;
    }
}

void wifi_manager_init(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    if (s_album_cache_mutex == NULL) {
        s_album_cache_mutex = xSemaphoreCreateMutex();
        if (s_album_cache_mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create album cache mutex");
        }
    }

    /* One slot is enough - the httpd handler returns immediately after
     * queueing, so the queue never backs up unless the SD card wedges. */
    s_upload_queue = xQueueCreate(1, sizeof(upload_job_t));
    if (s_upload_queue == NULL) {
        ESP_LOGE("wifi_mgr", "Failed to create upload queue");
    } else {
        /* Low priority so a slow SD write never preempts LVGL or WiFi.
         * Needs >= 12 KB stack because thumb_generate_for_png() calls
         * lodepng_encode() -> preProcessScanlines() -> filter() (~3.5 KB
         * of stack frames alone) plus FATFS/SDSPI and album cache rebuild. */
        xTaskCreate(upload_worker_task, "upload_wr", 16384, NULL, 1, NULL);
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    char ssid[32] = {0}, pass[64] = {0};
    nvs_handle_t handle;
    bool has_creds = false;
    if (nvs_open("storage", NVS_READWRITE, &handle) == ESP_OK) {
        size_t s_size = sizeof(ssid), p_size = sizeof(pass);
        if (nvs_get_str(handle, NVS_KEY_SSID, ssid, &s_size) == ESP_OK &&
            nvs_get_str(handle, NVS_KEY_PASS, pass, &p_size) == ESP_OK) {
            has_creds = true;
        }

        /* Restore the touch toggle state. The default is true (touch
         * enabled) if the key has never been written. nvs_get_bool on
         * an absent key returns ESP_ERR_NVS_NOT_FOUND - we treat that
         * as "default on" and skip the setter call entirely. */
        uint8_t touch_enabled = 1;
        if (nvs_get_u8(handle, NVS_KEY_TOUCH_ENABLED, &touch_enabled) == ESP_OK) {
            touch_bsp_set_enabled(touch_enabled != 0);
            ESP_LOGI(TAG, "Restored touch_enabled=%d", (int)touch_enabled);
        }

        nvs_close(handle);
    }

    if (has_creds) {
        ESP_LOGI(TAG, "Stored credentials found. Connecting to %s...", ssid);
        esp_netif_create_default_wifi_sta();
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));

        wifi_config_t sta_config = wifi_config_t_sta(ssid, pass);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
        ESP_ERROR_CHECK(esp_wifi_start());
        /* start_webserver() runs from event_handler on IP_EVENT_STA_GOT_IP
         * so the httpd only starts when the device actually has an IP. */
        sta_connect_fallback_to_ap_after(25 * 1000 * 1000);  /* 25 s */
    } else {
        ESP_LOGI(TAG, "No credentials found. Starting AP mode...");
        esp_netif_create_default_wifi_ap();
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        wifi_config_t wifi_config = {
            .ap = {
                .ssid = "ESP32-Gallery-Config",
                .ssid_len = strlen("ESP32-Gallery-Config"),
                .channel = 1,
                .password = "elephanttrunk",
                .max_connection = 4,
                .authmode = WIFI_AUTH_WPA2_PSK,
            },
        };
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
        ESP_ERROR_CHECK(esp_wifi_start());
        /* AP mode: the IP is always 192.168.4.1 once wifi_start returns, so
         * we can start the httpd immediately. */
        start_webserver();
    }
}

const char *wifi_manager_get_ssid(void)
{
    return s_ssid;
}

char *wifi_manager_get_ip(char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) return buf;
    /* resolve_display_ip() takes wifi mode into account so this returns
     * "192.168.4.1" in AP mode (the static AP default) and the cached
     * STA IP otherwise - matching what /status reports. */
    resolve_display_ip(buf, buf_len);
    return buf;
}

bool wifi_manager_consume_ssid_changed(void)
{
    /* Atomic read-and-clear. The only writer is the wifi event task
     * (single producer); main.c is the only consumer (single consumer),
     * so a plain read-modify-write is safe even on a 32-bit bool. */
    bool was = s_ssid_changed;
    s_ssid_changed = false;
    return was;
}

bool wifi_manager_consume_display_pending(void)
{
    taskENTER_CRITICAL(&s_display_mux);
    bool was = s_update_display_pending;
    s_update_display_pending = false;
    taskEXIT_CRITICAL(&s_display_mux);
    return was;
}

size_t wifi_manager_get_pending_image(char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) return 0;
    taskENTER_CRITICAL(&s_display_mux);
    size_t n = strlcpy(buf, s_next_image, buf_len);
    taskEXIT_CRITICAL(&s_display_mux);
    return n;
}

size_t wifi_manager_get_current_image(char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) return 0;
    taskENTER_CRITICAL(&s_display_mux);
    size_t n = strlcpy(buf, s_next_image, buf_len);
    taskEXIT_CRITICAL(&s_display_mux);
    return n;
}

/* ---------------------------------------------------------------- backfill removed
 *
 * The boot-time thumb-backfill task was deleted because it ran into
 * a v6.0.2 wifi softAP race (it spent ~1 s per file in the lodepng
 * decoder/encoder, starving the WiFi ppTask and corrupting the
 * softAP's connection-node linked list). Thumbs are now generated
 * only at upload time by the upload worker (see
 * thumb_generate_for_png in upload_worker_task). Photos that were on
 * the SD card before the thumb code shipped have no thumb file;
 * thumb_handler falls back to serving the original in that case. To
 * force-regenerate thumbnails for existing photos, re-upload them
 * through the web UI. */

/* ---------------------------------------------------------------- cache
 *
 * The cache functions. All run with a spinlock held because the
 * projects_handler (httpd worker task, priority 5) and the cache
 * refresher (boot-time main task, or the upload worker) both touch
 * the array. Critical sections are tiny - just an array scan and
 * a pointer swap - so a spinlock is faster and simpler than a
 * mutex. */

/* Free every entry's heap JSON buffer. Caller must hold the
 * spinlock. */
static void album_cache_clear_locked(void)
{
    for (int i = 0; i < s_album_cache_count; i++) {
        free(s_album_cache[i].json);
        s_album_cache[i].json = NULL;
    }
    s_album_cache_count = 0;
}



/* Build a JSON array of all cached album folder names (e.g. ["family","projects"]).
 * Caller owns the returned string and must free() it. Zero SD card I/O. */
static char *album_cache_list_albums_json(void)
{
    if (!s_album_cache_mutex) return strdup("[]");
    xSemaphoreTake(s_album_cache_mutex, portMAX_DELAY);
    size_t cap = (size_t)s_album_cache_count * 36 + 8;
    char *json = malloc(cap);
    if (!json) {
        xSemaphoreGive(s_album_cache_mutex);
        return NULL;
    }
    size_t len = 0;
    json[len++] = '[';
    for (int i = 0; i < s_album_cache_count; i++) {
        if (i > 0) json[len++] = ',';
        size_t flen = strlen(s_album_cache[i].folder);
        json[len++] = '"';
        memcpy(json + len, s_album_cache[i].folder, flen);
        len += flen;
        json[len++] = '"';
    }
    json[len++] = ']';
    json[len] = '\0';
    xSemaphoreGive(s_album_cache_mutex);
    return json;
}

/* Return a freshly-allocated copy of the cached JSON for `folder`, or
 * NULL if no entry exists. Caller owns the returned string and must
 * free() it. Returning a copy avoids a use-after-free if the cache is
 * rebuilt concurrently while httpd_resp_send() is running. */
char *album_cache_lookup(const char *folder)
{
    if (!folder || !s_album_cache_mutex) return NULL;
    char *result = NULL;
    xSemaphoreTake(s_album_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < s_album_cache_count; i++) {
        if (strcmp(s_album_cache[i].folder, folder) == 0 && s_album_cache[i].json) {
            result = strdup(s_album_cache[i].json);
            break;
        }
    }
    xSemaphoreGive(s_album_cache_mutex);
    return result;
}

/* Walk every album on /sd, build its JSON listing (no thumb files),
 * replace the cache. Called from main.c after mount_storage_fs() and
 * after any change to the album set. */
void wifi_manager_refresh_album_cache(void)
{
    if (!s_album_cache_mutex) {
        s_album_cache_mutex = xSemaphoreCreateMutex();
        if (!s_album_cache_mutex) return;
    }

    /* Build the new cache on the stack first, then swap atomically.
     * If any single album scan fails we just skip it - the old
     * cache entry stays in place until we explicitly clear below. */
    album_cache_entry_t new_cache[ALBUM_CACHE_MAX];
    int new_count = 0;
    memset(new_cache, 0, sizeof(new_cache));

    DIR *root = opendir("/sd");
    if (!root) {
        ESP_LOGW(TAG, "album_cache_refresh: /sd not mounted");
        xSemaphoreTake(s_album_cache_mutex, portMAX_DELAY);
        album_cache_clear_locked();
        xSemaphoreGive(s_album_cache_mutex);
        return;
    }
    struct dirent *album_ent;
    while ((album_ent = readdir(root)) != NULL) {
        if (album_ent->d_name[0] == '.') continue;
        if (!is_safe_folder_name(album_ent->d_name)) continue;
        if (is_reserved_route_name(album_ent->d_name)) continue;
        if (new_count >= ALBUM_CACHE_MAX) break;

        char album_path[96];
        snprintf(album_path, sizeof(album_path), "/sd/%s", album_ent->d_name);
        DIR *album = opendir(album_path);
        if (!album) continue;

        enum { JSON_CAP = 4096 };
        char *json = malloc(JSON_CAP);
        if (!json) { closedir(album); continue; }
        /* Zero-init so the leading-comma check at json[1] starts at
         * NUL, not random heap data. */
        memset(json, 0, JSON_CAP);
        size_t len = 1;
        json[0] = '[';

        struct dirent *file_ent;
        while ((file_ent = readdir(album)) != NULL) {
            if (file_ent->d_name[0] == '.') continue;
            if (strstr(file_ent->d_name, ".thumb.") != NULL) continue;
            size_t flen = strlen(file_ent->d_name);
            if (len + flen + 5 >= JSON_CAP) break;
            if (json[1] != '\0') json[len++] = ',';
            json[len++] = '"';
            memcpy(json + len, file_ent->d_name, flen);
            len += flen;
            json[len++] = '"';
        }
        closedir(album);
        json[len++] = ']';
        json[len]   = '\0';

        /* Copy the folder name. album_ent->d_name is null-terminated
         * by the FAT readdir implementation; we still cap to the
         * destination size. snprintf avoids the strncpy
         * truncation-warning that GCC 15 promotes to -Werror. */
        snprintf(new_cache[new_count].folder,
                 sizeof(new_cache[0].folder), "%s", album_ent->d_name);
        new_cache[new_count].json = json;
        new_count++;
    }
    closedir(root);

    /* Swap into the live cache. Free the old entries' JSON. */
    xSemaphoreTake(s_album_cache_mutex, portMAX_DELAY);
    album_cache_clear_locked();
    for (int i = 0; i < new_count; i++) {
        s_album_cache[i] = new_cache[i];
    }
    s_album_cache_count = new_count;
    xSemaphoreGive(s_album_cache_mutex);

    ESP_LOGI(TAG, "album cache rebuilt: %d entries", new_count);
}
