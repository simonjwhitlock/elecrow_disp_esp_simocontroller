/*
 * Display + touch + LVGL bring-up for the Elecrow Wizee / CrowPanel 5.0-inch
 * ESP32-S3 HMI Display (WZ8048C050):
 *  - 800x480 16-bit parallel RGB565 TFT-LCD
 *  - Backlight on GPIO 2
 *  - GT911 capacitive touch over I2C (SDA=19, SCL=20)
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_err.h"
#include "esp_log.h"

#include "sdkconfig.h"
#include "lvgl.h"
#include "display_bsp.h"

static const char *TAG = "display";
static SemaphoreHandle_t lvgl_mux = NULL;

/* Backlight */
#define PIN_NUM_BK_LIGHT  (GPIO_NUM_2)

/* Parallel RGB565 pins for Elecrow WZ8048C050 */
#define PIN_NUM_HSYNC     (GPIO_NUM_39)
#define PIN_NUM_VSYNC     (GPIO_NUM_41)
#define PIN_NUM_DE        (GPIO_NUM_40)
#define PIN_NUM_PCLK      (GPIO_NUM_0)

#define PIN_NUM_DATA0     (GPIO_NUM_8)   /* B0 */
#define PIN_NUM_DATA1     (GPIO_NUM_3)   /* B1 */
#define PIN_NUM_DATA2     (GPIO_NUM_46)  /* B2 */
#define PIN_NUM_DATA3     (GPIO_NUM_9)   /* B3 */
#define PIN_NUM_DATA4     (GPIO_NUM_1)   /* B4 */
#define PIN_NUM_DATA5     (GPIO_NUM_5)   /* G0 */
#define PIN_NUM_DATA6     (GPIO_NUM_6)   /* G1 */
#define PIN_NUM_DATA7     (GPIO_NUM_7)   /* G2 */
#define PIN_NUM_DATA8     (GPIO_NUM_15)  /* G3 */
#define PIN_NUM_DATA9     (GPIO_NUM_16)  /* G4 */
#define PIN_NUM_DATA10    (GPIO_NUM_4)   /* G5 */
#define PIN_NUM_DATA11    (GPIO_NUM_45)  /* R0 */
#define PIN_NUM_DATA12    (GPIO_NUM_48)  /* R1 */
#define PIN_NUM_DATA13    (GPIO_NUM_47)  /* R2 */
#define PIN_NUM_DATA14    (GPIO_NUM_21)  /* R3 */
#define PIN_NUM_DATA15    (GPIO_NUM_14)  /* R4 */

#define LCD_PIXEL_CLOCK_HZ (15 * 1000 * 1000)

/* GT911 Touch I2C */
#define TOUCH_I2C_SDA     (GPIO_NUM_19)
#define TOUCH_I2C_SCL     (GPIO_NUM_20)
#define TOUCH_I2C_FREQ_HZ (400 * 1000)
#define TOUCH_I2C_TIMEOUT 50

#define LVGL_BUF_HEIGHT   80
#define LVGL_TICK_PERIOD_MS 2
#define LVGL_TASK_MAX_DELAY_MS 500
#define LVGL_TASK_MIN_DELAY_MS 1
#define LVGL_TASK_STACK_SIZE (4 * 1024)
#define LVGL_TASK_PRIORITY 2

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2c_master_dev_handle_t s_touch_dev = NULL;

static void gt911_init(void) {
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = TOUCH_I2C_SDA,
        .scl_io_num = TOUCH_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bus_cfg, &s_i2c_bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C master bus init failed; touch disabled");
        return;
    }

    uint8_t addr = 0x5D;
    if (i2c_master_probe(s_i2c_bus, 0x5D, TOUCH_I2C_TIMEOUT) != ESP_OK) {
        if (i2c_master_probe(s_i2c_bus, 0x14, TOUCH_I2C_TIMEOUT) == ESP_OK) {
            addr = 0x14;
        } else {
            ESP_LOGW(TAG, "GT911 not found at 0x5D or 0x14; touch disabled");
            return;
        }
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = TOUCH_I2C_FREQ_HZ,
    };
    if (i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_touch_dev) == ESP_OK) {
        ESP_LOGI(TAG, "GT911 touch initialized at 0x%02x", addr);
    }
}

