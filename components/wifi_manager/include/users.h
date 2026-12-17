#ifndef USERS_H
#define USERS_H

/*
 * User store + access control for the wifi_manager web UI.
 *
 * Users live in /sd/.users (one JSON object per line, JSONL). Each
 * record carries username, access level, per-user salt, and a
 * PBKDF2-HMAC-SHA256 hash of the password. The file is readable on
 * a PC (pop the SD card) but the password is never recoverable in
 * plaintext - only verifiable by re-running the same hash.
 *
 * Access levels (lowest to highest):
 *   WEARER  - view-only (status screen, gallery thumbnail browse)
 *   USER    - can select a tile and push it to the panel via /set_display
 *   ADMIN   - upload/delete/push + WiFi management + user management
 *
 * Sessions are server-side: POST /login returns an opaque token;
 * subsequent requests send it as Cookie: session=<token>. Tokens are
 * 32-byte random hex, kept in an in-memory hash map. Lost on reboot
 * (user logs in again, which is fine on a softAP-only device).
 *
 * PBKDF2 cost: 10,000 iterations of HMAC-SHA256, 32-byte output,
 * 16-byte random salt. ~30-50 ms per auth on ESP32-S3 @ 240 MHz
 * using the hardware SHA peripheral (ets_sha_* ROM functions).
 * 10k iterations is the right balance for a softAP-only threat
 * model: resistant to brute-force if the SD card is pulled, but
 * doesn't noticeably delay legitimate logins.
 */

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Forward declaration to avoid pulling esp_http_server.h into this
 * header (which would chain-include into everything that uses users.h). */
struct httpd_req;
typedef struct httpd_req httpd_req_t;

#define USERS_FILE_PATH     "/sd/.users"
#define USERS_MAX           16
#define USER_NAME_MAX       32
#define USER_SALT_BYTES     16
#define USER_HASH_BYTES     32
#define USER_TOKEN_BYTES    32      /* 32 bytes -> 64 hex chars + NUL */
#define USER_TOKEN_HEX      (USER_TOKEN_BYTES * 2 + 1)
#define USER_PBKDF2_ITERS   10000
#define USER_COOKIE_NAME    "session"

typedef enum {
    ACCESS_WEARER = 0,
    ACCESS_USER   = 1,
    ACCESS_ADMIN  = 2,
} access_level_t;

/* Initialize the user store. Loads /sd/.users; if missing, creates
 * it with a single default admin (username "admin", password "admin").
 * Must be called after the SD card is mounted. Idempotent. */
esp_err_t users_init(void);

/* Authenticate a user. Used by login flow. Returns true and writes
 * the access level to *out_level on success. */
bool users_authenticate(const char *username, const char *password,
                       access_level_t *out_level);

/* Issue a session token. Returns a malloc'd hex string the caller
 * passes to the browser in a Set-Cookie header, or NULL on auth
 * failure. Free with free(). */
char *users_login(const char *username, const char *password);

/* Invalidate a session token (logout). Unknown tokens are ignored. */
void users_logout(const char *token_hex);

/* Resolve a session token to its access level. Returns ACCESS_WEARER
 * for unknown / expired / malformed tokens (i.e. unauthenticated). */
access_level_t users_session_level(const char *token_hex);

/* Admin-only (HTTP handler should gate on users_session_level >= ADMIN).
 * Adds a user with the given plaintext password. Returns ESP_ERR_INVALID_ARG
 * on bad input, ESP_ERR_NO_MEM, ESP_ERR_NOT_SUPPORTED if the store is full. */
esp_err_t users_add(const char *username, const char *password,
                    access_level_t level);

/* Admin-only. Removes a user. The bootstrap admin cannot be removed
 * while it's the only admin in the store (prevents lockout). */
esp_err_t users_delete(const char *username);

/* Change a password. The web UI allows users to change their own
 * password; admins can change anyone's. */
esp_err_t users_change_password(const char *username, const char *new_password);

/* For the user-management tab UI. Writes a JSON array of
 * {"u":"<name>","l":<level>} objects (without password data) into
 * buf. Returns the number of bytes written (excluding NUL), or the
 * required size if buf is too small (like snprintf). */
int users_list_json(char *buf, size_t buf_len);

/* Returns true if any user exists in the store. Used to decide
 * whether the /login page should show a "create first admin" hint
 * vs. just the login form. Always true after users_init() (it
 * creates the default admin if the file was missing). */
bool users_any_exist(void);

/* Single-pass, zero-malloc session lookup from an HTTP request's Cookie
 * header. Returns true if the request carries a valid active session,
 * optionally populating *out_level and copying the username into
 * out_username (NUL-terminated). On false, *out_level is set to
 * ACCESS_WEARER and out_username[0] to '\0'. */
bool users_get_session(httpd_req_t *req, access_level_t *out_level,
                       char *out_username, size_t username_cap);

/* Read the session cookie from an HTTP request and return the
 * user's access level. Returns ACCESS_WEARER for missing / invalid
 * cookies. */
access_level_t users_check_request(httpd_req_t *req);

/* True if the request carries a session cookie that maps to a real
 * session record. Distinct from users_check_request() >= some_level:
 * a wearer (level 0) IS authenticated, they just have the lowest
 * privilege. Used by the config_page_handler to decide whether to
 * redirect to /login. */
bool users_is_authenticated(httpd_req_t *req);

/* Read the session cookie and copy the username into `out` (NUL-terminated).
 * Returns true if logged in, false otherwise (sets out[0] = '\0'). */
bool users_request_username(httpd_req_t *req, char *out, size_t out_len);

#endif /* USERS_H */
