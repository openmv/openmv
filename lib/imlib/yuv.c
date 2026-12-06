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
 * Deyuv Functions
 */
#include "imlib.h"
#include "simd.h"

pixformat_t imlib_yuv_shift(pixformat_t pixfmt, int x) {
    if (x % 2) {
        return (pixfmt == PIXFORMAT_YUV422) ? PIXFORMAT_YVU422 : PIXFORMAT_YUV422;
    }

    return pixfmt;
}

#if (__ARM_ARCH >= 8)
// The loop of vdeyuv_line_rgb565(), with the chroma order (yuv) known at compile time.
static inline void vdeyuv_rgb565(int n, const uint16_t *src_row_ptr, uint16_t *dst_row_ptr, bool yuv) {
    // Counting down the remaining pixels lets the compiler use a tail predicated loop.
    for (; n > 0; n -= UINT16_VECTOR_SIZE, src_row_ptr += UINT16_VECTOR_SIZE, dst_row_ptr += UINT16_VECTOR_SIZE) {
        v128_predicate_t pred = vpredicate_16(n);

        // Each 16-bit lane is MSB [C, Y] LSB, and each 32-bit lane is a pixel pair.
        v128_t pixels = vldr_u16_pred(src_row_ptr, pred);
        v128_t y = vuxtb16(pixels);
        // Flipping the top bit and sign extending gives C - 128.
        v128_t c = vsxtb16_ror8(veor_u32(pixels, vdup_u16(0x8000)));

        // Duplicate the first and second chroma value of each pair to both pixels.
        v128_t c0 = vpkhbt(c, c);
        v128_t c1 = vpkhtb(c, c);
        v128_t u = yuv ? c0 : c1;
        v128_t v = yuv ? c1 : c0;

        v128_t ry = vasr_s16(vmul_n_s16(u, 179), 7);
        v128_t gy = vasr_s16(vmla_n_s16(u, 91, vmul_n_s16(v, 44)), 7);
        v128_t by = vasr_s16(vmul_n_s16(v, 227), 7);

        // Clamp each channel to 0..255 into the top byte of its lane (the bottom byte is
        // don't care), then pack: keep the top 5 bits of R, insert the top 6 bits of G below
        // them, and the top 5 bits of B below those.
        v128_t r = vadd_s16(y, ry);
        v128_t g = vsub_s16(y, gy);
        v128_t b = vadd_s16(y, by);
        r = vusat_s16_narrow_u8_hi(r, r, 0);
        g = vusat_s16_narrow_u8_hi(g, g, 0);
        b = vusat_s16_narrow_u8_hi(b, b, 0);
        v128_t rgb565 = vsri_u16(vsri_u16(r, g, 5), b, 11);
        vstr_u16_pred(dst_row_ptr, rgb565, pred);
    }
}

// Converts the pixel pairs that don't start on the last column to RGB565, with the same math as
// imlib_deyuv_line(), and returns the x position for imlib_deyuv_line() to continue from. The
// source row is loaded before the destination row is stored, so the conversion can be in place.
static int vdeyuv_line_rgb565(int x_start, int x_end, int y_row, uint16_t *dst_row_ptr, image_t *src) {
    int src_w = src->w;
    uint16_t *src_row_ptr = ((uint16_t *) src->data) + (y_row * src_w);
    bool yuv = (src->pixfmt == PIXFORMAT_YUV422);

    // An odd start column is the second pixel of a pair, so convert that pair on its own and
    // keep only the second pixel, then continue from the even column after it.
    if ((x_start % 2) && (x_start < x_end)) {
        uint16_t pair[UINT16_VECTOR_SIZE];
        vdeyuv_rgb565(2, src_row_ptr + x_start - 1, pair, yuv);
        dst_row_ptr[x_start] = pair[1];
        x_start += 1;
    }

    int x_limit = IM_MIN(x_end, src_w - 1);

    if (x_limit <= x_start) {
        return x_start;
    }

    // Pixel pairs start at x_start, x_start + 2, ... and both pixels of each pair are written.
    int n = ((x_limit - x_start + 1) / 2) * 2;
    src_row_ptr += x_start;
    dst_row_ptr += x_start;

    if (yuv) {
        vdeyuv_rgb565(n, src_row_ptr, dst_row_ptr, true);
    } else {
        vdeyuv_rgb565(n, src_row_ptr, dst_row_ptr, false);
    }

    return x_start + n;
}
#endif

