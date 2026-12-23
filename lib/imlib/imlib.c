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
 * Image library.
 */
#include <float.h>
#include <stdlib.h>
#include "py/obj.h"
#include "py/runtime.h"

#include "font.h"
#include "array.h"
#include "file_utils.h"
#include "imlib.h"
#include "omv_common.h"
#include "omv_gpu.h"
#include "board_config.h"
#include "simd.h"

#ifdef IMLIB_ENABLE_GAMMA_LUT
uint8_t gamma_table[256];
#endif

uint32_t imlib_last_poll_cyc;

void imlib_init() {
    omv_cycles_init();
    #if (OMV_GPU_ENABLE == 1)
    omv_gpu_init();
    #endif
    #if (OMV_JPEG_CODEC_ENABLE == 1)
    imlib_hardware_jpeg_init();
    #endif
    #if (OMV_VENC_CODEC_ENABLE == 1)
    imlib_hardware_venc_init();
    #endif
}

void imlib_deinit() {
    #if (OMV_GPU_ENABLE == 1)
    omv_gpu_deinit();
    #endif
    #if (OMV_JPEG_CODEC_ENABLE == 1)
    imlib_hardware_jpeg_deinit();
    #endif
    #if (OMV_VENC_CODEC_ENABLE == 1)
    imlib_hardware_venc_deinit();
    #endif
}

#ifdef IMLIB_ENABLE_GAMMA_LUT
// brightness: -1.0 to 1.0, contrast: 0.0 to 2.0, gamma: 0.0 to inf.
void imlib_update_gamma_table(float brightness, float contrast, float gamma) {
    for (int i = 0; i < 256; i++) {
        int v = fast_roundf((powf(i / 255.0f, 1.0f / gamma) * contrast + brightness) * 255.0f);
        gamma_table[i] = IM_CLAMP(v, 0, 255);
    }
}
#endif

int imlib_ksize_to_n(int ksize) {
    return ((ksize * 2) + 1) * ((ksize * 2) + 1);
}

/////////////////
// Point Stuff //
/////////////////

void point_init(point_t *ptr, int x, int y) {
    ptr->x = x;
    ptr->y = y;
}

void point_rotate(int x, int y, float r, int center_x, int center_y, int16_t *new_x, int16_t *new_y) {
    x -= center_x;
    y -= center_y;
    *new_x = (x * cosf(r)) - (y * sinf(r)) + center_x;
    *new_y = (x * sinf(r)) + (y * cosf(r)) + center_y;
}

// Finds the smallest rectangle around a convex polygon, whose points are in order. One of its sides
// lies on an edge of the polygon, so each edge is tried, projecting the points onto it.
void point_min_area_rectangle(point_t *corners, point_t *new_corners, int corners_len) {
    float best_area = FLT_MAX;

    for (int i = 0; i < corners_len; i++) {
        point_t *p = &corners[i];
        point_t *q = &corners[(i + 1) % corners_len];
        int ex = q->x - p->x;
        int ey = q->y - p->y;
        if (!ex && !ey) {
            ex = 1;
        }

        // The extents along the edge and across it, scaled by its length, which is divided out after.
        int u_min = 0;
        int u_max = 0;
        int v_min = 0;
        int v_max = 0;
        for (int j = 0; j < corners_len; j++) {
            int dx = corners[j].x - p->x;
            int dy = corners[j].y - p->y;
            int u = (dx * ex) + (dy * ey);
            int v = (dy * ex) - (dx * ey);
            u_min = IM_MIN(u_min, u);
            u_max = IM_MAX(u_max, u);
            v_min = IM_MIN(v_min, v);
            v_max = IM_MAX(v_max, v);
        }

        float len = fast_sqrtf((ex * ex) + (ey * ey));
        float ux = ex / len;
        float uy = ey / len;
        float area = (((u_max - u_min) / len) + 1) * (((v_max - v_min) / len) + 1);
        if (area < best_area) {
            float u_list[4] = {u_min / len, u_max / len, u_max / len, u_min / len};
            float v_list[4] = {v_min / len, v_min / len, v_max / len, v_max / len};
            best_area = area;
            for (int j = 0; j < 4; j++) {
                new_corners[j].x = fast_roundf(p->x + u_list[j] * ux - v_list[j] * uy);
                new_corners[j].y = fast_roundf(p->y + u_list[j] * uy + v_list[j] * ux);
            }
        }
    }
}

// Finds the smallest circle around points, with Welzl's algorithm done incrementally.
void point_min_enclosing_circle(point_t *points, int len, float *cx, float *cy, float *r) {
    float x = 0;
    float y = 0;
    float r2 = -1;

#define OUTSIDE(p) ((((p).x - x) * ((p).x - x)) + (((p).y - y) * ((p).y - y)) > (r2 + 1e-3f))

    for (int i = 0; i < len; i++) {
        if (!OUTSIDE(points[i])) {
            continue;
        }
        x = points[i].x;
        y = points[i].y;
        r2 = 0;
        for (int j = 0; j < i; j++) {
            if (!OUTSIDE(points[j])) {
                continue;
            }
            x = (points[i].x + points[j].x) / 2.0f;
            y = (points[i].y + points[j].y) / 2.0f;
            r2 = (points[i].x - x) * (points[i].x - x) + (points[i].y - y) * (points[i].y - y);
            for (int k = 0; k < j; k++) {
                if (!OUTSIDE(points[k])) {
                    continue;
                }
                // The circle through all three points.
                float ax = points[i].x;
                float ay = points[i].y;
                float bx = points[j].x - ax;
                float by = points[j].y - ay;
                float qx = points[k].x - ax;
                float qy = points[k].y - ay;
                float d = 2 * (bx * qy - by * qx);
                if (d == 0) {
                    continue;
                }
                float b2 = bx * bx + by * by;
                float q2 = qx * qx + qy * qy;
                float ux = (qy * b2 - by * q2) / d;
                float uy = (bx * q2 - qx * b2) / d;
                x = ax + ux;
                y = ay + uy;
                r2 = ux * ux + uy * uy;
            }
        }
    }

    #undef OUTSIDE

    *cx = x;
    *cy = y;
    *r = fast_sqrtf(IM_MAX(r2, 0));
}

