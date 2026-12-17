/*
 * users.c - user store + access control (see users.h for design)
 *
 * The /sd/.users file is JSONL: one user object per line, easy to
 * hand-edit on a PC (pop the SD card, edit in a text editor). The
 * password is stored as a PBKDF2-HMAC-SHA256 hash with a per-user
 * random salt - verifiable but not recoverable.
 *
 * The hash uses ESP32-S3's hardware SHA peripheral via the ROM
 * ets_sha_* functions (see esp_rom/esp32s3/rom/sha.h). PBKDF2 with
 * 10,000 iterations takes ~30-50 ms on ESP32-S3 @ 240 MHz, which
 * is fine for a softAP-only device.
 */

#include "users.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_http_server.h"
#include "esp32s3/rom/sha.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sys/stat.h"

static const char *TAG = "users";

/* ---------- SHA-256 (hardware) ---------- */

static void sha256_init(SHA_CTX *ctx)
{
    ets_sha_init(ctx, SHA2_256);
}

static void sha256_update(SHA_CTX *ctx, const void *data, size_t len)
{
    ets_sha_update(ctx, (const unsigned char *)data, (uint32_t)len, true);
}

static void sha256_final(SHA_CTX *ctx, uint8_t out[32])
{
    ets_sha_finish(ctx, out);
}

/* ---------- HMAC-SHA256 (RFC 2104) ----------
 *
 * ipad = 0x36 repeated 64 times, opad = 0x5c repeated 64 times.
 *   HMAC(K, m) = SHA256( (K xor opad) || SHA256( (K xor ipad) || m ) )
 * If K is longer than the block size, replace K with SHA256(K).
 */

#define HMAC_BLOCK_SIZE 64

static void hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *msg, size_t msg_len,
                        uint8_t out[32])
{
    uint8_t k_block[HMAC_BLOCK_SIZE];
    uint8_t inner_pad[HMAC_BLOCK_SIZE];
    uint8_t outer_pad[HMAC_BLOCK_SIZE];
    SHA_CTX ctx;
    uint8_t inner_hash[32];

    memset(k_block, 0, sizeof(k_block));
    if (key_len > HMAC_BLOCK_SIZE) {
        /* K is too long; hash it first to get a 32-byte key. */
        sha256_init(&ctx);
        sha256_update(&ctx, key, key_len);
        sha256_final(&ctx, k_block);
    } else {
        memcpy(k_block, key, key_len);
    }

    for (int i = 0; i < HMAC_BLOCK_SIZE; i++) {
        inner_pad[i] = k_block[i] ^ 0x36;
        outer_pad[i] = k_block[i] ^ 0x5c;
    }

    /* inner = SHA256(inner_pad || msg) */
    sha256_init(&ctx);
    sha256_update(&ctx, inner_pad, HMAC_BLOCK_SIZE);
    sha256_update(&ctx, msg, msg_len);
    sha256_final(&ctx, inner_hash);

    /* outer = SHA256(outer_pad || inner) */
    sha256_init(&ctx);
    sha256_update(&ctx, outer_pad, HMAC_BLOCK_SIZE);
    sha256_update(&ctx, inner_hash, 32);
    sha256_final(&ctx, out);
}

/* ---------- PBKDF2-HMAC-SHA256 (RFC 2898) ----------
 *
 *   DK = T1 || T2 || ... || Tdklen/hlen
 *   Ti = F(P, S, c, i)
 *   F(P, S, c, i) = U1 xor U2 xor ... xor Uc
 *   U1 = HMAC(P, S || INT(i))
 *   Uj = HMAC(P, U(j-1))
 *
 * INT(i) is the 4-byte big-endian iteration counter.
 *
 * For our 32-byte output (one hlen block) we only need i=1.
 */

