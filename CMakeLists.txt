# ESP32-S3-Touch-AMOLED-1.43 (non-C) - SD-card image swipe gallery
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
add_compile_options("-Wno-format")
project(esp32_gallery)

# The wifi_manager web UI is baked into the firmware image. The HTML source
# is at components/wifi_manager/manager.html; the generated C header is
# components/wifi_manager/include/manager_html.embed.h. To regenerate after
# editing the HTML run (from the project root):
#
#     python components/wifi_manager/embed_html.py \
#             components/wifi_manager/manager.html \
#             components/wifi_manager/include/manager_html.embed.h
#
# We keep the generated header checked in rather than running the embedder
# at configure time, because add_custom_command is not allowed inside IDF
# component-scope CMakeLists and adding the rule at project scope drags in
# more dependencies than the (rare) UI regen justifies.
# ---------------------------------------------------------------------------
