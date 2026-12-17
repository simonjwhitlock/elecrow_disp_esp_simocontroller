#ifndef TOUCH_BSP_H
#define TOUCH_BSP_H


void Touch_Init(void);
uint8_t getTouch(uint16_t *x,uint16_t *y);

/* Enable / disable the touch polling path. When disabled, getTouch()
 * short-circuits to "no touch" without touching the I2C bus. The
 * LVGL indev (registered in display_bsp.c) sees only RELEASED events
 * for the duration of the disable, so the panel becomes inert to taps.
 * Used by the web UI's "Touch" toggle. */
void touch_bsp_set_enabled(bool enabled);

/* Return the current touch-enabled flag. */
bool touch_bsp_is_enabled(void);

#endif
