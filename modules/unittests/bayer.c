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
 * Debayer unit tests, which compare the debayer against a scalar model of the same arithmetic.
 */
#include "imlib_config.h"

#if MICROPY_PY_UNITTEST

#include <string.h>
#include "py/runtime.h"
#include "py/obj.h"

#include "imlib.h"
#include "simd.h"
#include "umalloc.h"
#include "unittest.h"

#define BAYER_MAX_W     (136)
#define BAYER_MAX_H     (24)
#define BAYER_MAX_N     (BAYER_MAX_W * BAYER_MAX_H)

// Pixels debayered per kernel iteration, the row kernels handle partial blocks at the end of each row.
#define BAYER_BLOCK     (UINT8_VECTOR_SIZE * 2)

// Bytes around each buffer which must not be written.
#define BAYER_GUARD     (16)
#define BAYER_FILL      (0xA5)

// Raw fill patterns of bayer_fill().
#define BAYER_FILLS     (6)

// Sizes up to and past the vector and block sizes of every vector width, and odd sizes.
static const int bayer_sizes[][2] = {
    { 1, 1 }, { 2, 1 }, { 1, 2 }, { 2, 2 }, { 3, 3 }, { 7, 4 }, { 8, 4 }, { 9, 4 }, { 15, 3 }, { 16, 3 },
    { 17, 3 }, { 31, 5 }, { 32, 5 }, { 33, 5 }, { 37, 3 }, { 63, 2 }, { 64, 2 }, { 65, 2 }, { 70, 6 },
    { 97, 7 }, { 100, 12 }, { 136, 6 },
};

// Every width up to BAYER_MAX_W on short images, then every height up to BAYER_MAX_H on narrow images.
static const int bayer_sweep_h[] = { 1, 2, 3, 5 };
static const int bayer_sweep_w[] = { 1, 2, 3, 4, 5, 31, 33, 64, 67 };

static const pixformat_t bayer_patterns[] = {
    PIXFORMAT_BAYER_BGGR, PIXFORMAT_BAYER_GBRG, PIXFORMAT_BAYER_GRBG, PIXFORMAT_BAYER_RGGB,
};

// The destination and the source with guards around them, which the in-place tests overlap.
static uint8_t bayer_buf[(BAYER_MAX_N * 3) + (BAYER_GUARD * 4)] __attribute__((aligned(16)));
// The raw pixels, then a row of BAYER_FILL.
static uint8_t bayer_raw[BAYER_MAX_N + (BAYER_MAX_W * 2)] __attribute__((aligned(16)));

static uint32_t bayer_seed;

static int8_t bayer_y0[JPEG_444_GS_MCU_SIZE];
static int8_t bayer_cb[JPEG_444_GS_MCU_SIZE];
static int8_t bayer_cr[JPEG_444_GS_MCU_SIZE];

// Returns raw pixel (x, y) of an image w x h.
typedef int (*bayer_pixel_t) (const uint8_t *raw, int w, int h, int x, int y, void *arg);

typedef struct bayer_isp_ref {
    pixformat_t pixfmt;
    int level[3];
    int clamp[3];
    int k[3][3];
    int o[3];
    int a[3];
    int kg[3];
    int kd[3][2];
    int g[3];
    const int16_t *gamma_gain;
    const uint8_t *gamma;
} bayer_isp_ref_t;

static const imlib_isp_t bayer_isp_default = {
    .gains = { 1.6f, 1.0f, 2.4f },
    .ccm = { { 1.463f, -0.205f, -0.258f }, { -0.647f, 1.983f, -0.337f }, { -0.171f, -1.247f, 2.418f } },
    .offsets = { 2.0f, -1.0f, 0.5f },
    .black_level = { 3.0f, 2.0f, 4.0f },
    .stats_clip = 245,
    .stats_dark = 7,
};

// The settings of the ISP under test with their gamma tables.
static imlib_isp_t bayer_isp;

static uint8_t bayer_rand(void) {
    bayer_seed = (bayer_seed * 1103515245) + 12345;
    return bayer_seed >> 16;
}

// The tests run for seconds, so the events, which include USB on some ports, are handled between images.
static void bayer_yield(void) {
    mp_event_handle_nowait();
}

// Returns size i of the sweep, or false past the end.
static bool bayer_sweep(int i, int *w, int *h) {
    int n = BAYER_MAX_W * OMV_ARRAY_SIZE(bayer_sweep_h);

    if (i < n) {
        *w = (i % BAYER_MAX_W) + 1;
        *h = bayer_sweep_h[i / BAYER_MAX_W];
        return true;
    }

    i -= n;

    if (i < (int) (BAYER_MAX_H * OMV_ARRAY_SIZE(bayer_sweep_w))) {
        *w = bayer_sweep_w[i / BAYER_MAX_H];
        *h = (i % BAYER_MAX_H) + 1;
        return true;
    }

    return false;
}

// Fills n raw pixels of rows w wide with pattern fill:
// 0: noise around a gradient, with some clipped and some black pixels.
// 1: uniform noise.
// 2: black and white noise, the largest differences between neighbors.
// 3: white.
// 4: black.
// 5: pixels around the black level and the clip level of the ISP tests.
static void bayer_fill_raw(uint8_t *raw, int w, int n, int fill) {
    static const uint8_t levels[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 16, 17, 127, 128, 244, 245, 246, 254, 255 };

    for (int i = 0; i < n; i++) {
        int v;

        switch (fill) {
            case 0: {
                v = ((i % w) * 255 / IM_MAX(w - 1, 1)) + (bayer_rand() % 64) - 32;
                if (!(bayer_rand() % 16)) {
                    v = (bayer_rand() & 1) ? 255 : 0;
                }
                break;
            }
            case 1: {
                v = bayer_rand();
                break;
            }
            case 2: {
                v = (bayer_rand() & 1) ? 255 : 0;
                break;
            }
            case 3: {
                v = 255;
                break;
            }
            case 4: {
                v = 0;
                break;
            }
            default: {
                v = levels[bayer_rand() % OMV_ARRAY_SIZE(levels)];
                break;
            }
        }

        raw[i] = IM_CLAMP(v, 0, 255);
    }
}

static void bayer_fill(int w, int h, int fill) {
    bayer_fill_raw(bayer_raw, w, w * h, fill);
}