static void pbkdf2_hmac_sha256(const uint8_t *pw, size_t pw_len,
                               const uint8_t *salt, size_t salt_len,
                               uint32_t iterations,
                               uint8_t out[32])
{
    uint8_t U[32];
    uint8_t T[32];
    uint8_t salt_i[64];
    uint32_t i_block;

    /* U1 = HMAC(P, S || INT(1)) */
    memcpy(salt_i, salt, salt_len);
    i_block = 1;
    salt_i[salt_len + 0] = (uint8_t)(i_block >> 24);
    salt_i[salt_len + 1] = (uint8_t)(i_block >> 16);
    salt_i[salt_len + 2] = (uint8_t)(i_block >> 8);
    salt_i[salt_len + 3] = (uint8_t)(i_block);

    hmac_sha256(pw, pw_len, salt_i, salt_len + 4, U);
    memcpy(T, U, 32);

    /* Uj = HMAC(P, U(j-1)) for j = 2..c */
    for (uint32_t j = 1; j < iterations; j++) {
        hmac_sha256(pw, pw_len, U, 32, U);
        for (int k = 0; k < 32; k++) T[k] ^= U[k];
    }

    memcpy(out, T, 32);
}

/* ---------- Hex helpers ---------- */

static void hex_encode(const uint8_t *in, size_t in_len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < in_len; i++) {
        out[2 * i + 0] = hex[(in[i] >> 4) & 0x0f];
        out[2 * i + 1] = hex[ in[i]       & 0x0f];
    }
    out[2 * in_len] = '\0';
}

static bool hex_decode(const char *in, size_t in_len, uint8_t *out, size_t out_cap)
{
    if (in_len % 2 != 0 || in_len / 2 > out_cap) return false;
    for (size_t i = 0; i < in_len / 2; i++) {
        char a = in[2 * i];
        char b = in[2 * i + 1];
        uint8_t av = (a >= '0' && a <= '9') ? (a - '0') :
                     (a >= 'a' && a <= 'f') ? (a - 'a' + 10) :
                     (a >= 'A' && a <= 'F') ? (a - 'A' + 10) : 0xff;
        uint8_t bv = (b >= '0' && b <= '9') ? (b - '0') :
                     (b >= 'a' && b <= 'f') ? (b - 'a' + 10) :
                     (b >= 'A' && b <= 'F') ? (b - 'A' + 10) : 0xff;
        if (av == 0xff || bv == 0xff) return false;
        out[i] = (av << 4) | bv;
    }
    return true;
}

/* ---------- User store (in-memory + file-backed) ---------- */

typedef struct {
    char        username[USER_NAME_MAX + 1];
    access_level_t level;
    uint8_t     salt[USER_SALT_BYTES];
    uint8_t     hash[USER_HASH_BYTES];
    uint32_t    iterations;
} user_record_t;

typedef struct {
    char         token_hex[USER_TOKEN_HEX];
    access_level_t level;
    char         username[USER_NAME_MAX + 1];
} session_record_t;

static user_record_t  s_users[USERS_MAX];
static int            s_user_count = 0;
static session_record_t s_sessions[USERS_MAX * 2];  /* allow 2 sessions/user */
static int            s_session_count = 0;
static SemaphoreHandle_t s_mutex = NULL;
static SemaphoreHandle_t s_sha_mutex = NULL;  /* guards ROM hardware SHA peripheral */

static bool s_initialized = false;

/* Parse one JSONL line. Recognizes fields:
 *   u  username (string, required)
 *   l  level (number, required)
 *   s  salt (hex string, required)
 *   h  hash (hex string, required)
 *   i  iterations (number, optional, default 10000)
 * Returns true on success. */