void imlib_deyuv_line(int x_start, int x_end, int y_row, void *dst_row_ptr, pixformat_t pixfmt, image_t *src) {
    int shift = (src->pixfmt == PIXFORMAT_YUV422) ? 16 : 0;
    int src_w = src->w, w_limit = src_w - 1;

    uint16_t *rowptr_yuv = ((uint16_t *) src->data) + (y_row * src_w);

    #if (__ARM_ARCH >= 8)
    if (pixfmt == PIXFORMAT_RGB565) {
        x_start = vdeyuv_line_rgb565(x_start, x_end, y_row, dst_row_ptr, src);
    }
    #endif

    // YUV pixels share their chroma in pairs that start on even columns, so start from the pair
    // of the first pixel and skip the pixel before an odd start column.
    // If the image is an odd width this will go for the last loop and we drop the last column.
    for (int x = x_start & ~1; x < x_end; x += 2) {
        int32_t row_yuv; // signed

        // keep pixels in bounds
        if (x >= w_limit) {
            if (src_w >= 2) {
                uint32_t temp = *((uint32_t *) (rowptr_yuv + x - 1));
                row_yuv = ((temp & 0xff00) << 16) | (temp & 0xff0000) | (temp >> 16);
            } else {
                row_yuv = *((uint16_t *) (rowptr_yuv + x));
                row_yuv = ((row_yuv & 0xff) << 16) | 0x80000000;
            }
        } else {
            row_yuv = *((uint32_t *) (rowptr_yuv + x));
        }

        int y0 = row_yuv & 0xff, y1 = (row_yuv >> 16) & 0xff;

        switch (pixfmt) {
            case PIXFORMAT_BINARY: {
                uint32_t *row_ptr_32 = (uint32_t *) dst_row_ptr;
                if (x >= x_start) {
                    IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr_32, x, (y0 >> 7));
                }

                if (x != w_limit) {
                    IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr_32, x + 1, (y1 >> 7));
                }

                break;
            }
            case PIXFORMAT_GRAYSCALE: {
                uint8_t *row_ptr_8 = (uint8_t *) dst_row_ptr;
                if (x >= x_start) {
                    IMAGE_PUT_GRAYSCALE_PIXEL_FAST(row_ptr_8, x, y0);
                }

                if (x != w_limit) {
                    IMAGE_PUT_GRAYSCALE_PIXEL_FAST(row_ptr_8, x + 1, y1);
                }

                break;
            }
            case PIXFORMAT_RGB565: {
                uint16_t *row_ptr_16 = (uint16_t *) dst_row_ptr;

                // R = Y + (1.40200 * U)
                // G = Y - (0.34414 * V) - (0.71414 * U)
                // B = Y + (1.77200 * V)

                // R = Y + ((179 * U) >> 7)
                // G = Y - (((44 * V) - (91 * U)) >> 7)
                // B = Y + ((227 * V) >> 7)

                row_yuv ^= 0x80008000;

                int u = (row_yuv << shift) >> 24; // signed bit extraction
                int v = (row_yuv << (16 - shift)) >> 24; // signed bit extraction

                int ry = (179 * u) >> 7;
                int gy = ((44 * v) + (91 * u)) >> 7;
                int by = (227 * v) >> 7;

                int r0 = y0 + ry, g0 = y0 - gy, b0 = y0 + by;
                r0 = __USAT(r0, 8);
                g0 = __USAT(g0, 8);
                b0 = __USAT(b0, 8);
                int rgb565_0 = COLOR_R8_G8_B8_TO_RGB565(r0, g0, b0);
                if (x >= x_start) {
                    IMAGE_PUT_RGB565_PIXEL_FAST(row_ptr_16, x, rgb565_0);
                }

                if (x != w_limit) {
                    int r1 = y1 + ry, g1 = y1 - gy, b1 = y1 + by;
                    r1 = __USAT(r1, 8);
                    g1 = __USAT(g1, 8);
                    b1 = __USAT(b1, 8);
                    int rgb565_1 = COLOR_R8_G8_B8_TO_RGB565(r1, g1, b1);
                    IMAGE_PUT_RGB565_PIXEL_FAST(row_ptr_16, x + 1, rgb565_1);
                }

                break;
            }
            default: {
                break;
            }
        }
    }
}

void imlib_deyuv_image(image_t *dst, image_t *src) {
    for (int y = 0, src_w = src->w, src_h = src->h; y < src_h; y++) {
        void *row_ptr = NULL;

        switch (dst->pixfmt) {
            case PIXFORMAT_BINARY: {
                row_ptr = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(dst, y);
                break;
            }
            case PIXFORMAT_GRAYSCALE: {
                row_ptr = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(dst, y);
                break;
            }
            case PIXFORMAT_RGB565: {
                row_ptr = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(dst, y);
                break;
            }
        }

        imlib_deyuv_line(0, src_w, y, row_ptr, dst->pixfmt, src);
    }
}

// Converts two RGB565 rows of n pixels (n even) to NV12: a Y row for each, and one UV row (Cb Cr
// pairs) for each 2x2 block. Y and UV are computed from the 5 and 6-bit fields, with the
// COLOR_RGB888_TO_Y/U/V coefficients scaled to the field widths, which is within 1 of converting
// the 8-bit values (Y for all RGB565 values, measured).
#define NV12_Y_R    (625)       // ~38 * 33 / 4 * 2, Y fits in 16 bits
#define NV12_Y_G    (608)       // ~75 * 65 / 16 * 2
#define NV12_Y_B    (245)       // ~15 * 33 / 4 * 2
#define NV12_Y_SHIFT (8)
#define NV12_U_R    (-2772)     // -21 * 33 * 4
#define NV12_U_G    (-2795)     // -43 * 65
#define NV12_U_B    (8448)      // 64 * 33 * 4
#define NV12_V_R    (8448)      // 64 * 33 * 4
#define NV12_V_G    (-3510)     // -54 * 65
#define NV12_V_B    (-1320)     // -10 * 33 * 4
#define NV12_UV_SHIFT (13)      // 9 for the 4 pixel sum and 128 scale, 4 for the field scaling

