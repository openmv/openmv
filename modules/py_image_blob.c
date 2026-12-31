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
#include <string.h>
#include <limits.h>
#include "py/nlr.h"
#include "py/obj.h"
#include "py/objlist.h"
#include "py/objtuple.h"
#include "py/runtime.h"

#include "imlib.h"
#include "umalloc.h"
#include "py_assert.h"
#include "py_helper.h"
#include "py_image.h"
#include "py_image_blob.h"
#include "py_image_stats.h"

static const qstr blob_fields[BLOB_NUM_FIELDS] = {
    [BLOB_FIELD_X] = MP_QSTR_x,
    [BLOB_FIELD_Y] = MP_QSTR_y,
    [BLOB_FIELD_W] = MP_QSTR_w,
    [BLOB_FIELD_H] = MP_QSTR_h,
    [BLOB_FIELD_CX] = MP_QSTR_cx,
    [BLOB_FIELD_CY] = MP_QSTR_cy,
    [BLOB_FIELD_PIXELS] = MP_QSTR_pixels,
    [BLOB_FIELD_ROTATION] = MP_QSTR_rotation,
    [BLOB_FIELD_CODE] = MP_QSTR_code,
    [BLOB_FIELD_COUNT] = MP_QSTR_count,
    [BLOB_FIELD_PERIMETER] = MP_QSTR_perimeter,
    [BLOB_FIELD_ROUNDNESS] = MP_QSTR_roundness,
    [BLOB_FIELD_X_HIST_BINS] = MP_QSTR_x_hist_bins,
    [BLOB_FIELD_Y_HIST_BINS] = MP_QSTR_y_hist_bins,
    [BLOB_FIELD_CORNERS] = MP_QSTR_corners,
    [BLOB_FIELD_MIN_CORNERS] = MP_QSTR_min_corners,
    [BLOB_FIELD_CXF] = MP_QSTR_cxf,
    [BLOB_FIELD_CYF] = MP_QSTR_cyf,
    [BLOB_FIELD_ELONGATION] = MP_QSTR_elongation,
    [BLOB_FIELD_AREA] = MP_QSTR_area,
    [BLOB_FIELD_DENSITY] = MP_QSTR_density,
    [BLOB_FIELD_COMPACTNESS] = MP_QSTR_compactness,
    [BLOB_FIELD_RECT] = MP_QSTR_rect,
    [BLOB_FIELD_HULL] = MP_QSTR_hull,
    [BLOB_FIELD_MOMENTS] = MP_QSTR_moments,
    [BLOB_FIELD_CONTOURS] = MP_QSTR_contours,
};

// The convex hull of a blob, its points in order, stored compactly.
typedef struct py_hull_obj {
    mp_obj_base_t base;
    float perimeter;    // Of the blob, which its convexity compares the hull's to.
    size_t len;
    point_t points[];
} py_hull_obj_t;

static const mp_obj_type_t py_hull_type;

typedef struct py_hull_it_obj {
    mp_obj_base_t base;
    mp_fun_1_t iternext;
    py_hull_obj_t *hull;
    size_t index;
} py_hull_it_obj_t;

static mp_obj_t py_hull_new(point_t *points, size_t len, float perimeter) {
    py_hull_obj_t *o = mp_obj_malloc_var(py_hull_obj_t, points, point_t, len, &py_hull_type);
    o->perimeter = perimeter;
    o->len = len;
    memcpy(o->points, points, len * sizeof(point_t));
    return MP_OBJ_FROM_PTR(o);
}

static mp_obj_t py_hull_point(py_hull_obj_t *self, size_t i) {
    return mp_obj_new_tuple(2, (mp_obj_t []) {
        mp_obj_new_int(self->points[i].x), mp_obj_new_int(self->points[i].y)
    });
}

static void py_hull_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    py_hull_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_print_str(print, "(");
    for (size_t i = 0; i < self->len; i++) {
        mp_printf(print, "%s(%d, %d)", i ? ", " : "", self->points[i].x, self->points[i].y);
    }
    mp_print_str(print, ")");
}

static mp_obj_t py_hull_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    py_hull_obj_t *self = MP_OBJ_TO_PTR(self_in);
    switch (op) {
        case MP_UNARY_OP_LEN:
            return mp_obj_new_int(self->len);
        default:
            return MP_OBJ_NULL;
    }
}

static mp_obj_t py_hull_subscr(mp_obj_t self_in, mp_obj_t index, mp_obj_t value) {
    py_hull_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (value != MP_OBJ_SENTINEL) {
        return MP_OBJ_NULL;
    }
    return py_hull_point(self, mp_get_index(self->base.type, self->len, index, false));
}

static mp_obj_t py_hull_it_iternext(mp_obj_t self_in) {
    py_hull_it_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->index >= self->hull->len) {
        return MP_OBJ_STOP_ITERATION;
    }
    return py_hull_point(self->hull, self->index++);
}

