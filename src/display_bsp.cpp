#include "display_bsp.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

LGFX lcd;

static lv_disp_draw_buf_t draw_buf;
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;
static SemaphoreHandle_t lvgl_mux = nullptr;
static volatile bool lvgl_active = true;

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p) {
    uint32_t w = (area->x2 - area->x1 + 1);
    uint32_t h = (area->y2 - area->y1 + 1);

    lcd.startWrite();
    lcd.setAddrWindow(area->x1, area->y1, w, h);
    lcd.writePixels((lgfx::rgb565_t *)&color_p->full, w * h);
    lcd.endWrite();

    lv_disp_flush_ready(drv);
}

static void lvgl_touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    uint16_t touchX = 0, touchY = 0;
    bool touched = lcd.getTouch(&touchX, &touchY);
    if (!touched) {
        data->state = LV_INDEV_STATE_REL;
    } else {
        data->state = LV_INDEV_STATE_PR;
        data->point.x = touchX;
        data->point.y = touchY;
    }
}

static void lvgl_task(void *arg) {
    while (true) {
        if (lvgl_active && display_lvgl_lock(10)) {
            lv_timer_handler();
            display_lvgl_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void display_init() {
    lcd.init();
    lcd.setBrightness(220);
    lcd.fillScreen(TFT_BLACK);

    lv_init();

    // Allocate LVGL draw buffer in PSRAM (800 x 80 lines)
    size_t buf_pixels = LCD_H_RES * 80;
    lv_color_t *buf1 = (lv_color_t *)heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
    if (!buf1) {
        buf1 = (lv_color_t *)malloc(buf_pixels * sizeof(lv_color_t));
    }
    lv_disp_draw_buf_init(&draw_buf, buf1, nullptr, buf_pixels);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = LCD_H_RES;
    disp_drv.ver_res = LCD_V_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = lvgl_touch_read_cb;
    lv_indev_drv_register(&indev_drv);

    lvgl_mux = xSemaphoreCreateRecursiveMutex();
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 6144, nullptr, 2, nullptr, 1);
}

void display_set_lvgl_active(bool active) {
    lvgl_active = active;
}

bool display_lvgl_lock(int timeout_ms) {
    if (!lvgl_mux) return false;
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(lvgl_mux, ticks) == pdTRUE;
}

void display_lvgl_unlock() {
    if (lvgl_mux) {
        xSemaphoreGiveRecursive(lvgl_mux);
    }
}
