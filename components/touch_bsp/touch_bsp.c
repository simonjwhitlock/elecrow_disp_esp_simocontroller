/*
 * FT3168 capacitive touch driver for the Waveshare ESP32-S3-Touch-AMOLED-1.43.
 *
 * The FT3168 sits on the board's I2C bus (SDA=47, SCL=48, addr 0x38). There is
 * no dedicated reset line and no INT gpio wired to the ESP, so this driver is
 * purely polled. LVGL calls getTouch() from its touch read callback (on the
 * LVGL task) at the indev poll rate; each call only does short register reads
 * and never sleeps, so no mutex is needed.
 *
 * This iteration uses the new i2c_master API (driver/i2c_master.h), which
 * the old driver/i2c.h API is deprecated in favour of starting in IDF 5.1.
 * The new API wants a single bus handle plus a per-device handle, so
 * Touch_Init() installs the bus once and adds the FT3168 as a device.
 *
 * The migration is mechanical:
 *   - replaces i2c_param_config / i2c_driver_install with i2c_new_master_bus
 *     + i2c_master_bus_add_device,
 *   - replaces i2c_master_write_to_device / i2c_master_write_read_device
 *     with i2c_master_transmit / i2c_master_transmit_receive,
 *   - keeps the same return-value checks and sentinel / out-of-range
 *     coordinate rejection, and the same minimal FT3168 init probe.
 */
#include <stdint.h>
#include <stdbool.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_err.h"
#include "soc/gpio_num.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "touch_bsp.h"

/* Panel size; matches DISP_H_RES / DISP_V_RES used by display_bsp.c */
#define TOUCH_MAX_X             466
#define TOUCH_MAX_Y             466
#define TOUCH_I2C_FREQ_HZ       (400 * 1000)
#define TOUCH_I2C_TIMEOUT_MS    50             /* short; LVGL polls frequently */

static const char *TAG = "touch";

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_touch_dev;
static bool s_touch_ready = false;

/* Touch enable flag. Defaults to true so the panel behaves normally if
 * nobody ever calls touch_bsp_set_enabled(). Volatile because the setter
 * is called from the httpd task while the getter runs on the LVGL task. */
static volatile bool s_touch_enabled = true;

#if CONFIG_BOARD_WAVESHARE_AMOLED_1_75

/* --- Waveshare ESP32-S3-Touch-AMOLED-1.75 / 1.75-B: CST9217 ---------------- */
#define TOUCH_I2C_SDA           GPIO_NUM_15
#define TOUCH_I2C_SCL           GPIO_NUM_14
#define TOUCH_GPIO_RST          GPIO_NUM_40
#define TOUCH_GPIO_INT          GPIO_NUM_11

#define CST9217_ADDR            0x5A
#define CST9217_REG_DATA        0xD000
#define CST9217_REG_CMD_MODE    0xD101
#define CST9217_REG_CHECKCODE   0xD1FC
#define CST9217_ACK_VALUE       0xAB

static esp_err_t cst9217_read_reg(uint16_t reg, uint8_t *out, size_t len)
{
    const uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    return i2c_master_transmit_receive(s_touch_dev, addr, sizeof(addr), out, len,
                                       pdMS_TO_TICKS(TOUCH_I2C_TIMEOUT_MS));
}

static esp_err_t cst9217_write_ack(void)
{
    const uint8_t ack[3] = {
        (uint8_t)(CST9217_REG_DATA >> 8),
        (uint8_t)(CST9217_REG_DATA & 0xFF),
        CST9217_ACK_VALUE,
    };
    return i2c_master_transmit(s_touch_dev, ack, sizeof(ack),
                               pdMS_TO_TICKS(TOUCH_I2C_TIMEOUT_MS));
}