static mp_obj_t py_hull_getiter(mp_obj_t self_in, mp_obj_iter_buf_t *iter_buf) {
    MP_STATIC_ASSERT(sizeof(py_hull_it_obj_t) <= sizeof(mp_obj_iter_buf_t));
    py_hull_it_obj_t *o = (py_hull_it_obj_t *) iter_buf;
    o->base.type = &mp_type_polymorph_iter;
    o->iternext = py_hull_it_iternext;
    o->hull = MP_OBJ_TO_PTR(self_in);
    o->index = 0;
    return MP_OBJ_FROM_PTR(o);
}

static void py_hull_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    py_hull_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if ((dest[0] == MP_OBJ_NULL) && (attr == MP_QSTR_area)) {
        dest[0] = mp_obj_new_float(point_polygon_area(self->points, self->len));
    }
}

static MP_DEFINE_CONST_OBJ_TYPE(
    py_hull_type,
    MP_QSTR_Hull,
    MP_TYPE_FLAG_ITER_IS_GETITER,
    print, py_hull_print,
    unary_op, py_hull_unary_op,
    subscr, py_hull_subscr,
    iter, py_hull_getiter,
    attr, py_hull_attr
    );

// The moments of a blob: its pixels, centroid and central moments, from which the rest are computed
// when read.
typedef struct py_moments_obj {
    mp_obj_base_t base;
    find_blobs_moments_t moments;
} py_moments_obj_t;

static const mp_obj_type_t py_moments_type;

static mp_obj_t py_moments_new(find_blobs_list_lnk_data_t *blob) {
    py_moments_obj_t *o = mp_obj_malloc(py_moments_obj_t, &py_moments_type);
    imlib_find_blobs_moments(blob, &o->moments);
    return MP_OBJ_FROM_PTR(o);
}

static mp_obj_t py_moments_hu(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_log };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_log, MP_ARG_BOOL | MP_ARG_KW_ONLY, {.u_bool = false} },
    };
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    py_moments_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    float hu[7];
    imlib_find_blobs_hu(&self->moments, hu, args[ARG_log].u_bool);

    mp_obj_t items[7];
    for (int i = 0; i < 7; i++) {
        items[i] = mp_obj_new_float(hu[i]);
    }
    return mp_obj_new_tuple(7, items);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_moments_hu_obj, 1, py_moments_hu);

typedef enum {
    MOMENT_RAW,
    MOMENT_CENTRAL,
    MOMENT_NORMALIZED,
} moment_kind_t;

static const struct {
    qstr_short_t name;
    uint8_t kind;
    uint8_t p;
    uint8_t q;
} py_moments_attrs[] = {
    { MP_QSTR_m00, MOMENT_RAW, 0, 0 },
    { MP_QSTR_m10, MOMENT_RAW, 1, 0 },
    { MP_QSTR_m01, MOMENT_RAW, 0, 1 },
    { MP_QSTR_m20, MOMENT_RAW, 2, 0 },
    { MP_QSTR_m11, MOMENT_RAW, 1, 1 },
    { MP_QSTR_m02, MOMENT_RAW, 0, 2 },
    { MP_QSTR_m30, MOMENT_RAW, 3, 0 },
    { MP_QSTR_m21, MOMENT_RAW, 2, 1 },
    { MP_QSTR_m12, MOMENT_RAW, 1, 2 },
    { MP_QSTR_m03, MOMENT_RAW, 0, 3 },
    { MP_QSTR_mu20, MOMENT_CENTRAL, 2, 0 },
    { MP_QSTR_mu11, MOMENT_CENTRAL, 1, 1 },
    { MP_QSTR_mu02, MOMENT_CENTRAL, 0, 2 },
    { MP_QSTR_mu30, MOMENT_CENTRAL, 3, 0 },
    { MP_QSTR_mu21, MOMENT_CENTRAL, 2, 1 },
    { MP_QSTR_mu12, MOMENT_CENTRAL, 1, 2 },
    { MP_QSTR_mu03, MOMENT_CENTRAL, 0, 3 },
    { MP_QSTR_nu20, MOMENT_NORMALIZED, 2, 0 },
    { MP_QSTR_nu11, MOMENT_NORMALIZED, 1, 1 },
    { MP_QSTR_nu02, MOMENT_NORMALIZED, 0, 2 },
    { MP_QSTR_nu30, MOMENT_NORMALIZED, 3, 0 },
    { MP_QSTR_nu21, MOMENT_NORMALIZED, 2, 1 },
    { MP_QSTR_nu12, MOMENT_NORMALIZED, 1, 2 },
    { MP_QSTR_nu03, MOMENT_NORMALIZED, 0, 3 },
};

