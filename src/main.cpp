#include <Arduino.h>
#include <AnimatedGIF.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <vector>

#include "display_bsp.h"

// WiFi SoftAP configuration
static const char *AP_SSID = "CrowPanel_AP";
static const char *AP_PASS = ""; // Open AP

AsyncWebServer server(80);
AnimatedGIF gif;

// Playback state
static String pendingMedia = "";
static bool hasPendingMedia = false;
static bool playingGif = false;
static bool gifOpen = false;
static File gifFile;

static bool isSlideshow = false;
static unsigned long slideshowIntervalMs = 5000;
static unsigned long lastSlideshowUpdate = 0;
static int slideshowIndex = 0;
static std::vector<String> mediaFiles;

static lv_obj_t *status_label = nullptr;

// --- AnimatedGIF LittleFS callbacks ---

static void *gifOpenFile(const char *fname, int32_t *pSize) {
    gifFile = LittleFS.open(fname, "r");
    if (gifFile) {
        *pSize = gifFile.size();
        return (void *)&gifFile;
    }
    return nullptr;
}

static void gifCloseFile(void *pHandle) {
    File *f = static_cast<File *>(pHandle);
    if (f && *f) {
        f->close();
    }
}

static int32_t gifReadFile(GIFFILE *pFile, uint8_t *pBuf, int32_t iLen) {
    File *f = static_cast<File *>(pFile->fHandle);
    if (!f || !(*f)) return 0;
    int32_t bytesRead = f->read(pBuf, iLen);
    pFile->iPos = f->position();
    return bytesRead;
}

static int32_t gifSeekFile(GIFFILE *pFile, int32_t iPosition) {
    File *f = static_cast<File *>(pFile->fHandle);
    if (!f || !(*f)) return 0;
    f->seek(iPosition);
    pFile->iPos = f->position();
    return pFile->iPos;
}

static void gifDraw(GIFDRAW *pDraw) {
    static uint16_t lineBuf[LCD_H_RES];

    int canvasW = gif.getCanvasWidth();
    int canvasH = gif.getCanvasHeight();
    int offsetX = (LCD_H_RES - canvasW) / 2;
    int offsetY = (LCD_V_RES - canvasH) / 2;

    int y = offsetY + pDraw->iY + pDraw->y;
    if (y < 0 || y >= LCD_V_RES) return;

    uint8_t *s = pDraw->pPixels;
    uint16_t *usPalette = pDraw->pPalette;
    int width = pDraw->iWidth;
    if (width > LCD_H_RES) width = LCD_H_RES;

    int drawX = offsetX + pDraw->iX;

    if (pDraw->ucDisposalMethod == 2) {
        for (int x = 0; x < width; x++) {
            if (s[x] == pDraw->ucTransparent) {
                s[x] = pDraw->ucBackground;
            }
        }
        pDraw->ucHasTransparency = 0;
    }

    if (pDraw->ucHasTransparency) {
        uint8_t c, ucTransparent = pDraw->ucTransparent;
        int x = 0;
        while (x < width) {
            // Skip transparent pixels
            while (x < width && s[x] == ucTransparent) x++;
            int runStart = x;
            int count = 0;
            while (x < width && s[x] != ucTransparent) {
                c = s[x++];
                lineBuf[count++] = usPalette[c];
            }
            if (count > 0) {
                int px = drawX + runStart;
                if (px >= 0 && px + count <= LCD_H_RES) {
                    lcd.pushImage(px, y, count, 1, lineBuf);
                }
            }
        }
    } else {
        for (int x = 0; x < width; x++) {
            lineBuf[x] = usPalette[s[x]];
        }
        if (drawX >= 0 && drawX + width <= LCD_H_RES) {
            lcd.pushImage(drawX, y, width, 1, lineBuf);
        }
    }
}

// --- Media helpers ---

static bool isSupportedMedia(const String &name) {
    String lower = name;
    lower.toLowerCase();
    return lower.endsWith(".jpg") || lower.endsWith(".jpeg") ||
           lower.endsWith(".png") || lower.endsWith(".bmp") ||
           lower.endsWith(".gif");
}

static void scanMediaFiles() {
    mediaFiles.clear();
    File root = LittleFS.open("/");
    if (!root) return;

    File file = root.openNextFile();
    while (file) {
        String name = file.name();
        if (isSupportedMedia(name)) {
            if (!name.startsWith("/")) name = "/" + name;
            mediaFiles.push_back(name);
        }
        file = root.openNextFile();
    }
}

static void stopGif() {
    if (gifOpen) {
        gif.close();
        gifOpen = false;
    }
    playingGif = false;
}

static void showStaticImage(const String &path) {
    stopGif();
    display_set_lvgl_active(false);
    lcd.fillScreen(TFT_BLACK);

    String lower = path;
    lower.toLowerCase();

    if (lower.endsWith(".jpg") || lower.endsWith(".jpeg")) {
        lcd.drawJpgFile(LittleFS, path.c_str(), 0, 0, LCD_H_RES, LCD_V_RES, 0, 0, 1.0f, 0.0f, lgfx::datum_t::middle_center);
    } else if (lower.endsWith(".png")) {
        lcd.drawPngFile(LittleFS, path.c_str(), 0, 0, LCD_H_RES, LCD_V_RES, 0, 0, 1.0f, 0.0f, lgfx::datum_t::middle_center);
    } else if (lower.endsWith(".bmp")) {
        lcd.drawBmpFile(LittleFS, path.c_str(), 0, 0, LCD_H_RES, LCD_V_RES, 0, 0, 1.0f, 0.0f, lgfx::datum_t::middle_center);
    }
}

