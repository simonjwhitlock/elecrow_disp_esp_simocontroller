#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include "esp_err.h"

/**
 * @brief Initializes WiFi and starts the management process.
 * If credentials are found in NVS, it attempts to connect to the external network.
 * Otherwise, it starts an Access Point (AP) mode with a captive portal for configuration.
 */
void wifi_manager_init(void);

/**
 * @brief Register one GET handler per /sd subdirectory so the web UI can
 *        address each album. main.c calls this after mount_storage_fs()
 *        so the routes are populated even when the WiFi STA got an IP
 *        before the SD card was mounted. Safe to call multiple times.
 */
void wifi_manager_register_album_routes(void);

/**
 * @brief Return the SSID of the last STA network the firmware joined.
 *        Empty string if STA has never connected. Stable across the
 *        lifetime of the connection - the value is refreshed only on
 *        WIFI_EVENT_STA_CONNECTED.
 */
const char *wifi_manager_get_ssid(void);

/**
 * @brief Format the current IP address into buf as a dotted-quad string
 *        (e.g. "192.168.35.175"). Returns buf. "0.0.0.0" indicates
 *        no IP is currently held (DHCP not completed yet, or the
 *        station is disconnected). buf must be at least 16 bytes.
 */
char *wifi_manager_get_ip(char *buf, size_t buf_len);

/**
 * @brief True exactly once when the STA associates with a NEW SSID.
 *        Polling and clearing the flag from a single consumer (the
 *        LVGL timer task) is the contract - the wifi event handler
 *        sets it, main.c reads+clears it.
 *
 * @return true if the SSID changed since the last call to this function
 */
bool wifi_manager_consume_ssid_changed(void);

/**
 * @brief True exactly once when a /set_display request (or the upload
 *        worker's rescan signal) has stashed a new image path in the
 *        shared pending slot. Same one-shot contract as
 *        wifi_manager_consume_ssid_changed(): main.c polls and clears.
 *
 * @return true if a new image path is pending display
 */
bool wifi_manager_consume_display_pending(void);

/**
 * @brief Copy the most-recently-stashed image path (set by /set_display
 *        or the upload worker) into buf. The path is /sd/<folder>/<file>.
 *        If no image is pending, returns an empty string. buf must be
 *        at least 160 bytes (matches the internal storage size).
 *
 * @return number of bytes written (excluding NUL), like strlcpy.
 */
size_t wifi_manager_get_pending_image(char *buf, size_t buf_len);

/**
 * @brief Copy the path of the image currently being shown on the panel
 *        (the last path passed to show_photo(), or the last /set_display
 *        push if main.c hasn't run yet). Does NOT consume or clear the
 *        pending flag - polling is safe. Empty string if no image has
 *        been pushed yet (panel is still on the wifi info screen).
 *
 *        Used by the wearer view in the web UI, which only shows the
 *        currently-displayed photo rather than the whole library.
 */
size_t wifi_manager_get_current_image(char *buf, size_t buf_len);

/**
 * @brief Rebuild the in-memory album listing cache. Walks every
 *        album on /sd, builds a JSON array of filenames (no thumb
 *        files), and stores it for projects_handler to serve
 *        without touching the FATFS layer at request time.
 *
 *        Main.c calls this after mount_storage_fs() at boot.
 *        The upload worker, mkdir_handler, delete_image_handler,
 *        and delete_folder_handler should also call it whenever
 *        they change the album set, so the web UI sees fresh
 *        contents without a reboot. Cheap: one opendir + a
 *        readdir per album, in the caller's context.
 */
void wifi_manager_refresh_album_cache(void);

#endif // WIFI_MANAGER_H