static void py_moments_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    py_moments_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }

    if (attr == MP_QSTR_hu) {
        dest[0] = MP_OBJ_FROM_PTR(&py_moments_hu_obj);
        dest[1] = self_in;
        return;
    }

    for (size_t i = 0; i < MP_ARRAY_SIZE(py_moments_attrs); i++) {
        if (py_moments_attrs[i].name != attr) {
            continue;
        }

        int p = py_moments_attrs[i].p;
        int q = py_moments_attrs[i].q;
        float value;
        if (py_moments_attrs[i].kind == MOMENT_RAW) {
            value = imlib_find_blobs_raw_moment(&self->moments, p, q);
        } else if (py_moments_attrs[i].kind == MOMENT_CENTRAL) {
            value = imlib_find_blobs_mu(&self->moments, p, q);
        } else {
            value = imlib_find_blobs_nu(&self->moments, p, q);
        }

        dest[0] = mp_obj_new_float(value);
        return;
    }
}

static void py_moments_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    py_moments_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "{\"m00\":%f, \"mu20\":%f, \"mu11\":%f, \"mu02\":%f, \"mu30\":%f, "
              "\"mu21\":%f, \"mu12\":%f, \"mu03\":%f}",
              (double) self->moments.m00, (double) self->moments.mu20, (double) self->moments.mu11,
              (double) self->moments.mu02, (double) self->moments.mu30, (double) self->moments.mu21,
              (double) self->moments.mu12, (double) self->moments.mu03);
}

static MP_DEFINE_CONST_OBJ_TYPE(
    py_moments_type,
    MP_QSTR_Moments,
    MP_TYPE_FLAG_NONE,
    print, py_moments_print,
    attr, py_moments_attr
    );

// A contour of a blob, stored as the chain code of the steps around it, decoded when iterated.
typedef struct py_contour_obj {
    mp_obj_base_t base;
    find_blobs_contour_t contour;
} py_contour_obj_t;

typedef struct py_contour_it_obj {
    mp_obj_base_t base;
    mp_fun_1_t iternext;
    py_contour_obj_t *contour;
    size_t index;
    point_t p;
} py_contour_it_obj_t;

static const mp_obj_type_t py_contour_type;

static mp_obj_t py_contour_new(find_blobs_contour_t *contour) {
    size_t size = imlib_find_blobs_contour_size(contour);
    py_contour_obj_t *o = mp_obj_malloc_var(py_contour_obj_t, contour, uint8_t, size, &py_contour_type);
    memcpy(&o->contour, contour, size);
    return MP_OBJ_FROM_PTR(o);
}

static mp_obj_t py_contour_point(int x, int y) {
    return mp_obj_new_tuple(2, (mp_obj_t []) {mp_obj_new_int(x), mp_obj_new_int(y)});
}

static void py_contour_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "{\"x\":%d, \"y\":%d, \"hole\":%s, \"points\":%u}",
              self->contour.start.x, self->contour.start.y, self->contour.hole ? "true" : "false",
              (unsigned) imlib_find_blobs_contour_len(&self->contour));
}

static mp_obj_t py_contour_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    switch (op) {
        case MP_UNARY_OP_LEN:
            return mp_obj_new_int(imlib_find_blobs_contour_len(&self->contour));
        default:
            return MP_OBJ_NULL;
    }
}

static mp_obj_t py_contour_it_iternext(mp_obj_t self_in) {
    py_contour_it_obj_t *self = MP_OBJ_TO_PTR(self_in);
    find_blobs_contour_t *contour = &self->contour->contour;
    if (self->index >= imlib_find_blobs_contour_len(contour)) {
        return MP_OBJ_STOP_ITERATION;
    }
    if (contour->approximated) {
        point_t *p = &contour->points[self->index++];
        return py_contour_point(p->x, p->y);
    }

    mp_obj_t point = py_contour_point(self->p.x, self->p.y);
    if (self->index < contour->steps) {
        imlib_find_blobs_contour_step(contour, self->index, &self->p);
    }
    self->index += 1;
    return point;
}

static mp_obj_t py_contour_getiter(mp_obj_t self_in, mp_obj_iter_buf_t *iter_buf) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    py_contour_it_obj_t *o = m_new_obj(py_contour_it_obj_t);
    o->base.type = &mp_type_polymorph_iter;
    o->iternext = py_contour_it_iternext;
    o->contour = self;
    o->index = 0;
    o->p = self->contour.start;
    return MP_OBJ_FROM_PTR(o);
}

// Only approximated contours have their points stored, for indexing.
static mp_obj_t py_contour_subscr(mp_obj_t self_in, mp_obj_t index, mp_obj_t value) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (value != MP_OBJ_SENTINEL || !self->contour.approximated) {
        return MP_OBJ_NULL;
    }
    point_t *p = &self->contour.points[mp_get_index(self->base.type, self->contour.corners, index, false)];
    return py_contour_point(p->x, p->y);
}

static mp_obj_t py_contour_approx_poly(mp_obj_t self_in, mp_obj_t epsilon_obj) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    point_t *points = uma_malloc(imlib_find_blobs_contour_len(&self->contour) * sizeof(point_t), UMA_DTCM);
    size_t n = imlib_find_blobs_contour_decode(&self->contour, points);
    n = imlib_approx_poly(points, n, mp_obj_get_float(epsilon_obj));

    mp_obj_list_t *list = MP_OBJ_TO_PTR(mp_obj_new_list(n, NULL));
    for (size_t i = 0; i < n; i++) {
        list->items[i] = py_contour_point(points[i].x, points[i].y);
    }
    uma_free(points);
    return MP_OBJ_FROM_PTR(list);
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_contour_approx_poly_obj, py_contour_approx_poly);

