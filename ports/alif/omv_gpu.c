/*
 * Copyright (C) 2023-2026 OpenMV, LLC.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Any redistribution, use, or modification in source or binary form
 *    is done solely for personal benefit and not for any commercial
 *    purpose or for monetary gain. For commercial licensing options,
 *    please contact openmv@openmv.io
 *
 * THIS SOFTWARE IS PROVIDED BY THE LICENSOR AND COPYRIGHT OWNER "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE LICENSOR OR COPYRIGHT
 * OWNER BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * GPU driver for Alif port.
 */
#include <stdio.h>
#include <assert.h>
#include <math.h>

#include "py/mphal.h"
#include "py/runtime.h"

#include "omv_gpu.h"
#include "dave_d0lib.h"
#include "dave_registermap.h"
#include "dave_driver.h"

static d2_device *dev;
static d2_color CLUT_BUFFER[256];

extern char _gpu_memory_start;
extern char _gpu_memory_end;

#define OMV_GPU_CHECK_ERROR(err) \
    omv_gpu_check_error(err, __LINE__)
static void omv_gpu_check_error(uint32_t error, uint32_t line);

// The display lists' block size in entries (4 registers, 20 bytes each): a batch of
// GPU_BATCH_SIZE triangles or quads takes about 5 entries each (about 21 registers).
#define GPU_DLIST_BLOCK_SIZE    (2048)

#define D2_WIDTH(x) (((uint16_t) (x) << 4) & 0x3FF0) // 10:4 fixed-point number (4 bits fraction)
#define D2_POINT(x) (((uint16_t) (x) << 4) & 0x7FF0) // 1:11:4 FP (1 bit sign, 11 bits integer, 4 bits fraction)
#define D2_BLITP(x) (((uint16_t) (x) << 0) & 0x03FF) // unsigned short. The allowed range is 0 to 1023.

extern NORETURN void __fatal_error(const char *msg);

int omv_gpu_init() {
    if (dev != NULL) {
        return 0;
    }

    #if defined(WITH_MM_DYNAMIC)
    if (d0_initdefaultheapmanager() != 1) {
        __fatal_error("Failed to init GPU heap manager");
    }
    #elif defined(WITH_MM_FIXED_RANGE)
    if (d0_initheapmanager(&_gpu_memory_start,
                           &_gpu_memory_end - &_gpu_memory_start,
                           d0_mm_fixed_range,
                           NULL,    // unified memory.
                           0,
                           0,
                           d0_mm_fixed_range,
                           d0_ma_unified) != 1) {
        __fatal_error("Failed to init GPU heap manager");
    }
    #else
    #error "GPU heap manager is not defined"
    #endif

    // Without register caching: each register written is copied into the display list, instead
    // of being compared with its last value first, which was faster for triangles and quads,
    // whose registers mostly change from one to the next.
    dev = d2_opendevice(d2_df_no_irq | d2_df_no_registercaching);
    if (dev == NULL) {
        __fatal_error("Failed to init GPU device");
    }

    // Display lists are split into blocks, and the GPU didn't draw past about 78 textured
    // triangles with the default blocks of 204 entries (4 registers each), so they're large
    // enough for a batch of triangles or quads (GPU_BATCH_SIZE) in one block.
    if (d2_setdlistblocksize(dev, GPU_DLIST_BLOCK_SIZE) != D2_OK) {
        __fatal_error("Failed to set GPU display list block size");
    }

    if (d2_inithw(dev, 0) != D2_OK) {
        __fatal_error("Failed to init GPU hardware");
    }

    return 0;
}

void omv_gpu_deinit() {
    if (dev) {
        d2_closedevice(dev);
        dev = NULL;
    }
}

static void omv_gpu_load_clut(const uint16_t *color_palette, const uint8_t *alpha_palette) {
    for (int i = 0; i < 256; i++) {
        int r, g, b;
        if (color_palette) {
            int pixel = color_palette[i];
            r = COLOR_RGB565_TO_R8(pixel);
            g = COLOR_RGB565_TO_G8(pixel);
            b = COLOR_RGB565_TO_B8(pixel);
        } else {
            r = g = b = i;
        }
        int a = alpha_palette ? alpha_palette[i] : 255;
        CLUT_BUFFER[i] = a << 24 | r << 16 | g << 8 | b;
    }
}

