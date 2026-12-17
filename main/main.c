/*
 * Display-only launcher for the Waveshare ESP32-S3-Touch-AMOLED-1.43.
 *
 * The panel shows the current WiFi network name and IP address. When the
 * device associates with a NEW SSID, the screen updates automatically.
 * The web UI (built into wifi_manager) is used for everything else:
 * importing photos, browsing albums, toggling touch, etc.
 *
 * Boot sequence:
 *   1. wifi_manager_init()      - NVS + wifi (AP or STA) + httpd
 *   2. waveshare_lcd_init()     - panel + LVGL + touch
 *   3. mount_storage_fs()       - SD card so the web UI can serve images
 *   4. build_loader()           - brief "Booting" spinner
 *   5. build_wifi_info_scr()    - shows SSID + IP, refreshes on change
 *
 * The wifi-info screen is a LVGL timer-polled view of the cached
 * SSID/IP in wifi_manager. The web UI can also push a single photo
 * to the panel via /set_display (the "Send selected to display"
 * button) - the LVGL timer picks it up and calls show_photo() to
 * render the photo full-screen. Touch is disabled by default via
 * the web UI toggle (touch_bsp_set_enabled).
 */
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#if !CONFIG_BOARD_WAVESHARE_AMOLED_1_75
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#endif
#include "driver/gpio.h"

#include "lvgl.h"
#include "display_bsp.h"
#include "wifi_manager.h"

static const char *TAG = "display";

#define STORAGE_MOUNT    "/sd"
#define PINK             0xFFB6C1

/* --------------------------------------------------------------------------
 * WiFi info screen
 * --------------------------------------------------------------------------
 *
 * s_wifi_scr is the only persistent screen the firmware uses. It shows:
 *   - the current SSID (or a placeholder when in AP/no-creds mode)
 *   - the current IP address
 *   - the connection status (online / AP mode / disconnected)
 *
 * The screen is rebuilt from scratch whenever the SSID changes (via the
 * wifi_manager s_ssid_changed flag). Within a single connection the IP
 * label updates in place every REFRESH_MS - no flicker, no rebuild cost.
 */

static lv_obj_t *s_wifi_scr;
static lv_obj_t *s_ssid_label;
static lv_obj_t *s_ip_label;
static lv_obj_t *s_status_label;

/* Show the "Connected to <SSID>" / "AP mode" / "Disconnected" line. */
static void update_status_label(void)
{
    if (!s_status_label) return;
    const char *ssid = wifi_manager_get_ssid();

    if (ssid[0] != '\0') {
        lv_label_set_text(s_status_label, "Connected");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(0x6f6), 0);
    } else {
        lv_label_set_text(s_status_label, "Setup AP mode");
        lv_obj_set_style_text_color(s_status_label, lv_color_white(), 0);
    }
}

/* Cache last rendered SSID/IP so the 500 ms polling timer doesn't trigger
 * redundant LVGL label invalidations and QSPI panel flushes while idle. */
static char s_rendered_ssid[33];
static char s_rendered_ip[16];
static bool s_rendered_valid = false;

/* Rebuild the SSID + IP labels from the latest cached values. Only touches
 * LVGL widgets when SSID or IP actually changes. */
static void refresh_wifi_info_labels(void)
{
    if (!s_wifi_scr) return;

    const char *ssid = wifi_manager_get_ssid();
    char ip[16];
    wifi_manager_get_ip(ip, sizeof(ip));

    if (s_rendered_valid &&
        strcmp(ssid, s_rendered_ssid) == 0 &&
        strcmp(ip, s_rendered_ip) == 0) {
        return;
    }

    strlcpy(s_rendered_ssid, ssid, sizeof(s_rendered_ssid));
    strlcpy(s_rendered_ip, ip, sizeof(s_rendered_ip));
    s_rendered_valid = true;

    char line[80];

    if (ssid[0] != '\0') {
        snprintf(line, sizeof(line), "SSID: %s", ssid);
        lv_obj_set_style_text_color(s_ssid_label, lv_color_hex(PINK), 0);
    } else {
        snprintf(line, sizeof(line), "Setup AP");
        lv_obj_set_style_text_color(s_ssid_label, lv_color_white(), 0);
    }
    lv_label_set_text(s_ssid_label, line);

    snprintf(line, sizeof(line), "IP: %s", ip);
    lv_label_set_text(s_ip_label, line);

    update_status_label();
}

