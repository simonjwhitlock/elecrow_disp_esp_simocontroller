# manager.html is the on-flash browser UI. It cannot live on the SD card -
# the user could erase it by accident - so we bake it into the firmware
# image. The header `manager_html.embed.h` next to this file is generated
# at configure time by the top-level CMakeLists.txt from manager.html via
# embed_html.py. Component-scoped CMake has restrictions on
# add_custom_command, so the rule lives in the project CMakeLists.txt.
idf_component_register(
    SRCS "users.c" "thumb.c" "wifi_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_event nvs_flash esp_http_server esp_netif esp_timer fatfs
    PRIV_REQUIRES touch_bsp)