static d2_u32 omv_gpu_pixfmt(uint32_t omv_pixfmt, bool clut) {
    switch (omv_pixfmt) {
        case PIXFORMAT_GRAYSCALE:
            return clut ? d2_mode_i8 | d2_mode_clut : d2_mode_alpha8;
        case PIXFORMAT_RGB565:
            return d2_mode_rgb565;
    }
    __builtin_unreachable();
}

int omv_gpu_draw_image(image_t *src_img,
                       rectangle_t *src_rect,
                       image_t *dst_img,
                       rectangle_t *dst_rect,
                       int alpha,
                       const uint16_t *color_palette,
                       const uint8_t *alpha_palette,
                       image_hint_t hint,
                       float *transform) {
    image_t src_copy;
    image_t dst_copy;

    // BAYER is 8-bpp; the GPU can only do a plain 1:1 crop/copy of it. Any
    // scale/filter/mirror/flip/blend hint corrupts the raw mosaic, so alias
    // to GRAYSCALE only for a hintless 1:1 blit; everything else falls to SW.
    if (src_img->is_bayer && dst_img->is_bayer && hint == 0 &&
        src_rect->w == dst_rect->w && src_rect->h == dst_rect->h) {
        src_copy = *src_img;
        src_copy.pixfmt = PIXFORMAT_GRAYSCALE;
        src_img = &src_copy;
        dst_copy = *dst_img;
        dst_copy.pixfmt = PIXFORMAT_GRAYSCALE;
        dst_img = &dst_copy;
    }

    // GPU2D can only draw on RGB565/GRAYSCALE buffers.
    if (dst_img->pixfmt != PIXFORMAT_RGB565 && dst_img->pixfmt != PIXFORMAT_GRAYSCALE) {
        return -1;
    }

    // GPU can only blit grayscale destinations with a grayscale source.
    if (dst_img->pixfmt == PIXFORMAT_GRAYSCALE &&
        (src_img->pixfmt != PIXFORMAT_GRAYSCALE || alpha != 255 || color_palette || alpha_palette)) {
        return -1;
    }

    // GPU2D can only read from RGB565 or GRAYSCALE buffers.
    // If the source image is RGB565, it must not have a color or alpha palette.
    if (src_img->pixfmt != PIXFORMAT_GRAYSCALE &&
        (src_img->pixfmt != PIXFORMAT_RGB565 || color_palette || alpha_palette)) {
        return -1;
    }

    // Transformations are not supported.
    if (transform) {
        return -1;
    }

    // In-place blits with mirror/flip are not supported.
    if (src_img->data == dst_img->data && (hint & (IMAGE_HINT_HMIRROR | IMAGE_HINT_VFLIP))) {
        return -1;
    }

    // Check GPU hardware limits (per dave2d driver).
    if (src_img->w > 2048 || src_img->h > 1024 ||
        src_rect->x > 1023 || src_rect->y > 1023 ||
        dst_rect->w > 1023 || dst_rect->h > 1023 ||
        dst_rect->x > 2047 || dst_rect->y > 2047 ||
        ((src_img->h - 1) * src_img->w) >= (2 * 1024 * 1024)) {
        return -1;
    }

    d2_s32 err;
    d2_u32 blit_flags = 0;

    d2_renderbuffer *rbuffer = d2_getrenderbuffer(dev, 0);
    err = d2_selectrenderbuffer(dev, rbuffer);
    OMV_GPU_CHECK_ERROR(err);

    d2_u32 dst_pixfmt = omv_gpu_pixfmt(dst_img->pixfmt, false);
    err = d2_framebuffer(dev, (void *) LocalToGlobal(dst_img->data), dst_img->w, dst_img->w, dst_img->h, dst_pixfmt);
    OMV_GPU_CHECK_ERROR(err);

    d2_u32 src_pixfmt = omv_gpu_pixfmt(src_img->pixfmt, dst_img->pixfmt == PIXFORMAT_RGB565);
    err = d2_setblitsrc(dev, (void *) LocalToGlobal(src_img->data), src_img->w, src_img->w, src_img->h, src_pixfmt);
    OMV_GPU_CHECK_ERROR(err);

    err = d2_setalpha(dev, alpha);
    OMV_GPU_CHECK_ERROR(err);

    err = d2_setalphamode(dev, d2_am_constant);
    OMV_GPU_CHECK_ERROR(err);

    err = d2_setblendmode(dev, d2_bm_alpha, hint & IMAGE_HINT_BLACK_BACKGROUND ?
                          d2_bm_zero : d2_bm_one_minus_alpha);
    OMV_GPU_CHECK_ERROR(err);

    if (hint & IMAGE_HINT_BILINEAR) {
        blit_flags |= d2_bf_filter;
    }

    if (hint & IMAGE_HINT_HMIRROR) {
        blit_flags |= d2_bf_mirroru;
    }

    if (hint & IMAGE_HINT_VFLIP) {
        blit_flags |= d2_bf_mirrorv;
    }

    if (src_img->pixfmt == PIXFORMAT_GRAYSCALE) {
        blit_flags |= d2_bf_usealpha;

        if (dst_img->pixfmt == PIXFORMAT_RGB565) {
            // The CLUT is not read by the GPU: the driver copies it into the display list with
            // the CPU (dave_render.c), so it takes the local address. The core cannot read its
            // own DTCM through the global alias, so passing that hangs it.
            omv_gpu_load_clut(color_palette, alpha_palette);
            err = d2_settexclut(dev, CLUT_BUFFER);
            OMV_GPU_CHECK_ERROR(err);
        }
    }

    // Flush destination/source image
    SCB_CleanInvalidateDCache_by_Addr(dst_img->data, image_size(dst_img));
    SCB_CleanDCache_by_Addr(src_img->data, image_size(src_img));

    // Copy source image to the framebuffer.
    err = d2_blitcopy(dev,
                      src_rect->w,
                      src_rect->h,
                      D2_BLITP(src_rect->x),
                      D2_BLITP(src_rect->y),
                      D2_WIDTH(dst_rect->w),
                      D2_WIDTH(dst_rect->h),
                      D2_POINT(dst_rect->x),
                      D2_POINT(dst_rect->y),
                      blit_flags | d2_bf_no_blitctxbackup);
    OMV_GPU_CHECK_ERROR(err);

    err = d2_executerenderbuffer(dev, rbuffer, d2_ef_default);
    OMV_GPU_CHECK_ERROR(err);

    err = d2_flushframe(dev);
    OMV_GPU_CHECK_ERROR(err);

    // Invalidate the framebuffer image.
    SCB_InvalidateDCache_by_Addr(dst_img->data, image_size(dst_img));
    return 0;
}

