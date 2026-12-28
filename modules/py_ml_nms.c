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
 * Non-maximum suppression.
 */
#include <math.h>
#include <string.h>
#include "py/runtime.h"
#include "py/obj.h"

#if MICROPY_PY_ML
#include "ulab/code/ndarray.h"

typedef struct _py_ml_nms_box_t {
    int x, y, w, h;
    int label;
    float score;
    mp_obj_t keypoints;
} py_ml_nms_box_t;

typedef struct _py_ml_nms_obj_t {
    mp_obj_base_t base;
    int window_w;
    int window_h;
    int roi[4];
    size_t len;
    size_t alloc;
    py_ml_nms_box_t *boxes;
} py_ml_nms_obj_t;

// Not a number clamps to 0.
static inline float py_ml_nms_clamp(float x, float max) {
    return x > 0.0f ? MIN(x, max) : 0.0f;
}

static void py_ml_nms_add(py_ml_nms_obj_t *self, float xmin, float ymin, float xmax, float ymax,
                          float score, mp_int_t label, mp_obj_t keypoints) {
    if (!(score >= 0.0f && score <= 1.0f)) {
        return;
    }

    if (label < 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("Label index must not be negative"));
    }

    xmin = py_ml_nms_clamp(xmin, self->window_w);
    ymin = py_ml_nms_clamp(ymin, self->window_h);
    xmax = py_ml_nms_clamp(xmax, self->window_w);
    ymax = py_ml_nms_clamp(ymax, self->window_h);

    int w = (int) (xmax - xmin);
    int h = (int) (ymax - ymin);

    if (w <= 0 || h <= 0) {
        return;
    }

    if (self->len == self->alloc) {
        size_t alloc = self->alloc ? self->alloc * 2 : 16;
        self->boxes = m_renew(py_ml_nms_box_t, self->boxes, self->alloc, alloc);
        self->alloc = alloc;
    }

    self->boxes[self->len++] = (py_ml_nms_box_t) {
        .x = (int) xmin, .y = (int) ymin, .w = w, .h = h,
        .label = label, .score = score, .keypoints = keypoints
    };
}

// add_bounding_box(xmin, ymin, xmax, ymax, score, label_index, keypoints=None)
static mp_obj_t py_ml_nms_add_bounding_box(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_xmin, ARG_ymin, ARG_xmax, ARG_ymax, ARG_score, ARG_label_index, ARG_keypoints };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_xmin,        MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_ymin,        MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_xmax,        MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_ymax,        MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_score,       MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_label_index, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_keypoints,   MP_ARG_OBJ,                   {.u_rom_obj = MP_ROM_NONE} },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    mp_obj_t keypoints = args[ARG_keypoints].u_obj;
    if (keypoints != mp_const_none) {
        ndarray_obj_t *array = MP_OBJ_TO_PTR(keypoints);
        if (!mp_obj_is_type(keypoints, &ulab_ndarray_type) || array->dtype != NDARRAY_FLOAT ||
            array->ndim != 2 || array->shape[ULAB_MAX_DIMS - 1] < 2) {
            mp_raise_ValueError(MP_ERROR_TEXT("Expected keypoints as a (n, 2) or wider float ndarray"));
        }
    }

    py_ml_nms_add(MP_OBJ_TO_PTR(pos_args[0]),
                  mp_obj_get_float(args[ARG_xmin].u_obj), mp_obj_get_float(args[ARG_ymin].u_obj),
                  mp_obj_get_float(args[ARG_xmax].u_obj), mp_obj_get_float(args[ARG_ymax].u_obj),
                  mp_obj_get_float(args[ARG_score].u_obj), args[ARG_label_index].u_int, keypoints);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_ml_nms_add_bounding_box_obj, 1, py_ml_nms_add_bounding_box);

