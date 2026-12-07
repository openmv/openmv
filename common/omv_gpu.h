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
 * GPU driver.
 */
#ifndef __OMV_GPU_H__
#define __OMV_GPU_H__
#include "imlib.h"

int omv_gpu_init();
void omv_gpu_deinit();

// Draws src_rect from src_img to dst_rect in dst_img.
// If the sizes of src_rect and dst_rect are different then the image must be scaled.
// Alpha is the alpha value (0-255) to use when blending the source image with the destination image.
// If color_palette is not NULL, it is used to map the source image's 8-bit Y to an 16-bit RGB565 color.
// If alpha_palette is not NULL, it is used to map the source image's 8-bit Y to an 8-bit alpha value.
//
// Valid Hint Flags:
//
// * IMAGE_HINT_BILINEAR: Use 2D bilinear interpolation when scaling the image versus nearest-neighbor.
// * IMAGE_HINT_HMIRROR: The destination image result should be horizontally mirrored from the source image.
// * IMAGE_HINT_VFLIP: The destination image result should be vertically flipped from the source image.
// * IMAGE_HINT_BLACK_BACKGROUND: The destination image should be considered to be black (0) for alpha blending.

int omv_gpu_draw_image(image_t *src_img,
                       rectangle_t *src_rect,
                       image_t *dst_img,
                       rectangle_t *dst_rect,
                       int alpha,
                       const uint16_t *color_palette,
                       const uint8_t *alpha_palette,
                       image_hint_t hint,
                       float *transform);

// Draws triangles or quads into dst_img, in the order they're given, replacing its pixels
// (except anti-aliased edges, see omv_gpu_set_aa). This is how imlib draws 3D (e.g. imlib_draw_surface), from back to front, on boards that set
// OMV_GPU_3D_ENABLE (their GPU implements these).
//
// omv_gpu_begin() starts drawing into dst_img, clearing it to black first if clear is true.
// With tex_img, only textured triangles can be drawn (omv_gpu_draw_triangle), without it,
// only filled quads (omv_gpu_fill_quad). It returns 0, or -1 if the GPU can't draw into
// dst_img or from tex_img (then nothing else is called). omv_gpu_end() finishes drawing
// and returns 0 on success. bounds, if not NULL, is x_min, y_min, x_max, y_max around every
// corner that will be drawn (in pixels of dst_img), which lets the GPU skip checking each
// shape for what it can't draw.
int omv_gpu_begin(image_t *dst_img, image_t *tex_img, bool clear, bool antialias, const float *bounds);
int omv_gpu_end(void);

// A triangle: xyz are x, y (in pixels of dst_img) and z (its distance, for perspective
// correct texturing) of each corner, and uv its texture coordinates in pixels of tex_img.
void omv_gpu_draw_triangle(const float *xyz, const float *uv);

// A convex quad: xy are x, y (in pixels of dst_img) of its 4 corners, around it, filled
// with color (0xRRGGBB).
void omv_gpu_fill_quad(const float *xy, uint32_t color);

// With antialias (omv_gpu_begin), sets the edges of the next shapes that are anti-aliased,
// blending over what's already drawn (bit i is the edge from corner i to i + 1, none at first).
// Only silhouette edges should be: anti-aliasing an edge shared by two shapes shows it.
void omv_gpu_set_aa(uint32_t aa);

// For the GPUs' drivers: a triangle's corner, x, y in pixels of the image drawn into, z (its
// distance), and u, v in texels.
typedef struct {
    float x, y, z, u, v;
} omv_gpu_vertex_t;

// Whether an edge must be split (only depending on the edge, so that triangles that share it
// split it the same way), and draws a triangle that doesn't need to be (as omv_gpu_draw_triangle,
// with the edges in aa anti-aliased).
typedef bool (*omv_gpu_split_edge_t) (const omv_gpu_vertex_t *a, const omv_gpu_vertex_t *b);
typedef void (*omv_gpu_render_t) (const float *xyz, const float *uv, uint32_t aa);

// Draws a triangle (as omv_gpu_draw_triangle) with render, split at the middle of the edges
// where split_edge is true (with perspective correct z and u, v), a limited number of times.
// The new edges inside it aren't anti-aliased, and nothing off dst_img is drawn (or split).
void omv_gpu_split_triangle(const float *xyz, const float *uv, uint32_t aa, const image_t *dst_img,
                            omv_gpu_split_edge_t split_edge, omv_gpu_render_t render);

// Draws a quad (as omv_gpu_fill_quad, without its color) as two triangles, split the same way.
void omv_gpu_split_quad(const float *xy, uint32_t aa, const image_t *dst_img,
                        omv_gpu_split_edge_t split_edge, omv_gpu_render_t render);
#endif // __OMV_GPU_H__