static bool gt911_read(uint16_t *x, uint16_t *y) {
    if (!s_touch_dev) return false;

    uint8_t reg_status[2] = {0x81, 0x4E};
    uint8_t status = 0;
    if (i2c_master_transmit_receive(s_touch_dev, reg_status, sizeof(reg_status), &status, 1, TOUCH_I2C_TIMEOUT) != ESP_OK) {
        return false;
    }

    if ((status & 0x80) == 0) {
        return false;
    }

    uint8_t points = status & 0x0F;
    bool pressed = false;
    if (points > 0) {
        uint8_t reg_pt[2] = {0x81, 0x50};
        uint8_t buf[4] = {0};
        if (i2c_master_transmit_receive(s_touch_dev, reg_pt, sizeof(reg_pt), buf, sizeof(buf), TOUCH_I2C_TIMEOUT) == ESP_OK) {
            uint16_t rx = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
            uint16_t ry = (uint16_t)buf[2] | ((uint16_t)buf[3] << 8);
            if (rx < DISP_H_RES && ry < DISP_V_RES) {
                *x = rx;
                *y = ry;
                pressed = true;
            }
        }
    }

    uint8_t clear_cmd[3] = {0x81, 0x4E, 0x00};
    i2c_master_transmit(s_touch_dev, clear_cmd, sizeof(clear_cmd), TOUCH_I2C_TIMEOUT);
    return pressed;
}

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map) {
    esp_lcd_panel_handle_t panel_handle = (esp_lcd_panel_handle_t)drv->user_data;
    esp_lcd_panel_draw_bitmap(panel_handle, area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_map);
    lv_disp_flush_ready(drv);
}

static void lvgl_touch_cb(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    uint16_t x = 0, y = 0;
    if (gt911_read(&x, &y)) {
        data->point.x = x;
        data->point.y = y;
        data->state = LV_INDEV_STATE_PR;
    } else {
        data->state = LV_INDEV_STATE_REL;
    }
}