static void omv_gpu_check_error(uint32_t error, uint32_t line) {
    static const char *errors[] = {
        "success",
        "memory allocation failed %d",
        "invalid device %d",
        "invalid rendering context %d",
        "invalid renderbuffer context %d",
        "hardware device already in use %d",
        "device already assigned %d",
        "cannot operate on default context %d",
        "index is out of bounds %d",
        "rendermode not supported %d",
        "width out of legal range %d",
        "height out of legal range %d",
        "illegal framebuffer address %d",
        "parameter too close to zero %d",
        "parameter is negative %d",
        "parameter value is too large %d",
        "unsupported mode %d",
        "source pointer may not be null %d",
        "operation cannot execute while hardware is busy %d",
        "cannot operate on default buffer %d",
        "d2_df_no_dlist is not supported in low_localmemmode %d",
        "not enough dlistblocks. please adjust in d2_lowlocalmemmode(...) %d",
    };

    if (error == D2_OK) {
        return;
    }

    if (error > (sizeof(errors) / sizeof(errors[0]))) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unknown GPU error."));
    }

    mp_raise_msg_varg(&mp_type_RuntimeError, (mp_rom_error_text_t) errors[error], line);
}

// Triangles or quads are drawn in batches of this many: the display list of a batch is kept
// in the GPU's memory until it's drawn.
#define GPU_BATCH_SIZE  (256)
// The GPU's coordinates are 1:11:4 fixed point, so corners farther than this from the
// image (in pixels) can't be drawn.
#define GPU_MAX_COORD   (2000.0f)
// The most the texture coordinates can change per pixel, in texels.
#define GPU_MAX_STEP    (16384.0f)
// Triangles are split until their linearly mapped texture is at most this many pixels off
// (perspective correct texturing), and edges off the GPU's coordinates are split until
// they're this long (in pixels) (omv_gpu_split_triangle).
#define GPU_SPLIT_ERROR     (1.0f)
#define GPU_SPLIT_LENGTH    (256.0f)