// The area of the polygon through the points.
float point_polygon_area(point_t *points, int len) {
    int64_t area = 0;
    for (int i = 0; i < len; i++) {
        point_t *p = &points[i];
        point_t *q = &points[(i + 1) % len];
        area += (p->x * q->y) - (q->x * p->y);
    }
    return fabsf(area / 2.0f);
}

// The perimeter of the polygon through the points.
float point_polygon_perimeter(point_t *points, int len) {
    float perimeter = 0;
    for (int i = 0; (len > 1) && (i < len); i++) {
        point_t *p = &points[i];
        point_t *q = &points[(i + 1) % len];
        perimeter += fast_sqrtf(((q->x - p->x) * (q->x - p->x)) + ((q->y - p->y) * (q->y - p->y)));
    }
    return perimeter;
}

// The number of pixels in the polygon through the centers of pixels, from Pick's theorem: its area,
// plus half of the pixels on its edges, plus one.
float point_polygon_pixels(point_t *points, int len) {
    int boundary = 0;
    for (int i = 0; i < len; i++) {
        point_t *p = &points[i];
        point_t *q = &points[(i + 1) % len];
        int a = abs(q->x - p->x);
        int b = abs(q->y - p->y);
        while (b) {
            int t = a % b;
            a = b;
            b = t;
        }
        boundary += a;
    }
    return point_polygon_area(points, len) + boundary / 2.0f + 1;
}

////////////////
// Line Stuff //
////////////////

// http://www.skytopia.com/project/articles/compsci/clipping.html
bool lb_clip_line(line_t *l, int x, int y, int w, int h) {
    // line is drawn if this returns true
    int xdelta = l->x2 - l->x1, ydelta = l->y2 - l->y1, p[4], q[4];
    float umin = 0, umax = 1;

    p[0] = -(xdelta);
    p[1] = +(xdelta);
    p[2] = -(ydelta);
    p[3] = +(ydelta);

    q[0] = l->x1 - (x);
    q[1] = (x + w - 1) - l->x1;
    q[2] = l->y1 - (y);
    q[3] = (y + h - 1) - l->y1;

    for (int i = 0; i < 4; i++) {
        if (p[i]) {
            float u = ((float) q[i]) / ((float) p[i]);

            if (p[i] < 0) {
                // outside to inside
                if (u > umax) {
                    return false;
                }
                if (u > umin) {
                    umin = u;
                }
            }

            if (p[i] > 0) {
                // inside to outside
                if (u < umin) {
                    return false;
                }
                if (u < umax) {
                    umax = u;
                }
            }

        } else if (q[i] < 0) {
            return false;
        }
    }

    if (umax < umin) {
        return false;
    }

    int x1_c = l->x1 + (xdelta * umin);
    int y1_c = l->y1 + (ydelta * umin);
    int x2_c = l->x1 + (xdelta * umax);
    int y2_c = l->y1 + (ydelta * umax);
    l->x1 = x1_c;
    l->y1 = y1_c;
    l->x2 = x2_c;
    l->y2 = y2_c;

    return true;
}

/////////////////////
// Rectangle Stuff //
/////////////////////

void rectangle_init(rectangle_t *ptr, int x, int y, int w, int h) {
    ptr->x = x;
    ptr->y = y;
    ptr->w = w;
    ptr->h = h;
}

bool rectangle_overlap(rectangle_t *ptr0, rectangle_t *ptr1) {
    int x0 = ptr0->x;
    int y0 = ptr0->y;
    int w0 = ptr0->w;
    int h0 = ptr0->h;
    int x1 = ptr1->x;
    int y1 = ptr1->y;
    int w1 = ptr1->w;
    int h1 = ptr1->h;
    return (x0 < (x1 + w1)) && (y0 < (y1 + h1)) && (x1 < (x0 + w0)) && (y1 < (y0 + h0));
}

void rectangle_intersected(rectangle_t *dst, rectangle_t *src) {
    int leftX = IM_MAX(dst->x, src->x);
    int topY = IM_MAX(dst->y, src->y);
    int rightX = IM_MIN(dst->x + dst->w, src->x + src->w);
    int bottomY = IM_MIN(dst->y + dst->h, src->y + src->h);
    dst->x = leftX;
    dst->y = topY;
    dst->w = rightX - leftX;
    dst->h = bottomY - topY;
}

void rectangle_united(rectangle_t *dst, rectangle_t *src) {
    int leftX = IM_MIN(dst->x, src->x);
    int topY = IM_MIN(dst->y, src->y);
    int rightX = IM_MAX(dst->x + dst->w, src->x + src->w);
    int bottomY = IM_MAX(dst->y + dst->h, src->y + src->h);
    dst->x = leftX;
    dst->y = topY;
    dst->w = rightX - leftX;
    dst->h = bottomY - topY;
}

/////////////////
// Image Stuff //
/////////////////

void image_alloc(image_t *img, size_t size) {
    // Align the memory size to cache line.
    size = OMV_ALIGN_TO(size, OMV_CACHE_LINE_SIZE);
    // Allocate extra to align the pointer.
    img->_raw = m_malloc(size + OMV_CACHE_LINE_SIZE - 1);
    // Align the memory address to cache line.
    img->data = (void *) OMV_ALIGN_TO(img->_raw, OMV_CACHE_LINE_SIZE);
}

void image_alloc0(image_t *img, size_t size) {
    image_alloc(img, size);
    memset(img->data, 0, size);
}