static void increase_lvgl_tick(void *arg) {
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

bool lvgl_lock(int timeout_ms) {
    const TickType_t timeout_ticks = (timeout_ms == -1) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(lvgl_mux, timeout_ticks) == pdTRUE;
}

void lvgl_unlock(void) {
    xSemaphoreGive(lvgl_mux);
}

static void lvgl_port_task(void *arg) {
    uint32_t task_delay_ms = LVGL_TASK_MAX_DELAY_MS;
    while (1) {
        if (lvgl_lock(-1)) {
            task_delay_ms = lv_timer_handler();
            lvgl_unlock();
        }
        if (task_delay_ms > LVGL_TASK_MAX_DELAY_MS) {
            task_delay_ms = LVGL_TASK_MAX_DELAY_MS;
        } else if (task_delay_ms < LVGL_TASK_MIN_DELAY_MS) {
            task_delay_ms = LVGL_TASK_MIN_DELAY_MS;
        }
        vTaskDelay(pdMS_TO_TICKS(task_delay_ms));
    }
}

void waveshare_lcd_init(void) {
    static lv_disp_draw_buf_t disp_buf;
    static lv_disp_drv_t disp_drv;

    ESP_LOGI(TAG, "Enable backlight on GPIO %d", PIN_NUM_BK_LIGHT);
    gpio_config_t bk_cfg = {
        .pin_bit_mask = (1ULL << PIN_NUM_BK_LIGHT),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&bk_cfg));
    ESP_ERROR_CHECK(gpio_set_level(PIN_NUM_BK_LIGHT, 1));

    ESP_LOGI(TAG, "Install 800x480 RGB LCD panel driver (Elecrow WZ8048C050)");
    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_rgb_panel_config_t panel_config = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = LCD_PIXEL_CLOCK_HZ,
            .h_res = DISP_H_RES,
            .v_res = DISP_V_RES,
            .hsync_pulse_width = 4,
            .hsync_back_porch = 43,
            .hsync_front_porch = 8,
            .vsync_pulse_width = 4,
            .vsync_back_porch = 12,
            .vsync_front_porch = 8,
            .flags = {
                .hsync_idle_low = 0,
                .vsync_idle_low = 0,
                .de_idle_high = 0,
                .pclk_active_neg = 1,
                .pclk_idle_high = 0,
            },
        },
        .data_width = 16,
        .bits_per_pixel = 16,
        .num_fbs = 1,
        .bounce_buffer_size_px = 10 * DISP_H_RES,
        .sram_trans_align = 8,
        .psram_trans_align = 64,
        .hsync_gpio_num = PIN_NUM_HSYNC,
        .vsync_gpio_num = PIN_NUM_VSYNC,
        .de_gpio_num = PIN_NUM_DE,
        .pclk_gpio_num = PIN_NUM_PCLK,
        .disp_gpio_num = -1,
        .data_gpio_nums = {
            PIN_NUM_DATA0, PIN_NUM_DATA1, PIN_NUM_DATA2, PIN_NUM_DATA3,
            PIN_NUM_DATA4, PIN_NUM_DATA5, PIN_NUM_DATA6, PIN_NUM_DATA7,
            PIN_NUM_DATA8, PIN_NUM_DATA9, PIN_NUM_DATA10, PIN_NUM_DATA11,
            PIN_NUM_DATA12, PIN_NUM_DATA13, PIN_NUM_DATA14, PIN_NUM_DATA15,
        },
        .flags = {
            .fb_in_psram = true,
        },
    };
    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&panel_config, &panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));

    gt911_init();

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();
    lv_color_t *buf1 = heap_caps_malloc(DISP_H_RES * LVGL_BUF_HEIGHT * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    lv_color_t *buf2 = heap_caps_malloc(DISP_H_RES * LVGL_BUF_HEIGHT * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(buf1 && buf2);
    lv_disp_draw_buf_init(&disp_buf, buf1, buf2, DISP_H_RES * LVGL_BUF_HEIGHT);

    ESP_LOGI(TAG, "Register display driver to LVGL");
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_H_RES;
    disp_drv.ver_res = DISP_V_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &disp_buf;
    disp_drv.user_data = panel_handle;
#if CONFIG_GALLERY_ROT_90
    disp_drv.sw_rotate = 1;
    disp_drv.rotated = LV_DISP_ROT_90;
#elif CONFIG_GALLERY_ROT_180
    disp_drv.sw_rotate = 1;
    disp_drv.rotated = LV_DISP_ROT_180;
#elif CONFIG_GALLERY_ROT_270
    disp_drv.sw_rotate = 1;
    disp_drv.rotated = LV_DISP_ROT_270;
#else
    disp_drv.sw_rotate = 0;
    disp_drv.rotated = LV_DISP_ROT_NONE;
#endif
    lv_disp_t *disp = lv_disp_drv_register(&disp_drv);

    ESP_LOGI(TAG, "Install LVGL tick timer");
    const esp_timer_create_args_t tick_timer_args = {
        .callback = &increase_lvgl_tick,
        .name = "lvgl_tick",
    };
    esp_timer_handle_t tick_timer = NULL;
    ESP_ERROR_CHECK(esp_timer_create(&tick_timer_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, LVGL_TICK_PERIOD_MS * 1000));

    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.disp = disp;
    indev_drv.read_cb = lvgl_touch_cb;
    lv_indev_drv_register(&indev_drv);

    lvgl_mux = xSemaphoreCreateMutex();
    assert(lvgl_mux);
    xTaskCreate(lvgl_port_task, "LVGL", LVGL_TASK_STACK_SIZE, NULL, LVGL_TASK_PRIORITY, NULL);
}