static uint8_t read_first_point(uint16_t *x, uint16_t *y)
{
    if (!s_touch_ready) return 0;

    uint8_t data[10] = {0};
    if (cst9217_read_reg(CST9217_REG_DATA, data, sizeof(data)) != ESP_OK) {
        return 0;
    }
    /* Always acknowledge the frame so CST9217 clears its buffer immediately. */
    (void)cst9217_write_ack();

    if (data[6] != CST9217_ACK_VALUE) {
        return 0;
    }

    uint8_t points = data[5] & 0x7F;
    if (points == 0) {
        return 0;
    }

    uint8_t status = data[0] & 0x0F;
    if (status != 0x06) {
        return 0;
    }

    uint16_t raw_x = ((uint16_t)data[1] << 4) | (data[3] >> 4);
    uint16_t raw_y = ((uint16_t)data[2] << 4) | (data[3] & 0x0F);
    if (raw_x >= TOUCH_MAX_X || raw_y >= TOUCH_MAX_Y) {
        return 0;
    }

    /* Waveshare 1.75 BSP mirrors both X and Y axes to match panel orientation. */
    *x = (uint16_t)((TOUCH_MAX_X - 1) - raw_x);
    *y = (uint16_t)((TOUCH_MAX_Y - 1) - raw_y);
    return 1;
}

void Touch_Init(void)
{
    const gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << TOUCH_GPIO_RST,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&rst_cfg);
    gpio_set_level(TOUCH_GPIO_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(TOUCH_GPIO_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    const i2c_master_bus_config_t bus_conf = {
        .i2c_port      = I2C_NUM_0,
        .sda_io_num    = TOUCH_I2C_SDA,
        .scl_io_num    = TOUCH_I2C_SCL,
        .clk_source    = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_conf, &s_i2c_bus));

    const i2c_device_config_t dev_conf = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = CST9217_ADDR,
        .scl_speed_hz    = TOUCH_I2C_FREQ_HZ,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dev_conf, &s_touch_dev));

    /* Best-effort probe: if CST9217 does not ACK, log and continue cleanly. */
    esp_err_t err = i2c_master_probe(s_i2c_bus, CST9217_ADDR, TOUCH_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CST9217 not responding at 0x%02x (%s); touch disabled",
                 CST9217_ADDR, esp_err_to_name(err));
        return;
    }
    s_touch_ready = true;
    ESP_LOGI(TAG, "CST9217 detected on I2C (SDA=%d, SCL=%d, addr=0x%02x)",
             TOUCH_I2C_SDA, TOUCH_I2C_SCL, CST9217_ADDR);
}

#else /* CONFIG_BOARD_WAVESHARE_AMOLED_1_43: FT3168 */

/* --- Board wiring ----------------------------------------------------------- */
#define TOUCH_I2C_SDA           GPIO_NUM_47
#define TOUCH_I2C_SCL           GPIO_NUM_48

#define FT3168_ADDR             0x38

/* --- FT3168 register map --------------------------------------------------- */
#define FT3168_REG_TD_STATUS    0x02   /* RO: low nibble = number of touches       */
#define FT3168_REG_TOUCH1_XH    0x03   /* RO: 4 bytes per touch event       */
#define FT3168_REG_DEV_MODE     0x00   /* RW: 0=normal, 1=test, 2=system     */
#define FT3168_REG_GESTURE_EN   0xEC   /* RW: bit0 enables gesture           */
#define FT3168_REG_CHIP_ID      0xA3   /* RO: 0x11 for FT3268 family         */
#define FT3168_CHIP_ID_EXPECTED 0x11

/* Write a single register. Returns ESP_OK on success. */
static esp_err_t ft3168_write_reg(uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_touch_dev, buf, sizeof(buf),
                               pdMS_TO_TICKS(TOUCH_I2C_TIMEOUT_MS));
}

/* Read `len` bytes starting at `reg` into `out`. Returns ESP_OK on success. */
static esp_err_t ft3168_read_reg(uint8_t reg, void *out, size_t len)
{
    return i2c_master_transmit_receive(s_touch_dev, &reg, 1, out, len,
                                       pdMS_TO_TICKS(TOUCH_I2C_TIMEOUT_MS));
}