static int bayer_mirror(int i, int n) {
    i = (i < 0) ? -i : ((i >= n) ? ((n * 2) - 2 - i) : i);
    return IM_CLAMP(i, 0, n - 1);
}

static int bayer_hadd(int a, int b) {
    return (a + b) >> 1;
}

static int bayer_rhadd(int a, int b) {
    return (a + b + 1) >> 1;
}

// Color (0 = R, 1 = G, 2 = B) of pixel (x, y).
static int bayer_color(pixformat_t pixfmt, int x, int y) {
    static const int colors[4][4] = {
        { 2, 1, 1, 0 }, // BGGR
        { 1, 2, 0, 1 }, // GBRG
        { 1, 0, 2, 1 }, // GRBG
        { 0, 1, 1, 2 }, // RGGB
    };
    int p = (pixfmt == PIXFORMAT_BAYER_BGGR) ? 0 : (pixfmt == PIXFORMAT_BAYER_GBRG) ? 1 :
            (pixfmt == PIXFORMAT_BAYER_GRBG) ? 2 : 3;
    return colors[p][((y & 1) * 2) + (x & 1)];
}

static int bayer_raw_pixel(const uint8_t *raw, int w, int h, int x, int y, void *arg) {
    (void) arg;
    return raw[(bayer_mirror(y, h) * w) + bayer_mirror(x, w)];
}

// Bilinear interpolation of pixel (x, y), in the order the debayer rounds.
static void bayer_ref_rgb(pixformat_t pixfmt, const uint8_t *raw, int w, int h, int x, int y,
                          bayer_pixel_t get, void *arg, int rgb[3]) {
    int p[3][3];

    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            p[dy + 1][dx + 1] = get(raw, w, h, x + dx, y + dy, arg);
        }
    }

    int c = bayer_color(pixfmt, x, y);
    int xs = bayer_rhadd(p[1][0], p[1][2]);
    int ys = bayer_hadd(p[0][1], p[2][1]);
    int diag = bayer_rhadd(bayer_hadd(p[0][0], p[2][0]), bayer_hadd(p[0][2], p[2][2]));
    int cross = bayer_rhadd(bayer_hadd(p[1][0], p[1][2]), bayer_hadd(p[0][1], p[2][1]));

    if (c == 1) {
        // Green: the pixels left and right have the color of the row's other pixel.
        int row_color = bayer_color(pixfmt, x + 1, y);
        rgb[1] = p[1][1];
        rgb[row_color] = xs;
        rgb[2 - row_color] = ys;
    } else {
        rgb[c] = p[1][1];
        rgb[1] = cross;
        rgb[2 - c] = diag;
    }
}

// The debayer output of pixel (x, y) in format pixfmt.
static int bayer_ref_pixel(pixformat_t bayer, const uint8_t *raw, int w, int h, int x, int y, pixformat_t pixfmt) {
    int rgb[3];
    bayer_ref_rgb(bayer, raw, w, h, x, y, bayer_raw_pixel, NULL, rgb);
    int gray = ((rgb[0] * 38) + (rgb[1] * 75) + (rgb[2] * 15)) >> 7;

    if (pixfmt == PIXFORMAT_RGB565) {
        return ((rgb[0] >> 3) << 11) | ((rgb[1] >> 2) << 5) | (rgb[2] >> 3);
    } else if (pixfmt == PIXFORMAT_GRAYSCALE) {
        return gray;
    } else {
        return gray >> 7;
    }
}

static int bayer_get_pixel(image_t *img, int x, int y) {
    if (img->pixfmt == PIXFORMAT_RGB565) {
        return IMAGE_GET_RGB565_PIXEL_FAST(IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y), x);
    } else if (img->pixfmt == PIXFORMAT_GRAYSCALE) {
        return IMAGE_GET_GRAYSCALE_PIXEL_FAST(IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y), x);
    } else {
        return IMAGE_GET_BINARY_PIXEL_FAST(IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y), x);
    }
}

static bool bayer_check(const char *name, pixformat_t pixfmt, int w, int h, int i, int got, int exp) {
    if (got != exp) {
        mp_printf(&mp_plat_print, "%s: %d %dx%d pixel %d: got %d expected %d\n",
                  name, pixfmt, w, h, i, got, exp);
        return false;
    }
    return true;
}

// Checks that the n bytes at p weren't written.
static bool bayer_check_guard(const char *name, pixformat_t pixfmt, int w, int h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != BAYER_FILL) {
            mp_printf(&mp_plat_print, "%s: %d %dx%d guard byte %d was written\n",
                      name, pixfmt, w, h, (int) (p + i - bayer_buf));
            return false;
        }
    }
    return true;
}

// The pattern of the image cropped at (x, y), then transposed, is the pattern shifted to (x, y) and
// transposed.
static mp_obj_t test_bayer_shift(void) {
    for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
        for (int x = 0; x < 4; x++) {
            for (int y = 0; y < 4; y++) {
                for (int t = 0; t < 2; t++) {
                    pixformat_t pixfmt = imlib_bayer_shift(bayer_patterns[p], x, y, t);

                    for (int i = 0; i < 4; i++) {
                        int ox = i & 1;
                        int oy = i >> 1;
                        int exp = bayer_color(bayer_patterns[p], x + (t ? oy : ox), y + (t ? ox : oy));
                        if (!bayer_check("bayer_shift", bayer_patterns[p], x, y, i, bayer_color(pixfmt, ox, oy), exp)) {
                            return mp_const_false;
                        }
                    }
                }
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_shift_obj, test_bayer_shift);

static bool bayer_debayer_image_run(pixformat_t bayer, int w, int h, pixformat_t pixfmt, int offset) {
    image_t dst = { .w = w, .h = h, .pixfmt = pixfmt, .data = bayer_buf + BAYER_GUARD };
    size_t dst_size = image_size(&dst);
    image_t src = { .w = w, .h = h, .pixfmt = bayer, .data = dst.data + dst_size + BAYER_GUARD + offset };

    memset(bayer_buf, BAYER_FILL, sizeof(bayer_buf));
    memcpy(src.data, bayer_raw, w * h);
    imlib_debayer_image(&dst, &src);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int exp = bayer_ref_pixel(bayer, bayer_raw, w, h, x, y, pixfmt);
            if (!bayer_check("debayer_image", bayer, w, h, (y * w) + x, bayer_get_pixel(&dst, x, y), exp)) {
                return false;
            }
        }
    }

    if (memcmp(src.data, bayer_raw, w * h)) {
        mp_printf(&mp_plat_print, "debayer_image: %d %dx%d the source was written\n", bayer, w, h);
        return false;
    }

    // Binary rows are whole words, the bits past the end of each row are padding.
    return bayer_check_guard("debayer_image", bayer, w, h, bayer_buf, BAYER_GUARD) &&
           bayer_check_guard("debayer_image", bayer, w, h, dst.data + dst_size, BAYER_GUARD + offset) &&
           bayer_check_guard("debayer_image", bayer, w, h, src.data + (w * h), BAYER_GUARD);
}