size_t image_line_size(image_t *ptr) {
    switch (ptr->pixfmt) {
        case PIXFORMAT_BINARY: {
            return IMAGE_BINARY_LINE_LEN_BYTES(ptr);
        }
        case PIXFORMAT_GRAYSCALE:
        case PIXFORMAT_BAYER_ANY: {
            // re-use
            return IMAGE_GRAYSCALE_LINE_LEN_BYTES(ptr);
        }
        case PIXFORMAT_RGB565:
        case PIXFORMAT_YUV_ANY: {
            // re-use
            return IMAGE_RGB565_LINE_LEN_BYTES(ptr);
        }
        default: {
            return 0;
        }
    }
}

size_t image_size(image_t *ptr) {
    switch (ptr->pixfmt) {
        case PIXFORMAT_BINARY: {
            return IMAGE_BINARY_LINE_LEN_BYTES(ptr) * ptr->h;
        }
        case PIXFORMAT_GRAYSCALE:
        case PIXFORMAT_BAYER_ANY: {
            // re-use
            return IMAGE_GRAYSCALE_LINE_LEN_BYTES(ptr) * ptr->h;
        }
        case PIXFORMAT_RGB565:
        case PIXFORMAT_YUV_ANY: {
            // re-use
            return IMAGE_RGB565_LINE_LEN_BYTES(ptr) * ptr->h;
        }
        case PIXFORMAT_COMPRESSED_ANY: {
            return ptr->size;
        }
        default: {
            return 0;
        }
    }
}

bool image_get_mask_pixel(image_t *ptr, int x, int y) {
    if ((0 <= x) && (x < ptr->w) && (0 <= y) && (y < ptr->h)) {
        switch (ptr->pixfmt) {
            case PIXFORMAT_BINARY: {
                return IMAGE_GET_BINARY_PIXEL(ptr, x, y);
            }
            case PIXFORMAT_GRAYSCALE: {
                return COLOR_GRAYSCALE_TO_BINARY(IMAGE_GET_GRAYSCALE_PIXEL(ptr, x, y));
            }
            case PIXFORMAT_RGB565: {
                return COLOR_RGB565_TO_BINARY(IMAGE_GET_RGB565_PIXEL(ptr, x, y));
            }
            default: {
                return false;
            }
        }
    }

    return false;
}

// Gamma uncompress
extern const float xyz_table[256];

const int8_t kernel_gauss_3[3 * 3] = {
    1, 2, 1,
    2, 4, 2,
    1, 2, 1,
};

const int8_t kernel_gauss_5[5 * 5] = {
    1,  4,  6,  4, 1,
    4, 16, 24, 16, 4,
    6, 24, 36, 24, 6,
    4, 16, 24, 16, 4,
    1,  4,  6,  4, 1
};

const int kernel_laplacian_3[3 * 3] = {
    -1, -1, -1,
    -1,  8, -1,
    -1, -1, -1
};

const int kernel_high_pass_3[3 * 3] = {
    -1, -1, -1,
    -1, +8, -1,
    -1, -1, -1
};

// This function fills a grayscale image from an array of floating point numbers that are scaled
// between min and max. The image w*h must equal the floating point array w*h.
void imlib_fill_image_from_float(image_t *img, int w, int h, float *data, float min, float max,
                                 bool mirror, bool flip, bool dst_transpose, bool src_transpose) {
    float tmp = min;
    min = (min < max) ? min : max;
    max = (max > tmp) ? max : tmp;

    float diff = 255.f / (max - min);
    int w_1 = w - 1;
    int h_1 = h - 1;

    if (!src_transpose) {
        for (int y = 0; y < h; y++) {
            int y_dst = flip ? (h_1 - y) : y;
            float *raw_row = data + (y * w);
            uint8_t *row_pointer = ((uint8_t *) img->data) + (y_dst * w);
            uint8_t *t_row_pointer = ((uint8_t *) img->data) + y_dst;

            for (int x = 0; x < w; x++) {
                int x_dst = mirror ? (w_1 - x) : x;
                float raw = raw_row[x];

                if (raw < min) {
                    raw = min;
                }

                if (raw > max) {
                    raw = max;
                }

                int pixel = fast_roundf((raw - min) * diff);
                pixel = __USAT(pixel, 8);

                if (!dst_transpose) {
                    row_pointer[x_dst] = pixel;
                } else {
                    t_row_pointer[x_dst * h] = pixel;
                }
            }
        }
    } else {
        for (int x = 0; x < w; x++) {
            int x_dst = mirror ? (w_1 - x) : x;
            float *raw_row = data + (x * h);
            uint8_t *t_row_pointer = ((uint8_t *) img->data) + (x_dst * h);
            uint8_t *row_pointer = ((uint8_t *) img->data) + x_dst;

            for (int y = 0; y < h; y++) {
                int y_dst = flip ? (h_1 - y) : y;
                float raw = raw_row[y];

                if (raw < min) {
                    raw = min;
                }

                if (raw > max) {
                    raw = max;
                }

                int pixel = fast_roundf((raw - min) * diff);
                pixel = __USAT(pixel, 8);

                if (!dst_transpose) {
                    row_pointer[y_dst * w] = pixel;
                } else {
                    t_row_pointer[y_dst] = pixel;
                }
            }
        }
    }
}