#if (__ARM_ARCH >= 8)
// Splits 8 RGB565 pixels into 5/6/5-bit fields, one per 16-bit lane.
static inline void vnv12_fields(v128_t p, v128_t *r, v128_t *g, v128_t *b) {
    *r = vlsr_u16(p, 11);
    *g = vlsr_u16(vlsl_u16(p, 5), 10);
    *b = vlsr_u16(vlsl_u16(p, 11), 11);
}

// Converts a row of RGB565 pixels to Y.
static void vnv12_luma(const uint16_t *row, int n, uint8_t *y) {
    for (; n > 0; n -= UINT16_VECTOR_SIZE, row += UINT16_VECTOR_SIZE, y += UINT16_VECTOR_SIZE) {
        v128_predicate_t pred = vpredicate_16(n);
        v128_t r, g, b;
        vnv12_fields(vldr_u16_pred(row, pred), &r, &g, &b);
        v128_t luma = vmul_n_u16(r, NV12_Y_R);
        luma = vmla_n_u16(g, NV12_Y_G, luma);
        luma = vmla_n_u16(b, NV12_Y_B, luma);
        vstr_u16_narrow_u8_pred(y, vlsr_u16(luma, NV12_Y_SHIFT), pred);
    }
}
#endif

void imlib_rgb565_to_nv12_rows(const uint16_t *row0, const uint16_t *row1, int n,
                               uint8_t *y0, uint8_t *y1, uint8_t *uv) {
    #if (__ARM_ARCH >= 8)
    // Y and UV in separate passes, which keeps each loop within the vector registers. The rows
    // are still in the cache for the second pass.
    vnv12_luma(row0, n, y0);
    vnv12_luma(row1, n, y1);

    for (; n > 0; n -= UINT16_VECTOR_SIZE, row0 += UINT16_VECTOR_SIZE, row1 += UINT16_VECTOR_SIZE,
         uv += UINT16_VECTOR_SIZE) {
        v128_predicate_t pred = vpredicate_16(n);
        v128_t r, g, b, r1, g1, b1;
        vnv12_fields(vldr_u16_pred(row0, pred), &r, &g, &b);
        vnv12_fields(vldr_u16_pred(row1, pred), &r1, &g1, &b1);

        // Sum each 2x2 block: both rows, then the two pixels of each 32-bit lane.
        r = vadd_s16(r, r1);
        g = vadd_s16(g, g1);
        b = vadd_s16(b, b1);
        r = vadd_u32(vuxtb32(r), vlsr_u32(r, 16));
        g = vadd_u32(vuxtb32(g), vlsr_u32(g, 16));
        b = vadd_u32(vuxtb32(b), vlsr_u32(b, 16));

        v128_t u = vmul_n_s32(r, NV12_U_R);
        u = vmla_n_s32(g, NV12_U_G, u);
        u = vmla_n_s32(b, NV12_U_B, u);
        u = vadd_s32(vasr_s32(u, NV12_UV_SHIFT), vdup_s32(128));
        v128_t v = vmul_n_s32(r, NV12_V_R);
        v = vmla_n_s32(g, NV12_V_G, v);
        v = vmla_n_s32(b, NV12_V_B, v);
        v = vadd_s32(vasr_s32(v, NV12_UV_SHIFT), vdup_s32(128));

        // MSB [V, U] LSB in each 32-bit lane, stored as U V bytes.
        vstr_u16_narrow_u8_pred(uv, vpkhbt(u, v), pred);
    }
    #else
    for (int x = 0; x < n; x += 2) {
        int r = 0, g = 0, b = 0;
        const uint16_t p[4] = { row0[x], row0[x + 1], row1[x], row1[x + 1] };
        uint8_t *luma[4] = { y0 + x, y0 + x + 1, y1 + x, y1 + x + 1 };
        for (int i = 0; i < 4; i++) {
            int pr = p[i] >> 11, pg = (p[i] >> 5) & 0x3f, pb = p[i] & 0x1f;
            *luma[i] = (pr * NV12_Y_R + pg * NV12_Y_G + pb * NV12_Y_B) >> NV12_Y_SHIFT;
            r += pr;
            g += pg;
            b += pb;
        }
        uv[x] = ((r * NV12_U_R + g * NV12_U_G + b * NV12_U_B) >> NV12_UV_SHIFT) + 128;
        uv[x + 1] = ((r * NV12_V_R + g * NV12_V_G + b * NV12_V_B) >> NV12_UV_SHIFT) + 128;
    }
    #endif
}