static image_t *gpu_dst_img;
static image_t *gpu_tex_img;
// Two render buffers: one is filled while the other one is drawn by the GPU.
static d2_renderbuffer *gpu_rbuffers[2];
static d2_renderbuffer *gpu_rbuffer;
static int gpu_rbuffer_index;
static int gpu_count;
static d2_s32 gpu_antialiasing;
static bool gpu_aa;
// The anti-aliased edges of the next shapes (omv_gpu_set_aa).
static uint32_t gpu_aa_edges;
// Whether everything drawn is in the GPU's coordinates (from omv_gpu_begin's bounds).
static bool gpu_in_range;

// Sets up the GPU to draw into gpu_dst_img (from gpu_tex_img), for a new batch.
static void omv_gpu_setup(void) {
    d2_s32 err = d2_selectrenderbuffer(dev, gpu_rbuffer);
    OMV_GPU_CHECK_ERROR(err);

    err = d2_framebuffer(dev, (void *) LocalToGlobal(gpu_dst_img->data), gpu_dst_img->w,
                         gpu_dst_img->w, gpu_dst_img->h, d2_mode_rgb565);
    OMV_GPU_CHECK_ERROR(err);

    // Replace the pixels, without anti-aliasing, which would show the edges between them.
    OMV_GPU_CHECK_ERROR(d2_setantialiasing(dev, gpu_aa));
    OMV_GPU_CHECK_ERROR(d2_setalpha(dev, 255));
    OMV_GPU_CHECK_ERROR(d2_setalphamode(dev, d2_am_constant));
    if (gpu_aa) {
        OMV_GPU_CHECK_ERROR(d2_setblendmode(dev, d2_bm_alpha, d2_bm_one_minus_alpha));
    } else {
        OMV_GPU_CHECK_ERROR(d2_setblendmode(dev, d2_bm_one, d2_bm_zero));
    }

    if (gpu_tex_img) {
        image_t *tex = gpu_tex_img;
        err = d2_settexture(dev, (void *) LocalToGlobal(tex->data), tex->w, tex->w, tex->h,
                            omv_gpu_pixfmt(tex->pixfmt, true));
        OMV_GPU_CHECK_ERROR(err);
        if (tex->pixfmt == PIXFORMAT_GRAYSCALE) {
            // A gray palette (see omv_gpu_draw_image about the CLUT's address).
            omv_gpu_load_clut(NULL, NULL);
            OMV_GPU_CHECK_ERROR(d2_settexclut(dev, CLUT_BUFFER));
        }
        // Bilinear, and the texture's colors as they are (RGB565 has no alpha).
        OMV_GPU_CHECK_ERROR(d2_settexturemode(dev, d2_tm_filter));
        OMV_GPU_CHECK_ERROR(d2_settextureoperation(dev, d2_to_one, d2_to_copy, d2_to_copy, d2_to_copy));
        OMV_GPU_CHECK_ERROR(d2_setfillmode(dev, d2_fm_texture));
    } else {
        OMV_GPU_CHECK_ERROR(d2_setfillmode(dev, d2_fm_color));
    }
    gpu_count = 0;
}

// Starts drawing the batch, once the previous one is drawn, and switches to the other render
// buffer for the next batch (which is set up with omv_gpu_setup).
static void omv_gpu_flush(void) {
    OMV_GPU_CHECK_ERROR(d2_flushframe(dev));
    OMV_GPU_CHECK_ERROR(d2_executerenderbuffer(dev, gpu_rbuffer, d2_ef_default));
    gpu_rbuffer_index ^= 1;
    gpu_rbuffer = gpu_rbuffers[gpu_rbuffer_index];
}

