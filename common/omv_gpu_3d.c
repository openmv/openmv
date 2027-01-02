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
 * GPU 3D drawing: splitting triangles the GPU can't draw well as they are.
 */
#include <math.h>
#include "omv_gpu.h"

#if (OMV_GPU_3D_ENABLE == 1)
// Triangles are split at most this many times.
#define OMV_GPU_SPLIT_DEPTH (12)

// The middle of an edge on the screen, with its perspective correct z and u, v.
static void omv_gpu_split_point(const omv_gpu_vertex_t *a, const omv_gpu_vertex_t *b, omv_gpu_vertex_t *m) {
    float inv = 1.0f / (a->z + b->z);
    m->x = (a->x + b->x) * 0.5f;
    m->y = (a->y + b->y) * 0.5f;
    m->z = 2.0f * a->z * b->z * inv;
    m->u = ((a->u * b->z) + (b->u * a->z)) * inv;
    m->v = ((a->v * b->z) + (b->v * a->z)) * inv;
}

static void omv_gpu_split(const omv_gpu_vertex_t *c0, const omv_gpu_vertex_t *c1, const omv_gpu_vertex_t *c2,
                          uint32_t aa, int depth, const image_t *dst_img, omv_gpu_split_edge_t split_edge,
                          omv_gpu_render_t render) {
    // Nothing off the image is drawn (or split).
    if ((fmaxf(fmaxf(c0->x, c1->x), c2->x) < 0.0f) || (fmaxf(fmaxf(c0->y, c1->y), c2->y) < 0.0f) ||
        (fminf(fminf(c0->x, c1->x), c2->x) > dst_img->w) || (fminf(fminf(c0->y, c1->y), c2->y) > dst_img->h)) {
        return;
    }

    const omv_gpu_vertex_t *c[3] = { c0, c1, c2 };
    int split = 0;
    if (depth > 0) {
        for (int i = 0; i < 3; i++) {
            split |= split_edge(c[i], c[(i + 1) % 3]) << i;
        }
    }

    if (!split) {
        float xyz[9], uv[6];
        for (int i = 0; i < 3; i++) {
            xyz[i * 3] = c[i]->x;
            xyz[(i * 3) + 1] = c[i]->y;
            xyz[(i * 3) + 2] = c[i]->z;
            uv[i * 2] = c[i]->u;
            uv[(i * 2) + 1] = c[i]->v;
        }
        render(xyz, uv, aa);
        return;
    }

    // Turn the corners so that edge 0 is split, and with two edges split, edge 1 too.
    int turn = 0;
    while (!(split & 1) || (split == 5)) {
        turn++;
        split = (split >> 1) | ((split & 1) << 2);
        aa = (aa >> 1) | ((aa & 1) << 2);
    }
    const omv_gpu_vertex_t *v0 = c[turn], *v1 = c[(turn + 1) % 3], *v2 = c[(turn + 2) % 3];
    uint32_t e0 = aa & 1, e1 = (aa >> 1) & 1, e2 = (aa >> 2) & 1;
    omv_gpu_vertex_t m0, m1, m2;
    omv_gpu_split_point(v0, v1, &m0);
    depth--;

    if (split == 1) {
        omv_gpu_split(v0, &m0, v2, e0 | (e2 << 2), depth, dst_img, split_edge, render);
        omv_gpu_split(&m0, v1, v2, e0 | (e1 << 1), depth, dst_img, split_edge, render);
    } else if (split == 3) {
        omv_gpu_split_point(v1, v2, &m1);
        omv_gpu_split(v0, &m0, &m1, e0, depth, dst_img, split_edge, render);
        omv_gpu_split(&m0, v1, &m1, e0 | (e1 << 1), depth, dst_img, split_edge, render);
        omv_gpu_split(v0, &m1, v2, (e1 << 1) | (e2 << 2), depth, dst_img, split_edge, render);
    } else {
        omv_gpu_split_point(v1, v2, &m1);
        omv_gpu_split_point(v2, v0, &m2);
        omv_gpu_split(v0, &m0, &m2, e0 | (e2 << 2), depth, dst_img, split_edge, render);
        omv_gpu_split(&m0, v1, &m1, e0 | (e1 << 1), depth, dst_img, split_edge, render);
        omv_gpu_split(&m2, &m1, v2, (e1 << 1) | (e2 << 2), depth, dst_img, split_edge, render);
        omv_gpu_split(&m0, &m1, &m2, 0, depth, dst_img, split_edge, render);
    }
}

void omv_gpu_split_triangle(const float *xyz, const float *uv, uint32_t aa, const image_t *dst_img,
                            omv_gpu_split_edge_t split_edge, omv_gpu_render_t render) {
    omv_gpu_vertex_t c[3];
    for (int i = 0; i < 3; i++) {
        c[i] = (omv_gpu_vertex_t) {
            xyz[i * 3], xyz[(i * 3) + 1], xyz[(i * 3) + 2], uv[i * 2], uv[(i * 2) + 1]
        };
    }
    omv_gpu_split(&c[0], &c[1], &c[2], aa, OMV_GPU_SPLIT_DEPTH, dst_img, split_edge, render);
}

void omv_gpu_split_quad(const float *xy, uint32_t aa, const image_t *dst_img,
                        omv_gpu_split_edge_t split_edge, omv_gpu_render_t render) {
    omv_gpu_vertex_t c[4];
    for (int i = 0; i < 4; i++) {
        c[i] = (omv_gpu_vertex_t) {
            xy[i * 2], xy[(i * 2) + 1], 1.0f, 0.0f, 0.0f
        };
    }
    // Corners 0, 1, 2 (edges 0, 1) and 0, 2, 3 (edges 2, 3 as its edges 1, 2).
    omv_gpu_split(&c[0], &c[1], &c[2], aa & 3, OMV_GPU_SPLIT_DEPTH, dst_img, split_edge, render);
    omv_gpu_split(&c[0], &c[2], &c[3], (aa >> 1) & 6, OMV_GPU_SPLIT_DEPTH, dst_img, split_edge, render);
}
#endif // OMV_GPU_3D_ENABLE