// This function fills a grayscale image from an array of lepton 8/14/16-bit values that are scaled
// between min and max. The image w*h must equal the floating point array w*h.
void imlib_fill_image_from_lepton(image_t *img, int w, int h, uint16_t *data, float min, float max,
                                  bool auto_range, bool radiometric, int kelvin_offset,
                                  bool mirror, bool flip, bool transpose) {
    int new_min;
    int new_max;

    if (auto_range) {
        new_min = INT_MAX;
        new_max = INT_MIN;

        for (int i = 0; i < w * h; i++) {
            int temp = data[i];

            if (!radiometric) {
                temp = (temp - 8192) + kelvin_offset;
            }

            if (temp < new_min) {
                new_min = temp;
            }

            if (temp > new_max) {
                new_max = temp;
            }
        }
    } else {
        float tmp = min;
        min = (min < max) ? min : max;
        max = (max > tmp) ? max : tmp;
        new_min = fast_roundf((min + 273.15f) * 100.f); // to kelvin
        new_max = fast_roundf((max + 273.15f) * 100.f); // to kelvin
    }

    float diff = 255.f / (new_max - new_min);

    for (int y = 0; y < h; y++) {
        int y_dst = flip ? (h - 1 - y) : y;
        const uint16_t *raw_row = data + (y * w);
        uint8_t *row_pointer = ((uint8_t *) img->data) + (y_dst * w);
        uint8_t *t_row_pointer = ((uint8_t *) img->data) + y_dst;

        for (int x = 0; x < w; x++) {
            int x_dst = mirror ? (w - 1 - x) : x;
            int raw = raw_row[x];

            if (!radiometric) {
                raw = (raw - 8192) + kelvin_offset;
            }

            if (raw < new_min) {
                raw = new_min;
            }

            if (raw > new_max) {
                raw = new_max;
            }

            int pixel = __USAT(fast_roundf((raw - new_min) * diff), 8);

            if (!transpose) {
                row_pointer[x_dst] = pixel;
            } else {
                t_row_pointer[x_dst * h] = pixel;
            }
        }
    }
}

int8_t imlib_rgb565_to_l(uint16_t pixel) {
    float r_lin = xyz_table[COLOR_RGB565_TO_R8(pixel)];
    float g_lin = xyz_table[COLOR_RGB565_TO_G8(pixel)];
    float b_lin = xyz_table[COLOR_RGB565_TO_B8(pixel)];

    float y = ((r_lin * 0.2126f) + (g_lin * 0.7152f) + (b_lin * 0.0722f)) * (1.0f / 100.000f);

    y = (y > 0.008856f) ? fast_cbrtf(y) : ((y * 7.787037f) + 0.137931f);

    return IM_CLAMP(fast_floorf(116 * y) - 16, COLOR_L_MIN, COLOR_L_MAX);
}

int8_t imlib_rgb565_to_a(uint16_t pixel) {
    float r_lin = xyz_table[COLOR_RGB565_TO_R8(pixel)];
    float g_lin = xyz_table[COLOR_RGB565_TO_G8(pixel)];
    float b_lin = xyz_table[COLOR_RGB565_TO_B8(pixel)];

    float x = ((r_lin * 0.4124f) + (g_lin * 0.3576f) + (b_lin * 0.1805f)) * (1.0f / 095.047f);
    float y = ((r_lin * 0.2126f) + (g_lin * 0.7152f) + (b_lin * 0.0722f)) * (1.0f / 100.000f);

    x = (x > 0.008856f) ? fast_cbrtf(x) : ((x * 7.787037f) + 0.137931f);
    y = (y > 0.008856f) ? fast_cbrtf(y) : ((y * 7.787037f) + 0.137931f);

    return __SSAT(fast_floorf(500 * (x - y)), 8);
}

int8_t imlib_rgb565_to_b(uint16_t pixel) {
    float r_lin = xyz_table[COLOR_RGB565_TO_R8(pixel)];
    float g_lin = xyz_table[COLOR_RGB565_TO_G8(pixel)];
    float b_lin = xyz_table[COLOR_RGB565_TO_B8(pixel)];

    float y = ((r_lin * 0.2126f) + (g_lin * 0.7152f) + (b_lin * 0.0722f)) * (1.0f / 100.000f);
    float z = ((r_lin * 0.0193f) + (g_lin * 0.1192f) + (b_lin * 0.9505f)) * (1.0f / 108.883f);

    y = (y > 0.008856f) ? fast_cbrtf(y) : ((y * 7.787037f) + 0.137931f);
    z = (z > 0.008856f) ? fast_cbrtf(z) : ((z * 7.787037f) + 0.137931f);

    return __SSAT(fast_floorf(200 * (y - z)), 8);
}

// https://en.wikipedia.org/wiki/Lab_color_space -> CIELAB-CIEXYZ conversions
// https://en.wikipedia.org/wiki/SRGB -> Specification of the transformation
uint16_t imlib_lab_to_rgb(uint8_t l, int8_t a, int8_t b) {
    float x = ((l + 16) * 0.008621f) + (a * 0.002f);
    float y = ((l + 16) * 0.008621f);
    float z = ((l + 16) * 0.008621f) - (b * 0.005f);

    x = ((x > 0.206897f) ? (x * x * x) : ((0.128419f * x) - 0.017713f)) * 095.047f;
    y = ((y > 0.206897f) ? (y * y * y) : ((0.128419f * y) - 0.017713f)) * 100.000f;
    z = ((z > 0.206897f) ? (z * z * z) : ((0.128419f * z) - 0.017713f)) * 108.883f;

    float r_lin = ((x * +3.2406f) + (y * -1.5372f) + (z * -0.4986f)) / 100.0f;
    float g_lin = ((x * -0.9689f) + (y * +1.8758f) + (z * +0.0415f)) / 100.0f;
    float b_lin = ((x * +0.0557f) + (y * -0.2040f) + (z * +1.0570f)) / 100.0f;

    r_lin = (r_lin > 0.0031308f) ? ((1.055f * powf(r_lin, 0.416666f)) - 0.055f) : (r_lin * 12.92f);
    g_lin = (g_lin > 0.0031308f) ? ((1.055f * powf(g_lin, 0.416666f)) - 0.055f) : (g_lin * 12.92f);
    b_lin = (b_lin > 0.0031308f) ? ((1.055f * powf(b_lin, 0.416666f)) - 0.055f) : (b_lin * 12.92f);

    uint32_t red = __USAT(fast_floorf(r_lin * COLOR_R8_MAX), 8);
    uint32_t green = __USAT(fast_floorf(g_lin * COLOR_G8_MAX), 8);
    uint32_t blue = __USAT(fast_floorf(b_lin * COLOR_B8_MAX), 8);

    return COLOR_R8_G8_B8_TO_RGB565(red, green, blue);
}