static void startGif(const String &path) {
    stopGif();
    display_set_lvgl_active(false);
    lcd.fillScreen(TFT_BLACK);

    if (gif.open(path.c_str(), gifOpenFile, gifCloseFile, gifReadFile, gifSeekFile, gifDraw)) {
        gifOpen = true;
        playingGif = true;
    } else {
        Serial.printf("Failed to open GIF: %s\n", path.c_str());
    }
}

static void setupWebServer() {
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(LittleFS, "/index.html", "text/html");
    });
    server.on("/style.css", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(LittleFS, "/style.css", "text/css");
    });
    server.on("/app.js", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(LittleFS, "/app.js", "application/javascript");
    });

    server.on("/api/images", HTTP_GET, [](AsyncWebServerRequest *request) {
        JsonDocument doc;
        JsonArray array = doc["files"].to<JsonArray>();
        for (const auto &file : mediaFiles) {
            array.add(file);
        }
        String response;
        serializeJson(doc, response);
        request->send(200, "application/json", response);
    });

    server.on("/api/display", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (request->hasParam("file", true)) {
            pendingMedia = request->getParam("file", true)->value();
            hasPendingMedia = true;
            isSlideshow = false;
            request->send(200, "text/plain", "OK");
        } else {
            request->send(400, "text/plain", "Missing file parameter");
        }
    });

    server.on("/api/image", HTTP_DELETE, [](AsyncWebServerRequest *request) {
        if (request->hasParam("file")) {
            String file = request->getParam("file")->value();
            if (LittleFS.remove(file)) {
                scanMediaFiles();
                request->send(200, "text/plain", "Deleted");
            } else {
                request->send(500, "text/plain", "Failed to delete");
            }
        } else {
            request->send(400, "text/plain", "Missing file parameter");
        }
    });

    server.on("/api/slideshow", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (request->hasParam("action", true)) {
            String action = request->getParam("action", true)->value();
            if (action == "start") {
                isSlideshow = true;
                if (request->hasParam("interval", true)) {
                    int sec = request->getParam("interval", true)->value().toInt();
                    slideshowIntervalMs = (sec > 0 ? sec : 5) * 1000UL;
                }
                lastSlideshowUpdate = 0;
                request->send(200, "text/plain", "Started");
            } else {
                isSlideshow = false;
                request->send(200, "text/plain", "Stopped");
            }
        } else {
            request->send(400, "text/plain", "Missing action parameter");
        }
    });

    server.on(
        "/api/upload",
        HTTP_POST,
        [](AsyncWebServerRequest *request) {
            request->send(200, "text/plain", "Upload Complete");
        },
        [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
            static File uploadFile;
            if (!index) {
                String path = filename.startsWith("/") ? filename : ("/" + filename);
                uploadFile = LittleFS.open(path, "w");
            }
            if (uploadFile && len > 0) {
                uploadFile.write(data, len);
            }
            if (final) {
                if (uploadFile) uploadFile.close();
                scanMediaFiles();
            }
        }
    );

    server.begin();
}

void setup() {
    Serial.begin(115200);

    if (!LittleFS.begin(true)) {
        Serial.println("LittleFS Mount Failed");
        return;
    }

    display_init();
    gif.begin(LITTLE_ENDIAN_PIXELS);

    if (display_lvgl_lock(-1)) {
        lv_obj_set_style_bg_color(lv_scr_act(), lv_color_black(), 0);
        status_label = lv_label_create(lv_scr_act());
        lv_obj_align(status_label, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_text_color(status_label, lv_color_white(), 0);
        lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(status_label, "Starting WiFi AP...");
        display_lvgl_unlock();
    }

    WiFi.softAP(AP_SSID, AP_PASS);
    IPAddress ip = WiFi.softAPIP();
    Serial.printf("AP SSID: %s | IP: %s\n", AP_SSID, ip.toString().c_str());

    if (display_lvgl_lock(-1)) {
        lv_label_set_text_fmt(
            status_label,
            "CrowPanel 5.0\" Display\n\nWiFi AP: %s\nOpen: http://%s\n\nUpload an image or GIF to display",
            AP_SSID,
            ip.toString().c_str()
        );
        display_lvgl_unlock();
    }

    scanMediaFiles();
    setupWebServer();
    Serial.println("HTTP server started");
}

void loop() {
    if (isSlideshow && !mediaFiles.empty()) {
        if (lastSlideshowUpdate == 0 || millis() - lastSlideshowUpdate >= slideshowIntervalMs) {
            slideshowIndex = (slideshowIndex + 1) % mediaFiles.size();
            pendingMedia = mediaFiles[slideshowIndex];
            hasPendingMedia = true;
            lastSlideshowUpdate = millis();
        }
    }

    if (hasPendingMedia) {
        String target = pendingMedia;
        hasPendingMedia = false;

        Serial.printf("Displaying: %s\n", target.c_str());
        String lower = target;
        lower.toLowerCase();

        if (lower.endsWith(".gif")) {
            startGif(target);
        } else {
            showStaticImage(target);
        }
    }

    if (playingGif && gifOpen) {
        if (!gif.playFrame(true, nullptr)) {
            gif.reset();
        }
    } else {
        delay(10);
    }
}
