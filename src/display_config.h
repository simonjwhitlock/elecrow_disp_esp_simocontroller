#pragma once

#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <lgfx/v1/platforms/esp32s3/Bus_RGB.hpp>
#include <lgfx/v1/platforms/esp32s3/Panel_RGB.hpp>

#define LCD_H_RES 800
#define LCD_V_RES 480
#define LCD_BL_PIN GPIO_NUM_2

/**
 * LovyanGFX device configuration for Elecrow Wizee / CrowPanel 5.0" (WZ8048C050).
 * 16-bit parallel RGB565 panel + PWM backlight + GT911 capacitive touch.
 */
class LGFX : public lgfx::LGFX_Device {
public:
    lgfx::Bus_RGB _bus_instance;
    lgfx::Panel_RGB _panel_instance;
    lgfx::Light_PWM _light_instance;
    lgfx::Touch_GT911 _touch_instance;

    LGFX(void) {
        {
            auto cfg = _bus_instance.config();
            cfg.panel = &_panel_instance;

            // Blue
            cfg.pin_d0 = GPIO_NUM_8;   // B0
            cfg.pin_d1 = GPIO_NUM_3;   // B1
            cfg.pin_d2 = GPIO_NUM_46;  // B2
            cfg.pin_d3 = GPIO_NUM_9;   // B3
            cfg.pin_d4 = GPIO_NUM_1;   // B4

            // Green
            cfg.pin_d5 = GPIO_NUM_5;   // G0
            cfg.pin_d6 = GPIO_NUM_6;   // G1
            cfg.pin_d7 = GPIO_NUM_7;   // G2
            cfg.pin_d8 = GPIO_NUM_15;  // G3
            cfg.pin_d9 = GPIO_NUM_16;  // G4
            cfg.pin_d10 = GPIO_NUM_4;  // G5

            // Red
            cfg.pin_d11 = GPIO_NUM_45; // R0
            cfg.pin_d12 = GPIO_NUM_48; // R1
            cfg.pin_d13 = GPIO_NUM_47; // R2
            cfg.pin_d14 = GPIO_NUM_21; // R3
            cfg.pin_d15 = GPIO_NUM_14; // R4

            cfg.pin_henable = GPIO_NUM_40;
            cfg.pin_vsync   = GPIO_NUM_41;
            cfg.pin_hsync   = GPIO_NUM_39;
            cfg.pin_pclk    = GPIO_NUM_0;

            cfg.freq_write = 15000000;

            cfg.hsync_polarity    = 0;
            cfg.hsync_front_porch = 8;
            cfg.hsync_pulse_width = 4;
            cfg.hsync_back_porch  = 43;

            cfg.vsync_polarity    = 0;
            cfg.vsync_front_porch = 8;
            cfg.vsync_pulse_width = 4;
            cfg.vsync_back_porch  = 12;

            cfg.pclk_active_neg = 1;
            cfg.de_idle_high    = 0;
            cfg.pclk_idle_high  = 0;

            _bus_instance.config(cfg);
        }

        {
            auto cfg = _panel_instance.config();
            cfg.memory_width  = LCD_H_RES;
            cfg.memory_height = LCD_V_RES;
            cfg.panel_width   = LCD_H_RES;
            cfg.panel_height  = LCD_V_RES;
            cfg.offset_x      = 0;
            cfg.offset_y      = 0;
            cfg.pin_cs        = -1;
            cfg.pin_rst       = -1;
            cfg.pin_busy      = -1;
            _panel_instance.config(cfg);
        }

        {
            auto cfg = _light_instance.config();
            cfg.pin_bl      = LCD_BL_PIN;
            cfg.invert      = false;
            cfg.freq        = 44100;
            cfg.pwm_channel = 7;
            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance);
        }

        {
            auto cfg = _touch_instance.config();
            cfg.x_min           = 0;
            cfg.x_max           = LCD_H_RES - 1;
            cfg.y_min           = 0;
            cfg.y_max           = LCD_V_RES - 1;
            cfg.pin_int         = -1;
            cfg.pin_rst         = -1;
            cfg.bus_shared      = false;
            cfg.offset_rotation = 0;
            cfg.i2c_port        = I2C_NUM_0;
            cfg.i2c_addr        = 0x5D;
            cfg.pin_sda         = GPIO_NUM_19;
            cfg.pin_scl         = GPIO_NUM_20;
            cfg.freq            = 400000;
            _touch_instance.config(cfg);
            _panel_instance.setTouch(&_touch_instance);
        }

        _panel_instance.setBus(&_bus_instance);
        setPanel(&_panel_instance);
    }
};