// https://en.wikipedia.org/wiki/YCbCr -> JPEG Conversion
uint16_t imlib_yuv_to_rgb(uint8_t y, int8_t u, int8_t v) {
    uint32_t r = __USAT(y + ((91881 * v) >> 16), 8);
    uint32_t g = __USAT(y - (((22554 * u) + (46802 * v)) >> 16), 8);
    uint32_t b = __USAT(y + ((116130 * u) >> 16), 8);

    return COLOR_R8_G8_B8_TO_RGB565(r, g, b);
}

////////////////////////////////////////////////////////////////////////////////

#if defined(IMLIB_ENABLE_IMAGE_FILE_IO)
typedef struct imlib_extension {
    const char *ext;
    save_image_format_t format;
} imlib_extension_t;

static const imlib_extension_t imlib_extensions[] = {
    { ".jpeg", FORMAT_JPG },
    { ".jpg",  FORMAT_JPG },
    { ".png",  FORMAT_PNG },
    { ".bmp",  FORMAT_BMP },
    { ".ppm",  FORMAT_PNM },
    { ".pgm",  FORMAT_PNM },
    { ".raw",  FORMAT_RAW },
};

// Case-insensitive suffix match. The suffix must be lower case.
static bool imlib_ends_with(const char *str, size_t len, const char *suffix) {
    size_t n = strlen(suffix);

    if (len < n) {
        return false;
    }

    for (str += len - n; n; n--, str++, suffix++) {
        char c = *str;
        if ((c >= 'A') && (c <= 'Z')) {
            c += 'a' - 'A';
        }
        if (c != *suffix) {
            return false;
        }
    }

    return true;
}

static save_image_format_t imlib_parse_extension(image_t *img, const char *path) {
    size_t len = strlen(path);
    const imlib_extension_t *e = NULL;

    for (size_t i = 0; i < OMV_ARRAY_SIZE(imlib_extensions); i++) {
        if (imlib_ends_with(path, len, imlib_extensions[i].ext)) {
            e = &imlib_extensions[i];
            break;
        }
    }

    if (e == NULL) {
        return FORMAT_DONT_CARE;
    }

    bool supported = true;

    switch (e->format) {
        // Compressed images are copied as-is, and can't be converted.
        case FORMAT_JPG:
            supported = !img->is_compressed || IM_IS_JPEG(img);
            break;
        case FORMAT_PNG:
            supported = !img->is_compressed || (img->pixfmt == PIXFORMAT_PNG);
            break;
        case FORMAT_BMP:
            // GRAYSCALE and RGB565 are written as-is, BAYER and YUV are converted to RGB565.
            supported = IM_IS_GS(img) || IM_IS_RGB565(img) || IM_IS_BAYER(img) || IM_IS_YUV(img);
            break;
        case FORMAT_PNM:
            // .pgm writes P5 from grayscale, .ppm writes P6 from RGB565.
            supported = (e->ext[2] == 'g') ? IM_IS_GS(img) : IM_IS_RGB565(img);
            break;
        case FORMAT_RAW:
            supported = IM_IS_BAYER(img);
            break;
        case FORMAT_DONT_CARE:
            // A new format won't compile until it's added here.
            break;
    }

    if (!supported) {
        mp_raise_msg_varg(&mp_type_OSError,
                          MP_ERROR_TEXT("Image can't be saved as %s"), e->ext);
    }

    return e->format;
}

bool imlib_read_geometry(file_t *fp, image_t *img, const char *path, img_read_settings_t *rs) {
    uint8_t magic[4];
    file_open(fp, path, FA_READ | FA_OPEN_EXISTING);
    file_read(fp, &magic, 4);
    file_close(fp);

    bool vflipped = false;
    if ((magic[0] == 'P')
        && ((magic[1] == '2') || (magic[1] == '3')
            || (magic[1] == '5') || (magic[1] == '6'))) {
        // PPM
        rs->format = FORMAT_PNM;
        file_open(fp, path, FA_READ | FA_OPEN_EXISTING);
        ppm_read_geometry(fp, img, path, &rs->ppm_rs);
    } else if ((magic[0] == 'B') && (magic[1] == 'M')) {
        // BMP
        rs->format = FORMAT_BMP;
        file_open(fp, path, FA_READ | FA_OPEN_EXISTING);
        vflipped = bmp_read_geometry(fp, img, path, &rs->bmp_rs);
    } else if ((magic[0] == 0xFF) && (magic[1] == 0xD8)) {
        // JPG
        rs->format = FORMAT_JPG;
        file_open(fp, path, FA_READ | FA_OPEN_EXISTING);
        jpeg_read_geometry(fp, img, path, &rs->jpg_rs);
    } else if ((magic[0] == 0x89) && (magic[1] == 0x50) && (magic[2] == 0x4E) && (magic[3] == 0x47)) {
        // PNG
        rs->format = FORMAT_PNG;
        file_open(fp, path, FA_READ | FA_OPEN_EXISTING);
        png_read_geometry(fp, img, path, &rs->png_rs);
    } else {
        file_raise_format(NULL);
    }
    imlib_parse_extension(img, path); // Enforce extension!
    return vflipped;
}
#endif  //IMLIB_ENABLE_IMAGE_FILE_IO