static bool parse_user_line(const char *line, user_record_t *out)
{
    /* Naive JSON parse: look for key/value pairs inside a {...}
     * object. We don't need full JSON for our own well-formed file -
     * this is hand-edit-friendly validation only.
     *
     * NOTE: the previous version of this parser started the per-field
     * loop immediately on the leading '{' and returned false because
     * '{' isn't a '"'. That meant EVERY saved line was rejected on
     * boot, s_user_count stayed at 0, users_init() fell through to
     * the bootstrap path, and the device shipped with a fresh
     * `admin`/`admin` account that overwrote whatever real users had
     * been created. The symptom was that "any password works" for
     * admin: the only user in the store was the freshly-created
     * bootstrap one with the default password - and any user that
     * had been "saved" via /users never actually persisted because
     * save_users_file() ran successfully but the file was unreadable
     * on next boot. Always skip the leading '{' and stop at the
     * trailing '}'. */
    const char *p = line;
    memset(out, 0, sizeof(*out));
    out->iterations = USER_PBKDF2_ITERS;

    /* Skip leading whitespace and the opening '{'. */
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '{') return false;
    p++;

    while (*p) {
        /* Skip whitespace and the field separator (','). The opening
         * '{' has already been consumed above. */
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        /* End-of-object: trailing '}' or end of string. */
        if (*p == '}' || *p == '\0') break;
        if (*p != '"') return false;
        p++;
        char key[16] = {0};
        size_t ki = 0;
        while (*p && *p != '"' && ki < sizeof(key) - 1) key[ki++] = *p++;
        if (*p != '"') return false;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != ':') return false;
        p++;
        while (*p == ' ' || *p == '\t') p++;

        if (strcmp(key, "u") == 0) {
            if (*p != '"') return false;
            p++;
            size_t i = 0;
            while (*p && *p != '"' && i < USER_NAME_MAX) {
                out->username[i++] = *p++;
            }
            out->username[i] = '\0';
            if (*p != '"') return false;
            p++;
        } else if (strcmp(key, "l") == 0) {
            int lvl = 0;
            while (*p >= '0' && *p <= '9') {
                lvl = lvl * 10 + (*p - '0');
                p++;
            }
            out->level = (access_level_t)lvl;
        } else if (strcmp(key, "s") == 0) {
            if (*p != '"') return false;
            p++;
            char hex[USER_SALT_BYTES * 2 + 1];
            size_t i = 0;
            while (*p && *p != '"' && i < sizeof(hex) - 1) hex[i++] = *p++;
            hex[i] = '\0';
            if (*p != '"') return false;
            p++;
            if (!hex_decode(hex, i, out->salt, sizeof(out->salt))) return false;
        } else if (strcmp(key, "h") == 0) {
            if (*p != '"') return false;
            p++;
            char hex[USER_HASH_BYTES * 2 + 1];
            size_t i = 0;
            while (*p && *p != '"' && i < sizeof(hex) - 1) hex[i++] = *p++;
            hex[i] = '\0';
            if (*p != '"') return false;
            p++;
            if (!hex_decode(hex, i, out->hash, sizeof(out->hash))) return false;
            /* Reject records whose hash was never actually computed
             * (e.g. an early-boot firmware wrote all-zero bytes when
             * PBKDF2 failed silently). An all-zero hash would match
             * ANY password with an empty hash, or no password at all,
             * which is a hard fail. Better to drop the entry and let
             * users_init() recreate the bootstrap admin if that was
             * the only record. */
            bool all_zero = true;
            for (int j = 0; j < USER_HASH_BYTES; j++) {
                if (out->hash[j] != 0) { all_zero = false; break; }
            }
            if (all_zero) return false;
        } else if (strcmp(key, "i") == 0) {
            unsigned int it = 0;
            while (*p >= '0' && *p <= '9') {
                it = it * 10 + (*p - '0');
                p++;
            }
            out->iterations = it;
        } else {
            /* Skip unknown field (string or number). */
            if (*p == '"') {
                p++;
                while (*p && *p != '"') p++;
                if (*p == '"') p++;
            } else {
                while (*p && *p != ',' && *p != '}') p++;
            }
        }
        while (*p == ' ' || *p == '\t') p++;
    }

    return out->username[0] != '\0';
}