// Returns true if a point is on or inside the contour.
static mp_obj_t py_contour_contains(mp_obj_t self_in, mp_obj_t point_obj) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_obj_t *point;
    mp_obj_get_array_fixed_n(point_obj, 2, &point);
    return mp_obj_new_bool(imlib_find_blobs_contour_contains(&self->contour, mp_obj_get_int(point[0]),
                                                             mp_obj_get_int(point[1])));
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_contour_contains_obj, py_contour_contains);

static const qstr py_defect_fields[] = {MP_QSTR_start, MP_QSTR_end, MP_QSTR_far, MP_QSTR_depth};

// Returns the convexity defects of the contour at least min_depth pixels deep, 1 by default.
static mp_obj_t py_contour_defects(size_t n_args, const mp_obj_t *args) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    float min_depth = n_args > 1 ? mp_obj_get_float(args[1]) : 1.0f;
    size_t n = imlib_find_blobs_contour_len(&self->contour);
    find_blobs_defect_t *defects = uma_malloc(n * sizeof(find_blobs_defect_t), UMA_DTCM);
    n = imlib_find_blobs_contour_defects(&self->contour, min_depth, defects);

    mp_obj_list_t *list = MP_OBJ_TO_PTR(mp_obj_new_list(n, NULL));
    for (size_t i = 0; i < n; i++) {
        find_blobs_defect_t *d = &defects[i];
        mp_obj_t items[] = {
            py_contour_point(d->start.x, d->start.y),
            py_contour_point(d->end.x, d->end.y),
            py_contour_point(d->far.x, d->far.y),
            mp_obj_new_float(d->depth),
        };
        list->items[i] = mp_obj_new_attrtuple(py_defect_fields, 4, items);
    }
    uma_free(defects);
    return MP_OBJ_FROM_PTR(list);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_contour_defects_obj, 1, 2, py_contour_defects);

static void py_contour_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    py_contour_obj_t *self = MP_OBJ_TO_PTR(self_in);
    find_blobs_contour_t *contour = &self->contour;
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    switch (attr) {
        case MP_QSTR_hole:
            dest[0] = mp_obj_new_bool(contour->hole);
            break;
        case MP_QSTR_arc_length:
            dest[0] = mp_obj_new_float(imlib_find_blobs_contour_arc_length(contour));
            break;
        case MP_QSTR_area:
            dest[0] = mp_obj_new_float(imlib_find_blobs_contour_area(contour));
            break;
        case MP_QSTR_contains:
            dest[0] = MP_OBJ_FROM_PTR(&py_contour_contains_obj);
            dest[1] = self_in;
            break;
        case MP_QSTR_defects:
            dest[0] = MP_OBJ_FROM_PTR(&py_contour_defects_obj);
            dest[1] = self_in;
            break;
        case MP_QSTR_approx_poly:
            dest[0] = MP_OBJ_FROM_PTR(&py_contour_approx_poly_obj);
            dest[1] = self_in;
            break;
        default:
            break;
    }
}

static MP_DEFINE_CONST_OBJ_TYPE(
    py_contour_type,
    MP_QSTR_Contour,
    MP_TYPE_FLAG_ITER_IS_GETITER,
    print, py_contour_print,
    unary_op, py_contour_unary_op,
    subscr, py_contour_subscr,
    iter, py_contour_getiter,
    attr, py_contour_attr
    );

// Draws a blob's contours, a contour, or a list of contours.
static mp_obj_t py_image_draw_contours(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_color, ARG_thickness, ARG_fill };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_color,     MP_ARG_OBJ,  {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_thickness, MP_ARG_INT,  {.u_int = 1} },
        { MP_QSTR_fill,      MP_ARG_BOOL, {.u_bool = false} },
    };

    image_t *image = py_helper_arg_to_image(pos_args[0], ARG_IMAGE_MUTABLE);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 2, pos_args + 2, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    mp_obj_t arg = pos_args[1];
    size_t len = 1;
    mp_obj_t *items = &arg;

    if (!mp_obj_is_type(arg, &py_contour_type)) {
        if (mp_obj_is_tuple_compatible(arg)) {
            mp_obj_tuple_get(arg, &len, &items);
        } else {
            mp_obj_get_array(arg, &len, &items);
        }
        // A blob holds its contours in a list.
        if (len > BLOB_FIELD_CONTOURS && !mp_obj_is_type(items[0], &py_contour_type)) {
            if (items[BLOB_FIELD_CONTOURS] == mp_const_none) {
                mp_raise_ValueError(MP_ERROR_TEXT("The blob has no contours, use find_blobs(contours=True)"));
            }
            mp_obj_get_array(items[BLOB_FIELD_CONTOURS], &len, &items);
        }
    }

    find_blobs_contour_t **contours = uma_malloc(len * sizeof(find_blobs_contour_t *), UMA_DTCM);
    for (size_t i = 0; i < len; i++) {
        if (!mp_obj_is_type(items[i], &py_contour_type)) {
            mp_raise_TypeError(MP_ERROR_TEXT("Expected a blob or contours"));
        }
        contours[i] = &((py_contour_obj_t *) MP_OBJ_TO_PTR(items[i]))->contour;
    }

    int color = py_helper_arg_to_color(image, args[ARG_color].u_obj, -1); // White.
    imlib_draw_contours(image, contours, len, color, args[ARG_thickness].u_int, args[ARG_fill].u_bool);
    uma_free(contours);
    return pos_args[0];
}
MP_DEFINE_CONST_FUN_OBJ_KW(py_image_draw_contours_obj, 2, py_image_draw_contours);

