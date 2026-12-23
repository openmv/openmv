/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2013-2024 OpenMV, LLC.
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
 * Debayering Functions
 *
 * Each output row is debayered in two passes over line buffers:
 *
 * 1. The three raw rows around it are copied into padded lines, with the edge pixels mirrored, so the
 *    row kernels never see the image edges. The lines are deinterleaved into even and odd columns with
 *    VLD2 and bilinearly interpolated in 8-bit lanes into R, G and B planes in pixel order.
 * 2. The planes are converted into the target pixel format.
 *
 * Row pairs share the same two row kernels for all Bayer patterns: a row that starts with the red or blue
 * pixel (X G) and a row that starts with the green pixel (G X). The patterns only differ in which row
 * comes first and which plane the X and Y (the other of red or blue) pixels are written to.
 */
#include <math.h>
#include "imlib.h"
#include "simd.h"
#include "umalloc.h"

// Pixels debayered per row kernel iteration.
#define VDEBAYER_BLOCK          ((UINT8_VECTOR_SIZE) * 2)

// Line padding on each side, which keeps the pixels at x = 0 vector aligned.
#define VDEBAYER_LINE_PAD       (UINT8_VECTOR_SIZE)

// Rows the line ring holds: the row above, the row and the row below.
#define VDEBAYER_LINES          (3)

// Rows the line ring of the ISP holds for rgb565, which also reads 5 rows ahead for the chroma.
#define VDEBAYER_LINES_MAX      (7)

// The row kernels and the ISP kernels are inlined into each caller, so the conditions passed to them are folded.
#define VDEBAYER_INLINE         static inline __attribute__((always_inline))

// Buffer size of the debayer of up to n pixels per row.
#define VDEBAYER_LINE_SIZE(n)   (VDEBAYER_LINE_PAD + (n) + VDEBAYER_BLOCK + VDEBAYER_LINE_PAD)
#define VDEBAYER_BUF_SIZE(n, lines) ((VDEBAYER_LINE_SIZE(n) * (lines) * 2) + (((n) + VDEBAYER_BLOCK) * 3))

// Small regions, like the JPEG MCUs, are debayered with a buffer on the stack.
#define VDEBAYER_STACK_PIXELS   (VDEBAYER_BLOCK * 2)
#define VDEBAYER_STACK_SIZE     (VDEBAYER_BUF_SIZE(VDEBAYER_STACK_PIXELS, VDEBAYER_LINES))

// The row kernels read the line from x - 1 to x + n + 2.
#define VDEBAYER_LINE_START     (-1)
#define VDEBAYER_LINE_END(n)    ((n) + 3)

// Fixed point formats of the ISP: the planes are widened to Q7 and the color correction matrix (which
// includes the white balance gains) is Q11, so the corrected pixels and their offsets are Q3. The grayscale
// luminance weights are Q8, so its luminance is Q0. The gamma gains are Q12, so the rgb565 pixels scaled by
// them are Q0.
//
// For rgb565 the chroma is Q4 (the Q7 pixels times the Q12 white balance gains) until it's filtered down,
// which makes it Q5, and the color correction matrix columns it's scaled by are Q13, so it's Q3 too.
#define VISP_X_SHIFT            (7)
#define VISP_K_ONE              (2048.0f)
#define VISP_A_ONE              (256.0f)
#define VISP_O_ONE              (8.0f)
#define VISP_K_MAX              (32767.0f / VISP_K_ONE)
#define VISP_G_ONE              (4096.0f)
#define VISP_D_ONE              (8192.0f)
#define VISP_D_MAX              (32767.0f / VISP_D_ONE)
#define VISP_GAMMA_ONE          (4096.0f)

// Q15 luminance weights of the color corrected pixels, which pick their gamma gain.
#define VISP_LUMA_R             (9798)
#define VISP_LUMA_G             (19235)
#define VISP_LUMA_B             (3735)

// The R, G and B planes of a row. Each block of VDEBAYER_BLOCK pixels of a plane is stride bytes after
// the previous one, so the planes are either separate (stride == VDEBAYER_BLOCK) or block interleaved
// (stride == VDEBAYER_BLOCK * 3) which lets the ISP kernel reach all three from one pointer.
typedef struct vdebayer_planes {
    uint8_t *p[3];
    size_t stride;
} vdebayer_planes_t;

typedef struct vdebayer_buf {
    uint8_t *lines[VDEBAYER_LINES_MAX];
    int32_t line_y[VDEBAYER_LINES_MAX];
    int32_t count;      // Lines in the ring.
    size_t shift;       // Offset from each line to its copy shifted by 2 pixels.
    vdebayer_planes_t planes;
    int32_t x;          // First (even) source column of the lines.
    int32_t n;          // Pixels per line, a multiple of VDEBAYER_BLOCK.
    void *mem;
} vdebayer_buf_t;

// Fixed point coefficients of the ISP.
typedef struct visp_coeffs {
    int16_t o[3];           // Color correction offsets.
    int16_t a[3];           // Luminance weights of the color corrected pixels.
    int16_t kg[3];          // Color correction of the green plane, the row sums times the green gain.
    int16_t kd[3][2];       // Color correction of the red and blue chroma, the red and blue columns.
    int16_t g[3];           // White balance gains of the chroma.
    const int16_t *gamma_gain;  // Q12 gamma gain of each luminance.
    const uint8_t *gamma;       // Grayscale luminance after the gamma.
} visp_coeffs_t;

// Black level and clamp of a row. The clamp keeps each channel from passing 255 after its gain, which keeps
// clipped pixels white after the color correction.
typedef struct visp_levels {
    v128_t bl;              // Black level of each byte of the row.
    v128_t bl_e;            // Black level of the even pixels.
    v128_t bl_o;            // Black level of the odd pixels.
    v128_t clamp;           // Clamp of each byte of the row.
    v128_t clamp_e;         // Clamp of the even pixels.
    v128_t clamp_o;         // Clamp of the odd pixels.
} visp_levels_t;

// The chroma of the rgb565 output, which is the white balanced red and blue pixels minus the green pixels. It's
// computed for each 2x2 quad of pixels and smoothed by [1 2 1] filters across and down the quads, which removes
// most of the color noise the color correction amplifies. Each quad's chroma is added to the green pixels of its
// 4 pixels, so the luminance detail comes from the green pixels, which are at full resolution.
//
// The red and blue pixels are at opposite corners of their quads, so they're first interpolated to the quad
// centers, from 3/4 of the pixel and 1/4 of the next pixel of its color down and then across. Otherwise each edge
// would get a fringe of one color on one side and of the other color on the other side.
//
// The X pixels (red or blue) are at the top left of the quads and the Y pixels (the other color) at the bottom
// right. Each quad row holds its channels one after the other, each padded by a vector on both sides, and the
// filters repeat the first and last quads past the edges.
typedef struct visp_chroma {
    int16_t *w[3];          // X, Y and green pixels of the last 3 row pairs.
    int16_t *c;             // X and Y pixels of a row pair, interpolated down.
    int16_t *d;             // Red and blue chroma of a row pair.
    int16_t *h[4];          // Chroma filtered across, of the last 4 row pairs.
    int16_t *v;             // Chroma filtered down, of the row pair being output.
    uint16_t *row;          // Rgb565 pixels of a row, for rows that aren't word aligned.
    size_t stride;          // Offset from one channel of a quad row to the next.
    int32_t quads;          // Quads per row.
    int32_t t;              // Row of each pair (0 or 1) with the X pixels.
    int16_t gx;             // White balance gain of the X pixels.
    int16_t gy;             // White balance gain of the Y pixels.
    int16_t gg;             // White balance gain of the green pixels.
    bool x_is_red;
    void *mem;
} visp_chroma_t;