/* Build the wifi info screen. Idempotent: reuses the existing screen
 * object if present, otherwise creates a new one.
 *
 * Layout: four labels stacked vertically, each positioned by TOP_MID
 * with explicit y offsets. Earlier attempts used LV_ALIGN_CENTER with
 * relative offsets and small gaps, and the SSID / IP glyph boxes
 * ended up overlapping - "Setup AP" and "192.168.4.1" rendered as
 * garbled superimposed glyphs. The fix:
 *   - SSID and IP use Montserrat 22 (glyph box ~30 px) instead of
 *     Montserrat 28 (~36 px) so there's more headroom for the gap.
 *   - Each label sets pad_top = pad_bottom = 0 explicitly so LVGL's
 *     default 2 px label padding can't inflate the layout.
 *   - Baselines are 70 px apart - far more than the glyph height, so
 *     even with line-height padding there is no overlap.
 *   - The label width is the full DISP_H_RES minus 20 px padding so
 *     text is centred without wrapping. */
#define TITLE_Y    70   /* top edge -> "WiFi" baseline (font 28)    */
#define SSID_Y     180  /* top edge -> SSID baseline  (font 22)    */
#define IP_Y       250  /* top edge -> IP baseline    (font 22)    */
#define STATUS_Y   340  /* top edge -> status line    (font 16)    */

