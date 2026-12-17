#ifndef THUMB_H
#define THUMB_H

#include <esp_err.h>
#include <stddef.h>
#include <stdint.h>

/* Generate a thumbnail for an already-decoded PNG byte buffer. The
 * thumb is written to `thumb_path_out` (must be a writable filesystem
 * path, typically "/sd/<album>/<orig>.thumb.png"). The function owns
 * `png_data` only via reference; the caller still frees it. */
esp_err_t thumb_generate_for_png(const uint8_t *png_data, size_t png_len,
                                 const char    *thumb_path_out,
                                 size_t         thumb_path_cap);

#endif