// Luminance weights (0.299, 0.587, 0.114) of the grayscale output.
static const float visp_luma[3] = { 0.299f, 0.587f, 0.114f };

pixformat_t imlib_bayer_shift(pixformat_t pixfmt, int x, int y, bool transpose) {
    bool shift_right = x % 2;
    bool shift_down = y % 2;

    switch (pixfmt) {
        case PIXFORMAT_BAYER_BGGR: {
            if (shift_right && shift_down) {
                return PIXFORMAT_BAYER_RGGB;
            } else if (shift_right) {
                return transpose ? PIXFORMAT_BAYER_GRBG : PIXFORMAT_BAYER_GBRG;
            } else if (shift_down) {
                return transpose ? PIXFORMAT_BAYER_GBRG : PIXFORMAT_BAYER_GRBG;
            } else {
                return pixfmt;
            }
        }
        case PIXFORMAT_BAYER_GBRG: {
            if (shift_right && shift_down) {
                return transpose ? PIXFORMAT_BAYER_GBRG : PIXFORMAT_BAYER_GRBG;
            } else if (shift_right) {
                return PIXFORMAT_BAYER_BGGR;
            } else if (shift_down) {
                return PIXFORMAT_BAYER_RGGB;
            } else {
                return transpose ? PIXFORMAT_BAYER_GRBG : pixfmt;
            }
        }
        case PIXFORMAT_BAYER_GRBG: {
            if (shift_right && shift_down) {
                return transpose ? PIXFORMAT_BAYER_GRBG : PIXFORMAT_BAYER_GBRG;
            } else if (shift_right) {
                return PIXFORMAT_BAYER_RGGB;
            } else if (shift_down) {
                return PIXFORMAT_BAYER_BGGR;
            } else {
                return transpose ? PIXFORMAT_BAYER_GBRG : pixfmt;
            }
        }
        case PIXFORMAT_BAYER_RGGB: {
            if (shift_right && shift_down) {
                return PIXFORMAT_BAYER_BGGR;
            } else if (shift_right) {
                return transpose ? PIXFORMAT_BAYER_GBRG : PIXFORMAT_BAYER_GRBG;
            } else if (shift_down) {
                return transpose ? PIXFORMAT_BAYER_GRBG : PIXFORMAT_BAYER_GBRG;
            } else {
                return pixfmt;
            }
        }
        default: {
            __builtin_unreachable();
        }
    }
}

// Returns true if row y of the pattern starts with the red or blue pixel and sets x_is_red for it.
static inline bool vdebayer_row_is_xg(pixformat_t pixfmt, int32_t y, bool *x_is_red) {
    bool odd = y & 1;

    switch (pixfmt) {
        case PIXFORMAT_BAYER_BGGR: {
            // B G / G R
            *x_is_red = odd;
            return !odd;
        }
        case PIXFORMAT_BAYER_GBRG: {
            // G B / R G
            *x_is_red = odd;
            return odd;
        }
        case PIXFORMAT_BAYER_GRBG: {
            // G R / B G
            *x_is_red = !odd;
            return odd;
        }
        case PIXFORMAT_BAYER_RGGB: {
            // R G / G B
            *x_is_red = !odd;
            return !odd;
        }
        default: {
            __builtin_unreachable();
        }
    }
}

// Mirrors i about the first and last pixels so the pixels past the edges keep the Bayer pattern.
static inline int32_t vdebayer_mirror(int32_t i, int32_t n) {
    i = (i < 0) ? -i : ((i >= n) ? ((n * 2) - 2 - i) : i);
    return IM_CLAMP(i, 0, n - 1);
}

// Sets up the buffers to debayer w pixels per row starting at column x, with a ring of lines. The stack buffer
// is used if it's big enough, else the buffers are allocated and must be freed with uma_free(buf->mem).
static void vdebayer_buf_init(vdebayer_buf_t *buf, int32_t x, int32_t w, int32_t lines, bool interleaved,
                              uint8_t *stack) {
    buf->x = x;
    buf->count = lines;
    buf->n = ((w + VDEBAYER_BLOCK - 1) / VDEBAYER_BLOCK) * VDEBAYER_BLOCK;

    // The row kernels read one block past the end of the line and the ISP kernel one block past the
    // end of the planes.
    size_t line_size = VDEBAYER_LINE_SIZE(buf->n);
    uint8_t *p = stack;
    buf->mem = NULL;

    if (!stack || buf->n > VDEBAYER_STACK_PIXELS) {
        buf->mem = uma_malloc(VDEBAYER_BUF_SIZE(buf->n, lines) + UINT8_VECTOR_SIZE, UMA_FAST | UMA_DTCM);
        p = (uint8_t *) ((((uintptr_t) buf->mem) + UINT8_VECTOR_SIZE - 1) & ~(UINT8_VECTOR_SIZE - 1));
    }

    // Each line is followed by a copy of itself shifted by 2 pixels, which keeps the VLD2 loads of the
    // pixels to the right aligned.
    for (int32_t i = 0; i < lines; i++) {
        buf->lines[i] = p + VDEBAYER_LINE_PAD;
        buf->line_y[i] = -1;
        p += line_size * 2;
    }

    buf->shift = line_size;

    for (int32_t i = 0; i < 3; i++) {
        buf->planes.p[i] = p + (i * (interleaved ? VDEBAYER_BLOCK : (buf->n + VDEBAYER_BLOCK)));
    }

    buf->planes.stride = interleaved ? (VDEBAYER_BLOCK * 3) : VDEBAYER_BLOCK;
}

// Returns the line holding source row y, copying it into the line ring if needed.
static uint8_t *vdebayer_line(vdebayer_buf_t *buf, const image_t *src, int32_t y) {
    y = vdebayer_mirror(y, src->h);

    for (int32_t i = 0; i < VDEBAYER_LINES; i++) {
        if (buf->line_y[i] == y) {
            return buf->lines[i];
        }
    }

    // Use an empty line, or else replace the line furthest from y, which the row being debayered
    // doesn't need since rows are debayered in order.
    int32_t slot = 0;
    for (int32_t i = 0; i < VDEBAYER_LINES; i++) {
        if (buf->line_y[i] < 0) {
            slot = i;
            break;
        }

        if (abs(buf->line_y[i] - y) > abs(buf->line_y[slot] - y)) {
            slot = i;
        }
    }

    uint8_t *line = buf->lines[slot];
    uint8_t *shifted = line + buf->shift - 2;
    const uint8_t *row = src->data + (y * src->w) + buf->x;
    int32_t w = src->w - buf->x;
    int32_t end = IM_MIN(w, VDEBAYER_LINE_END(buf->n));

    // Copy the pixels in the image, and the same pixels shifted by 2.
    for (int32_t i = 0; i < end; i += UINT8_VECTOR_SIZE) {
        v128_t v = vldr_u8_pred(row + i, vpredicate_8(end - i));
        vstr_u8(line + i, v);
        vstr_u8(shifted + i, v);
    }

    // Mirror the pixels past the image edges.
    line[-1] = (buf->x > 0) ? row[-1] : row[1 % src->w];

    for (int32_t i = IM_MAX(w, 0); i < VDEBAYER_LINE_END(buf->n); i++) {
        line[i] = row[vdebayer_mirror(buf->x + i, src->w) - buf->x];
        shifted[i] = line[i];
    }

    buf->line_y[slot] = y;
    return line;
}

