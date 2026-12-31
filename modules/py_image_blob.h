/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2013-2026 OpenMV, LLC.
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
 * Blob, hull, moments and contour Python objects.
 */
#ifndef __PY_IMAGE_BLOB_H__
#define __PY_IMAGE_BLOB_H__
#include "imlib.h"

// Blob fields, in tuple order.
typedef enum {
    BLOB_FIELD_X,
    BLOB_FIELD_Y,
    BLOB_FIELD_W,
    BLOB_FIELD_H,
    BLOB_FIELD_CX,
    BLOB_FIELD_CY,
    BLOB_FIELD_PIXELS,
    BLOB_FIELD_ROTATION,
    BLOB_FIELD_CODE,
    BLOB_FIELD_COUNT,
    BLOB_FIELD_PERIMETER,
    BLOB_FIELD_ROUNDNESS,
    BLOB_FIELD_X_HIST_BINS,
    BLOB_FIELD_Y_HIST_BINS,
    BLOB_FIELD_CORNERS,
    BLOB_FIELD_MIN_CORNERS,
    BLOB_FIELD_CXF,
    BLOB_FIELD_CYF,
    BLOB_FIELD_ELONGATION,
    BLOB_FIELD_AREA,
    BLOB_FIELD_DENSITY,
    BLOB_FIELD_COMPACTNESS,
    BLOB_FIELD_RECT,
    BLOB_FIELD_HULL,
    BLOB_FIELD_MOMENTS,
    BLOB_FIELD_CONTOURS,
    BLOB_NUM_FIELDS,
} blob_field_t;

MP_DECLARE_CONST_FUN_OBJ_KW(py_image_find_blobs_obj);
MP_DECLARE_CONST_FUN_OBJ_KW(py_image_draw_contours_obj);
MP_DECLARE_CONST_FUN_OBJ_2(py_image_match_shapes_obj);
MP_DECLARE_CONST_FUN_OBJ_2(py_image_match_histograms_obj);
MP_DECLARE_CONST_FUN_OBJ_1(py_image_get_solidity_obj);
MP_DECLARE_CONST_FUN_OBJ_1(py_image_get_convexity_obj);
MP_DECLARE_CONST_FUN_OBJ_1(py_image_get_enclosing_circle_obj);

void py_get_min_corners(mp_obj_t min_corners, int *x0, int *y0, int *x1, int *y1,
                        int *x2, int *y2, int *x3, int *y3);
#endif // __PY_IMAGE_BLOB_H__