// add_bounding_boxes(xmin, ymin, xmax, ymax, scores, label_indices=None)
//
// Adds many boxes at once, from 1D arrays. Without label indices, they are all 0.
static mp_obj_t py_ml_nms_add_bounding_boxes(size_t n_args, const mp_obj_t *args) {
    py_ml_nms_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    size_t count = n_args > 6 && args[6] != mp_const_none ? 6 : 5;
    ndarray_obj_t *arrays[6];

    for (size_t i = 0; i < count; i++) {
        arrays[i] = MP_OBJ_TO_PTR(args[i + 1]);
        if (!mp_obj_is_type(args[i + 1], &ulab_ndarray_type) || arrays[i]->ndim != 1 ||
            arrays[i]->len != arrays[0]->len) {
            mp_raise_ValueError(MP_ERROR_TEXT("Expected 1D ndarrays of the same length"));
        }
    }

    for (size_t i = 0; i < arrays[0]->len; i++) {
        float v[6] = { 0 };
        for (size_t j = 0; j < count; j++) {
            uint8_t *data = (uint8_t *) arrays[j]->array + (int32_t) i * arrays[j]->strides[ULAB_MAX_DIMS - 1];
            v[j] = ndarray_get_float_value(data, arrays[j]->dtype);
        }
        // Also catches a label that's not a number, or too large to convert.
        if (!(v[5] >= 0.0f && v[5] < 2147483648.0f)) {
            mp_raise_ValueError(MP_ERROR_TEXT("Invalid label index"));
        }
        py_ml_nms_add(self, v[0], v[1], v[2], v[3], v[4], (mp_int_t) v[5], mp_const_none);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_ml_nms_add_bounding_boxes_obj, 6, 7, py_ml_nms_add_bounding_boxes);

static float py_ml_nms_iou(const py_ml_nms_box_t *a, const py_ml_nms_box_t *b) {
    int w = MIN(a->x + a->w, b->x + b->w) - MAX(a->x, b->x);
    int h = MIN(a->y + a->h, b->y + b->h) - MAX(a->y, b->y);

    if (w <= 0 || h <= 0) {
        return 0.0f;
    }

    int intersection = w * h;
    return (float) intersection / (float) (a->w * a->h + b->w * b->h - intersection);
}

// Scales x and y in place.
static void py_ml_nms_map_keypoints(mp_obj_t keypoints, float x_scale, float y_scale,
                                    float x_offset, float y_offset) {
    ndarray_obj_t *array = MP_OBJ_TO_PTR(keypoints);
    uint8_t *row = array->array;

    for (size_t i = 0; i < array->shape[ULAB_MAX_DIMS - 2]; i++, row += array->strides[ULAB_MAX_DIMS - 2]) {
        mp_float_t *x = (mp_float_t *) row;
        mp_float_t *y = (mp_float_t *) (row + array->strides[ULAB_MAX_DIMS - 1]);
        *x = *x * x_scale + x_offset;
        *y = *y * y_scale + y_offset;
    }
}

// get_bounding_boxes(threshold=0.1, sigma=0.1)
//
// Soft-NMS: takes the box with the highest score, lowers the scores of the others by how much
// they overlap it, drops the ones under the threshold, and repeats. Returns a list per label
// index of ([x, y, w, h], score) or ([x, y, w, h], score, keypoints), with the highest scores
// first, in the coordinates of the image that the ROI is in. This removes all of the boxes.
static mp_obj_t py_ml_nms_get_bounding_boxes(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_threshold, ARG_sigma };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_threshold, MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_sigma,     MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    py_ml_nms_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    float threshold = args[ARG_threshold].u_obj == mp_const_none ? 0.1f :
                      mp_obj_get_float(args[ARG_threshold].u_obj);
    float sigma = args[ARG_sigma].u_obj == mp_const_none ? 0.1f : mp_obj_get_float(args[ARG_sigma].u_obj);
    float sigma_scale = sigma > 0.0f ? -1.0f / sigma : 0.0f;

    py_ml_nms_box_t *boxes = self->boxes;
    size_t len = self->len;
    int max_label = 0;

    // The boxes up to i are done, and the ones after are in the order they were added.
    for (size_t i = 0; i < len; i++) {
        size_t best = i;
        for (size_t j = i + 1; j < len; j++) {
            if (boxes[j].score > boxes[best].score) {
                best = j;
            }
        }

        py_ml_nms_box_t box = boxes[best];
        memmove(&boxes[i + 1], &boxes[i], (best - i) * sizeof(py_ml_nms_box_t));
        boxes[i] = box;
        max_label = MAX(max_label, box.label);

        size_t keep = i + 1;
        for (size_t j = i + 1; j < len; j++) {
            float v = py_ml_nms_iou(&box, &boxes[j]);
            float score = boxes[j].score;
            if (v > 0.0f) {
                score *= expf(sigma_scale * v * v);
            }
            if (score >= threshold && score > 0.0f) {
                boxes[keep] = boxes[j];
                boxes[keep++].score = score;
            }
        }
        len = keep;
    }

    // Map the boxes back to the input image.
    const int *roi = self->roi;
    float x_scale = roi[2] / (float) self->window_w;
    float y_scale = roi[3] / (float) self->window_h;
    float x_offset = (roi[2] - self->window_w * x_scale) / 2 + roi[0];
    float y_offset = (roi[3] - self->window_h * y_scale) / 2 + roi[1];

    // Create a list per label with (rect, score) tuples.
    mp_obj_t output = mp_obj_new_list(0, NULL);
    for (int i = 0; i <= max_label; i++) {
        mp_obj_list_append(output, mp_obj_new_list(0, NULL));
    }

    mp_obj_t *lists;
    size_t lists_len;
    mp_obj_list_get(output, &lists_len, &lists);

    for (size_t i = 0; i < len; i++) {
        py_ml_nms_box_t *box = &boxes[i];
        mp_obj_t rect[4] = {
            mp_obj_new_int((int) (box->x * x_scale + x_offset)),
            mp_obj_new_int((int) (box->y * y_scale + y_offset)),
            mp_obj_new_int((int) (box->w * x_scale)),
            mp_obj_new_int((int) (box->h * y_scale)),
        };
        mp_obj_t items[3] = { mp_obj_new_list(4, rect), mp_obj_new_float(box->score), box->keypoints };
        bool has_keypoints = box->keypoints != mp_const_none;
        if (has_keypoints) {
            py_ml_nms_map_keypoints(box->keypoints, x_scale, y_scale, x_offset, y_offset);
        }
        mp_obj_list_append(lists[box->label], mp_obj_new_tuple(has_keypoints ? 3 : 2, items));
    }

    self->len = 0;
    return output;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_ml_nms_get_bounding_boxes_obj, 1, py_ml_nms_get_bounding_boxes);