// Row X G with rows G Y above and below, X is red or blue and Y is the other one.
//
// The lines are deinterleaved into even (E) and odd (O) columns, so the pixel at x + 2i is E[i] and the
// pixel at x + 2i + 1 is O[i]. The pixel left of E[i] is O[i - 1], which is O shifted up by one lane with
// the last lane of the previous block, and the pixel right of O[i] is E[i + 1], loaded 2 pixels ahead.
//
// Even pixels: X = E, G = (O[i - 1] + O + U.E + D.E) / 4, Y = (U.O[i - 1] + U.O + D.O[i - 1] + D.O) / 4.
// Odd pixels: X = (E + E[i + 1]) / 2, G = O, Y = (U.O + D.O) / 2.
//
// Without rb only G is written, its even pixels to pg and its odd pixels to px.
VDEBAYER_INLINE void vdebayer_row_xg(const uint8_t *u, const uint8_t *c, const uint8_t *d, size_t shift,
                                     uint8_t *px, uint8_t *pg, uint8_t *py, size_t stride, int32_t n, bool rb) {
    uint32_t c_carry = c[-1];
    uint32_t v_carry = (u[-1] + d[-1]) >> 1;

    // Each row is used up before the next one is loaded, which keeps the live vectors in the registers.
    for (int32_t x = 0; x < n; x += VDEBAYER_BLOCK, px += stride, pg += stride, py += stride) {
        v2x_rows_t ur = vld2_u8(u + x);
        v2x_rows_t dr = vld2_u8(d + x);
        v128_t ve = vhadd_u8(ur.r0, dr.r0);

        if (rb) {
            v128_t vo = vhadd_u8(ur.r1, dr.r1);
            v128_t vop = vshlc(vo, &v_carry, 8);
            vst2_u8(py, (v2x_rows_t) { vrhadd_u8(vop, vo), vo });
        }

        v2x_rows_t cr = vld2_u8(c + x);

        if (rb) {
            v128_t c_en = vld2_u8(c + shift + x).r0;
            vst2_u8(px, (v2x_rows_t) { cr.r0, vrhadd_u8(cr.r0, c_en) });
        }

        v128_t c_op = vshlc(cr.r1, &c_carry, 8);
        v128_t g = vrhadd_u8(vhadd_u8(c_op, cr.r1), ve);

        if (rb) {
            vst2_u8(pg, (v2x_rows_t) { g, cr.r1 });
        } else {
            vstr_u8(pg, g);
            vstr_u8(px, cr.r1);
        }
    }
}

// Row G X with rows Y G above and below, X is red or blue and Y is the other one.
//
// Even pixels: X = (O[i - 1] + O) / 2, G = E, Y = (U.E + D.E) / 2.
// Odd pixels: X = O, G = (E + E[i + 1] + U.O + D.O) / 4, Y = (U.E + U.E[i + 1] + D.E + D.E[i + 1]) / 4.
//
// Without rb only G is written, its even pixels to pg and its odd pixels to px.
VDEBAYER_INLINE void vdebayer_row_gx(const uint8_t *u, const uint8_t *c, const uint8_t *d, size_t shift,
                                     uint8_t *px, uint8_t *pg, uint8_t *py, size_t stride, int32_t n, bool rb) {
    uint32_t c_carry = c[-1];

    for (int32_t x = 0; x < n; x += VDEBAYER_BLOCK, px += stride, pg += stride, py += stride) {
        v2x_rows_t ur = vld2_u8(u + x);
        v2x_rows_t dr = vld2_u8(d + x);
        v128_t vo = vhadd_u8(ur.r1, dr.r1);

        if (rb) {
            v128_t ve = vhadd_u8(ur.r0, dr.r0);
            v128_t ven = vhadd_u8(vld2_u8(u + shift + x).r0, vld2_u8(d + shift + x).r0);
            vst2_u8(py, (v2x_rows_t) { ve, vrhadd_u8(ve, ven) });
        }

        v2x_rows_t cr = vld2_u8(c + x);
        v128_t c_en = vld2_u8(c + shift + x).r0;
        v128_t g = vrhadd_u8(vhadd_u8(cr.r0, c_en), vo);

        if (rb) {
            vst2_u8(pg, (v2x_rows_t) { cr.r0, g });
            v128_t c_op = vshlc(cr.r1, &c_carry, 8);
            vst2_u8(px, (v2x_rows_t) { vrhadd_u8(c_op, cr.r1), cr.r1 });
        } else {
            vstr_u8(pg, cr.r0);
            vstr_u8(px, g);
        }
    }
}


// Debayers line c with lines u and d above and below it into the planes.
static void vdebayer_row(pixformat_t pixfmt, int32_t y, const uint8_t *u, const uint8_t *c, const uint8_t *d,
                         size_t shift, vdebayer_planes_t *planes, int32_t n) {
    bool x_is_red;
    bool xg = vdebayer_row_is_xg(pixfmt, y, &x_is_red);
    uint8_t *px = planes->p[x_is_red ? 0 : 2];
    uint8_t *py = planes->p[x_is_red ? 2 : 0];

    if (xg) {
        vdebayer_row_xg(u, c, d, shift, px, planes->p[1], py, planes->stride, n, true);
    } else {
        vdebayer_row_gx(u, c, d, shift, px, planes->p[1], py, planes->stride, n, true);
    }
}

// Loads pixels.r, pixels.g and pixels.b from separate planes at pixel i.
//
// pixels.r = MSB [0, R1, 0, R0] LSB pixels where each pixel is 8-bits.
// pixels.g = MSB [0, G1, 0, G0] LSB pixels where each pixel is 8-bits.
// pixels.b = MSB [0, B1, 0, B0] LSB pixels where each pixel is 8-bits.
static inline vrgb_pixels_t vdebayer_load_pixels(const vdebayer_planes_t *planes, int32_t i) {
    vrgb_pixels_t pixels;
    pixels.r = vldr_u8_widen_u16(planes->p[0] + i);
    pixels.g = vldr_u8_widen_u16(planes->p[1] + i);
    pixels.b = vldr_u8_widen_u16(planes->p[2] + i);
    return pixels;
}

// The JPEG Y, CB and CR of the pixels. The software encoder takes signed Y and the hardware encoder
// unsigned CB and CR.
static inline v128_t vdebayer_to_y(vrgb_pixels_t pixels) {
    v128_t y = vrgb_pixels_to_grayscale(pixels);
    #if (OMV_JPEG_CODEC_ENABLE == 0)
    y = veor_u32(y, vdup_u32(0x800080));
    #endif
    return y;
}

static inline v128_t vdebayer_to_cb(vrgb_pixels_t pixels) {
    v128_t cb = vrgb_pixels_to_cb(pixels);
    #if (OMV_JPEG_CODEC_ENABLE == 1)
    cb = veor_u32(cb, vdup_u32(0x800080));
    #endif
    return cb;
}

static inline v128_t vdebayer_to_cr(vrgb_pixels_t pixels) {
    v128_t cr = vrgb_pixels_to_cr(pixels);
    #if (OMV_JPEG_CODEC_ENABLE == 1)
    cr = veor_u32(cr, vdup_u32(0x800080));
    #endif
    return cr;
}