/* Write the in-memory user list to /sd/.users, replacing the file. */
static esp_err_t save_users_file(void)
{
    FILE *f = fopen(USERS_FILE_PATH, "w");
    if (!f) {
        ESP_LOGE(TAG, "save_users_file: fopen(%s) failed", USERS_FILE_PATH);
        return ESP_FAIL;
    }
    for (int i = 0; i < s_user_count; i++) {
        char salt_hex[USER_SALT_BYTES * 2 + 1];
        char hash_hex[USER_HASH_BYTES * 2 + 1];
        hex_encode(s_users[i].salt, USER_SALT_BYTES, salt_hex);
        hex_encode(s_users[i].hash, USER_HASH_BYTES, hash_hex);
        fprintf(f, "{\"u\":\"%s\",\"l\":%d,\"s\":\"%s\",\"h\":\"%s\",\"i\":%lu}\n",
                s_users[i].username,
                (int)s_users[i].level,
                salt_hex,
                hash_hex,
                (unsigned long)s_users[i].iterations);
    }
    fclose(f);
    return ESP_OK;
}

/* Read /sd/.users into memory. Creates a default admin if missing. */
esp_err_t users_init(void)
{
    if (s_initialized) return ESP_OK;

    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) return ESP_ERR_NO_MEM;
    }
    if (!s_sha_mutex) {
        s_sha_mutex = xSemaphoreCreateMutex();
        if (!s_sha_mutex) return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    /* Make sure the SD card is mounted and the file is reachable. */
    struct stat st;
    bool need_create_default = (stat(USERS_FILE_PATH, &st) != 0);

    if (!need_create_default) {
        FILE *f = fopen(USERS_FILE_PATH, "r");
        if (!f) {
            need_create_default = true;
        } else {
            char line[512];
            s_user_count = 0;
            int malformed = 0;
            int line_no = 0;
            while (fgets(line, sizeof(line), f) && s_user_count < USERS_MAX) {
                line_no++;
                /* Strip newline + whitespace. */
                size_t end = strlen(line);
                while (end > 0 && (line[end-1] == '\n' || line[end-1] == '\r' ||
                                    line[end-1] == ' '  || line[end-1] == '\t')) {
                    line[--end] = '\0';
                }
                if (line[0] == '\0' || line[0] == '#') {
                    ESP_LOGD(TAG, "users_init: line %d blank/comment, skip", line_no);
                    continue;
                }

                user_record_t rec;
                if (parse_user_line(line, &rec)) {
                    ESP_LOGI(TAG, "users_init: imported user='%s' level=%d (line %d, %u chars)",
                             rec.username, (int)rec.level, line_no, (unsigned)strlen(line));
                    s_users[s_user_count++] = rec;
                } else {
                    ESP_LOGW(TAG, "users_init: skipping malformed line %d (len=%u): %.120s%s",
                             line_no, (unsigned)strlen(line), line,
                             strlen(line) > 120 ? "..." : "");
                    malformed++;
                }
            }
            fclose(f);
            ESP_LOGI(TAG, "users_init: loaded %d users (%d malformed skipped of %d total lines)",
                     s_user_count, malformed, line_no);
            /* If any lines were malformed (all-zero hash from a
             * previous broken firmware, truncated line, JSON syntax
             * error, etc.) rewrite the file with only the valid
             * entries. Otherwise the file keeps growing with junk
             * every boot and the operator has to hand-edit the SD
             * card to recover. The rewrite happens with the mutex
             * held, so save_users_file() can't race with a concurrent
             * users_add() / users_change_password(). */
            if (malformed > 0 && s_user_count > 0) {
                esp_err_t err = save_users_file();
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "users_init: failed to rewrite clean users file");
                } else {
                    ESP_LOGI(TAG, "users_init: rewrote %s with %d valid users",
                             USERS_FILE_PATH, s_user_count);
                }
            }
        }
    }

    if (need_create_default || s_user_count == 0) {
        /* Create the bootstrap admin with default credentials. */
        memset(&s_users[0], 0, sizeof(s_users[0]));
        strncpy(s_users[0].username, "admin", USER_NAME_MAX);
        s_users[0].level = ACCESS_ADMIN;
        s_users[0].iterations = USER_PBKDF2_ITERS;
        esp_fill_random(s_users[0].salt, USER_SALT_BYTES);
        pbkdf2_hmac_sha256((const uint8_t *)"admin", 5,
                           s_users[0].salt, USER_SALT_BYTES,
                           s_users[0].iterations,
                           s_users[0].hash);
        s_user_count = 1;
        esp_err_t err = save_users_file();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "users_init: failed to write default admin");
            xSemaphoreGive(s_mutex);
            return err;
        }
        ESP_LOGW(TAG, "=================================================");
        ESP_LOGW(TAG, " BOOTSTRAP admin created: username=admin password=admin");
        ESP_LOGW(TAG, " Change the password via the web UI after first login.");
        ESP_LOGW(TAG, "=================================================");
    }

    s_initialized = true;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