#define NEW_CORNER_TUPLE(corners, index) \
    mp_obj_new_tuple(2, (mp_obj_t []) {mp_obj_new_int(corners[(index)].x), mp_obj_new_int(corners[(index)].y)})

static mp_obj_t py_blob_new(find_blobs_list_lnk_data_t *blob) {
    point_t corners[4];
    point_t min_corners[4];
    imlib_find_blobs_corners(blob, corners, min_corners);

    int pixels = blob->pixels;
    float cxf = blob->centroid_x;
    float cyf = blob->centroid_y;
    float rotation = blob->rotation;
    float roundness = blob->roundness;
    float perimeter = blob->perimeter;
    int area = blob->rect.w * blob->rect.h;
    mp_obj_t density_obj = mp_obj_new_float(IM_DIV(pixels, ((float) area)));

    mp_obj_t x_hist_bins = mp_obj_new_list(blob->x_hist_bins_count, NULL);
    mp_obj_t y_hist_bins = mp_obj_new_list(blob->y_hist_bins_count, NULL);

    mp_obj_list_t *xhb = MP_OBJ_TO_PTR(x_hist_bins);
    mp_obj_list_t *yhb = MP_OBJ_TO_PTR(y_hist_bins);
    for (int i = 0; i < blob->x_hist_bins_count; i++) {
        xhb->items[i] = mp_obj_new_int(blob->x_hist_bins[i]);
    }
    for (int i = 0; i < blob->y_hist_bins_count; i++) {
        yhb->items[i] = mp_obj_new_int(blob->y_hist_bins[i]);
    }

    mp_obj_t x = mp_obj_new_int(blob->rect.x);
    mp_obj_t y = mp_obj_new_int(blob->rect.y);
    mp_obj_t w = mp_obj_new_int(blob->rect.w);
    mp_obj_t h = mp_obj_new_int(blob->rect.h);

    mp_obj_t items[BLOB_NUM_FIELDS];
    items[BLOB_FIELD_X] = x;
    items[BLOB_FIELD_Y] = y;
    items[BLOB_FIELD_W] = w;
    items[BLOB_FIELD_H] = h;
    items[BLOB_FIELD_CX] = mp_obj_new_int(fast_roundf(cxf));
    items[BLOB_FIELD_CY] = mp_obj_new_int(fast_roundf(cyf));
    items[BLOB_FIELD_PIXELS] = mp_obj_new_int(pixels);
    items[BLOB_FIELD_ROTATION] = mp_obj_new_float(rotation);
    items[BLOB_FIELD_CODE] = mp_obj_new_int(blob->code);
    items[BLOB_FIELD_COUNT] = mp_obj_new_int(blob->count);
    items[BLOB_FIELD_PERIMETER] = mp_obj_new_int(fast_roundf(perimeter));
    items[BLOB_FIELD_ROUNDNESS] = mp_obj_new_float(roundness);
    items[BLOB_FIELD_X_HIST_BINS] = x_hist_bins;
    items[BLOB_FIELD_Y_HIST_BINS] = y_hist_bins;
    items[BLOB_FIELD_CORNERS] = mp_obj_new_tuple(4, (mp_obj_t []) {
        NEW_CORNER_TUPLE(corners, 0),
        NEW_CORNER_TUPLE(corners, 1),
        NEW_CORNER_TUPLE(corners, 2),
        NEW_CORNER_TUPLE(corners, 3)
    });
    items[BLOB_FIELD_MIN_CORNERS] = mp_obj_new_tuple(4, (mp_obj_t []) {
        NEW_CORNER_TUPLE(min_corners, 0),
        NEW_CORNER_TUPLE(min_corners, 1),
        NEW_CORNER_TUPLE(min_corners, 2),
        NEW_CORNER_TUPLE(min_corners, 3)
    });
    items[BLOB_FIELD_CXF] = mp_obj_new_float(cxf);
    items[BLOB_FIELD_CYF] = mp_obj_new_float(cyf);
    items[BLOB_FIELD_ELONGATION] = mp_obj_new_float(1.0f - roundness);
    items[BLOB_FIELD_AREA] = mp_obj_new_int(area);
    items[BLOB_FIELD_DENSITY] = density_obj;
    items[BLOB_FIELD_COMPACTNESS] = mp_obj_new_float(IM_DIV(pixels * 4.0f * IMLIB_PI, perimeter * perimeter));
    items[BLOB_FIELD_RECT] = mp_obj_new_tuple(4, (mp_obj_t []) {x, y, w, h});
    items[BLOB_FIELD_HULL] = py_hull_new(blob->hull, blob->hull_count, blob->perimeter);
    items[BLOB_FIELD_MOMENTS] = py_moments_new(blob);
    items[BLOB_FIELD_CONTOURS] = mp_const_none;

    if (blob->contours) {
        mp_obj_list_t *contours = MP_OBJ_TO_PTR(mp_obj_new_list(blob->contours_count, NULL));
        for (int i = 0; i < blob->contours_count; i++) {
            contours->items[i] = py_contour_new(blob->contours[i]);
        }
        items[BLOB_FIELD_CONTOURS] = MP_OBJ_FROM_PTR(contours);
    }

    return mp_obj_new_attrtuple(blob_fields, BLOB_NUM_FIELDS, items);
}

