#pragma once

#include "display_config.h"
#include "lvgl.h"

extern LGFX lcd;

void display_init();
void display_set_lvgl_active(bool active);
bool display_lvgl_lock(int timeout_ms = -1);
void display_lvgl_unlock();