int omv_gpu_begin(image_t *dst_img, image_t *tex_img, bool clear, bool antialias, const float *bounds) {
    // Only RGB565 images are drawn into, from RGB565 or GRAYSCALE textures.
    if ((dst_img->pixfmt != PIXFORMAT_RGB565) ||
        (tex_img && (tex_img->pixfmt != PIXFORMAT_RGB565) && (tex_img->pixfmt != PIXFORMAT_GRAYSCALE)) ||
        (tex_img && ((tex_img->w > 2048) || (tex_img->h > 2048))) ||
        (dst_img->w > 2048) || (dst_img->h > 2048)) {
        return -1;
    }

    gpu_dst_img = dst_img;
    gpu_tex_img = tex_img;
    gpu_aa = antialias;
    gpu_aa_edges = 0;
    gpu_in_range = bounds && (bounds[0] > -GPU_MAX_COORD) && (bounds[1] > -GPU_MAX_COORD) &&
                   (bounds[2] < GPU_MAX_COORD) && (bounds[3] < GPU_MAX_COORD);
    gpu_rbuffers[0] = d2_getrenderbuffer(dev, 0);
    gpu_rbuffers[1] = d2_getrenderbuffer(dev, 1);
    gpu_rbuffer_index = 0;
    gpu_rbuffer = gpu_rbuffers[0];
    gpu_antialiasing = d2_getantialiasing(dev);

    SCB_CleanInvalidateDCache_by_Addr(dst_img->data, image_size(dst_img));
    if (tex_img) {
        SCB_CleanDCache_by_Addr(tex_img->data, image_size(tex_img));
    }

    omv_gpu_setup();
    if (clear) {
        OMV_GPU_CHECK_ERROR(d2_clear(dev, 0x000000));
    }

    // With anti-aliasing, shapes are blended into the image, and the GPU's framebuffer cache
    // loses blended pixels where shapes drawn one after another overlap, leaving holes, so it's
    // off until omv_gpu_end. It's turned off with the GPU idle, after the clear (much slower
    // without it).
    if (antialias) {
        if (clear) {
            omv_gpu_flush();
            OMV_GPU_CHECK_ERROR(d2_flushframe(dev));
            omv_gpu_setup();
        }
        d1_setregister(d2_level1interface(dev), D1_DAVE2D, D2_CACHECTL, D2C_CACHECTL_ENABLE_TX);
    }
    return 0;
}

// Starts a new batch if this one is full.
static void omv_gpu_next(void) {
    if (++gpu_count >= GPU_BATCH_SIZE) {
        omv_gpu_flush();
        omv_gpu_setup();
    }
}

static inline bool omv_gpu_in_range(float x, float y) {
    return (fabsf(x) < GPU_MAX_COORD) && (fabsf(y) < GPU_MAX_COORD);
}