void py_get_min_corners(mp_obj_t min_corners, int *x0, int *y0, int *x1, int *y1,
                        int *x2, int *y2, int *x3, int *y3) {
    mp_obj_t *corners, *p0, *p1, *p2, *p3;
    mp_obj_get_array_fixed_n(min_corners, 4, &corners);
    mp_obj_get_array_fixed_n(corners[0], 2, &p0);
    mp_obj_get_array_fixed_n(corners[1], 2, &p1);
    mp_obj_get_array_fixed_n(corners[2], 2, &p2);
    mp_obj_get_array_fixed_n(corners[3], 2, &p3);
    *x0 = mp_obj_get_int(p0[0]);
    *y0 = mp_obj_get_int(p0[1]);
    *x1 = mp_obj_get_int(p1[0]);
    *y1 = mp_obj_get_int(p1[1]);
    *x2 = mp_obj_get_int(p2[0]);
    *y2 = mp_obj_get_int(p2[1]);
    *x3 = mp_obj_get_int(p3[0]);
    *y3 = mp_obj_get_int(p3[1]);
}

static py_hull_obj_t *py_blob_get_hull(size_t len, mp_obj_t *items) {
    if (len <= BLOB_FIELD_HULL || !mp_obj_is_type(items[BLOB_FIELD_HULL], &py_hull_type)) {
        mp_raise_TypeError(MP_ERROR_TEXT("Expected a blob"));
    }
    return MP_OBJ_TO_PTR(items[BLOB_FIELD_HULL]);
}

static bool py_image_find_blobs_threshold_cb(void *fun_obj, find_blobs_list_lnk_data_t *blob) {
    return mp_obj_is_true(mp_call_function_1(fun_obj, py_blob_new(blob)));
}

static bool py_image_find_blobs_merge_cb(void *fun_obj, find_blobs_list_lnk_data_t *blob0, find_blobs_list_lnk_data_t *blob1) {
    return mp_obj_is_true(mp_call_function_2(fun_obj, py_blob_new(blob0), py_blob_new(blob1)));
}