// Debayers the roi of src into dst, which is written starting at column x_offset of its row 0.
static void vdebayer(image_t *src, rectangle_t *roi, int32_t x_offset, image_t *dst) {
    vdebayer_buf_t buf;
    uint8_t stack[VDEBAYER_STACK_SIZE] __attribute__((aligned(UINT8_VECTOR_SIZE)));
    int32_t x = roi->x & ~1;
    int32_t s = roi->x - x;

    if (roi->w <= 0 || roi->h <= 0) {
        return;
    }

    vdebayer_buf_init(&buf, x, s + roi->w, VDEBAYER_LINES, false, stack);

    for (int32_t y = 0; y < roi->h; y++) {
        int32_t sy = roi->y + y;
        const uint8_t *u = vdebayer_line(&buf, src, sy - 1);
        const uint8_t *c = vdebayer_line(&buf, src, sy);
        const uint8_t *d = vdebayer_line(&buf, src, sy + 1);
        vdebayer_row(src->pixfmt, sy, u, c, d, buf.shift, &buf.planes, buf.n);

        for (int32_t i = 0; i < roi->w; i += UINT16_VECTOR_SIZE) {
            v128_predicate_t pred = vpredicate_16(roi->w - i);
            vrgb_pixels_t pixels = vdebayer_load_pixels(&buf.planes, s + i);

            switch (dst->pixfmt) {
                case PIXFORMAT_BINARY: {
                    uint32_t *p = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(dst, y);
                    vrgb_pixels_store_binary(p, x_offset + i, pixels, pred);
                    break;
                }
                case PIXFORMAT_GRAYSCALE: {
                    uint8_t *p = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(dst, y) + x_offset;
                    vrgb_pixels_store_grayscale(p, i, pixels, pred);
                    break;
                }
                case PIXFORMAT_RGB565: {
                    uint16_t *p = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(dst, y) + x_offset;
                    vrgb_pixels_store_rgb565(p, i, pixels, pred);
                    break;
                }
                default: {
                    __builtin_unreachable();
                }
            }
        }
    }

    uma_free(buf.mem);
}

// assumes dst->w == src->w
// assumes dst->h == 1
void imlib_debayer_line(int x_start, int x_end, int y_row, void *dst_row_ptr, pixformat_t pixfmt, image_t *src) {
    rectangle_t roi = {
        .x = x_start,
        .y = y_row,
        .w = x_end - x_start,
        .h = 1,
    };
    image_t dst = {
        .w = src->w,
        .h = 1,
        .pixfmt = pixfmt,
        .data = dst_row_ptr,
    };
    // The kernels read the CFA pattern relative to the ROI origin, so shift it for the
    // parity of the requested column and row. Callers can then pass any line as-is.
    image_t src_shifted = *src;
    src_shifted.pixfmt = imlib_bayer_shift(src->pixfmt, x_start, y_row, false);
    vdebayer(&src_shifted, &roi, x_start, &dst);
}

// assumes dst->w == src->w
// assumes dst->h == src->h
// src and dst may not overlap
void imlib_debayer_image(image_t *dst, image_t *src) {
    rectangle_t roi = {
        .x = 0,
        .y = 0,
        .w = src->w,
        .h = src->h,
    };
    vdebayer(src, &roi, 0, dst);
}

// Converts pixels [s, s + w) of the planes into JPEG Y, CB and CR rows.
static inline void vdebayer_ycbcr_row(const vdebayer_planes_t *planes, int32_t s, int32_t w,
                                      uint8_t *Y0p, uint8_t *CBp, uint8_t *CRp) {
    for (int32_t i = 0; i < w; i += UINT16_VECTOR_SIZE) {
        v128_predicate_t pred = vpredicate_16(w - i);
        vrgb_pixels_t pixels = vdebayer_load_pixels(planes, s + i);
        vstr_u16_narrow_u8_pred(Y0p + i, vdebayer_to_y(pixels), pred);
        vstr_u16_narrow_u8_pred(CBp + i, vdebayer_to_cb(pixels), pred);
        vstr_u16_narrow_u8_pred(CRp + i, vdebayer_to_cr(pixels), pred);
    }
}

void imlib_debayer_ycbcr(image_t *src, rectangle_t *roi, int8_t *Y0, int8_t *CB, int8_t *CR) {
    if (roi->w <= 0 || roi->h <= 0) {
        return;
    }

    vdebayer_buf_t buf;
    uint8_t stack[VDEBAYER_STACK_SIZE] __attribute__((aligned(UINT8_VECTOR_SIZE)));
    int32_t x = roi->x & ~1;
    vdebayer_buf_init(&buf, x, (roi->x - x) + roi->w, VDEBAYER_LINES, false, stack);

    for (int32_t y = 0; y < roi->h; y++) {
        int32_t sy = roi->y + y;
        const uint8_t *u = vdebayer_line(&buf, src, sy - 1);
        const uint8_t *c = vdebayer_line(&buf, src, sy);
        const uint8_t *d = vdebayer_line(&buf, src, sy + 1);
        vdebayer_row(src->pixfmt, sy, u, c, d, buf.shift, &buf.planes, buf.n);
        vdebayer_ycbcr_row(&buf.planes, roi->x - x, roi->w, ((uint8_t *) Y0) + (y * JPEG_MCU_W),
                           ((uint8_t *) CB) + (y * JPEG_MCU_W), ((uint8_t *) CR) + (y * JPEG_MCU_W));
    }

    uma_free(buf.mem);
}

static inline int16_t visp_quantize(float v, float one) {
    return IM_CLAMP(fast_roundf(v * one), -32768, 32767);
}

// Converts the ISP settings into the fixed point coefficients for rgb565 or grayscale output.
static void visp_coeffs_init(const imlib_isp_t *isp, bool color, visp_coeffs_t *coeffs) {
    int16_t k[3][3];

    // The color correction matrix with the white balance gains.
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float v = (color ? isp->ccm[r][c] : (r == c)) * isp->gains[c];
            k[r][c] = visp_quantize(IM_CLAMP(v, -VISP_K_MAX, VISP_K_MAX), VISP_K_ONE);
        }

        coeffs->o[r] = color ? visp_quantize(isp->offsets[r], VISP_O_ONE) : 0;
    }

    // The luminance of the color corrected pixels is a linear function of the input pixels.
    for (int c = 0; c < 3; c++) {
        float a = 0.0f;
        for (int r = 0; r < 3; r++) {
            a += visp_luma[r] * k[r][c] / VISP_K_ONE;
        }
        coeffs->a[c] = visp_quantize(a, VISP_A_ONE);
    }

    // With the white balanced red and blue pixels written as the green pixel plus their chroma, the color
    // correction of the green pixel is the row sums of the matrix.
    for (int r = 0; r < 3; r++) {
        float m[3];
        for (int c = 0; c < 3; c++) {
            m[c] = color ? isp->ccm[r][c] : (r == c);
        }

        float kg = (m[0] + m[1] + m[2]) * isp->gains[1];
        coeffs->kg[r] = visp_quantize(IM_CLAMP(kg, -VISP_K_MAX, VISP_K_MAX), VISP_K_ONE);
        coeffs->kd[r][0] = visp_quantize(IM_CLAMP(m[0], -VISP_D_MAX, VISP_D_MAX), VISP_D_ONE);
        coeffs->kd[r][1] = visp_quantize(IM_CLAMP(m[2], -VISP_D_MAX, VISP_D_MAX), VISP_D_ONE);
    }

    for (int c = 0; c < 3; c++) {
        coeffs->g[c] = visp_quantize(IM_MAX(isp->gains[c], 0.0f), VISP_G_ONE);
    }

    coeffs->gamma_gain = isp->gamma_gain;
    coeffs->gamma = isp->gamma;
}