// Debayers every size of the sweep, from sources at every alignment.
static mp_obj_t test_bayer_debayer_image(void) {
    static const pixformat_t formats[] = { PIXFORMAT_RGB565, PIXFORMAT_GRAYSCALE, PIXFORMAT_BINARY };
    int w;
    int h;
    int run = 0;
    bayer_seed = 1;

    for (int s = 0; bayer_sweep(s, &w, &h); s++) {
        bayer_yield();
        bayer_fill(w, h, s % BAYER_FILLS);

        for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
            for (size_t f = 0; f < OMV_ARRAY_SIZE(formats); f++) {
                if (!bayer_debayer_image_run(bayer_patterns[p], w, h, formats[f], run++ % 4)) {
                    return mp_const_false;
                }
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_debayer_image_obj, test_bayer_debayer_image);

// Debayers spans of each row starting at every column, checking that the rest of the row isn't written.
static mp_obj_t test_bayer_debayer_line(void) {
    static const pixformat_t formats[] = { PIXFORMAT_RGB565, PIXFORMAT_GRAYSCALE, PIXFORMAT_BINARY };
    static const int widths[] = { 1, 2, 3, 5, 8, 9, 16, 17, 31, 33, 63, 64, 65, 67, 97, 129, 136 };
    static const int lengths[] = { 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 66, 129 };
    bayer_seed = 2;
    memset(bayer_raw + BAYER_MAX_N, BAYER_FILL, BAYER_MAX_W * 2);

    for (size_t s = 0; s < OMV_ARRAY_SIZE(widths); s++) {
        for (int h = 1; h <= 3; h++) {
            int w = widths[s];
            bayer_fill(w, h, (s + h) % BAYER_FILLS);

            for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
                pixformat_t bayer = bayer_patterns[p];
                image_t src = { .w = w, .h = h, .pixfmt = bayer, .data = bayer_raw };

                for (size_t f = 0; f < OMV_ARRAY_SIZE(formats); f++) {
                    image_t dst = { .w = w, .h = 1, .pixfmt = formats[f], .data = bayer_buf + BAYER_GUARD };
                    size_t row_size = image_size(&dst);
                    // The pixels of the row before the debayer.
                    image_t fill = { .w = w, .h = 1, .pixfmt = formats[f], .data = bayer_raw + BAYER_MAX_N };

                    for (int y = 0; y < h; y++) {
                        bayer_yield();

                        for (int x0 = 0; x0 < w; x0++) {
                            for (size_t l = 0; l <= OMV_ARRAY_SIZE(lengths); l++) {
                                // The last span is the rest of the row.
                                int x1 = (l < OMV_ARRAY_SIZE(lengths)) ? (x0 + lengths[l]) : w;
                                if (x1 > w) {
                                    continue;
                                }

                                memset(bayer_buf, BAYER_FILL, row_size + (BAYER_GUARD * 2));
                                imlib_debayer_line(x0, x1, y, dst.data, formats[f], &src);

                                for (int x = 0; x < w; x++) {
                                    int got = bayer_get_pixel(&dst, x, 0);
                                    int exp;

                                    if (x >= x0 && x < x1) {
                                        exp = bayer_ref_pixel(bayer, bayer_raw, w, h, x, y, formats[f]);
                                    } else {
                                        exp = bayer_get_pixel(&fill, x, 0);
                                    }

                                    if (!bayer_check("debayer_line", bayer, w, h, (y * w) + x, got, exp)) {
                                        mp_printf(&mp_plat_print, "span %d to %d\n", x0, x1);
                                        return mp_const_false;
                                    }
                                }

                                if (!bayer_check_guard("debayer_line", bayer, w, h, bayer_buf, BAYER_GUARD) ||
                                    !bayer_check_guard("debayer_line", bayer, w, h, dst.data + row_size, BAYER_GUARD)) {
                                    return mp_const_false;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_debayer_line_obj, test_bayer_debayer_line);

// Converts the roi, checking the block against the reference and that the rest of it isn't written.
static bool bayer_ycbcr_run(image_t *src, const uint8_t *raw, int bx, int by, int bw, int bh) {
    int w = src->w;
    int h = src->h;
    pixformat_t pixfmt = src->pixfmt;
    rectangle_t roi = { bx, by, bw, bh };

    memset(bayer_y0, BAYER_FILL, sizeof(bayer_y0));
    memset(bayer_cb, BAYER_FILL, sizeof(bayer_cb));
    memset(bayer_cr, BAYER_FILL, sizeof(bayer_cr));
    imlib_debayer_ycbcr(src, &roi, bayer_y0, bayer_cb, bayer_cr);

    for (int y = 0; y < JPEG_MCU_H; y++) {
        for (int x = 0; x < JPEG_MCU_W; x++) {
            int i = (y * JPEG_MCU_W) + x;
            int yy = BAYER_FILL;
            int cb = BAYER_FILL;
            int cr = BAYER_FILL;

            if (x < bw && y < bh) {
                int rgb[3];
                bayer_ref_rgb(pixfmt, raw, w, h, bx + x, by + y, bayer_raw_pixel, NULL, rgb);
                yy = ((rgb[0] * 38) + (rgb[1] * 75) + (rgb[2] * 15)) >> 7;
                cb = ((rgb[2] * 64) - ((rgb[0] * 21) + (rgb[1] * 43))) >> 7;
                cr = ((rgb[0] * 64) - ((rgb[1] * 54) + (rgb[2] * 10))) >> 7;
                #if (OMV_JPEG_CODEC_ENABLE == 0)
                yy ^= 0x80;
                #else
                cb ^= 0x80;
                cr ^= 0x80;
                #endif
            }

            int pix = ((by + y) * w) + bx + x;
            if (!bayer_check("ycbcr_y", pixfmt, w, h, pix, (uint8_t) bayer_y0[i], yy & 0xFF) ||
                !bayer_check("ycbcr_cb", pixfmt, w, h, pix, (uint8_t) bayer_cb[i], cb & 0xFF) ||
                !bayer_check("ycbcr_cr", pixfmt, w, h, pix, (uint8_t) bayer_cr[i], cr & 0xFF)) {
                mp_printf(&mp_plat_print, "roi %d %d %d %d\n", bx, by, bw, bh);
                return false;
            }
        }
    }

    return true;
}

// Converts the image in 8x8 blocks in the order of the JPEG encoder, without and with 4:2:0 subsampling.
static bool bayer_ycbcr_image(image_t *src, const uint8_t *raw) {
    for (int order = 0; order < 2; order++) {
        int mcu = order ? 16 : 8;

        for (int y0 = 0; y0 < src->h; y0 += mcu) {
            for (int x0 = 0; x0 < src->w; x0 += mcu) {
                for (int b = 0; b < (order ? 4 : 1); b++) {
                    int bx = x0 + ((b & 1) * 8);
                    int by = y0 + ((b >> 1) * 8);
                    if (bx >= src->w || by >= src->h) {
                        continue;
                    }

                    if (!bayer_ycbcr_run(src, raw, bx, by, IM_MIN(8, src->w - bx), IM_MIN(8, src->h - by))) {
                        return false;
                    }
                }
            }
        }
    }

    return true;
}

static mp_obj_t test_bayer_debayer_ycbcr(void) {
    bayer_seed = 4;

    for (size_t s = 0; s < OMV_ARRAY_SIZE(bayer_sizes); s++) {
        int w = bayer_sizes[s][0];
        int h = bayer_sizes[s][1];
        bayer_fill(w, h, s % BAYER_FILLS);

        for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
            image_t src = { .w = w, .h = h, .pixfmt = bayer_patterns[p], .data = bayer_raw };
            if (!bayer_ycbcr_image(&src, bayer_raw)) {
                return mp_const_false;
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_debayer_ycbcr_obj, test_bayer_debayer_ycbcr);

// Converts random rois of up to 8x8 pixels in random order, which reuses and replaces the kept blocks and
// converts the rois that cross blocks without them.
static mp_obj_t test_bayer_debayer_ycbcr_roi(void) {
    bayer_seed = 5;

    for (size_t s = 0; s < OMV_ARRAY_SIZE(bayer_sizes); s++) {
        int w = bayer_sizes[s][0];
        int h = bayer_sizes[s][1];
        bayer_fill(w, h, s % BAYER_FILLS);

        for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
            image_t src = { .w = w, .h = h, .pixfmt = bayer_patterns[p], .data = bayer_raw };

            // Each image starts with the first block, like the encoders.
            if (!bayer_ycbcr_run(&src, bayer_raw, 0, 0, IM_MIN(8, w), IM_MIN(8, h))) {
                return mp_const_false;
            }

            for (int i = 0; i < 64; i++) {
                int bx = bayer_rand() % w;
                int by = bayer_rand() % h;
                int bw = (bayer_rand() % IM_MIN(8, w - bx)) + 1;
                int bh = (bayer_rand() % IM_MIN(8, h - by)) + 1;

                if (!bayer_ycbcr_run(&src, bayer_raw, bx, by, bw, bh)) {
                    return mp_const_false;
                }
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_debayer_ycbcr_roi_obj, test_bayer_debayer_ycbcr_roi);

// Empty regions don't write anything.
static mp_obj_t test_bayer_debayer_empty(void) {
    image_t src = { .w = 8, .h = 8, .pixfmt = PIXFORMAT_BAYER_RGGB, .data = bayer_raw };
    bayer_fill(8, 8, 1);
    memset(bayer_buf, BAYER_FILL, sizeof(bayer_buf));

    imlib_debayer_line(4, 4, 0, bayer_buf, PIXFORMAT_RGB565, &src);
    imlib_debayer_line(5, 3, 0, bayer_buf, PIXFORMAT_RGB565, &src);

    for (int i = 0; i < 2; i++) {
        image_t empty = { .w = i ? 8 : 0, .h = i ? 0 : 8, .pixfmt = PIXFORMAT_BAYER_RGGB, .data = bayer_raw };
        image_t dst = { .w = empty.w, .h = empty.h, .pixfmt = PIXFORMAT_RGB565, .data = bayer_buf };
        imlib_debayer_image(&dst, &empty);
    }

    rectangle_t rois[] = { { 0, 0, 0, 8 }, { 0, 0, 8, 0 } };
    for (size_t i = 0; i < OMV_ARRAY_SIZE(rois); i++) {
        memset(bayer_y0, BAYER_FILL, sizeof(bayer_y0));
        imlib_debayer_ycbcr(&src, &rois[i], bayer_y0, bayer_cb, bayer_cr);
        if (bayer_y0[0] != (int8_t) BAYER_FILL) {
            return mp_const_false;
        }
    }

    return bayer_check_guard("debayer_empty", src.pixfmt, 0, 0, bayer_buf, sizeof(bayer_buf)) ?
           mp_const_true : mp_const_false;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_debayer_empty_obj, test_bayer_debayer_empty);

static int bayer_sat16(int v) {
    return IM_CLAMP(v, -32768, 32767);
}

// Saturating rounding doubling multiply returning the high half, (2ab + 2^15) >> 16 == (ab + 2^14) >> 15.
static int bayer_rdmulh(int a, int b) {
    return bayer_sat16(((a * b) + 0x4000) >> 15);
}

static int bayer_rdmlah(int acc, int a, int b) {
    return bayer_sat16(acc + (((a * b) + 0x4000) >> 15));
}

static int bayer_qshlu(int v, int n) {
    return IM_CLAMP(v * (1 << n), 0, 0xFFFF);
}

// Raw pixel after the black level and the clamp.
static int bayer_isp_pixel(const uint8_t *raw, int w, int h, int x, int y, void *arg) {
    bayer_isp_ref_t *ref = arg;
    int mx = bayer_mirror(x, w);
    int my = bayer_mirror(y, h);
    int c = bayer_color(ref->pixfmt, mx, my);
    int v = IM_MAX(raw[(my * w) + mx] - ref->level[c], 0);
    return IM_MIN(v, ref->clamp[c]);
}

static void bayer_isp_ref_init(const imlib_isp_t *isp, pixformat_t pixfmt, bool color, bayer_isp_ref_t *ref) {
    static const float luma[3] = { 0.299f, 0.587f, 0.114f };
    ref->pixfmt = pixfmt;
    ref->gamma_gain = isp->gamma_gain;
    ref->gamma = isp->gamma;

    for (int c = 0; c < 3; c++) {
        ref->clamp[c] = (isp->gains[c] > 1.0f) ? IM_CLAMP(fast_floorf(255.0f / isp->gains[c]), 0, 255) : 255;
        ref->level[c] = IM_CLAMP(fast_roundf(isp->black_level[c]), 0, 255);
    }

    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float k = (color ? isp->ccm[r][c] : (r == c)) * isp->gains[c];
            k = IM_CLAMP(k, -32767.0f / 2048.0f, 32767.0f / 2048.0f);
            ref->k[r][c] = IM_CLAMP(fast_roundf(k * 2048.0f), -32768, 32767);
        }

        ref->o[r] = color ? IM_CLAMP(fast_roundf(isp->offsets[r] * 8.0f), -32768, 32767) : 0;
    }

    for (int c = 0; c < 3; c++) {
        float a = 0.0f;
        for (int r = 0; r < 3; r++) {
            a += luma[r] * ref->k[r][c] / 2048.0f;
        }
        ref->a[c] = IM_CLAMP(fast_roundf(a * 256.0f), -32768, 32767);
    }

    // The green pixels are corrected by the Q11 row sums of the matrix times the green gain, and the chroma by
    // the Q13 red and blue columns.
    for (int r = 0; r < 3; r++) {
        float m[3];
        for (int c = 0; c < 3; c++) {
            m[c] = color ? isp->ccm[r][c] : (r == c);
        }

        float kg = IM_CLAMP((m[0] + m[1] + m[2]) * isp->gains[1], -32767.0f / 2048.0f, 32767.0f / 2048.0f);
        ref->kg[r] = IM_CLAMP(fast_roundf(kg * 2048.0f), -32768, 32767);

        for (int i = 0; i < 2; i++) {
            float kd = IM_CLAMP(m[i * 2], -32767.0f / 8192.0f, 32767.0f / 8192.0f);
            ref->kd[r][i] = IM_CLAMP(fast_roundf(kd * 8192.0f), -32768, 32767);
        }
    }

    for (int c = 0; c < 3; c++) {
        ref->g[c] = IM_CLAMP(fast_roundf(IM_MAX(isp->gains[c], 0.0f) * 4096.0f), -32768, 32767);
    }
}

// The Q4 white balanced X, Y and green pixels of quad (i, j), clamped to the quads of the image. The row of the
// pair with red or blue (X) at the even columns is the top row, which has green at the odd columns, and the other
// color (Y) is at the odd columns of the bottom row.
static void bayer_isp_ref_quad_pixels(const bayer_isp_ref_t *ref, const uint8_t *raw, int w, int h, int i, int j,
                                      int out[3]) {
    i = IM_CLAMP(i, 0, ((w + 1) / 2) - 1);
    j = IM_CLAMP(j, 0, ((h + 1) / 2) - 1);
    int t = bayer_color(ref->pixfmt, 0, 0) == 1;
    int x = i * 2;
    int ty = (j * 2) + t;
    int by = (j * 2) + 1 - t;
    int px = bayer_isp_pixel(raw, w, h, x, ty, (void *) ref);
    int py = bayer_isp_pixel(raw, w, h, x + 1, by, (void *) ref);
    int pg = bayer_isp_pixel(raw, w, h, x + 1, ty, (void *) ref) + bayer_isp_pixel(raw, w, h, x, by, (void *) ref);
    out[0] = bayer_rdmulh(px << 7, ref->g[bayer_color(ref->pixfmt, 0, t)]);
    out[1] = bayer_rdmulh(py << 7, ref->g[bayer_color(ref->pixfmt, 1, 1 - t)]);
    out[2] = bayer_rdmulh(pg << 6, ref->g[1]);
}

// The X (c = 0) or Y (c = 1) pixels of quad (i, j) interpolated down to the quad center, 3/4 of the pixel and 1/4
// of the pixel in the pair below for X and above for Y.
static int bayer_isp_ref_quad_down(const bayer_isp_ref_t *ref, const uint8_t *raw, int w, int h, int i, int j, int c) {
    int p[3];
    int n[3];
    i = IM_CLAMP(i, 0, ((w + 1) / 2) - 1);
    bayer_isp_ref_quad_pixels(ref, raw, w, h, i, j, p);
    bayer_isp_ref_quad_pixels(ref, raw, w, h, i, c ? IM_MAX(j - 1, 0) : IM_MIN(j + 1, ((h + 1) / 2) - 1), n);
    return bayer_hadd(bayer_hadd(p[c], n[c]), p[c]);
}

// The Q4 red and blue chroma of quad (i, j), clamped to the quads of the image. The X and Y pixels are
// interpolated to the quad center, down then across (X from the right, Y from the left), less the green pixels.
static void bayer_isp_ref_quad(const bayer_isp_ref_t *ref, const uint8_t *raw, int w, int h, int i, int j,
                               int chroma[2]) {
    int quads = (w + 1) / 2;
    i = IM_CLAMP(i, 0, quads - 1);
    j = IM_CLAMP(j, 0, ((h + 1) / 2) - 1);
    int t = bayer_color(ref->pixfmt, 0, 0) == 1;
    int cx = bayer_color(ref->pixfmt, 0, t);
    int p[3];
    bayer_isp_ref_quad_pixels(ref, raw, w, h, i, j, p);

    int x = bayer_isp_ref_quad_down(ref, raw, w, h, i, j, 0);
    int xn = bayer_isp_ref_quad_down(ref, raw, w, h, IM_MIN(i + 1, quads - 1), j, 0);
    int y = bayer_isp_ref_quad_down(ref, raw, w, h, i, j, 1);
    int yp = bayer_isp_ref_quad_down(ref, raw, w, h, IM_MAX(i - 1, 0), j, 1);
    int dx = bayer_hadd(bayer_hadd(x, xn), x) - p[2];
    int dy = bayer_hadd(bayer_hadd(y, yp), y) - p[2];
    chroma[cx / 2] = dx;
    chroma[1 - (cx / 2)] = dy;
}

// The quad chroma filtered across the quads.
static void bayer_isp_ref_quad_h(const bayer_isp_ref_t *ref, const uint8_t *raw, int w, int h, int i, int j,
                                 int chroma[2]) {
    int l[2];
    int c[2];
    int r[2];
    int quads = (w + 1) / 2;
    bayer_isp_ref_quad(ref, raw, w, h, IM_MAX(i - 1, 0), j, l);
    bayer_isp_ref_quad(ref, raw, w, h, i, j, c);
    bayer_isp_ref_quad(ref, raw, w, h, IM_MIN(i + 1, quads - 1), j, r);

    for (int k = 0; k < 2; k++) {
        chroma[k] = bayer_hadd(bayer_hadd(l[k], r[k]), c[k]);
    }
}

// The Q5 chroma of pixel (x, y), its quad's chroma filtered across and down the quads.
static void bayer_isp_ref_chroma(const bayer_isp_ref_t *ref, const uint8_t *raw, int w, int h, int x, int y,
                                 int chroma[2]) {
    int u[2];
    int c[2];
    int d[2];
    int pairs = (h + 1) / 2;
    int j = y / 2;
    bayer_isp_ref_quad_h(ref, raw, w, h, x / 2, IM_MAX(j - 1, 0), u);
    bayer_isp_ref_quad_h(ref, raw, w, h, x / 2, j, c);
    bayer_isp_ref_quad_h(ref, raw, w, h, x / 2, IM_MIN(j + 1, pairs - 1), d);

    for (int k = 0; k < 2; k++) {
        chroma[k] = bayer_hadd(u[k], d[k]) + c[k];
    }
}

// The ISP output of pixel (x, y), rgb565 or grayscale.
static int bayer_isp_ref_pixel(const bayer_isp_ref_t *ref, const uint8_t *raw, int w, int h, int x, int y,
                               bool color) {
    int rgb[3];
    bayer_ref_rgb(ref->pixfmt, raw, w, h, x, y, bayer_isp_pixel, (void *) ref, rgb);

    int xr = rgb[0] << 7;
    int xg = rgb[1] << 7;
    int xb = rgb[2] << 7;
    int lum = bayer_rdmlah(bayer_rdmlah(bayer_rdmulh(xr, ref->a[0]), xg, ref->a[1]), xb, ref->a[2]);
    int index = bayer_qshlu(lum, 8) >> 8;

    if (!color) {
        return ref->gamma[index];
    }

    // The corrected pixels and their offsets are Q3, scaled by the Q12 gamma gain of their luminance and saturated
    // to 8 bits. The chroma is corrected first, then the green pixel.
    int chroma[2];
    bayer_isp_ref_chroma(ref, raw, w, h, x, y, chroma);

    int v[3];
    for (int r = 0; r < 3; r++) {
        v[r] = bayer_rdmlah(ref->o[r], chroma[0], ref->kd[r][0]);
        v[r] = bayer_rdmlah(v[r], chroma[1], ref->kd[r][1]);
        v[r] = bayer_rdmlah(v[r], xg, ref->kg[r]);
    }

    int luma = bayer_rdmlah(bayer_rdmlah(bayer_rdmulh(v[0], 9798), v[1], 19235), v[2], 3735);
    int gain = ref->gamma_gain[bayer_qshlu(luma, 5) >> 8];

    int out[3];
    for (int r = 0; r < 3; r++) {
        out[r] = bayer_qshlu(bayer_rdmulh(v[r], gain), 8) >> 8;
    }

    return ((out[0] >> 3) << 11) | ((out[1] >> 2) << 5) | (out[2] >> 3);
}

// The stats of the row pairs the ISP samples, of the quads of whole blocks.
static bool bayer_isp_check_stats(const imlib_isp_t *isp, pixformat_t pixfmt, const uint8_t *raw, int w, int h,
                                  const imlib_isp_stats_t *stats) {
    uint32_t sum[3] = { 0, 0, 0 };
    uint32_t all[3] = { 0, 0, 0 };
    uint32_t usable = 0;
    uint32_t total = 0;
    int quads_w = (w / BAYER_BLOCK) * (BAYER_BLOCK / 2);
    int step = IM_MAX(((w / 2) * (h / 2)) / IMLIB_ISP_STATS_QUADS, 1);

    for (int y = 0; (y + 1) < h; y += 2) {
        if ((y / 2) % step) {
            continue;
        }

        for (int x = 0; x < quads_w * 2; x += 2) {
            int q[4] = {
                raw[(y * w) + x], raw[(y * w) + x + 1],
                raw[((y + 1) * w) + x], raw[((y + 1) * w) + x + 1]
            };
            int min = IM_MIN(IM_MIN(q[0], q[1]), IM_MIN(q[2], q[3]));
            int max = IM_MAX(IM_MAX(q[0], q[1]), IM_MAX(q[2], q[3]));
            bool ok = (max < isp->stats_clip) && (min >= isp->stats_dark);

            for (int i = 0; i < 4; i++) {
                int c = bayer_color(pixfmt, x + (i & 1), y + (i >> 1));
                all[c] += q[i];
                sum[c] += ok ? q[i] : 0;
            }

            usable += ok;
            total += 1;
        }
    }

    for (int c = 0; c < 3; c++) {
        if (!bayer_check("isp_stats_sum", pixfmt, w, h, c, stats->sum[c], sum[c]) ||
            !bayer_check("isp_stats_all", pixfmt, w, h, c, stats->all[c], all[c])) {
            return false;
        }
    }

    return bayer_check("isp_stats_usable", pixfmt, w, h, 0, stats->usable, usable) &&
           bayer_check("isp_stats_total", pixfmt, w, h, 0, stats->total, total);
}

// Checks that the buffer is unwritten outside of [p, p + n).
static bool bayer_check_outside(const char *name, pixformat_t pixfmt, int w, int h, const uint8_t *p, size_t n) {
    const uint8_t *end = bayer_buf + sizeof(bayer_buf);
    return bayer_check_guard(name, pixfmt, w, h, bayer_buf, p - bayer_buf) &&
           bayer_check_guard(name, pixfmt, w, h, p + n, end - (p + n));
}

// Returns the ISP with the settings and the gamma.
static const imlib_isp_t *bayer_isp_set(const imlib_isp_t *settings, float brightness, float contrast, float gamma) {
    bayer_isp = *settings;
    imlib_isp_update_gamma(&bayer_isp, brightness, contrast, gamma);
    return &bayer_isp;
}

// Runs the ISP on bayer_raw. In place the raw pixels are the second half of the rgb565 pixels or the
// grayscale pixels, else the source follows the destination. Offset misaligns the buffers.
static bool bayer_isp_run(const imlib_isp_t *isp, pixformat_t pixfmt, int w, int h, bool color, bool in_place,
                          int offset, bool with_stats) {
    bayer_isp_ref_t ref;
    bayer_isp_ref_init(isp, pixfmt, color, &ref);

    // The rgb565 pixels must be halfword aligned.
    uint8_t *base = bayer_buf + BAYER_GUARD + (color ? (offset & ~1) : offset);
    size_t dst_size = w * h * (color ? 2 : 1);
    uint8_t *src_data = in_place ? (base + (color ? (w * h) : 0)) : (base + dst_size + BAYER_GUARD + offset);

    memset(bayer_buf, BAYER_FILL, sizeof(bayer_buf));
    memcpy(src_data, bayer_raw, w * h);

    image_t src = { .w = w, .h = h, .pixfmt = pixfmt, .data = src_data };
    image_t dst = { .w = w, .h = h, .pixfmt = color ? PIXFORMAT_RGB565 : PIXFORMAT_GRAYSCALE, .data = base };
    imlib_isp_stats_t stats;
    imlib_debayer_image_isp(&dst, &src, isp, with_stats ? &stats : NULL);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int i = (y * w) + x;
            int got = color ? ((uint16_t *) base)[i] : base[i];
            int exp = bayer_isp_ref_pixel(&ref, bayer_raw, w, h, x, y, color);
            if (!bayer_check(color ? "isp_rgb565" : "isp_grayscale", pixfmt, w, h, i, got, exp)) {
                return false;
            }
        }
    }

    if (in_place) {
        if (!bayer_check_outside("isp", pixfmt, w, h, base, dst_size)) {
            return false;
        }
    } else {
        if (memcmp(src_data, bayer_raw, w * h)) {
            mp_printf(&mp_plat_print, "isp: %d %dx%d the source was written\n", pixfmt, w, h);
            return false;
        }

        if (!bayer_check_guard("isp", pixfmt, w, h, bayer_buf, base - bayer_buf) ||
            !bayer_check_guard("isp", pixfmt, w, h, base + dst_size, src_data - (base + dst_size)) ||
            !bayer_check_guard("isp", pixfmt, w, h, src_data + (w * h), BAYER_GUARD)) {
            return false;
        }
    }

    return !with_stats || bayer_isp_check_stats(isp, pixfmt, bayer_raw, w, h, &stats);
}

// Runs the ISP on every size of the sweep, in place and not, from buffers at every alignment.
static mp_obj_t test_bayer_isp(void) {
    int w;
    int h;
    int run = 0;

    const imlib_isp_t *isp = bayer_isp_set(&bayer_isp_default, 0.0f, 1.0f, 2.2f);
    bayer_seed = 3;

    for (int s = 0; bayer_sweep(s, &w, &h); s++) {
        bayer_yield();
        bayer_fill(w, h, s % BAYER_FILLS);

        for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
            for (int mode = 0; mode < 4; mode++) {
                if (!bayer_isp_run(isp, bayer_patterns[p], w, h, mode & 1, mode & 2,
                                   run++ % 4, true)) {
                    return mp_const_false;
                }
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_isp_obj, test_bayer_isp);

// Runs the ISP with settings at the limits of each stage: black levels that remove everything, gains that
// clamp the pixels, color correction coefficients and offsets that saturate, with gamma tables that saturate the
// gains, the luminance and the output, and with stats levels that leave out every quad or none.
static mp_obj_t test_bayer_isp_settings(void) {
    static const imlib_isp_t isps[] = {
        {
            .gains = { 1.0f, 1.0f, 1.0f },
            .ccm = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } },
            .black_level = { 0.0f, 0.0f, 0.0f },
            .stats_clip = 255,
            .stats_dark = 0,
        },
        {
            .gains = { 4.0f, 4.0f, 4.0f },
            .ccm = { { 8.0f, -4.0f, -3.0f }, { -5.0f, 9.0f, -3.0f }, { -2.0f, -6.0f, 9.0f } },
            .offsets = { 4000.0f, -4000.0f, 255.0f },
            .black_level = { 16.0f, 16.0f, 16.0f },
            .stats_clip = 128,
            .stats_dark = 17,
        },
        {
            .gains = { 0.03125f, 0.0f, 0.9f },
            .ccm = { { 0.5f, 0.5f, 0.0f }, { -1.0f, 2.0f, -1.0f }, { 0.0f, -2.0f, 3.0f } },
            .offsets = { -512.0f, 511.0f, -255.0f },
            .black_level = { -5.0f, 3.0f, 300.0f },
            .stats_clip = 0,
            .stats_dark = 0,
        },
        {
            .gains = { 2.0f, 1.0f, 2.0f },
            .ccm = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } },
            .black_level = { 254.6f, 254.6f, 254.6f },
            .stats_clip = 255,
            .stats_dark = 255,
        },
        {
            .gains = { 1.0001f, 2.5f, 3.99f },
            .ccm = { { -1.0f, 0.0f, 2.0f }, { 0.0f, -1.0f, 2.0f }, { 2.0f, 0.0f, -1.0f } },
            .offsets = { 0.06f, -0.07f, 12.94f },
            .black_level = { 100.4f, 99.6f, 0.5f },
            .stats_clip = 246,
            .stats_dark = 1,
        },
        {
            .gains = { 1.5f, 0.75f, 1.25f },
            .ccm = { { 16.0f, -16.0f, 0.0f }, { 0.0f, 16.0f, -16.0f }, { -16.0f, 0.0f, 16.0f } },
            .black_level = { 1.5f, 1.5f, 1.5f },
            .stats_clip = 1,
            .stats_dark = 0,
        },
    };
    // brightness, contrast, gamma
    static const float gammas[][3] = {
        { 0.0f, 1.0f, 1.0f }, { 1.0f, 2.0f, 0.4f }, { -1.0f, 0.0f, 1.0f }, { 0.3f, 1.5f, 3.0f },
        { 0.0f, 1.0f, 2.2f }, { -0.2f, 1.0f, 2.2f },
    };
    int run = 0;
    bayer_seed = 7;

    for (size_t c = 0; c < OMV_ARRAY_SIZE(isps); c++) {
        const imlib_isp_t *isp = bayer_isp_set(&isps[c], gammas[c][0], gammas[c][1], gammas[c][2]);

        for (size_t s = 0; s < OMV_ARRAY_SIZE(bayer_sizes); s++) {
            int w = bayer_sizes[s][0];
            int h = bayer_sizes[s][1];
            bayer_yield();
            bayer_fill(w, h, (c + s) % BAYER_FILLS);

            for (size_t p = 0; p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
                for (int mode = 0; mode < 4; mode++) {
                    if (!bayer_isp_run(isp, bayer_patterns[p], w, h, mode & 1, mode & 2, run % 4, run & 4)) {
                        return mp_const_false;
                    }
                    run++;
                }
            }
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_isp_settings_obj, test_bayer_isp_settings);

// Images with more than twice IMLIB_ISP_STATS_QUADS quads sample every other row pair, with aligned rows and
// with rows that alternate between word aligned and not.
static mp_obj_t test_bayer_isp_stats_step(void) {
    static const int widths[] = { 1040, 1042 };
    int h = 520;
    bool ok = true;

    const imlib_isp_t *isp = bayer_isp_set(&bayer_isp_default, 0.0f, 1.0f, 2.2f);
    bayer_seed = 8;

    for (size_t s = 0; ok && s < OMV_ARRAY_SIZE(widths); s++) {
        int w = widths[s];
        uint8_t *raw = uma_malloc(w * h, UMA_MAYBE);
        uint8_t *buf = uma_malloc(w * h, UMA_MAYBE);

        if (!raw || !buf) {
            uma_free(raw);
            uma_free(buf);
            return MP_OBJ_NEW_QSTR(MP_QSTR_skip);
        }

        bayer_fill_raw(raw, w, w * h, 0);
        memcpy(buf, raw, w * h);

        for (size_t p = 0; ok && p < OMV_ARRAY_SIZE(bayer_patterns); p++) {
            bayer_isp_ref_t ref;
            bayer_isp_ref_init(isp, bayer_patterns[p], false, &ref);

            image_t src = { .w = w, .h = h, .pixfmt = bayer_patterns[p], .data = raw };
            image_t dst = { .w = w, .h = h, .pixfmt = PIXFORMAT_GRAYSCALE, .data = buf };
            imlib_isp_stats_t stats;
            imlib_debayer_image_isp(&dst, &src, isp, &stats);
            ok = bayer_isp_check_stats(isp, bayer_patterns[p], raw, w, h, &stats);

            for (int y = 0; ok && y < h; y++) {
                bayer_yield();

                for (int x = 0; ok && x < w; x++) {
                    int exp = bayer_isp_ref_pixel(&ref, raw, w, h, x, y, false);
                    ok = bayer_check("isp_stats_step", bayer_patterns[p], w, h, (y * w) + x, buf[(y * w) + x], exp);
                }
            }
        }

        uma_free(buf);
        uma_free(raw);
    }

    return ok ? mp_const_true : mp_const_false;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_isp_stats_step_obj, test_bayer_isp_stats_step);

// Empty images don't write anything and have empty stats.
static mp_obj_t test_bayer_isp_empty(void) {
    const imlib_isp_t *isp = bayer_isp_set(&bayer_isp_default, 0.0f, 1.0f, 2.2f);

    for (int i = 0; i < 2; i++) {
        image_t src = { .w = i ? 8 : 0, .h = i ? 0 : 8, .pixfmt = PIXFORMAT_BAYER_RGGB, .data = bayer_raw };
        image_t dst = { .w = src.w, .h = src.h, .pixfmt = PIXFORMAT_RGB565, .data = bayer_buf };
        imlib_isp_stats_t stats;

        memset(bayer_buf, BAYER_FILL, sizeof(bayer_buf));
        memset(&stats, BAYER_FILL, sizeof(stats));
        imlib_debayer_image_isp(&dst, &src, isp, &stats);

        if (!bayer_check_guard("isp_empty", src.pixfmt, src.w, src.h, bayer_buf, sizeof(bayer_buf)) ||
            !bayer_check("isp_empty_total", src.pixfmt, src.w, src.h, 0, stats.total, 0) ||
            !bayer_check("isp_empty_usable", src.pixfmt, src.w, src.h, 0, stats.usable, 0) ||
            !bayer_check("isp_empty_all", src.pixfmt, src.w, src.h, 0, stats.all[1], 0)) {
            return mp_const_false;
        }
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(test_bayer_isp_empty_obj, test_bayer_isp_empty);

static const mp_rom_map_elem_t unittest_bayer_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_unittest_bayer) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_shift), MP_ROM_PTR(&test_bayer_shift_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_debayer_image), MP_ROM_PTR(&test_bayer_debayer_image_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_debayer_line), MP_ROM_PTR(&test_bayer_debayer_line_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_debayer_ycbcr), MP_ROM_PTR(&test_bayer_debayer_ycbcr_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_debayer_ycbcr_roi), MP_ROM_PTR(&test_bayer_debayer_ycbcr_roi_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_debayer_empty), MP_ROM_PTR(&test_bayer_debayer_empty_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_isp), MP_ROM_PTR(&test_bayer_isp_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_isp_settings), MP_ROM_PTR(&test_bayer_isp_settings_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_isp_stats_step), MP_ROM_PTR(&test_bayer_isp_stats_step_obj) },
    { MP_ROM_QSTR(MP_QSTR_test_bayer_isp_empty), MP_ROM_PTR(&test_bayer_isp_empty_obj) },
};

static MP_DEFINE_CONST_DICT(unittest_bayer_module_globals, unittest_bayer_module_globals_table);

const mp_obj_module_t unittest_bayer_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *) &unittest_bayer_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_unittest_bayer, unittest_bayer_module);

#endif // MICROPY_PY_UNITTEST