static mp_obj_t py_image_find_blobs(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum {
        ARG_thresholds, ARG_invert, ARG_roi, ARG_x_stride, ARG_y_stride,
        ARG_area_threshold, ARG_pixels_threshold, ARG_merge, ARG_margin,
        ARG_threshold_cb, ARG_merge_cb, ARG_x_hist_bins_max, ARG_y_hist_bins_max, ARG_connectivity,
        ARG_contours, ARG_holes, ARG_approx
    };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_thresholds,       MP_ARG_OBJ | MP_ARG_REQUIRED },
        { MP_QSTR_invert,           MP_ARG_BOOL | MP_ARG_KW_ONLY, {.u_bool = false} },
        { MP_QSTR_roi,              MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_x_stride,        MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 2} },
        { MP_QSTR_y_stride,        MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 1} },
        { MP_QSTR_area_threshold,  MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 10} },
        { MP_QSTR_pixels_threshold, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 10} },
        { MP_QSTR_merge,            MP_ARG_BOOL | MP_ARG_KW_ONLY, {.u_bool = false} },
        { MP_QSTR_margin,           MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 0} },
        { MP_QSTR_threshold_cb,     MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_merge_cb,         MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_x_hist_bins_max, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 0} },
        { MP_QSTR_y_hist_bins_max, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 0} },
        { MP_QSTR_connectivity,    MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = 4} },
        { MP_QSTR_contours,        MP_ARG_BOOL | MP_ARG_KW_ONLY, {.u_bool = false} },
        { MP_QSTR_holes,           MP_ARG_BOOL | MP_ARG_KW_ONLY, {.u_bool = false} },
        { MP_QSTR_approx,          MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
    };
    image_t *image = py_helper_arg_to_image(pos_args[0], ARG_IMAGE_MUTABLE);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    list_t thresholds;
    list_init(&thresholds, sizeof(color_thresholds_list_lnk_data_t));
    py_helper_arg_to_thresholds(args[ARG_thresholds].u_obj, &thresholds);
    if (!list_size(&thresholds)) {
        return mp_obj_new_list(0, NULL);
    }
    bool invert = args[ARG_invert].u_bool;
    rectangle_t roi = py_helper_arg_to_roi(args[ARG_roi].u_obj, image);
    unsigned int x_stride = args[ARG_x_stride].u_int;
    PY_ASSERT_TRUE_MSG(x_stride > 0, "x_stride must not be zero.");
    unsigned int y_stride = args[ARG_y_stride].u_int;
    PY_ASSERT_TRUE_MSG(y_stride > 0, "y_stride must not be zero.");
    unsigned int area_threshold = args[ARG_area_threshold].u_int;
    unsigned int pixels_threshold = args[ARG_pixels_threshold].u_int;
    bool merge = args[ARG_merge].u_bool;
    // Blobs merge when their hulls are within margin pixels, so they can't be closer than touching.
    int margin = IM_MAX(args[ARG_margin].u_int, 0);
    mp_obj_t threshold_cb = args[ARG_threshold_cb].u_obj;
    if (threshold_cb == mp_const_none) {
        threshold_cb = NULL;
    }
    mp_obj_t merge_cb = args[ARG_merge_cb].u_obj;
    if (merge_cb == mp_const_none) {
        merge_cb = NULL;
    }
    unsigned int x_hist_bins_max = args[ARG_x_hist_bins_max].u_int;
    unsigned int y_hist_bins_max = args[ARG_y_hist_bins_max].u_int;
    unsigned int connectivity = args[ARG_connectivity].u_int;
    // Holes and approx only apply to contours, like the merge settings to merge.
    bool contours = args[ARG_contours].u_bool;
    bool holes = contours && args[ARG_holes].u_bool;
    float approx = contours ? py_helper_arg_to_float(args[ARG_approx].u_obj, 0) : 0;
    PY_ASSERT_TRUE_MSG(connectivity == 4 || connectivity == 8, "connectivity must be 4 or 8.");

    // A callback that catches an exception would otherwise free the buffers find_blobs is using.
    list_t out;
    nlr_buf_t nlr;
    uma_collect_lock();
    if (nlr_push(&nlr) == 0) {
        imlib_find_blobs(&out, image, &roi, x_stride, y_stride, &thresholds,
                         invert, area_threshold, pixels_threshold, merge, margin,
                         py_image_find_blobs_threshold_cb, threshold_cb,
                         py_image_find_blobs_merge_cb, merge_cb,
                         x_hist_bins_max, y_hist_bins_max, connectivity,
                         contours, holes, approx);
        nlr_pop();
        uma_collect_unlock();
    } else {
        uma_collect_unlock();
        nlr_jump(nlr.ret_val);
    }
    list_free(&thresholds);

    mp_obj_list_t *objects_list = mp_obj_new_list(list_size(&out), NULL);
    for (size_t i = 0; list_size(&out); i++) {
        find_blobs_list_lnk_data_t lnk_data;
        list_pop_front(&out, &lnk_data);
        objects_list->items[i] = py_blob_new(&lnk_data);
        imlib_find_blobs_free(&lnk_data);
    }

    return objects_list;
}
MP_DEFINE_CONST_FUN_OBJ_KW(py_image_find_blobs_obj, 2, py_image_find_blobs);

static mp_obj_t py_image_get_solidity(mp_obj_t blob_obj) {
    size_t len;
    mp_obj_t *items;
    mp_obj_tuple_get(blob_obj, &len, &items);

    py_hull_obj_t *hull = py_blob_get_hull(len, items);
    float hull_area = point_polygon_pixels(hull->points, hull->len);
    int pixels = mp_obj_get_int(items[BLOB_FIELD_PIXELS]);

    return mp_obj_new_float(IM_MIN(IM_DIV(pixels, hull_area), 1));
}
MP_DEFINE_CONST_FUN_OBJ_1(py_image_get_solidity_obj, py_image_get_solidity);

static mp_obj_t py_image_get_convexity(mp_obj_t blob_obj) {
    size_t len;
    mp_obj_t *items;
    mp_obj_tuple_get(blob_obj, &len, &items);

    // Both go through the centers of the pixels on the outside of the blob. A blob of one pixel or one
    // line has no inside, so it's convex.
    py_hull_obj_t *hull = py_blob_get_hull(len, items);
    float hull_perimeter = point_polygon_perimeter(hull->points, hull->len);
    if (hull->perimeter <= hull_perimeter) {
        return mp_obj_new_float(1.0f);
    }
    return mp_obj_new_float(hull_perimeter / hull->perimeter);
}
MP_DEFINE_CONST_FUN_OBJ_1(py_image_get_convexity_obj, py_image_get_convexity);