#if defined(IMLIB_ENABLE_IMAGE_FILE_IO)
void imlib_load_image(image_t *img, const char *path) {
    file_t fp;
    uint8_t magic[4];
    file_open(&fp, path, FA_READ | FA_OPEN_EXISTING);
    file_read(&fp, &magic, 4);
    file_close(&fp);

    if ((magic[0] == 'P')
        && ((magic[1] == '2') || (magic[1] == '3')
            || (magic[1] == '5') || (magic[1] == '6'))) {
        // PPM
        ppm_read(img, path);
    } else if ((magic[0] == 'B') && (magic[1] == 'M')) {
        // BMP
        bmp_read(img, path);
    } else if ((magic[0] == 0xFF) && (magic[1] == 0xD8)) {
        // JPEG
        jpeg_read(img, path);
    } else if ((magic[0] == 0x89) && (magic[1] == 0x50) && (magic[2] == 0x4E) && (magic[3] == 0x47)) {
        // PNG
        png_read(img, path);
    } else {
        file_raise_format(NULL);
    }
    imlib_parse_extension(img, path); // Enforce extension!
}

void imlib_save_image(image_t *img, const char *path, rectangle_t *roi, int quality) {
    switch (imlib_parse_extension(img, path)) {
        case FORMAT_BMP:
            bmp_write_subimg(img, path, roi);
            break;
        case FORMAT_PNM:
            ppm_write_subimg(img, path, roi);
            break;
        case FORMAT_RAW: {
            file_t fp;
            file_open(&fp, path, FA_WRITE | FA_CREATE_ALWAYS);
            file_write(&fp, img->data, img->w * img->h);
            file_close(&fp);
            break;
        }
        case FORMAT_JPG:
            jpeg_write(img, path, quality);
            break;
        case FORMAT_PNG:
            png_write(img, path);
            break;
        case FORMAT_DONT_CARE:
            // Path doesn't have an extension.
            if (IM_IS_JPEG(img)) {
                char *new_path = strcat(strcpy(uma_malloc(strlen(path) + 5, 0), path), ".jpg");
                jpeg_write(img, new_path, quality);
                uma_free(new_path);
            } else if (img->pixfmt == PIXFORMAT_PNG) {
                char *new_path = strcat(strcpy(uma_malloc(strlen(path) + 5, 0), path), ".png");
                png_write(img, new_path);
                uma_free(new_path);
            } else if (IM_IS_BAYER(img)) {
                file_t fp;
                char *new_path = strcat(strcpy(uma_malloc(strlen(path) + 5, 0), path), ".raw");
                file_open(&fp, new_path, FA_WRITE | FA_CREATE_ALWAYS);
                file_write(&fp, img->data, img->w * img->h);
                file_close(&fp);
                uma_free(new_path);
            } else {
                // RGB or GS, save as BMP.
                char *new_path = strcat(strcpy(uma_malloc(strlen(path) + 5, 0), path), ".bmp");
                bmp_write_subimg(img, new_path, roi);
                uma_free(new_path);
            }
            break;
    }
}
#endif //IMLIB_ENABLE_IMAGE_FILE_IO

////////////////////////////////////////////////////////////////////////////////

void imlib_zero(image_t *img, image_t *mask, bool invert) {
    switch (img->pixfmt) {
        case PIXFORMAT_BINARY: {
            for (int y = 0, yy = img->h; y < yy; y++) {
                uint32_t *row_ptr = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y);
                for (int x = 0, xx = img->w; x < xx; x++) {
                    if (image_get_mask_pixel(mask, x, y) ^ invert) {
                        IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr, x, 0);
                    }
                }
            }
            break;
        }
        case PIXFORMAT_GRAYSCALE: {
            for (int y = 0, yy = img->h; y < yy; y++) {
                uint8_t *row_ptr = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y);
                for (int x = 0, xx = img->w; x < xx; x++) {
                    if (image_get_mask_pixel(mask, x, y) ^ invert) {
                        IMAGE_PUT_GRAYSCALE_PIXEL_FAST(row_ptr, x, 0);
                    }
                }
            }
            break;
        }
        case PIXFORMAT_RGB565: {
            for (int y = 0, yy = img->h; y < yy; y++) {
                uint16_t *row_ptr = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y);
                for (int x = 0, xx = img->w; x < xx; x++) {
                    if (image_get_mask_pixel(mask, x, y) ^ invert) {
                        IMAGE_PUT_RGB565_PIXEL_FAST(row_ptr, x, 0);
                    }
                }
            }
            break;
        }
        default: {
            break;
        }
    }
}