bool users_authenticate(const char *username, const char *password,
                       access_level_t *out_level)
{
    if (!s_initialized || !username || !password) return false;

    /* Copy the user's record under s_mutex, then release s_mutex BEFORE
     * running the ~30-50 ms PBKDF2 loop so concurrent HTTP session checks
     * are never stalled during a login. */
    user_record_t rec;
    bool found = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_user_count; i++) {
        if (strcmp(s_users[i].username, username) == 0) {
            rec = s_users[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_mutex);

    if (!found) {
        /* Avoid timing attacks: still do a dummy hash unlocked (guarded by
         * s_sha_mutex for the hardware SHA peripheral). */
        uint8_t dummy_salt[USER_SALT_BYTES] = {0};
        uint8_t dummy_hash[32];
        xSemaphoreTake(s_sha_mutex, portMAX_DELAY);
        pbkdf2_hmac_sha256((const uint8_t *)password, strlen(password),
                           dummy_salt, USER_SALT_BYTES,
                           USER_PBKDF2_ITERS, dummy_hash);
        xSemaphoreGive(s_sha_mutex);
        return false;
    }

    uint8_t computed[32];
    xSemaphoreTake(s_sha_mutex, portMAX_DELAY);
    pbkdf2_hmac_sha256((const uint8_t *)password, strlen(password),
                       rec.salt, USER_SALT_BYTES,
                       rec.iterations,
                       computed);
    xSemaphoreGive(s_sha_mutex);

    uint8_t diff = 0;
    for (int j = 0; j < 32; j++) {
        diff |= computed[j] ^ rec.hash[j];
    }
    bool ok = (diff == 0);
    if (ok && out_level) *out_level = rec.level;
    return ok;
}

char *users_login(const char *username, const char *password)
{
    access_level_t level;
    if (!users_authenticate(username, password, &level)) return NULL;

    /* Generate a 32-byte random token, hex-encode it. */
    uint8_t token_raw[USER_TOKEN_BYTES];
    esp_fill_random(token_raw, USER_TOKEN_BYTES);
    char *token_hex = malloc(USER_TOKEN_HEX);
    if (!token_hex) return NULL;
    hex_encode(token_raw, USER_TOKEN_BYTES, token_hex);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_session_count >= (int)(USERS_MAX * 2)) {
        /* Full - kick the oldest. */
        for (int i = 1; i < s_session_count; i++) {
            s_sessions[i - 1] = s_sessions[i];
        }
        s_session_count--;
    }
    strncpy(s_sessions[s_session_count].token_hex, token_hex, USER_TOKEN_HEX - 1);
    s_sessions[s_session_count].token_hex[USER_TOKEN_HEX - 1] = '\0';
    s_sessions[s_session_count].level = level;
    strncpy(s_sessions[s_session_count].username, username, USER_NAME_MAX);
    s_session_count++;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "login: user='%s' level=%d", username, (int)level);
    return token_hex;
}