// Fills the line pixels past the image edges with the mirrored pixels of row, which starts at column x.
static void vdebayer_line_pad(int32_t w, const uint8_t *row, uint8_t *line, int32_t x, int32_t n) {
    for (int32_t i = VDEBAYER_LINE_START; (x + i) < 0; i++) {
        line[i] = row[vdebayer_mirror(x + i, w) - x];
    }

    for (int32_t i = IM_MAX(w - x, VDEBAYER_LINE_START); i < VDEBAYER_LINE_END(n); i++) {
        line[i] = row[vdebayer_mirror(x + i, w) - x];
    }
}

// Copies the line shifted by 2 pixels after it. The unaligned loads are plain byte loads.
static void vdebayer_line_shift(uint8_t *line, size_t shift, int32_t n) {
    for (int32_t x = 0; x < n; x += UINT8_VECTOR_SIZE) {
        vstr_u8(line + shift + x, vldr_u8(line + x + 2));
    }
}

// Returns the levels of a row whose even pixels are color e and odd pixels are color o.
static void visp_row_levels(const imlib_isp_t *isp, int e, int o, visp_levels_t *levels) {
    uint8_t limit[3];
    uint8_t level[3];

    for (int c = 0; c < 3; c++) {
        limit[c] = (isp->gains[c] > 1.0f) ? IM_CLAMP(fast_floorf(255.0f / isp->gains[c]), 0, 255) : 255;
        level[c] = IM_CLAMP(fast_roundf(isp->black_level[c]), 0, 255);
    }

    levels->bl = vdup_u16(level[e] | (level[o] << 8));
    levels->bl_e = vdup_u8(level[e]);
    levels->bl_o = vdup_u8(level[o]);
    levels->clamp = vdup_u16(limit[e] | (limit[o] << 8));
    levels->clamp_e = vdup_u8(limit[e]);
    levels->clamp_o = vdup_u8(limit[o]);
}

// Color index (0 = R, 1 = G, 2 = B) of the even and odd pixels of row y.
static void visp_row_colors(pixformat_t pixfmt, int32_t y, int *e, int *o) {
    bool x_is_red;
    bool xg = vdebayer_row_is_xg(pixfmt, y, &x_is_red);
    int x = x_is_red ? 0 : 2;
    *e = xg ? x : 1;
    *o = xg ? 1 : x;
}

// Adds the stats of the quads at positions (0, 0), (0, 1), (1, 0), (1, 1) of rows y and y + 1.
static void visp_stats_add(const image_t *src, int32_t y, const uint32_t sum[4], const uint32_t all[4],
                           uint32_t usable, uint32_t total, imlib_isp_stats_t *stats) {
    int color[4];
    visp_row_colors(src->pixfmt, y, &color[0], &color[1]);
    visp_row_colors(src->pixfmt, y + 1, &color[2], &color[3]);

    for (int i = 0; i < 4; i++) {
        stats->sum[color[i]] += sum[i];
        stats->all[color[i]] += all[i];
    }

    stats->usable += usable;
    stats->total += total;
}

// Copies source row y into a line, subtracting the black level and applying the clamp. If stats isn't NULL
// the AWB stats of the 2x2 quads of rows y - 1 and y are accumulated from the raw pixels too. Quads with a
// pixel at or above the clip level or below the dark level have an unknown color and are left out of the
// sums, but not out of the luminance sums.
static uint8_t *visp_line(vdebayer_buf_t *buf, const image_t *src, int32_t y, const visp_levels_t *levels,
                          const imlib_isp_t *isp, imlib_isp_stats_t *stats) {
    uint8_t *line = buf->lines[y % buf->count];
    const uint8_t *row = src->data + (y * src->w);
    int32_t x = 0;

    if (stats) {
        const uint8_t *prev = row - src->w;
        v128_t one = vdup_u8(1);
        uint32_t sum[4] = { 0, 0, 0, 0 };
        uint32_t all[4] = { 0, 0, 0, 0 };
        uint32_t usable = 0;

        // VLD2 may need word aligned rows, which odd widths don't have.
        bool aligned = !((((uintptr_t) prev) | ((uintptr_t) row)) & 3);

        // The same quads as the vector loop, so the stats don't depend on the alignment.
        int32_t quads_end = (src->w / VDEBAYER_BLOCK) * VDEBAYER_BLOCK;

        for (; !aligned && x < quads_end; x += 2) {
            uint8_t q[4] = { prev[x], prev[x + 1], row[x], row[x + 1] };
            uint8_t max = IM_MAX(IM_MAX(q[0], q[1]), IM_MAX(q[2], q[3]));
            uint8_t min = IM_MIN(IM_MIN(q[0], q[1]), IM_MIN(q[2], q[3]));
            bool ok = (max < isp->stats_clip) && (min >= isp->stats_dark);

            for (int i = 0; i < 4; i++) {
                sum[i] += ok ? q[i] : 0;
                all[i] += q[i];
            }

            usable += ok;
        }

        // The unaligned rows are only measured, and copied below.
        if (!aligned) {
            visp_stats_add(src, y - 1, sum, all, usable, x / 2, stats);
            x = 0;
        }

        for (; aligned && (x + VDEBAYER_BLOCK) <= src->w; x += VDEBAYER_BLOCK) {
            v2x_rows_t a = vld2_u8(prev + x);
            v2x_rows_t b = vld2_u8(row + x);
            v128_t max = vmax_u8(vmax_u8(a.r0, a.r1), vmax_u8(b.r0, b.r1));
            v128_t min = vmin_u8(vmin_u8(a.r0, a.r1), vmin_u8(b.r0, b.r1));
            v128_t mask = vand_u32(vcmp_lt_n_u8(max, isp->stats_clip), vcmp_ge_n_u8(min, isp->stats_dark));
            sum[0] = vaddva_u8(vand_u32(a.r0, mask), sum[0]);
            sum[1] = vaddva_u8(vand_u32(a.r1, mask), sum[1]);
            sum[2] = vaddva_u8(vand_u32(b.r0, mask), sum[2]);
            sum[3] = vaddva_u8(vand_u32(b.r1, mask), sum[3]);
            all[0] = vaddva_u8(a.r0, all[0]);
            all[1] = vaddva_u8(a.r1, all[1]);
            all[2] = vaddva_u8(b.r0, all[2]);
            all[3] = vaddva_u8(b.r1, all[3]);
            usable = vaddva_u8(vand_u32(mask, one), usable);

            b.r0 = vmin_u8(vqsub_u8(b.r0, levels->bl_e), levels->clamp_e);
            b.r1 = vmin_u8(vqsub_u8(b.r1, levels->bl_o), levels->clamp_o);
            vst2_u8(line + x, b);
        }

        if (aligned) {
            visp_stats_add(src, y - 1, sum, all, usable, x / 2, stats);
        }
    }

    // Rows copied with the stats are shifted after padding, the rest are shifted as they're copied.
    bool shifted = x == 0;
    uint8_t *shift = line + buf->shift - 2;

    for (int32_t w = src->w; x < w; x += UINT8_VECTOR_SIZE) {
        v128_t v = vldr_u8_pred(row + x, vpredicate_8(w - x));
        v = vmin_u8(vqsub_u8(v, levels->bl), levels->clamp);
        vstr_u8(line + x, v);
        vstr_u8(shift + x, v);
    }

    vdebayer_line_pad(src->w, line, line, 0, buf->n);

    if (shifted) {
        // The padding past the end of the row.
        for (int32_t i = src->w; i < VDEBAYER_LINE_END(buf->n); i++) {
            shift[i] = line[i];
        }
    } else {
        vdebayer_line_shift(line, buf->shift, buf->n);
    }

    buf->line_y[y % buf->count] = y;
    return line;
}