#ifdef IMLIB_ENABLE_LENS_CORR
// A simple algorithm for correcting lens distortion.
// See http://www.tannerhelland.com/4743/simple-algorithm-correcting-lens-distortion/
void imlib_lens_corr(image_t *img, float strength, float zoom, float x_corr, float y_corr) {
    int w = img->w;
    int h = img->h;
    int halfWidth = w / 2;
    int halfHeight = h / 2;
    float maximum_diameter = fast_sqrtf((w * w) + (h * h));
    float lens_corr_diameter = strength / maximum_diameter;
    zoom = 1 / zoom;

    // Convert percentage offset to pixels from center of image
    int x_off = w * x_corr;
    int y_off = h * y_corr;

    // Create a tmp copy of the image to pull pixels from.
    size_t size = image_size(img);
    void *data = uma_malloc(size, 0);
    memcpy(data, img->data, size);
    memset(img->data, 0, size);

    int maximum_radius = fast_ceilf(maximum_diameter / 2) + 1; // +1 inclusive of final value
    float *precalculated_table = uma_malloc(maximum_radius * sizeof(float), UMA_DTCM);

    for (int i = 0; i < maximum_radius; i++) {
        float r = lens_corr_diameter * i;
        precalculated_table[i] = (fast_atanf(r) / r) * zoom;
    }

    int down_adj = halfHeight + y_off;
    int up_adj = h - 1 - halfHeight + y_off;
    int right_adj = halfWidth + x_off;
    int left_adj = w - 1 - halfWidth + x_off;

    switch (img->pixfmt) {
        case PIXFORMAT_BINARY: {
            uint32_t *tmp = (uint32_t *) data;

            for (int y = 0; y < halfHeight; y++) {
                uint32_t *row_ptr = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y);
                uint32_t *row_ptr2 = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, h - 1 - y);
                int newY = y - halfHeight;
                int newY2 = newY * newY;

                for (int x = 0; x < halfWidth; x++) {
                    int newX = x - halfWidth;
                    int newX2 = newX * newX;
                    float precalculated = precalculated_table[(int) fast_sqrtf(newX2 + newY2)];
                    int sourceY = fast_roundf(precalculated * newY); // rounding is necessary
                    int sourceX = fast_roundf(precalculated * newX); // rounding is necessary
                    int sourceY_down = down_adj + sourceY;
                    int sourceY_up = up_adj - sourceY;
                    int sourceX_right = right_adj + sourceX;
                    int sourceX_left = left_adj - sourceX;

                    // plot the 4 symmetrical pixels
                    // top 2 pixels
                    if (sourceY_down >= 0 && sourceY_down < h) {
                        uint32_t *ptr = tmp + (((w + UINT32_T_MASK) >> UINT32_T_SHIFT) * sourceY_down);

                        if (sourceX_right >= 0 && sourceX_right < w) {
                            uint8_t pixel = IMAGE_GET_BINARY_PIXEL_FAST(ptr, sourceX_right);
                            IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr, x, pixel);
                        }

                        if (sourceX_left >= 0 && sourceX_left < w) {
                            uint8_t pixel = IMAGE_GET_BINARY_PIXEL_FAST(ptr, sourceX_left);
                            IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr, w - 1 - x, pixel);
                        }
                    }

                    // bottom 2 pixels
                    if (sourceY_up >= 0 && sourceY_up < h) {
                        uint32_t *ptr = tmp + (((w + UINT32_T_MASK) >> UINT32_T_SHIFT) * sourceY_up);

                        if (sourceX_right >= 0 && sourceX_right < w) {
                            uint8_t pixel = IMAGE_GET_BINARY_PIXEL_FAST(ptr, sourceX_right);
                            IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr2, x, pixel);
                        }

                        if (sourceX_left >= 0 && sourceX_left < w) {
                            uint8_t pixel = IMAGE_GET_BINARY_PIXEL_FAST(ptr, sourceX_left);
                            IMAGE_PUT_BINARY_PIXEL_FAST(row_ptr2, w - 1 - x, pixel);
                        }
                    }
                }
            }
            break;
        }
        case PIXFORMAT_GRAYSCALE: {
            uint8_t *tmp = (uint8_t *) data;

            for (int y = 0; y < halfHeight; y++) {
                uint8_t *row_ptr = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y);
                uint8_t *row_ptr2 = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, h - 1 - y);
                int newY = y - halfHeight;
                int newY2 = newY * newY;

                for (int x = 0; x < halfWidth; x++) {
                    int newX = x - halfWidth;
                    int newX2 = newX * newX;
                    float precalculated = precalculated_table[(int) fast_sqrtf(newX2 + newY2)];
                    int sourceY = fast_roundf(precalculated * newY); // rounding is necessary
                    int sourceX = fast_roundf(precalculated * newX); // rounding is necessary
                    int sourceY_down = down_adj + sourceY;
                    int sourceY_up = up_adj - sourceY;
                    int sourceX_right = right_adj + sourceX;
                    int sourceX_left = left_adj - sourceX;

                    // plot the 4 symmetrical pixels
                    // top 2 pixels
                    if (sourceY_down >= 0 && sourceY_down < h) {
                        uint8_t *ptr = tmp + (w * sourceY_down);

                        if (sourceX_right >= 0 && sourceX_right < w) {
                            row_ptr[x] = ptr[sourceX_right];
                        }

                        if (sourceX_left >= 0 && sourceX_left < w) {
                            row_ptr[w - 1 - x] = ptr[sourceX_left];
                        }
                    }

                    // bottom 2 pixels
                    if (sourceY_up >= 0 && sourceY_up < h) {
                        uint8_t *ptr = tmp + (w * sourceY_up);

                        if (sourceX_right >= 0 && sourceX_right < w) {
                            row_ptr2[x] = ptr[sourceX_right];
                        }

                        if (sourceX_left >= 0 && sourceX_left < w) {
                            row_ptr2[w - 1 - x] = ptr[sourceX_left];
                        }
                    }
                }
            }
            break;
        }
        case PIXFORMAT_RGB565: {
            uint16_t *tmp = (uint16_t *) data;

            for (int y = 0; y < halfHeight; y++) {
                uint16_t *row_ptr = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y);
                uint16_t *row_ptr2 = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, h - 1 - y);
                int newY = y - halfHeight;
                int newY2 = newY * newY;

                for (int x = 0; x < halfWidth; x++) {
                    int newX = x - halfWidth;
                    int newX2 = newX * newX;
                    float precalculated = precalculated_table[(int) fast_sqrtf(newX2 + newY2)];
                    int sourceY = fast_roundf(precalculated * newY); // rounding is necessary
                    int sourceX = fast_roundf(precalculated * newX); // rounding is necessary
                    int sourceY_down = down_adj + sourceY;
                    int sourceY_up = up_adj - sourceY;
                    int sourceX_right = right_adj + sourceX;
                    int sourceX_left = left_adj - sourceX;

                    // plot the 4 symmetrical pixels
                    // top 2 pixels
                    if (sourceY_down >= 0 && sourceY_down < h) {
                        uint16_t *ptr = tmp + (w * sourceY_down);

                        if (sourceX_right >= 0 && sourceX_right < w) {
                            row_ptr[x] = ptr[sourceX_right];
                        }

                        if (sourceX_left >= 0 && sourceX_left < w) {
                            row_ptr[w - 1 - x] = ptr[sourceX_left];
                        }
                    }

                    // bottom 2 pixels
                    if (sourceY_up >= 0 && sourceY_up < h) {
                        uint16_t *ptr = tmp + (w * sourceY_up);

                        if (sourceX_right >= 0 && sourceX_right < w) {
                            row_ptr2[x] = ptr[sourceX_right];
                        }

                        if (sourceX_left >= 0 && sourceX_left < w) {
                            row_ptr2[w - 1 - x] = ptr[sourceX_left];
                        }
                    }
                }
            }
            break;
        }
        default: {
            break;
        }
    }

    uma_free(precalculated_table);
    uma_free(data);
}
#endif //IMLIB_ENABLE_LENS_CORR