static mp_obj_t py_image_get_enclosing_circle(mp_obj_t blob_obj) {
    size_t len;
    mp_obj_t *items;
    mp_obj_tuple_get(blob_obj, &len, &items);

    py_hull_obj_t *hull = py_blob_get_hull(len, items);
    float cx, cy, r;
    point_min_enclosing_circle(hull->points, hull->len, &cx, &cy, &r);

    mp_obj_t result[] = {
        mp_obj_new_int(fast_roundf(cx)), mp_obj_new_int(fast_roundf(cy)), mp_obj_new_int(fast_ceilf(r)),
    };
    return mp_obj_new_attrtuple(circle_fields, 3, result);
}
MP_DEFINE_CONST_FUN_OBJ_1(py_image_get_enclosing_circle_obj, py_image_get_enclosing_circle);

// Gets the Hu invariants of a blob, a Moments object or a tuple of the seven values.
static void py_get_hu(mp_obj_t obj, float *hu) {
    if (mp_obj_is_type(obj, &py_moments_type)) {
        imlib_find_blobs_hu(&((py_moments_obj_t *) MP_OBJ_TO_PTR(obj))->moments, hu, false);
        return;
    }

    size_t len;
    mp_obj_t *items;
    if (mp_obj_is_tuple_compatible(obj)) {
        mp_obj_tuple_get(obj, &len, &items);
    } else {
        mp_obj_get_array(obj, &len, &items);
    }

    if (len > BLOB_FIELD_MOMENTS && mp_obj_is_type(items[BLOB_FIELD_MOMENTS], &py_moments_type)) {
        imlib_find_blobs_hu(&((py_moments_obj_t *) MP_OBJ_TO_PTR(items[BLOB_FIELD_MOMENTS]))->moments, hu, false);
    } else if (len == 7) {
        for (int i = 0; i < 7; i++) {
            hu[i] = mp_obj_get_float(items[i]);
        }
    } else {
        mp_raise_TypeError(MP_ERROR_TEXT("Expected a blob, Moments or 7 Hu moments"));
    }
}

// Compares two shapes by their Hu invariants. 0 is a perfect match.
static mp_obj_t py_image_match_shapes(mp_obj_t a_obj, mp_obj_t b_obj) {
    float hu_a[7];
    float hu_b[7];
    py_get_hu(a_obj, hu_a);
    py_get_hu(b_obj, hu_b);
    return mp_obj_new_float(imlib_match_shapes(hu_a, hu_b));
}
MP_DEFINE_CONST_FUN_OBJ_2(py_image_match_shapes_obj, py_image_match_shapes);

// Gets the bins of each channel of a histogram, or of a list of bins, and returns how many channels.
static size_t py_get_histogram(mp_obj_t obj, mp_obj_t *channels) {
    if (!mp_obj_is_type(obj, &py_histogram_type)) {
        channels[0] = obj;
        return 1;
    }
    py_histogram_obj_t *hist = MP_OBJ_TO_PTR(obj);
    mp_obj_t bins[3] = {hist->LBins, hist->ABins, hist->BBins};
    size_t n = 0;
    for (int i = 0; i < 3; i++) {
        size_t len;
        mp_obj_t *items;
        mp_obj_get_array(bins[i], &len, &items);
        if (len) {
            channels[n++] = bins[i];
        }
    }
    return n;
}

// Compares two histograms, or lists of bins, by their Bhattacharyya distance. 0 is a perfect match, and
// 1 means they don't overlap. A color histogram's distance is the average of its channels'.
static mp_obj_t py_image_match_histograms(mp_obj_t a_obj, mp_obj_t b_obj) {
    mp_obj_t a_channels[3];
    mp_obj_t b_channels[3];
    size_t channels = py_get_histogram(a_obj, a_channels);
    if (py_get_histogram(b_obj, b_channels) != channels) {
        mp_raise_TypeError(MP_ERROR_TEXT("Expected histograms of the same kind"));
    }

    float distance = 0;
    for (size_t c = 0; c < channels; c++) {
        size_t a_len;
        size_t b_len;
        mp_obj_t *a_items;
        mp_obj_t *b_items;
        mp_obj_get_array(a_channels[c], &a_len, &a_items);
        mp_obj_get_array(b_channels[c], &b_len, &b_items);
        if (!a_len || a_len != b_len) {
            mp_raise_ValueError(MP_ERROR_TEXT("Expected the same number of bins"));
        }

        float *bins = uma_malloc(a_len * 2 * sizeof(float), UMA_DTCM);
        for (size_t i = 0; i < a_len; i++) {
            bins[i] = mp_obj_get_float(a_items[i]);
            bins[a_len + i] = mp_obj_get_float(b_items[i]);
        }
        distance += imlib_match_histograms(bins, bins + a_len, a_len);
        uma_free(bins);
    }
    return mp_obj_new_float(distance / channels);
}
MP_DEFINE_CONST_FUN_OBJ_2(py_image_match_histograms_obj, py_image_match_histograms);