// Draws a triangle (nothing if check and it's off the GPU's coordinates), textured if there's
// a texture.
static OMV_ATTR_ALWAYS_INLINE void omv_gpu_render_triangle_inline(const float *xyz, const float *uv, uint32_t aa,
                                                                  bool check) {
    float x0 = xyz[0], y0 = xyz[1], x1 = xyz[3], y1 = xyz[4], x2 = xyz[6], y2 = xyz[7];
    if (check && (!omv_gpu_in_range(x0, y0) || !omv_gpu_in_range(x1, y1) || !omv_gpu_in_range(x2, y2))) {
        return;
    }

    // The texture is mapped linearly (not perspective correct): u and v change by du/dx,
    // du/dy, dv/dx and dv/dy per pixel, from the triangle's corners.
    float ex1 = x1 - x0, ey1 = y1 - y0, ex2 = x2 - x0, ey2 = y2 - y0;
    float det = (ex1 * ey2) - (ex2 * ey1);
    if (fabsf(det) < 1e-3f) {
        return;
    }

    // The first corner, rounded to the GPU's coordinates.
    d2_point px0 = (d2_point) lrintf(x0 * 16.0f), py0 = (d2_point) lrintf(y0 * 16.0f);

    if (gpu_tex_img) {
        float du1 = uv[2] - uv[0], dv1 = uv[3] - uv[1], du2 = uv[4] - uv[0], dv2 = uv[5] - uv[1];
        float inv = 1.0f / det;
        float dudx = ((du1 * ey2) - (du2 * ey1)) * inv, dudy = ((du2 * ex1) - (du1 * ex2)) * inv;
        float dvdx = ((dv1 * ey2) - (dv2 * ey1)) * inv, dvdy = ((dv2 * ex1) - (dv1 * ex2)) * inv;

        // The steps are 16:16 fixed point (a tiny triangle can't be drawn anyway).
        if ((fabsf(dudx) > GPU_MAX_STEP) || (fabsf(dudy) > GPU_MAX_STEP) ||
            (fabsf(dvdx) > GPU_MAX_STEP) || (fabsf(dvdy) > GPU_MAX_STEP)) {
            return;
        }

        // u, v at the first corner.
        float ox = (px0 / 16.0f) - x0, oy = (py0 / 16.0f) - y0;
        float u0 = uv[0] + (dudx * ox) + (dudy * oy), v0 = uv[1] + (dvdx * ox) + (dvdy * oy);

        OMV_GPU_CHECK_ERROR(d2_settexturemapping(dev, px0, py0,
                                                 (d2_s32) (u0 * 65536.0f), (d2_s32) (v0 * 65536.0f),
                                                 (d2_s32) (dudx * 65536.0f), (d2_s32) (dudy * 65536.0f),
                                                 (d2_s32) (dvdx * 65536.0f), (d2_s32) (dvdy * 65536.0f)));
    }

    // Triangles are drawn clockwise on the screen (y down).
    d2_point px1 = (d2_point) lrintf(x1 * 16.0f), py1 = (d2_point) lrintf(y1 * 16.0f);
    d2_point px2 = (d2_point) lrintf(x2 * 16.0f), py2 = (d2_point) lrintf(y2 * 16.0f);
    // With anti-aliasing, the edges that aren't anti-aliased are shared (edge i is from corner i
    // to i + 1). Without it, no edge is: the GPU draws shapes a little larger, so they overlap.
    d2_u32 shared = 0;
    if (gpu_aa) {
        shared = ~aa & 7;
        if (det <= 0.0f) {
            // Corners 0, 2, 1: edges 2, 1, 0.
            shared = ((shared >> 2) & 1) | (shared & 2) | ((shared & 1) << 2);
        }
    }
    if (det > 0.0f) {
        OMV_GPU_CHECK_ERROR(d2_rendertri(dev, px0, py0, px1, py1, px2, py2, shared));
    } else {
        OMV_GPU_CHECK_ERROR(d2_rendertri(dev, px0, py0, px2, py2, px1, py1, shared));
    }
    omv_gpu_next();
}

static void omv_gpu_render_triangle(const float *xyz, const float *uv, uint32_t aa) {
    omv_gpu_render_triangle_inline(xyz, uv, aa, true);
}

// Whether an edge is split: if it's off the GPU's coordinates and long, or if its texture,
// mapped linearly, would be more than GPU_SPLIT_ERROR pixels off at its middle. It only
// depends on the edge, so triangles that share it split it the same way.
static inline bool omv_gpu_split_edge(const omv_gpu_vertex_t *a, const omv_gpu_vertex_t *b) {
    float length = fabsf(b->x - a->x) + fabsf(b->y - a->y);
    if (!omv_gpu_in_range(a->x, a->y) || !omv_gpu_in_range(b->x, b->y)) {
        return length > GPU_SPLIT_LENGTH;
    }
    return gpu_tex_img && ((length * fabsf(a->z - b->z)) > (2.0f * GPU_SPLIT_ERROR * (a->z + b->z)));
}

void omv_gpu_set_aa(uint32_t aa) {
    gpu_aa_edges = aa;
}

