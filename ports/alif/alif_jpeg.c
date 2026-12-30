/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2026 OpenMV, LLC.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * Hardware JPEG encoder (VC9000E).
 */
#include "board_config.h"
#if (OMV_VENC_CODEC_ENABLE == 1)
#include <stdbool.h>
#include CMSIS_MCU_H

#include "py/mphal.h"

#include "imlib.h"
#include "umalloc.h"
#include "vc9000e.h"

#define JPEG_CODEC_TIMEOUT  (1000)
#define JPEG_BAND_MAX       (64)    // Rows per band for converted images, at most.

static bool venc_ready = false;

static uint32_t jpeg_ticks_ms(void) {
    return mp_hal_ticks_ms();
}

void imlib_hardware_venc_init() {
    venc_ready = (vc9000e_init() == VC9000E_OK);
}

void imlib_hardware_venc_deinit() {
    vc9000e_deinit();
    venc_ready = false;
}

// Returns RGB565 row y of src, converted into line if it isn't RGB565.
static const uint16_t *jpeg_rgb565_row(image_t *src, int y, uint16_t *line) {
    switch (src->pixfmt) {
        case PIXFORMAT_RGB565:
            return IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(src, y);
        case PIXFORMAT_BAYER_ANY:
            imlib_debayer_line(0, src->w, y, line, PIXFORMAT_RGB565, src);
            return line;
        case PIXFORMAT_YUV_ANY:
            imlib_deyuv_line(0, src->w, y, line, PIXFORMAT_RGB565, src);
            return line;
        default: {
            uint32_t *row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(src, y);
            for (int x = 0; x < src->w; x++) {
                line[x] = IMAGE_GET_BINARY_PIXEL_FAST(row, x) ? 0xFFFF : 0x0000;
            }
            return line;
        }
    }
}

// Converts rows [y, y + rows) of src to NV12 in buf: a Y plane of w16 x rows, followed by a
// UV plane of w16 x rows / 2. Rows and columns past the image repeat the last row and column.
static void jpeg_convert_band(image_t *src, int y, int rows, uint8_t *buf, int w16, uint16_t *lines) {
    uint8_t *uv = buf + w16 * rows;
    int w = src->w;

    for (int i = 0; i < rows; i += 2) {
        int y0 = IM_MIN(y + i, src->h - 1);
        int y1 = IM_MIN(y + i + 1, src->h - 1);
        const uint16_t *row0 = jpeg_rgb565_row(src, y0, lines);
        const uint16_t *row1 = jpeg_rgb565_row(src, y1, lines + w16);
        uint8_t *luma0 = buf + w16 * i;
        uint8_t *luma1 = luma0 + w16;
        uint8_t *chroma = uv + w16 * (i / 2);

        imlib_rgb565_to_nv12_rows(row0, row1, w, luma0, luma1, chroma);

        for (int x = w; x < w16; x += 2) {
            luma0[x] = luma0[x + 1] = luma0[w - 1];
            luma1[x] = luma1[x + 1] = luma1[w - 1];
            chroma[x] = chroma[w - 2];
            chroma[x + 1] = chroma[w - 1];
        }
    }
}

