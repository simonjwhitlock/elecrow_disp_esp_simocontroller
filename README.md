# CrowPanel 5.0" Image & GIF Display (`WZ8048C050`)

A PlatformIO firmware and web UI for displaying static images (`.jpg`, `.png`, `.bmp`) and animated `.gif` files on the **Elecrow Wizee / CrowPanel 5.0" ESP32-S3 HMI Display** (`WZ8048C050` / `WX8048C050`).

## Hardware

- **MCU:** ESP32-S3-WROOM-1-N4R8 (240 MHz dual-core, 4 MB Flash, 8 MB OPI PSRAM)
- **Display:** 5.0" 800×480 16-bit parallel RGB565 TFT-LCD
- **Touch:** GT911 capacitive touch (`I2C`, `GPIO 19` SDA / `GPIO 20` SCL)
- **Backlight:** PWM on `GPIO 2`

> **16 MB Flash revision:** If your board has 16 MB Flash (e.g., Advance/v1.3), update `board_upload.flash_size = 16MB` in `platformio.ini` and expand the `spiffs` partition in `partitions.csv`.

## Build & Upload (PlatformIO)

1. Upload the LittleFS web UI (`data/`):
   ```bash
   pio run -t uploadfs
   ```
2. Build and flash the firmware:
   ```bash
   pio run -t upload
   ```
3. (Optional) Open serial monitor:
   ```bash
   pio device monitor -b 115200
   ```

## Usage

1. Power the display via USB-C.
2. Connect to the **`CrowPanel_AP`** Wi-Fi network (open AP).
3. Open `http://192.168.4.1` (or the IP shown on the screen) in a browser.
4. Drag and drop images or GIFs to upload, cast individual files, or start a slideshow.