// Debayers only the green pixels of line c, the even pixels into ge and the odd pixels into go.
static void vdebayer_row_green(pixformat_t pixfmt, int32_t y, const uint8_t *u, const uint8_t *c,
                               const uint8_t *d, size_t shift, uint8_t *ge, uint8_t *go, int32_t n) {
    bool x_is_red;

    if (vdebayer_row_is_xg(pixfmt, y, &x_is_red)) {
        vdebayer_row_xg(u, c, d, shift, go, ge, ge, UINT8_VECTOR_SIZE, n, false);
    } else {
        vdebayer_row_gx(u, c, d, shift, go, ge, ge, UINT8_VECTOR_SIZE, n, false);
    }
}

// Sets up the chroma of w pixels per row, which the line buffers pad to n pixels.
static void visp_chroma_init(visp_chroma_t *ch, pixformat_t pixfmt, const visp_coeffs_t *k, int32_t w, int32_t n) {
    int e0;
    int o0;
    int e1;
    int o1;

    // With the green pixels on the diagonal of the quads, the second row has the X pixels at the even columns.
    visp_row_colors(pixfmt, 0, &e0, &o0);
    ch->t = e0 == 1;
    visp_row_colors(pixfmt, ch->t, &e0, &o0);
    visp_row_colors(pixfmt, !ch->t, &e1, &o1);
    ch->x_is_red = e0 == 0;
    ch->gx = k->g[e0];
    ch->gy = k->g[o1];
    ch->gg = k->g[1];
    ch->quads = (w + 1) / 2;

    // The quads of each channel are padded by a vector on each side.
    ch->stride = (n / 2) + (UINT16_VECTOR_SIZE * 2);
    size_t size = (ch->stride * 23) + n;
    ch->mem = uma_malloc((size * sizeof(int16_t)) + UINT8_VECTOR_SIZE, UMA_FAST | UMA_DTCM);

    int16_t *p = (int16_t *) ((((uintptr_t) ch->mem) + UINT8_VECTOR_SIZE - 1) & ~(UINT8_VECTOR_SIZE - 1));
    int16_t **rows[10] = {
        &ch->w[0], &ch->w[1], &ch->w[2], &ch->c, &ch->d, &ch->h[0], &ch->h[1], &ch->h[2], &ch->h[3], &ch->v
    };
    size_t channels[10] = { 3, 3, 3, 2, 2, 2, 2, 2, 2, 2 };

    for (int i = 0; i < 10; i++) {
        *rows[i] = p + UINT16_VECTOR_SIZE;
        p += ch->stride * channels[i];
    }

    ch->row = (uint16_t *) p;
}

// Repeats the first and last quads of the channels of a row past its edges.
static void visp_chroma_pad(const visp_chroma_t *ch, int16_t *row, int32_t channels) {
    for (int32_t i = 0; i < channels; i++, row += ch->stride) {
        row[-1] = row[0];
        row[ch->quads] = row[ch->quads - 1];
    }
}

// Computes the white balanced X, Y and green pixels of the quads of row pair j from its lines. The green pixels
// are averaged.
static void visp_chroma_quads(visp_chroma_t *ch, const vdebayer_buf_t *buf, int32_t h, int32_t j) {
    const uint8_t *top = buf->lines[vdebayer_mirror((j * 2) + ch->t, h) % buf->count];
    const uint8_t *bot = buf->lines[vdebayer_mirror((j * 2) + 1 - ch->t, h) % buf->count];
    int16_t *w = ch->w[j % 3];

    // The X pixels are at the even columns of the top row, the Y pixels at the odd columns of the bottom row and
    // the green pixels at the others. The green pixels are summed, so they're shifted one less to average them.
    for (int32_t x = 0; x < (ch->quads * 2); x += UINT8_VECTOR_SIZE) {
        v128_t t = vldr_u8(top + x);
        v128_t b = vldr_u8(bot + x);
        v128_t g = vadd_s16(vuxtb16_ror8(t), vuxtb16(b));
        vstr_u16((uint16_t *) (w + (x / 2)), vqrdmulh_n_s16(vlsl_u16(vuxtb16(t), VISP_X_SHIFT), ch->gx));
        v128_t y = vqrdmulh_n_s16(vlsl_u16(vuxtb16_ror8(b), VISP_X_SHIFT), ch->gy);
        vstr_u16((uint16_t *) (w + ch->stride + (x / 2)), y);
        vstr_u16((uint16_t *) (w + (ch->stride * 2) + (x / 2)), vqrdmulh_n_s16(vlsl_u16(g, VISP_X_SHIFT - 1), ch->gg));
    }
}

// Computes the chroma of row pair j of the pairs, then filters it across the quads. The X pixels are interpolated
// to the quad centers from the pair below, and the Y pixels from the pair above.
static void visp_chroma_pair(visp_chroma_t *ch, int32_t pairs, int32_t j) {
    const int16_t *w = ch->w[j % 3];
    const int16_t *wx = ch->w[IM_MIN(j + 1, pairs - 1) % 3];
    const int16_t *wy = ch->w[IM_MAX(j - 1, 0) % 3] + ch->stride;

    for (int32_t i = 0; i < ch->quads; i += UINT16_VECTOR_SIZE) {
        v128_t x = vldr_u16((const uint16_t *) (w + i));
        v128_t y = vldr_u16((const uint16_t *) (w + ch->stride + i));
        vstr_u16((uint16_t *) (ch->c + i), vhadd_s16(vhadd_s16(x, vldr_u16((const uint16_t *) (wx + i))), x));
        vstr_u16((uint16_t *) (ch->c + ch->stride + i), vhadd_s16(vhadd_s16(y, vldr_u16((const uint16_t *) (wy + i))), y));
    }

    visp_chroma_pad(ch, ch->c, 2);

    const int16_t *cx = ch->c;
    const int16_t *cy = ch->c + ch->stride;
    const int16_t *g = w + (ch->stride * 2);
    int16_t *dx = ch->d + (ch->x_is_red ? 0 : ch->stride);
    int16_t *dy = ch->d + (ch->x_is_red ? ch->stride : 0);

    for (int32_t i = 0; i < ch->quads; i += UINT16_VECTOR_SIZE) {
        v128_t vg = vldr_u16((const uint16_t *) (g + i));
        v128_t x = vldr_u16((const uint16_t *) (cx + i));
        v128_t y = vldr_u16((const uint16_t *) (cy + i));
        x = vhadd_s16(vhadd_s16(x, vldr_u16((const uint16_t *) (cx + i + 1))), x);
        y = vhadd_s16(vhadd_s16(y, vldr_u16((const uint16_t *) (cy + i - 1))), y);
        vstr_u16((uint16_t *) (dx + i), vsub_s16(x, vg));
        vstr_u16((uint16_t *) (dy + i), vsub_s16(y, vg));
    }

    visp_chroma_pad(ch, ch->d, 2);

    int16_t *hr = ch->h[j % 4];
    for (size_t c = 0; c < (ch->stride * 2); c += ch->stride) {
        const int16_t *q = ch->d + c;
        for (int32_t i = 0; i < ch->quads; i += UINT16_VECTOR_SIZE) {
            v128_t l = vldr_u16((const uint16_t *) (q + i - 1));
            v128_t r = vldr_u16((const uint16_t *) (q + i + 1));
            vstr_u16((uint16_t *) (hr + c + i), vhadd_s16(vhadd_s16(l, r), vldr_u16((const uint16_t *) (q + i))));
        }
    }
}