void users_logout(const char *token_hex)
{
    if (!s_initialized || !token_hex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_session_count; i++) {
        if (strcmp(s_sessions[i].token_hex, token_hex) == 0) {
            for (int j = i; j < s_session_count - 1; j++) {
                s_sessions[j] = s_sessions[j + 1];
            }
            s_session_count--;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
}

access_level_t users_session_level(const char *token_hex)
{
    if (!s_initialized || !token_hex || token_hex[0] == '\0') {
        return ACCESS_WEARER;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    access_level_t lvl = ACCESS_WEARER;
    for (int i = 0; i < s_session_count; i++) {
        if (strcmp(s_sessions[i].token_hex, token_hex) == 0) {
            lvl = s_sessions[i].level;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
    return lvl;
}

/* (Session username lookups now go through users_get_session().) */

esp_err_t users_add(const char *username, const char *password,
                    access_level_t level)
{
    if (!s_initialized) return ESP_FAIL;
    if (!username || !password || !*username || !*password) return ESP_ERR_INVALID_ARG;
    if (level < ACCESS_WEARER || level > ACCESS_ADMIN) return ESP_ERR_INVALID_ARG;
    if (strlen(username) > USER_NAME_MAX) return ESP_ERR_INVALID_ARG;
    if (strlen(username) >= USER_NAME_MAX) return ESP_ERR_INVALID_ARG;
    /* Disallow '/', '\\', ':', '"', ',', control chars - keep it
     * filename-safe and JSONL-safe. */
    for (const char *p = username; *p; p++) {
        if (*p < 0x20 || *p == '/' || *p == '\\' || *p == ':' ||
            *p == '"' || *p == ',') {
            return ESP_ERR_INVALID_ARG;
        }
    }

    user_record_t rec = {0};
    strncpy(rec.username, username, USER_NAME_MAX);
    rec.level = level;
    rec.iterations = USER_PBKDF2_ITERS;
    esp_fill_random(rec.salt, USER_SALT_BYTES);
    xSemaphoreTake(s_sha_mutex, portMAX_DELAY);
    pbkdf2_hmac_sha256((const uint8_t *)password, strlen(password),
                       rec.salt, USER_SALT_BYTES,
                       rec.iterations, rec.hash);
    xSemaphoreGive(s_sha_mutex);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_user_count >= USERS_MAX) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_SUPPORTED;
    }
    for (int i = 0; i < s_user_count; i++) {
        if (strcmp(s_users[i].username, username) == 0) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_INVALID_STATE;  /* already exists */
        }
    }
    s_users[s_user_count++] = rec;
    esp_err_t err = save_users_file();
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t users_delete(const char *username)
{
    if (!s_initialized || !username) return ESP_FAIL;
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    /* Refuse to delete the last admin (preventing lockout). */
    bool is_admin = false;
    int admins = 0;
    for (int i = 0; i < s_user_count; i++) {
        if (s_users[i].level == ACCESS_ADMIN) {
            admins++;
            if (strcmp(s_users[i].username, username) == 0) {
                is_admin = true;
            }
        }
    }
    if (is_admin && admins <= 1) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_STATE;  /* can't delete last admin */
    }

    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < s_user_count; i++) {
        if (strcmp(s_users[i].username, username) == 0) {
            for (int j = i; j < s_user_count - 1; j++) {
                s_users[j] = s_users[j + 1];
            }
            s_user_count--;
            /* Invalidate any sessions for this user. */
            for (int k = s_session_count - 1; k >= 0; k--) {
                if (strcmp(s_sessions[k].username, username) == 0) {
                    for (int l = k; l < s_session_count - 1; l++) {
                        s_sessions[l] = s_sessions[l + 1];
                    }
                    s_session_count--;
                }
            }
            err = save_users_file();
            break;
        }
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t users_change_password(const char *username, const char *new_password)
{
    if (!s_initialized || !username || !new_password || !*new_password) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(new_password) > 128) return ESP_ERR_INVALID_ARG;
    /* Pre-compute the new salt + PBKDF2 hash outside s_mutex so concurrent
     * HTTP session checks aren't stalled. */
    uint8_t new_salt[USER_SALT_BYTES];
    uint8_t new_hash[USER_HASH_BYTES];
    esp_fill_random(new_salt, USER_SALT_BYTES);
    xSemaphoreTake(s_sha_mutex, portMAX_DELAY);
    pbkdf2_hmac_sha256((const uint8_t *)new_password,
                       strlen(new_password),
                       new_salt, USER_SALT_BYTES,
                       USER_PBKDF2_ITERS,
                       new_hash);
    xSemaphoreGive(s_sha_mutex);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < s_user_count; i++) {
        if (strcmp(s_users[i].username, username) == 0) {
            memcpy(s_users[i].salt, new_salt, USER_SALT_BYTES);
            memcpy(s_users[i].hash, new_hash, USER_HASH_BYTES);
            s_users[i].iterations = USER_PBKDF2_ITERS;
            err = save_users_file();
            break;
        }
    }
    xSemaphoreGive(s_mutex);
    return err;
}

int users_list_json(char *buf, size_t buf_len)
{
    if (!s_initialized || !buf || buf_len == 0) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int written = 0;
    int n = snprintf(buf, buf_len, "[");
    if (n < 0 || n >= (int)buf_len) { xSemaphoreGive(s_mutex); return 0; }
    written += n;
    for (int i = 0; i < s_user_count && written < (int)buf_len; i++) {
        n = snprintf(buf + written, buf_len - written,
                     "%s{\"u\":\"%s\",\"l\":%d}",
                     i == 0 ? "" : ",",
                     s_users[i].username,
                     (int)s_users[i].level);
        if (n < 0 || n >= (int)(buf_len - written)) {
            xSemaphoreGive(s_mutex);
            return 0;
        }
        written += n;
    }
    if (written < (int)buf_len) {
        buf[written++] = ']';
        buf[written] = '\0';
    }
    xSemaphoreGive(s_mutex);
    return written;
}

bool users_any_exist(void)
{
    return s_initialized && s_user_count > 0;
}

/* Extract the session token from a Cookie header into a caller-provided
 * stack buffer (zero heap allocations). Returns true if found. */
static bool extract_session_cookie_buf(const char *cookie_header,
                                       char *out, size_t out_cap)
{
    if (!cookie_header || !out || out_cap == 0) return false;
    out[0] = '\0';
    const char *key = USER_COOKIE_NAME "=";
    size_t key_len = strlen(key);
    const char *p = cookie_header;
    while ((p = strstr(p, key)) != NULL) {
        bool left_ok = (p == cookie_header || p[-1] == ' ' || p[-1] == ';');
        if (left_ok) {
            const char *start = p + key_len;
            const char *end = start;
            while (*end && *end != ';' && *end != ' ' && *end != '\r' &&
                   *end != '\n') end++;
            size_t len = (size_t)(end - start);
            if (len == 0 || len >= out_cap) return false;
            memcpy(out, start, len);
            out[len] = '\0';
            return true;
        }
        p += key_len;
    }
    return false;
}

bool users_get_session(httpd_req_t *req, access_level_t *out_level,
                       char *out_username, size_t username_cap)
{
    if (out_level) *out_level = ACCESS_WEARER;
    if (out_username && username_cap > 0) out_username[0] = '\0';
    if (!s_initialized || !req) return false;

    int clen = httpd_req_get_hdr_value_len(req, "Cookie");
    if (clen <= 0) return false;

    char cookie_hdr[256] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie_hdr, sizeof(cookie_hdr) - 1) != ESP_OK) {
        return false;
    }

    char token[USER_TOKEN_HEX];
    if (!extract_session_cookie_buf(cookie_hdr, token, sizeof(token))) {
        return false;
    }

    bool found = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_session_count; i++) {
        if (strcmp(s_sessions[i].token_hex, token) == 0) {
            if (out_level) *out_level = s_sessions[i].level;
            if (out_username && username_cap > 0) {
                strlcpy(out_username, s_sessions[i].username, username_cap);
            }
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
    return found;
}

access_level_t users_check_request(httpd_req_t *req)
{
    access_level_t lvl = ACCESS_WEARER;
    users_get_session(req, &lvl, NULL, 0);
    return lvl;
}

bool users_request_username(httpd_req_t *req, char *out, size_t out_len)
{
    return users_get_session(req, NULL, out, out_len);
}

bool users_is_authenticated(httpd_req_t *req)
{
    return users_get_session(req, NULL, NULL, 0);
}