void omv_gpu_draw_triangle(const float *xyz, const float *uv) {
    float x0 = xyz[0], y0 = xyz[1], x1 = xyz[3], y1 = xyz[4], x2 = xyz[6], y2 = xyz[7];

    // The texture is mapped linearly over each triangle drawn, so triangles are split where
    // that's visible, or where they're off the GPU's coordinates. None of the triangle's edges
    // is split if it's in the GPU's coordinates and its texture error is small by its size
    // (|dx| + |dy| of its box) and depth range: for every edge, length <= size,
    // |z0 - z1| <= z_max - z_min and z0 + z1 >= 2 * z_min.
    float x_min = fminf(fminf(x0, x1), x2), x_max = fmaxf(fmaxf(x0, x1), x2);
    float y_min = fminf(fminf(y0, y1), y2), y_max = fmaxf(fmaxf(y0, y1), y2);
    bool split = !gpu_in_range && ((x_min <= -GPU_MAX_COORD) || (x_max >= GPU_MAX_COORD) ||
                                   (y_min <= -GPU_MAX_COORD) || (y_max >= GPU_MAX_COORD));
    if (!split && gpu_tex_img) {
        float z_min = fminf(fminf(xyz[2], xyz[5]), xyz[8]), z_max = fmaxf(fmaxf(xyz[2], xyz[5]), xyz[8]);
        split = (((x_max - x_min) + (y_max - y_min)) * (z_max - z_min)) > (4.0f * GPU_SPLIT_ERROR * z_min);
    }

    if (split) {
        omv_gpu_split_triangle(xyz, uv, gpu_aa_edges, gpu_dst_img, omv_gpu_split_edge, omv_gpu_render_triangle);
    } else {
        omv_gpu_render_triangle_inline(xyz, uv, gpu_aa_edges, false);
    }
}

void omv_gpu_fill_quad(const float *xy, uint32_t color) {
    d2_point p[8];
    for (int i = 0; i < 4; i++) {
        // A quad off the GPU's coordinates is drawn as two triangles, split until they fit.
        if (!gpu_in_range && !omv_gpu_in_range(xy[i * 2], xy[(i * 2) + 1])) {
            OMV_GPU_CHECK_ERROR(d2_setcolor(dev, 0, 0xFF000000 | color));
            omv_gpu_split_quad(xy, gpu_aa_edges, gpu_dst_img, omv_gpu_split_edge, omv_gpu_render_triangle);
            return;
        }
        p[i * 2] = (d2_point) lrintf(xy[i * 2] * 16.0f);
        p[(i * 2) + 1] = (d2_point) lrintf(xy[(i * 2) + 1] * 16.0f);
    }

    OMV_GPU_CHECK_ERROR(d2_setcolor(dev, 0, 0xFF000000 | color));

    // Quads are drawn clockwise on the screen (y down). With anti-aliasing, the edges that aren't
    // anti-aliased are shared (see omv_gpu_draw_triangle).
    float cross = ((xy[2] - xy[0]) * (xy[5] - xy[1])) - ((xy[3] - xy[1]) * (xy[4] - xy[0]));
    d2_u32 shared = 0;
    if (gpu_aa) {
        shared = ~gpu_aa_edges & 15;
        if (cross <= 0.0f) {
            // Corners 0, 3, 2, 1: edges 3, 2, 1, 0.
            shared = ((shared >> 3) & 1) | ((shared >> 1) & 2) | ((shared << 1) & 4) | ((shared << 3) & 8);
        }
    }
    if (cross > 0.0f) {
        OMV_GPU_CHECK_ERROR(d2_renderquad(dev, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], shared));
    } else {
        OMV_GPU_CHECK_ERROR(d2_renderquad(dev, p[0], p[1], p[6], p[7], p[4], p[5], p[2], p[3], shared));
    }
    omv_gpu_next();
}

int omv_gpu_end(void) {
    omv_gpu_flush();
    OMV_GPU_CHECK_ERROR(d2_flushframe(dev));

    // Restore what omv_gpu_draw_image doesn't set.
    OMV_GPU_CHECK_ERROR(d2_setantialiasing(dev, gpu_antialiasing));
    OMV_GPU_CHECK_ERROR(d2_setfillmode(dev, d2_fm_color));
    if (gpu_aa) {
        d1_setregister(d2_level1interface(dev), D1_DAVE2D, D2_CACHECTL,
                       D2C_CACHECTL_ENABLE_FB | D2C_CACHECTL_ENABLE_TX);
    }

    SCB_InvalidateDCache_by_Addr(gpu_dst_img->data, image_size(gpu_dst_img));
    gpu_dst_img = NULL;
    gpu_tex_img = NULL;
    return 0;
}