////////////////////////////////////////////////////////////////////////////////

int imlib_image_mean(image_t *src, int *r_mean, int *g_mean, int *b_mean) {
    int r_s = 0;
    int g_s = 0;
    int b_s = 0;
    int n = src->w * src->h;

    switch (src->pixfmt) {
        case PIXFORMAT_BINARY: {
            // Can't run this on a binary image.
            break;
        }
        case PIXFORMAT_GRAYSCALE: {
            for (int i = 0; i < n; i++) {
                r_s += src->data[i];
            }
            *r_mean = r_s / n;
            *g_mean = r_s / n;
            *b_mean = r_s / n;
            break;
        }
        case PIXFORMAT_RGB565: {
            for (int i = 0; i < n; i++) {
                uint16_t p = ((uint16_t *) src->data)[i];
                r_s += COLOR_RGB565_TO_R8(p);
                g_s += COLOR_RGB565_TO_G8(p);
                b_s += COLOR_RGB565_TO_B8(p);
            }
            *r_mean = r_s / n;
            *g_mean = g_s / n;
            *b_mean = b_s / n;
            break;
        }
        default: {
            break;
        }
    }

    return 0;
}

// One pass standard deviation.
int imlib_image_std(image_t *src) {
    int w = src->w;
    int h = src->h;
    int n = w * h;
    uint8_t *data = src->data;

    uint32_t s = 0, sq = 0;
    for (int i = 0; i < n; i += 2) {
        s += data[i + 0] + data[i + 1];
        uint32_t tmp = __PKHBT(data[i + 0], data[i + 1], 16);
        sq = __SMLAD(tmp, tmp, sq);
    }

    if (n % 2) {
        s += data[n - 1];
        sq += data[n - 1] * data[n - 1];
    }

    /* mean */
    int m = s / n;

    /* variance */
    uint32_t v = sq / n - (m * m);

    /* std */
    return fast_sqrtf(v);
}

// Vertical pass: convolve 3 rows with kernel, store u16 results.
// Border: clamps row index to [0, h-1].
static inline void sepconv3_vpass(uint8_t *data, int w, int h, int y,
                                  int8_t k0, int8_t k1, int8_t k2,
                                  uint16_t *vrow) {
    int y0 = y > 0 ? y - 1 : 0;
    int y2 = y < h - 1 ? y + 1 : h - 1;
    uint8_t *r0 = data + y0 * w;
    uint8_t *r1 = data + y * w;
    uint8_t *r2 = data + y2 * w;

    int x = 0;
    for (; x <= w - (int) UINT8_VECTOR_SIZE; x += UINT8_VECTOR_SIZE) {
        v128_t p0 = vldr_u8(r0 + x);
        v128_t p1 = vldr_u8(r1 + x);
        v128_t p2 = vldr_u8(r2 + x);

        // Even bytes -> u16
        v128_t lo = vmla_n_u16(vuxtb16(p0), k0, vdup_u16(0));
        lo = vmla_n_u16(vuxtb16(p1), k1, lo);
        lo = vmla_n_u16(vuxtb16(p2), k2, lo);

        // Odd bytes -> u16
        v128_t hi = vmla_n_u16(vuxtb16_ror8(p0), k0, vdup_u16(0));
        hi = vmla_n_u16(vuxtb16_ror8(p1), k1, hi);
        hi = vmla_n_u16(vuxtb16_ror8(p2), k2, hi);

        // Interleave even/odd back to sequential order
        vst2_u16(vrow + x, (v2x_rows_t) { .r0 = lo, .r1 = hi });
    }
    for (; x < w; x++) {
        vrow[x] = k0 * r0[x] + k1 * r1[x] + k2 * r2[x];
    }
}

// Horizontal pass: convolve u16 row with kernel, scale, clamp, store u8.
// Border: clamps column index to [0, w-1].
static inline void sepconv3_hpass(uint16_t *prev, uint8_t *dst, int w,
                                  int8_t k0, int8_t k1, int8_t k2,
                                  float m, int b) {
    for (int x = 0; x < w; x++) {
        int x0 = x > 0 ? x - 1 : 0;
        int x2 = x < w - 1 ? x + 1 : w - 1;
        int acc = k0 * prev[x0] + k1 * prev[x] + k2 * prev[x2];
        acc = (int) (acc * m) + b;
        dst[x] = (uint8_t) __USAT(acc, 8);
    }
}

void imlib_sepconv3(image_t *img, const int8_t *krn, const float m, const int b) {
    int w = img->w;
    int h = img->h;
    uint8_t *data = img->data;
    int8_t k0 = krn[0], k1 = krn[1], k2 = krn[2];

    // Ping-pong buffer: 2 rows of u16 (max value 4*255=1020, fits u16).
    uint16_t *vbuf = uma_malloc(w * sizeof(uint16_t) * 2, UMA_DTCM);

    for (int y = 0; y < h; y++) {
        uint16_t *vrow = vbuf + (y & 1) * w;
        sepconv3_vpass(data, w, h, y, k0, k1, k2, vrow);

        if (y > 0) {
            uint16_t *prev = vbuf + ((y - 1) & 1) * w;
            sepconv3_hpass(prev, data + (y - 1) * w, w, k0, k1, k2, m, b);
        }
    }

    // Final flush for the last row.
    sepconv3_hpass(vbuf + ((h - 1) & 1) * w, data + (h - 1) * w, w, k0, k1, k2, m, b);

    uma_free(vbuf);
}