// The number of boxes added.
static mp_obj_t py_ml_nms_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    py_ml_nms_obj_t *self = MP_OBJ_TO_PTR(self_in);
    switch (op) {
        case MP_UNARY_OP_BOOL:
            return mp_obj_new_bool(self->len);
        case MP_UNARY_OP_LEN:
            return MP_OBJ_NEW_SMALL_INT(self->len);
        default:
            return MP_OBJ_NULL; // op not supported
    }
}

// NMS(window_w, window_h, roi)
//
// The window is the input of the model, which the boxes are in, and the ROI (x, y, w, h) is
// the part of the image that was scaled to it.
static mp_obj_t py_ml_nms_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    enum { ARG_window_w, ARG_window_h, ARG_roi };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_window_w, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_window_h, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_roi,      MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    mp_obj_t *roi;
    mp_obj_get_array_fixed_n(args[ARG_roi].u_obj, 4, &roi);

    py_ml_nms_obj_t *self = mp_obj_malloc(py_ml_nms_obj_t, type);
    self->window_w = args[ARG_window_w].u_int;
    self->window_h = args[ARG_window_h].u_int;
    for (size_t i = 0; i < 4; i++) {
        self->roi[i] = mp_obj_get_int(roi[i]);
    }
    self->len = 0;
    self->alloc = 0;
    self->boxes = NULL;

    if (self->window_w < 1 || self->window_h < 1) {
        mp_raise_ValueError(MP_ERROR_TEXT("Invalid window dimensions!"));
    }

    if (self->roi[2] < 1 || self->roi[3] < 1) {
        mp_raise_ValueError(MP_ERROR_TEXT("Invalid ROI dimensions!"));
    }

    return MP_OBJ_FROM_PTR(self);
}

static const mp_rom_map_elem_t py_ml_nms_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR_add_bounding_box),    MP_ROM_PTR(&py_ml_nms_add_bounding_box_obj) },
    { MP_ROM_QSTR(MP_QSTR_add_bounding_boxes),  MP_ROM_PTR(&py_ml_nms_add_bounding_boxes_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_bounding_boxes),  MP_ROM_PTR(&py_ml_nms_get_bounding_boxes_obj) },
};
static MP_DEFINE_CONST_DICT(py_ml_nms_locals_dict, py_ml_nms_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    py_ml_nms_type,
    MP_QSTR_NMS,
    MP_TYPE_FLAG_NONE,
    make_new, py_ml_nms_make_new,
    unary_op, py_ml_nms_unary_op,
    locals_dict, &py_ml_nms_locals_dict
    );
#endif // MICROPY_PY_ML
