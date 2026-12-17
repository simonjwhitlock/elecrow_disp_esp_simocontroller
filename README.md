# ESP32 Gallery — Elecrow Wizee / CrowPanel 5.0" (`WZ8048C050`)

ESP-IDF firmware adapted from [`esp32-gallery-paci`](https://github.com/simonjwhitlock/esp32-gallery-paci) for the **Elecrow Wizee / CrowPanel 5.0-inch ESP32-S3 HMI Display** (`WZ8048C050` / `WX8048C050`, 800×480 RGB565).

## Hardware Configuration

* **MCU:** ESP32-S3-WROOM-1-N4R8 (240 MHz dual-core, 4 MB Flash, 8 MB OPI PSRAM)
* **Display:** 5.0" 800×480 16-bit parallel RGB565 TFT-LCD (`esp_lcd_new_rgb_panel`)
* **Backlight:** `GPIO 2`
* **Touch:** GT911 capacitive touch over `I2C_NUM_0` (`SDA = GPIO 19`, `SCL = GPIO 20`)
* **microSD (SPI3):** `CS = GPIO 10`, `MOSI = GPIO 11`, `SCLK = GPIO 12`, `MISO = GPIO 13`

> **16 MB Flash revision:** If your board has 16 MB Flash (e.g., Advance/v1.3), update `CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y` in `sdkconfig.defaults` to `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` and expand `factory` in `partitions.csv`.

## Build & Flash (ESP-IDF v5.5+)

1. Load your ESP-IDF environment:
   ```bash
   . $IDF_PATH/export.sh
   ```
2. Set target (first time only):
   ```bash
   idf.py set-target esp32s3
   ```
3. Build, flash, and monitor:
   ```bash
   idf.py -p <PORT> flash monitor
   ```
   *(On macOS, `<PORT>` is typically `/dev/cu.usbmodem*` or `/dev/cu.usbserial*`.)*

## Usage

1. Insert a **FAT32-formatted microSD card** with album folders at the root (or upload via the web UI).
2. Power the board via USB-C. On first boot (with no saved Wi-Fi credentials), it starts a SoftAP and shows the SSID and IP on the screen.
3. Open `http://<board-ip>/` in a browser to configure Wi-Fi, browse albums, crop/resize images to `800×480` PNG, and push them to the display.
