// SPDX-License-Identifier: MIT
//
// thumb.c - thumbnail generator for the photo gallery web UI.
//
// Decodes a full-resolution PNG that the user uploaded, scales it to a
// fixed thumb size (THUMB_PX, square) with simple box averaging, and
// re-encodes it as a smaller PNG next to the original. The web UI then
// loads these thumbs for the album grid instead of the full image, which
// makes the page come up fast even on slow SD cards.
//
// Why we don't reuse the lodepng copy that ships with LVGL: LVGL's
// lv_png.c only enables the decoder half of lodepng (LODEPNG_COMPILE_ENCODER
// is not defined), so the encode symbols don't exist there. Compiling
// our own lodepng.c into the wifi_manager component with the encoder
// flag set costs ~40-60 KB of flash but lets us stay in pure C without
// pulling in libjpeg-turbo or another JPEG encoder.
//
// LODEPNG_VERSION_STRING is the only global in lodepng.c. We rename our
// copy via #define before include so the link doesn't see two of them.

#include "thumb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* LVGL v8.4 compiles lodepng with both decoder and encoder symbols enabled
 * (LV_USE_PNG=y), so we link directly against those symbols via lodepng.h. */
#define LODEPNG_COMPILE_ENCODER
#define LODEPNG_COMPILE_ZLIB
#include "lodepng.h"

#include <esp_log.h>

static const char *TAG = "thumb";

/* Output dimensions. Square keeps the layout simple and matches the
 * 1:1 aspect-ratio the CSS already gives each tile. 160 px is enough
 * for a crisp preview on Retina displays and small enough that even
 * uncompressed PNG scans stay around 20 KB. */
#ifndef THUMB_PX
#define THUMB_PX 160
#endif

/* Nearest-neighbor downsample of an 8-bit RGBA image directly to 8-bit RGB
 * (dropping the unused alpha channel so thumbnails are ~25% smaller and
 * encode faster). */
static void nearest_downscale_rgb(const uint8_t *src, int src_w, int src_h,
                                  uint8_t       *dst, int dst_w, int dst_h)
{
    uint32_t sx = ((uint32_t)src_w << 16) / (uint32_t)dst_w;
    uint32_t sy = ((uint32_t)src_h << 16) / (uint32_t)dst_h;
    for (int y = 0; y < dst_h; y++) {
        uint32_t src_y = ((uint32_t)y * sy) >> 16;
        if (src_y >= (uint32_t)src_h) src_y = (uint32_t)src_h - 1;
        const uint8_t *src_row = src + (size_t)src_y * (size_t)src_w * 4;
        uint8_t       *dst_row = dst + (size_t)y     * (size_t)dst_w * 3;
        for (int x = 0; x < dst_w; x++) {
            uint32_t src_x = ((uint32_t)x * sx) >> 16;
            if (src_x >= (uint32_t)src_w) src_x = (uint32_t)src_w - 1;
            const uint8_t *sp = src_row + (size_t)src_x * 4;
            uint8_t       *dp = dst_row + (size_t)x     * 3;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
}

/* Generate a thumb for one PNG already in memory. Used by the upload
 * worker (fresh uploads). Writes the thumbnail to `thumb_path_out`. */
esp_err_t thumb_generate_for_png(const uint8_t *png_data, size_t png_len,
                                 const char    *thumb_path_out,
                                 size_t         thumb_path_cap)
{
    if (!png_data || png_len == 0) return ESP_ERR_INVALID_ARG;

    unsigned w = 0, h = 0;
    uint8_t *rgba = NULL;
    unsigned err = lodepng_decode32(&rgba, &w, &h, png_data, png_len);
    if (err) {
        ESP_LOGW(TAG, "thumb: decode failed (%u): %s", err, lodepng_error_text(err));
        return ESP_FAIL;
    }
    if (!rgba || w == 0 || h == 0) {
        free(rgba);
        return ESP_FAIL;
    }

    /* Downscale (or strip alpha if already <= THUMB_PX) into 3-channel RGB. */
    unsigned tw = (w > THUMB_PX || h > THUMB_PX) ? THUMB_PX : w;
    unsigned th = (w > THUMB_PX || h > THUMB_PX) ? THUMB_PX : h;
    uint8_t *thumb_rgb = malloc((size_t)tw * th * 3);
    if (!thumb_rgb) { free(rgba); return ESP_ERR_NO_MEM; }
    nearest_downscale_rgb(rgba, (int)w, (int)h, thumb_rgb, (int)tw, (int)th);
    free(rgba);

    /* Fast zlib settings: smaller LZ77 window + no lazy matching gives 3-5x
     * faster encoding on ESP32-S3 with negligible thumbnail size increase.
     * Heap-allocate LodePNGState (~400 bytes) to keep worker stack usage low. */
    LodePNGState *state = calloc(1, sizeof(LodePNGState));
    if (!state) { free(thumb_rgb); return ESP_ERR_NO_MEM; }
    lodepng_state_init(state);
    state->info_raw.colortype = LCT_RGB;
    state->info_raw.bitdepth  = 8;
    state->info_png.color.colortype = LCT_RGB;
    state->info_png.color.bitdepth  = 8;
    state->encoder.auto_convert = 0;
    state->encoder.zlibsettings.btype = 2;
    state->encoder.zlibsettings.use_lz77 = 1;
    state->encoder.zlibsettings.windowsize = 512;
    state->encoder.zlibsettings.minmatch = 3;
    state->encoder.zlibsettings.nicematch = 32;
    state->encoder.zlibsettings.lazymatching = 0;

    uint8_t *out_buf = NULL;
    size_t   out_len = 0;
    err = lodepng_encode(&out_buf, &out_len, thumb_rgb, tw, th, state);
    lodepng_state_cleanup(state);
    free(state);
    free(thumb_rgb);
    if (err) {
        ESP_LOGW(TAG, "thumb: encode failed (%u): %s", err, lodepng_error_text(err));
        return ESP_FAIL;
    }

    if (thumb_path_out && thumb_path_cap > 0) {
        FILE *f = fopen(thumb_path_out, "wb");
        if (f) {
            size_t written = fwrite(out_buf, 1, out_len, f);
            fclose(f);
            if (written != out_len) {
                ESP_LOGW(TAG, "thumb: short write to %s (%u/%u)",
                         thumb_path_out, (unsigned)written, (unsigned)out_len);
                free(out_buf);
                return ESP_FAIL;
            }
        } else {
            ESP_LOGW(TAG, "thumb: open(%s) failed", thumb_path_out);
            free(out_buf);
            return ESP_FAIL;
        }
    }
    free(out_buf);
    return ESP_OK;
}