/* Read the first touch into x_out / y_out. Returns 1 if a valid point is
 * available, 0 otherwise. Out-of-range / sentinel values are treated as
 * "no touch". */
static uint8_t read_first_point(uint16_t *x, uint16_t *y)
{
    if (!s_touch_ready) return 0;

    uint8_t td_status = 0;
    esp_err_t err = ft3168_read_reg(FT3168_REG_TD_STATUS, &td_status, 1);
    if (err != ESP_OK || (td_status & 0x0F) == 0) {
        return 0;
    }

    uint8_t xy[4] = {0};
    err = ft3168_read_reg(FT3168_REG_TOUCH1_XH, xy, sizeof(xy));
    if (err != ESP_OK) {
        return 0;
    }

    uint16_t raw_x = ((uint16_t)(xy[0] & 0x0F) << 8) | xy[1];
    uint16_t raw_y = ((uint16_t)(xy[2] & 0x0F) << 8) | xy[3];

    /* FT3168 occasionally reports sentinel 0xFFF for a release that races a
     * press; ignore those instead of passing garbage into LVGL. */
    if (raw_x == 0 || raw_y == 0 ||
        raw_x >= TOUCH_MAX_X || raw_y >= TOUCH_MAX_Y) {
        return 0;
    }

    *x = raw_x;
    *y = raw_y;
    return 1;
}

void Touch_Init(void)
{
    const i2c_master_bus_config_t bus_conf = {
        .i2c_port      = I2C_NUM_0,
        .sda_io_num    = TOUCH_I2C_SDA,
        .scl_io_num    = TOUCH_I2C_SCL,
        .clk_source    = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_conf, &s_i2c_bus));

    const i2c_device_config_t dev_conf = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = FT3168_ADDR,
        .scl_speed_hz    = TOUCH_I2C_FREQ_HZ,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dev_conf, &s_touch_dev));

    /* Probe the device ID. If nothing responds, log and keep going — LVGL will
     * just receive no touches, which is better than hard-failing the whole
     * gallery because of a touch-IC mismatch on a board variant. */
    uint8_t chip_id = 0;
    esp_err_t err = ft3168_read_reg(FT3168_REG_CHIP_ID, &chip_id, 1);
    if (err != ESP_OK || chip_id != FT3168_CHIP_ID_EXPECTED) {
        ESP_LOGW(TAG, "FT3168 not responding (err=%s, id=0x%02x); touch disabled",
                 esp_err_to_name(err), chip_id);
        return;
    }
    ESP_LOGI(TAG, "FT3168 detected (chip id 0x%02x)", chip_id);

    /* Normal operating mode + enable gesture recognizer so the panel reports
     * swipes that LVGL translates into gestures. */
    ESP_ERROR_CHECK(ft3168_write_reg(FT3168_REG_DEV_MODE, 0x00));
    ESP_ERROR_CHECK(ft3168_write_reg(FT3168_REG_GESTURE_EN, 0x01));
    s_touch_ready = true;
}

#endif /* CONFIG_BOARD_WAVESHARE_AMOLED_1_75 */

uint8_t getTouch(uint16_t *x, uint16_t *y)
{
    if (x == NULL || y == NULL) {
        return 0;
    }
    /* Short-circuit when the user has disabled touch via the web UI.
     * Returning 0 means "no touch", so the LVGL indev reports RELEASED
     * and the panel is inert to taps. The I2C bus is left alone so
     * re-enabling is instant (no re-init dance). */
    if (!s_touch_enabled) {
        *x = 0;
        *y = 0;
        return 0;
    }
    return read_first_point(x, y);
}

void touch_bsp_set_enabled(bool enabled)
{
    bool was = s_touch_enabled;
    s_touch_enabled = enabled;
    if (was != enabled) {
        ESP_LOGI(TAG, "touch %s", enabled ? "enabled" : "disabled");
    }
}

bool touch_bsp_is_enabled(void)
{
    return s_touch_enabled;
}