// Filters the chroma of row pair j of the pairs down the quads. The last step doesn't halve, which makes it Q5.
static void visp_chroma_filter(visp_chroma_t *ch, int32_t pairs, int32_t j) {
    const int16_t *u = ch->h[IM_MAX(j - 1, 0) % 4];
    const int16_t *c = ch->h[j % 4];
    const int16_t *d = ch->h[IM_MIN(j + 1, pairs - 1) % 4];

    for (size_t s = 0; s < (ch->stride * 2); s += ch->stride) {
        for (int32_t i = 0; i < ch->quads; i += UINT16_VECTOR_SIZE) {
            v128_t vu = vldr_u16((const uint16_t *) (u + s + i));
            v128_t vd = vldr_u16((const uint16_t *) (d + s + i));
            v128_t vc = vldr_u16((const uint16_t *) (c + s + i));
            vstr_u16((uint16_t *) (ch->v + s + i), vadd_s16(vhadd_s16(vu, vd), vc));
        }
    }
}

// Scales the Q3 pixels by the gamma gain of their luminance and packs them into rgb565. The Q12 gain makes
// the scaled pixels Q0, and shifting them left by 8 puts their saturated 8 bits on top, where the top bits of
// each color are inserted into the rgb565 pixels.
VDEBAYER_INLINE v128_t visp_pack(const int16_t *gamma_gain, v128_t r, v128_t g, v128_t b) {
    v128_t y = vqrdmulh_n_s16(r, VISP_LUMA_R);
    y = vqrdmlah_n_s16(y, g, VISP_LUMA_G);
    y = vqrdmlah_n_s16(y, b, VISP_LUMA_B);

    // The luminance is Q3, so shifting it left by 5 puts its saturated 8 bits on top.
    v128_t gain = vldr_s16_gather(gamma_gain, vlsr_u16(vqshlu_n_s16(y, 5), 8));
    v128_t r8 = vqshlu_n_s16(vqrdmulh_s16(r, gain), 8);
    v128_t g8 = vqshlu_n_s16(vqrdmulh_s16(g, gain), 8);
    v128_t b8 = vqshlu_n_s16(vqrdmulh_s16(b, gain), 8);
    return vsri_u16(vsri_u16(r8, g8, 5), b8, 11);
}

// Color corrects n pixels into rgb565, applying the gamma gain of each pixel. The even and odd pixels of each
// quad are corrected separately, sharing the correction of their chroma, which is accumulated onto the offsets.
VDEBAYER_INLINE void visp_rgb565_row(const uint8_t *ge, const uint8_t *go, const visp_chroma_t *ch,
                                     const visp_coeffs_t *k, bool offsets, uint16_t *dst, int32_t n) {
    const int16_t *dr = ch->v;
    const int16_t *db = ch->v + ch->stride;
    const int16_t *gamma_gain = k->gamma_gain;

    for (int32_t i = 0; (i * 2) < n; i += UINT16_VECTOR_SIZE, dst += UINT16_VECTOR_SIZE * 2) {
        v128_t xr = vldr_u16((const uint16_t *) (dr + i));
        v128_t xb = vldr_u16((const uint16_t *) (db + i));
        v128_t r;
        v128_t g;
        v128_t b;

        if (offsets) {
            r = vqrdmlah_n_s16(vdup_s16(k->o[0]), xr, k->kd[0][0]);
            g = vqrdmlah_n_s16(vdup_s16(k->o[1]), xr, k->kd[1][0]);
            b = vqrdmlah_n_s16(vdup_s16(k->o[2]), xr, k->kd[2][0]);
        } else {
            r = vqrdmulh_n_s16(xr, k->kd[0][0]);
            g = vqrdmulh_n_s16(xr, k->kd[1][0]);
            b = vqrdmulh_n_s16(xr, k->kd[2][0]);
        }

        r = vqrdmlah_n_s16(r, xb, k->kd[0][1]);
        g = vqrdmlah_n_s16(g, xb, k->kd[1][1]);
        b = vqrdmlah_n_s16(b, xb, k->kd[2][1]);

        v128_t xe = vlsl_u16(vldr_u8_widen_u16(ge + i), VISP_X_SHIFT);
        v128_t pe = visp_pack(gamma_gain, vqrdmlah_n_s16(r, xe, k->kg[0]), vqrdmlah_n_s16(g, xe, k->kg[1]),
                              vqrdmlah_n_s16(b, xe, k->kg[2]));
        v128_t xo = vlsl_u16(vldr_u8_widen_u16(go + i), VISP_X_SHIFT);
        v128_t po = visp_pack(gamma_gain, vqrdmlah_n_s16(r, xo, k->kg[0]), vqrdmlah_n_s16(g, xo, k->kg[1]),
                              vqrdmlah_n_s16(b, xo, k->kg[2]));

        if (((i + UINT16_VECTOR_SIZE) * 2) <= n) {
            vst2_u16(dst, (v2x_rows_t) { pe, po });
        } else {
            vst2_u16_len(dst, (v2x_rows_t) { pe, po }, n - (i * 2));
        }
    }
}

// Sensors rarely have color correction offsets, so the row without them keeps their registers free.
static void __attribute__((noinline)) visp_rgb565(const uint8_t *ge, const uint8_t *go, const visp_chroma_t *ch,
                                                  const visp_coeffs_t *k, uint16_t *dst, int32_t n) {
    visp_rgb565_row(ge, go, ch, k, false, dst, n);
}

static void __attribute__((noinline)) visp_rgb565_offsets(const uint8_t *ge, const uint8_t *go,
                                                          const visp_chroma_t *ch, const visp_coeffs_t *k,
                                                          uint16_t *dst, int32_t n) {
    visp_rgb565_row(ge, go, ch, k, true, dst, n);
}

// Converts pixels [i, i + UINT16_VECTOR_SIZE) of the block of planes at p into luminance gamma table indices.
VDEBAYER_INLINE v128_t visp_luma_index(const uint8_t *p, int32_t i, const visp_coeffs_t *k) {
    v128_t y = vqrdmulh_n_s16(vlsl_u16(vldr_u8_widen_u16(p + i), VISP_X_SHIFT), k->a[0]);
    y = vqrdmlah_n_s16(y, vlsl_u16(vldr_u8_widen_u16(p + VDEBAYER_BLOCK + i), VISP_X_SHIFT), k->a[1]);
    y = vqrdmlah_n_s16(y, vlsl_u16(vldr_u8_widen_u16(p + (VDEBAYER_BLOCK * 2) + i), VISP_X_SHIFT), k->a[2]);
    return vlsr_u16(vqshlu_n_s16(y, 8), 8);
}