static void build_wifi_info_scr(void)
{
    if (!s_wifi_scr) {
        s_rendered_valid = false;
        s_wifi_scr = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(s_wifi_scr, lv_color_black(), 0);
        lv_obj_clear_flag(s_wifi_scr, LV_OBJ_FLAG_SCROLLABLE);

        /* Title */
        lv_obj_t *title = lv_label_create(s_wifi_scr);
        lv_label_set_text(title, "WiFi");
        lv_obj_set_style_text_color(title, lv_color_hex(PINK), 0);
        lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
        lv_obj_set_style_pad_top(title, 0, 0);
        lv_obj_set_style_pad_bottom(title, 0, 0);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(title, DISP_H_RES);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, TITLE_Y);

        /* SSID label */
        s_ssid_label = lv_label_create(s_wifi_scr);
        lv_obj_set_style_text_color(s_ssid_label, lv_color_hex(PINK), 0);
        lv_obj_set_style_text_font(s_ssid_label, &lv_font_montserrat_22, 0);
        lv_obj_set_style_pad_top(s_ssid_label, 0, 0);
        lv_obj_set_style_pad_bottom(s_ssid_label, 0, 0);
        lv_obj_set_style_pad_left(s_ssid_label, 0, 0);
        lv_obj_set_style_pad_right(s_ssid_label, 0, 0);
        lv_obj_set_style_text_align(s_ssid_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(s_ssid_label, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_ssid_label, DISP_H_RES - 20);
        lv_obj_align(s_ssid_label, LV_ALIGN_TOP_MID, 0, SSID_Y);

        /* IP label */
        s_ip_label = lv_label_create(s_wifi_scr);
        lv_obj_set_style_text_color(s_ip_label, lv_color_white(), 0);
        lv_obj_set_style_text_font(s_ip_label, &lv_font_montserrat_22, 0);
        lv_obj_set_style_pad_top(s_ip_label, 0, 0);
        lv_obj_set_style_pad_bottom(s_ip_label, 0, 0);
        lv_obj_set_style_pad_left(s_ip_label, 0, 0);
        lv_obj_set_style_pad_right(s_ip_label, 0, 0);
        lv_obj_set_style_text_align(s_ip_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(s_ip_label, DISP_H_RES - 20);
        lv_obj_align(s_ip_label, LV_ALIGN_TOP_MID, 0, IP_Y);

        /* Status label */
        s_status_label = lv_label_create(s_wifi_scr);
        lv_obj_set_style_text_color(s_status_label, lv_color_white(), 0);
        lv_obj_set_style_text_font(s_status_label, &lv_font_montserrat_16, 0);
        lv_obj_set_style_pad_top(s_status_label, 0, 0);
        lv_obj_set_style_pad_bottom(s_status_label, 0, 0);
        lv_obj_set_style_pad_left(s_status_label, 0, 0);
        lv_obj_set_style_pad_right(s_status_label, 0, 0);
        lv_obj_set_style_text_align(s_status_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(s_status_label, DISP_H_RES);
        lv_obj_align(s_status_label, LV_ALIGN_TOP_MID, 0, STATUS_Y);
    }

    refresh_wifi_info_labels();
}

/* --------------------------------------------------------------------------
 * Photo screen
 * --------------------------------------------------------------------------
 *
 * Shown when the user clicks "Send selected to display" in the web UI's
 * Browse tab. The firmware's /set_display handler stashes the path in
 * wifi_manager's s_next_image buffer and sets s_update_display_pending;
 * the LVGL timer below polls for that flag, loads the PNG from /sd via
 * the LVGL stdio filesystem driver, and fades into this screen.
 *
 * Persistence model: the photo STAYS on screen until something else
 * replaces it - a new push from the web UI, or the device moving to
 * a new wifi network (which fades back to the wifi info screen). No
 * auto-return timer. The web UI's "Send selected to display" button
 * is the only way to leave the photo view by design.
 */

/* Single image object + the screen it's parented to. Reusing the
 * same lv_img across calls means the previous image's decoded buffer
 * is freed by LVGL when lv_img_set_src replaces it, which keeps PSRAM
 * pressure low. */
static lv_obj_t *s_photo_scr;
static lv_obj_t *s_photo_img;

/* Set to true whenever the photo screen is the active screen so the
 * wifi_info_timer_cb knows not to fade back to the wifi info screen
 * until something explicitly asks it to (e.g. an SSID change). */
static bool s_photo_active = false;

/* The LVGL stdio driver is mounted at 'S' (LV_FS_STDIO_LETTER=83) with
 * empty PATH, so /sd/foo/bar.png becomes "S:/foo/bar.png". Prepend
 * that drive letter to whatever path wifi_manager hands us. */
static void format_lvgl_path(char *out, size_t out_len, const char *sd_path)
{
    if (sd_path[0] == '/') {
        snprintf(out, out_len, "S:%s", sd_path);
    } else {
        snprintf(out, out_len, "S:/%s", sd_path);
    }
}

/* Show the requested photo full-screen. Creates the screen and image
 * on first use, then just re-targets the image src on subsequent
 * invocations. No timer - the photo stays until the user pushes a
 * new one or the wifi changes networks. */
static void show_photo(const char *sd_path)
{
    if (!s_photo_scr) {
        s_photo_scr = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(s_photo_scr, lv_color_black(), 0);
        lv_obj_clear_flag(s_photo_scr, LV_OBJ_FLAG_SCROLLABLE);

        s_photo_img = lv_img_create(s_photo_scr);
        /* The image keeps its source aspect ratio and is centred
         * inside the 466x466 screen. Portraits get letterboxed top/
         * bottom, landscapes get pillarboxed L/R, squares fill the
         * panel exactly. lv_img does not have an inner-align API in
         * LVGL v8 - the image's draw position is determined by the
         * lv_obj_align we set below. */
        lv_obj_align(s_photo_img, LV_ALIGN_CENTER, 0, 0);
    }

    char lvgl_path[168];
    format_lvgl_path(lvgl_path, sizeof(lvgl_path), sd_path);
    ESP_LOGI(TAG, "Loading photo: %s", lvgl_path);
    lv_img_set_src(s_photo_img, lvgl_path);

    /* Only fade in on the very first photo (or when leaving the wifi
     * info screen for the first time). Subsequent pushes while the
     * photo screen is already active just swap the source in place -
     * a fade-in/fade-out cycle for every push would feel sluggish. */
    if (!s_photo_active) {
        lv_scr_load_anim(s_photo_scr, LV_SCR_LOAD_ANIM_FADE_ON, 300, 0, false);
        s_photo_active = true;
    }
}

/* LVGL timer callback. Polls wifi_manager for:
 *   1. A "send to display" request from the web UI (loads a photo)
 *   2. A new SSID association (rebuilds and shows the wifi info screen)
 *   3. Otherwise refreshes the IP/SSID/status labels in place.
 * Polling at 500 ms is plenty - all three events are user-perceptible
 * at human timescales and the timer runs on the LVGL task, which is
 * already polling the I2C touch and the SPI panel. */
#define REFRESH_MS   500

static void wifi_info_timer_cb(lv_timer_t *t)
{
    (void)t;

    /* (1) "Send to display" request from the web UI. The firmware
     * handler stashed the image path in s_next_image and set
     * s_update_display_pending; we just consumed the flag and now
     * pull the path. Highest priority - overrides both the SSID and
     * the in-place refresh. show_photo() stays on the photo screen
     * (no auto-return timer); a subsequent push replaces the image
     * in place rather than fading through wifi info. */
    if (wifi_manager_consume_display_pending()) {
        char path[160];
        wifi_manager_get_pending_image(path, sizeof(path));
        if (path[0] != '\0') {
            show_photo(path);
            return;
        }
    }

    /* (2) New SSID - the wifi info screen is the canonical "the device
     * joined a new network" surface, so a network change always brings
     * the user back to it. If a photo was on screen, fade back and
     * mark the photo screen inactive so the next push will fade-in
     * again. While already on the wifi info screen, just rebuild the
     * labels in place. */
    if (wifi_manager_consume_ssid_changed()) {
        ESP_LOGI(TAG, "New SSID - returning to wifi info screen");
        build_wifi_info_scr();
        if (s_photo_active) {
            lv_scr_load_anim(s_wifi_scr, LV_SCR_LOAD_ANIM_FADE_ON, 300, 0, false);
            s_photo_active = false;
        }
    }

    /* (3) In-place label refresh on the wifi info screen. */
    if (s_wifi_scr == lv_scr_act()) {
        refresh_wifi_info_labels();
    }
}

/* --------------------------------------------------------------------------
 * Boot loader screen
 * --------------------------------------------------------------------------
 *
 * A brief pulsing spinner shown for ~1.5 s while the SD card mounts and
 * the LVGL tick timer comes up. The wifi_info screen takes over once
 * load_timer_cb fires.
 */

static lv_obj_t  *s_load_cont;
static lv_timer_t *s_load_timer;

static void load_timer_cb(lv_timer_t *t)
{
    /* We don't actually track decode progress anymore - there are no
     * thumbnails to decode. The "loader" is purely a "the SD card is
     * mounting" cue. Drop it after a short fixed delay so the wifi
     * info screen takes over. */
    build_wifi_info_scr();
    lv_scr_load_anim(s_wifi_scr, LV_SCR_LOAD_ANIM_FADE_ON, 300, 0, true);
    lv_timer_del(t);
    s_load_timer = NULL;
}

static void build_loader(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    s_load_cont = lv_obj_create(scr);
    lv_obj_remove_style_all(s_load_cont);
    lv_obj_set_size(s_load_cont, DISP_H_RES, DISP_V_RES);
    lv_obj_center(s_load_cont);
    lv_obj_set_style_bg_color(s_load_cont, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_load_cont, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_load_cont, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *spinner = lv_spinner_create(s_load_cont, 1000, 60);
    lv_obj_set_size(spinner, 150, 150);
    lv_obj_align(spinner, LV_ALIGN_CENTER, 0, -6);
    lv_obj_set_style_arc_width(spinner, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spinner, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0x4D343C), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(PINK), LV_PART_INDICATOR);

    lv_obj_t *title = lv_label_create(s_load_cont);
    lv_obj_set_style_text_color(title, lv_color_hex(PINK), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_label_set_text(title, "Booting up!");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 92);

    /* The loader is dropped after a fixed delay of 1.5 s. The wifi
     * manager needs ~1 s to either complete the STA association or
     * fall back to AP, so this gives the screen time to settle. */
    s_load_timer = lv_timer_create(load_timer_cb, 1500, NULL);
}

/* --------------------------------------------------------------------------
 * SD card mount
 * --------------------------------------------------------------------------
 *
 * The wifi manager uses /sd to serve PNG files from the album folders
 * (the web UI's Browse tab). The mount dance is unchanged from the
 * gallery launcher: pulse CS low-high, then let the SDSPI driver do its
 * 80-clock wake-up sequence. Up to 5 attempts with 200 ms between them.
 */

#if CONFIG_BOARD_WAVESHARE_AMOLED_1_75
/* Waveshare ESP32-S3-Touch-AMOLED-1.75 / 1.75-B wires the microSD slot to
 * native 1-bit SDMMC: CLK=GPIO2, CMD=GPIO1, D0=GPIO3. */
static void mount_storage_fs(void)
{
    ESP_LOGI(TAG, "Attempting to mount SD card via 1-bit SDMMC (1.75 board)...");

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 12,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.clk = GPIO_NUM_2;
    slot_config.cmd = GPIO_NUM_1;
    slot_config.d0  = GPIO_NUM_3;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    sdmmc_card_t *card = NULL;
    esp_err_t err = ESP_FAIL;
    for (int attempt = 1; attempt <= 5 && err != ESP_OK; attempt++) {
        if (attempt > 1) {
            ESP_LOGW(TAG, "SDMMC mount attempt %d failed, retrying", attempt);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        err = esp_vfs_fat_sdmmc_mount(STORAGE_MOUNT, &host, &slot_config, &mount_cfg, &card);
        ESP_LOGI(TAG, "SDMMC mount attempt %d: returned 0x%x (%s)",
                 attempt, err, esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SD card (%s). Error code: 0x%x",
                 esp_err_to_name(err), err);
    } else {
        ESP_LOGI(TAG, "SD card mounted successfully at %s (1-bit SDMMC)", STORAGE_MOUNT);
    }
}
#else /* CONFIG_BOARD_WAVESHARE_AMOLED_1_43 */
static void sd_pulse_cs(int cs_gpio)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << cs_gpio,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(cs_gpio, 1);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(cs_gpio, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(cs_gpio, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
}

static void mount_storage_fs(void)
{
    ESP_LOGI(TAG, "Attempting to mount SD card via SPI (Elecrow WZ8048C050)...");

    esp_vfs_fat_mount_config_t mount_cfg = {
        .max_files = 12,
        .disk_status_check_enable = 0,
    };

    sd_pulse_cs(GPIO_NUM_10);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = GPIO_NUM_11,
        .miso_io_num = GPIO_NUM_13,
        .sclk_io_num = GPIO_NUM_12,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };

    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SPI bus (%s)", esp_err_to_name(err));
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(50));

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = GPIO_NUM_10;
    slot_config.host_id = SPI3_HOST;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;

    sdmmc_card_t *card = NULL;

    err = ESP_FAIL;
    for (int attempt = 1; attempt <= 5 && err != ESP_OK; attempt++) {
        /* Try 20 MHz first for 2x SD throughput on modern cards; fall back
         * to 10 MHz after two failures for older / marginal cards. */
        host.max_freq_khz = (attempt <= 2) ? SDMMC_FREQ_DEFAULT : 10000;
        if (attempt > 1) {
            ESP_LOGW(TAG, "SD mount attempt %d failed, retrying at %u kHz",
                     attempt, (unsigned)host.max_freq_khz);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        ESP_LOGI(TAG, "SD mount attempt %d (%u kHz): invoking esp_vfs_fat_sdspi_mount",
                 attempt, (unsigned)host.max_freq_khz);
        err = esp_vfs_fat_sdspi_mount(STORAGE_MOUNT, &host, &slot_config, &mount_cfg, &card);
        ESP_LOGI(TAG, "SD mount attempt %d: returned 0x%x (%s)", attempt, err, esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SD card (%s). Error code: 0x%x",
                 esp_err_to_name(err), err);
    } else {
        ESP_LOGI(TAG, "SD card mounted successfully at %s", STORAGE_MOUNT);
    }
}
#endif

/* --------------------------------------------------------------------------
 * app_main
 * --------------------------------------------------------------------------
 *
 * Linear sequence; the only inter-task coupling is the LVGL timer
 * callback (wifi_info_timer_cb) which polls the wifi manager's cached
 * state. No globals needing locking, no shared LVGL objects.
 */

void app_main(void)
{
    /* Firmware version banner - bumped whenever auth/login cookie
     * parsing changes, so a quick glance at the boot log confirms
     * the running image matches the build you're flashing. */
    ESP_LOGI(TAG, "esp32_gallery firmware v2026.08.22-r3 (cookie-parser fix)");

    ESP_LOGI(TAG, "Starting display launcher...");

    /* 0. WiFi management (NVS + STA/AP + httpd). Boot in STA if creds
     * are present, AP otherwise. */
    wifi_manager_init();

    /* 1. Display + touch + LVGL. */
    waveshare_lcd_init();

    /* 2. SD card so the web UI can serve photos. */
    mount_storage_fs();

    /* 3. Re-register /<folder> routes now that /sd is mounted. */
    extern void wifi_manager_register_album_routes(void);
    wifi_manager_register_album_routes();

    /* 3a. Load (or create) the user store. Must run after mount_storage_fs
     *    because the store lives at /sd/.users, and before the httpd
     *    starts accepting login requests. Idempotent. */
    extern esp_err_t users_init(void);
    esp_err_t uerr = users_init();
    if (uerr != ESP_OK) {
        ESP_LOGE(TAG, "users_init failed: %s", esp_err_to_name(uerr));
        /* Non-fatal: the firmware still serves the UI, every protected
         * endpoint will just 401. The user can pop the SD card, remove
         * /sd/.users, and reboot to reset to the bootstrap admin. */
    }

    /* 3b. Build the in-memory album listing cache. projects_handler
     *    serves the cached JSON without touching the SD card, which
     *    is what avoids the v6.0.2 softAP panic that triggered
     *    whenever opendir ran on the httpd worker task. */
    extern void wifi_manager_refresh_album_cache(void);
    wifi_manager_refresh_album_cache();

    /* 4. Boot-time thumb backfill is currently disabled - it walks
     *    the SD card with opendir/readdir in a low-priority task, and
     *    even with the 30 s defer it can race the v6.0.2 softAP
     *    firmware's beacon timer when a station is connected. The
     *    upload worker still generates a thumb per file, so new
     *    uploads get the small-thumb UX; existing photos fall back
     *    to the full image (thumb_handler serves the original when
     *    no <name>.thumb.png exists). The backfill can be re-enabled
     *    later via a manual "regenerate thumbs" button in the web UI,
     *    triggered only when the user is actively in the settings. */
    /* extern void wifi_manager_start_thumb_backfill(void); */
    /* wifi_manager_start_thumb_backfill(); */

    /* 5-6. Show the brief "Booting up!" spinner and start the polling timer.
     *      waveshare_lcd_init() has already started lvgl_port_task, so lock
     *      LVGL while mutating objects/timers from app_main. */
    if (lvgl_lock(-1)) {
        build_loader();
        lv_timer_create(wifi_info_timer_cb, REFRESH_MS, NULL);
        lvgl_unlock();
    }
}