int jpeg_compress(image_t *src, image_t *dst, int quality, jpeg_subsampling_t subsampling) {
    bool convert = true;

    if (!venc_ready || src->is_compressed) {
        return -1;
    }

    // The encoder only works in 4:2:0.
    if ((subsampling != JPEG_SUBSAMPLING_AUTO) && (subsampling != JPEG_SUBSAMPLING_420)) {
        return -1;
    }

    // The encoder only reads NV12. Gray is the Y plane of NV12 with neutral chroma, anything
    // else is converted to NV12 one band at a time, while the previous band is encoded.
    switch (src->pixfmt) {
        case PIXFORMAT_GRAYSCALE:
            convert = false;
            break;
        case PIXFORMAT_RGB565:
        case PIXFORMAT_BINARY:
        case PIXFORMAT_BAYER_ANY:
        case PIXFORMAT_YUV_ANY:
            break;
        default:
            return -1;
    }

    uint8_t qt_luma[64];
    uint8_t qt_chroma[64];
    vc9000e_quant_table(qt_luma, quality, false);
    vc9000e_quant_table(qt_chroma, quality, true);

    int w16 = OMV_ALIGN_TO(src->w, 16);

    // Gray is encoded with neutral chroma: one UV row of 128s, read for every row.
    uint8_t *chroma = NULL;
    if (!convert) {
        size_t chroma_size = OMV_ALIGN_TO(w16, OMV_CACHE_LINE_SIZE);
        chroma = uma_malloc(chroma_size, UMA_FAST | UMA_CACHE);
        memset(chroma, 128, chroma_size);
        SCB_CleanDCache_by_Addr(chroma, chroma_size);
    }

    // Two NV12 band buffers, the bands as tall as fast memory allows (16 to 64 rows), and two
    // line buffers for formats converted through RGB565.
    uint8_t *bands = NULL;
    size_t band_size = 0;
    int band_h = 0;
    if (convert) {
        size_t lines_size = OMV_ALIGN_TO(w16 * 2 * 2, OMV_CACHE_LINE_SIZE);
        band_h = IM_MIN(JPEG_BAND_MAX, (int) OMV_ALIGN_TO(src->h, 16));
        while ((band_h > 16) && ((OMV_ALIGN_TO(w16 * band_h * 3 / 2, OMV_CACHE_LINE_SIZE) * 2 + lines_size) >
                                 uma_avail(UMA_FAST))) {
            band_h /= 2;
        }
        band_size = OMV_ALIGN_TO(w16 * band_h * 3 / 2, OMV_CACHE_LINE_SIZE);
        bands = uma_malloc(band_size * 2 + lines_size, UMA_FAST | UMA_CACHE);
    }

    uint32_t alloc_size = dst->size;
    bool owned = false;

    if (!dst->data) {
        dst->size = IMLIB_IMAGE_MAX_SIZE(uma_avail(0));
        dst->data = uma_malloc(dst->size, UMA_CACHE);
        alloc_size = dst->size;
        owned = true;
    }

    vc9000e_config_t cfg = {
        .in_addr = convert ? 0 : LocalToGlobal(src->data),
        .width = src->w,
        .height = src->h,
        .row_length = convert ? w16 : src->w,
        .chroma_addr = chroma ? LocalToGlobal(chroma) : 0,
        .chroma_stride = convert ? w16 : 0,
        .qt_luma = qt_luma,
        .qt_chroma = qt_chroma,
        .out = dst->data,
        .out_addr = LocalToGlobal(dst->data),
        .out_size = dst->size,
        .band_height = band_h,
    };

    // Write back and drop any cached lines of dest.
    SCB_CleanInvalidateDCache_by_Addr(dst->data, dst->size);

    int hdr_size;
    int size = 0;

    if (!convert) {
        // Clean src for the encoder.
        SCB_CleanDCache_by_Addr(src->data, image_size(src));

        // Writes the header and starts the encoder.
        hdr_size = vc9000e_start(&cfg);
        if (hdr_size < 0) {
            goto exit_error;
        }

        size = vc9000e_wait(JPEG_CODEC_TIMEOUT, jpeg_ticks_ms);
        if (size < 0) {
            goto exit_error;
        }
    } else {
        hdr_size = vc9000e_write_header(cfg.out, cfg.out_size, cfg.out_addr, &cfg);
        if (hdr_size < 0) {
            goto exit_error;
        }

        uint16_t *lines = (uint16_t *) (bands + band_size * 2);
        int n_bands = (src->h + band_h - 1) / band_h;

        jpeg_convert_band(src, 0, band_h, bands, w16, lines);
        SCB_CleanDCache_by_Addr(bands, band_size);

        for (int i = 0; i < n_bands; i++) {
            uint8_t *buf = bands + (i & 1) * band_size;
            uint32_t strm_addr = cfg.out_addr + hdr_size + size;
            uint32_t strm_size = cfg.out_size - hdr_size - size;
            uint32_t buf_addr = LocalToGlobal(buf);
            if (vc9000e_start_band(&cfg, buf_addr, buf_addr + w16 * band_h, i, strm_addr, strm_size) < 0) {
                goto exit_error;
            }

            // Convert the next band while this one is encoded.
            if ((i + 1) < n_bands) {
                uint8_t *next = bands + ((i + 1) & 1) * band_size;
                jpeg_convert_band(src, (i + 1) * band_h, band_h, next, w16, lines);
                SCB_CleanDCache_by_Addr(next, band_size);
            }

            int n = vc9000e_wait(JPEG_CODEC_TIMEOUT, jpeg_ticks_ms);
            if (n < 0) {
                goto exit_error;
            }
            size += n;
        }
    }

    if (((uint32_t) (hdr_size + size) > dst->size)) {
        goto exit_error;
    }

    if (chroma) {
        uma_free(chroma);
    }
    if (bands) {
        uma_free(bands);
    }

    // Drop any speculative reads of the hardware output. The header is
    // cache line aligned, so its dirty lines are not touched.
    SCB_InvalidateDCache_by_Addr(dst->data + hdr_size, size);

    // Clean trailing data after 0xFFD9 at the end of the jpeg byte stream.
    dst->size = jpeg_clean_trailing_bytes(hdr_size + size, dst->data);

    // Trim the unused tail of the buffer.
    if (owned && ((alloc_size - dst->size) >= 1024)) {
        // Shrinking a block resizes it in place, so this can't fail.
        dst->data = uma_realloc(dst->data, dst->size, UMA_CACHE);
    }
    return 0;

exit_error:
    if (chroma) {
        uma_free(chroma);
    }
    if (bands) {
        uma_free(bands);
    }
    if (owned) {
        uma_free(dst->data);
        dst->size = 0;
        dst->data = NULL;
    }
    return -1;
}
#endif // OMV_VENC_CODEC_ENABLE