// Converts the n pixels of block interleaved planes into grayscale, a block of pixels at a time.
static void __attribute__((noinline)) visp_grayscale(const vdebayer_planes_t *planes, const visp_coeffs_t *k,
                                                     uint8_t *dst, int32_t n) {
    const uint8_t *table = k->gamma;
    const uint8_t *p = planes->p[0];
    int32_t blocks = n / VDEBAYER_BLOCK;

    for (int32_t x = 0; x < blocks; x++, p += planes->stride, dst += VDEBAYER_BLOCK) {
        // A block is 4 groups of pixels.
        v128_t y0 = visp_luma_index(p, 0, k);
        v128_t y1 = visp_luma_index(p, UINT16_VECTOR_SIZE, k);
        v128_t y2 = visp_luma_index(p, UINT16_VECTOR_SIZE * 2, k);
        v128_t y3 = visp_luma_index(p, UINT16_VECTOR_SIZE * 3, k);
        vstr_u16_narrow_u8(dst, vldr_u8_widen_u16_gather(table, y0));
        vstr_u16_narrow_u8(dst + UINT16_VECTOR_SIZE, vldr_u8_widen_u16_gather(table, y1));
        vstr_u16_narrow_u8(dst + (UINT16_VECTOR_SIZE * 2), vldr_u8_widen_u16_gather(table, y2));
        vstr_u16_narrow_u8(dst + (UINT16_VECTOR_SIZE * 3), vldr_u8_widen_u16_gather(table, y3));
    }

    for (int32_t i = 0; i < (n % VDEBAYER_BLOCK); i += UINT16_VECTOR_SIZE) {
        v128_t v = vldr_u8_widen_u16_gather(table, visp_luma_index(p, i, k));
        vstr_u16_narrow_u8_pred(dst + i, v, vpredicate_16((n % VDEBAYER_BLOCK) - i));
    }
}

// assumes dst->w == src->w
// assumes dst->h == src->h
// src and dst may overlap
// GRAYSCALE: src->data == dst->data
// RGB565: src->data == dst->data + image_size(src)
// The gamma is a gain of the luminance, which keeps the color ratios like the N6 ISP. The gain of the shadows is
// limited to IMLIB_ISP_GAMMA_GAIN_MAX, which keeps it from amplifying their noise.
// brightness: -1.0 to 1.0, contrast: 0.0 to 2.0, gamma: 0.0 to inf.
void imlib_isp_update_gamma(imlib_isp_t *isp, float brightness, float contrast, float gamma) {
    for (int i = 0; i < 256; i++) {
        float x = IM_MAX(i / 255.0f, 0.0001f);
        float y = powf(x, 1.0f / gamma) * contrast + brightness;
        float gain = IM_CLAMP(y / x, 0.0f, IMLIB_ISP_GAMMA_GAIN_MAX);
        isp->gamma_gain[i] = IM_MIN(fast_roundf(gain * VISP_GAMMA_ONE), 32767);
        isp->gamma[i] = IM_MIN(((i * isp->gamma_gain[i]) + 2048) >> 12, 255);
    }
}

void imlib_debayer_image_isp(image_t *dst, image_t *src, const imlib_isp_t *isp, imlib_isp_stats_t *stats) {
    vdebayer_buf_t buf;
    visp_coeffs_t coeffs;
    visp_chroma_t chroma;
    bool color = dst->pixfmt == PIXFORMAT_RGB565;

    if (stats) {
        memset(stats, 0, sizeof(*stats));
    }

    if (src->w <= 0 || src->h <= 0) {
        return;
    }

    // Grayscale debayers the three planes, interleaved for its kernel, and rgb565 only the green pixels.
    vdebayer_buf_init(&buf, 0, src->w, color ? VDEBAYER_LINES_MAX : VDEBAYER_LINES, !color, NULL);

    visp_coeffs_init(isp, color, &coeffs);
    bool offsets = coeffs.o[0] || coeffs.o[1] || coeffs.o[2];

    if (color) {
        visp_chroma_init(&chroma, src->pixfmt, &coeffs, src->w, buf.n);
    }

    // The black level and clamp of the even and odd rows.
    visp_levels_t levels[2];
    for (int32_t i = 0; i < 2; i++) {
        int e;
        int o;
        visp_row_colors(src->pixfmt, i, &e, &o);
        visp_row_levels(isp, e, o, &levels[i]);
    }

    // Sample about IMLIB_ISP_STATS_QUADS quads, from evenly spaced row pairs.
    int32_t stats_step = 0;
    if (stats) {
        stats_step = IM_MAX(((src->w / 2) * (src->h / 2)) / IMLIB_ISP_STATS_QUADS, 1);
    }

    int32_t pairs = (src->h + 1) / 2;
    int32_t copied = -1;
    int32_t chroma_pair = -1;

    for (int32_t y = 0; y < src->h; y++) {
        // Row y needs the rows above and below it, and for rgb565 the chroma of its row pair, which is filtered
        // from the pairs above and below it, whose X pixels are interpolated from the pairs below them.
        int32_t j = y / 2;
        int32_t last = IM_MIN(y + 1, src->h - 1);

        if (color) {
            last = IM_MAX(last, IM_MIN((IM_MIN(j + 2, pairs - 1) * 2) + 1, src->h - 1));
        }

        // Copy the rows in order, which reads each one before the output overwrites it, sampling the stats of
        // each row pair when its second row is copied. The quads of each pair are computed once both of its rows
        // are copied, and the chroma of a pair once the quads of the pair below it are.
        while (copied < last) {
            int32_t r = ++copied;
            bool sample = stats && (r & 1) && !((r / 2) % stats_step);
            visp_line(&buf, src, r, &levels[r & 1], isp, sample ? stats : NULL);

            if (color && ((r & 1) || (r == (src->h - 1)))) {
                int32_t k = r / 2;
                visp_chroma_quads(&chroma, &buf, src->h, k);

                while (chroma_pair < ((k == (pairs - 1)) ? k : (k - 1))) {
                    visp_chroma_pair(&chroma, pairs, ++chroma_pair);
                }
            }
        }

        int32_t yu = vdebayer_mirror(y - 1, src->h);
        int32_t yd = vdebayer_mirror(y + 1, src->h);
        const uint8_t *u = buf.lines[yu % buf.count];
        const uint8_t *c = buf.lines[y % buf.count];
        const uint8_t *d = buf.lines[yd % buf.count];

        if (color) {
            // Both rows of a pair share its chroma.
            if (!(y & 1)) {
                visp_chroma_filter(&chroma, pairs, j);
            }

            uint8_t *ge = buf.planes.p[0];
            uint8_t *go = buf.planes.p[1];
            vdebayer_row_green(src->pixfmt, y, u, c, d, buf.shift, ge, go, buf.n);

            // VST2 needs word aligned rows, which odd widths don't have, so they're copied.
            uint16_t *row = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(dst, y);
            uint16_t *out = (((uintptr_t) row) & 3) ? chroma.row : row;

            if (offsets) {
                visp_rgb565_offsets(ge, go, &chroma, &coeffs, out, src->w);
            } else {
                visp_rgb565(ge, go, &chroma, &coeffs, out, src->w);
            }

            if (out != row) {
                vmemcpy_16(row, out, src->w * sizeof(uint16_t));
            }
        } else {
            vdebayer_row(src->pixfmt, y, u, c, d, buf.shift, &buf.planes, buf.n);
            visp_grayscale(&buf.planes, &coeffs, IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(dst, y), src->w);
        }
    }

    if (color) {
        uma_free(chroma.mem);
    }

    uma_free(buf.mem);
}
