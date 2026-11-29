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
 * Orientation from a gyroscope and an accelerometer, with x-io Technologies' Fusion.
 */
#include "py/runtime.h"
#include "py/obj.h"

#if MICROPY_PY_FUSION
#include "ulab/code/ndarray.h"
#include "py_helper.h"
#include "FusionAhrs.h"
#include "FusionBias.h"

typedef struct _py_fusion_ahrs_obj_t {
    mp_obj_base_t base;
    FusionAhrs ahrs;
    FusionBias bias;
} py_fusion_ahrs_obj_t;

static mp_obj_t py_fusion_tuple(const float *v, size_t n) {
    mp_obj_t items[9];
    for (size_t i = 0; i < n; i++) {
        items[i] = mp_obj_new_float(v[i]);
    }
    return mp_obj_new_tuple(n, items);
}

// AHRS(rate, gain=0.5, acceleration_rejection=10, rejection_timeout=5, gyroscope_range=2000)
// rate is the sample rate in Hz, acceleration_rejection the error (degrees) above which the
// accelerometer is ignored while moving, for up to rejection_timeout seconds, and
// gyroscope_range the range (degrees per second) above which the orientation recovers.
static mp_obj_t py_fusion_ahrs_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    enum { ARG_rate, ARG_gain, ARG_acceleration_rejection, ARG_rejection_timeout, ARG_gyroscope_range };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_rate,                   MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_gain,                   MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_acceleration_rejection, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_rejection_timeout,      MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_gyroscope_range,        MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    float rate = mp_obj_get_float(args[ARG_rate].u_obj);
    if (rate <= 0.0f) {
        mp_raise_ValueError(MP_ERROR_TEXT("Expected a positive rate"));
    }

    py_fusion_ahrs_obj_t *self = mp_obj_malloc(py_fusion_ahrs_obj_t, type);

    FusionAhrsSettings settings = fusionAhrsDefaultSettings;
    settings.convention = FusionConventionNed;
    settings.sampleRate = rate;
    settings.gain = py_helper_arg_to_float(args[ARG_gain].u_obj, 0.5f);
    settings.accelerationRejection = py_helper_arg_to_float(args[ARG_acceleration_rejection].u_obj, 10.0f);
    settings.rejectionTimeout = py_helper_arg_to_float(args[ARG_rejection_timeout].u_obj, 5.0f);
    settings.gyroscopeRange = py_helper_arg_to_float(args[ARG_gyroscope_range].u_obj, 2000.0f);
    FusionAhrsInitialise(&self->ahrs);
    FusionAhrsSetSettings(&self->ahrs, &settings);

    FusionBiasSettings bias_settings = fusionBiasDefaultSettings;
    bias_settings.sampleRate = rate;
    FusionBiasInitialise(&self->bias);
    FusionBiasSetSettings(&self->bias, &bias_settings);

    return MP_OBJ_FROM_PTR(self);
}

// update(samples, dt=None)
// Updates the orientation with samples, a (N, 6) float array of the gyroscope in degrees per
// second and the accelerometer in g. dt is the time of each sample in seconds, which is
// 1 / rate by default.
static mp_obj_t py_fusion_ahrs_update(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_samples, ARG_dt };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_samples, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_dt,      MP_ARG_KW_ONLY | MP_ARG_OBJ,  {.u_rom_obj = MP_ROM_NONE} },
    };

    py_fusion_ahrs_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    if (!MP_OBJ_IS_TYPE(args[ARG_samples].u_obj, &ulab_ndarray_type)) {
        mp_raise_TypeError(MP_ERROR_TEXT("Expected a ndarray"));
    }

    ndarray_obj_t *array = MP_OBJ_TO_PTR(args[ARG_samples].u_obj);
    if ((array->dtype != NDARRAY_FLOAT) || !ndarray_is_dense(array) || (array->len % 6)) {
        mp_raise_ValueError(MP_ERROR_TEXT("Expected a dense float ndarray of shape (N, 6)"));
    }

    if (args[ARG_dt].u_obj != mp_const_none) {
        FusionAhrsSetSamplePeriod(&self->ahrs, mp_obj_get_float(args[ARG_dt].u_obj));
    }

    const float *s = (const float *) array->array;
    for (size_t i = 0; i < array->len; i += 6, s += 6) {
        FusionVector g = { .axis = { s[0], s[1], s[2] } };
        FusionVector a = { .axis = { s[3], s[4], s[5] } };
        FusionAhrsUpdateNoMagnetometer(&self->ahrs, FusionBiasUpdate(&self->bias, g), a);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_fusion_ahrs_update_obj, 2, py_fusion_ahrs_update);

// Returns the rotation from the sensor's axes to the earth's (north, east, down), as 9 floats
// of a row-major 3x3 matrix. Without a magnetometer, the heading starts at north.
static mp_obj_t py_fusion_ahrs_rotation(mp_obj_t self_in) {
    py_fusion_ahrs_obj_t *self = MP_OBJ_TO_PTR(self_in);
    FusionMatrix m = FusionQuaternionToMatrix(FusionAhrsGetQuaternion(&self->ahrs));
    return py_fusion_tuple(m.array, 9);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_fusion_ahrs_rotation_obj, py_fusion_ahrs_rotation);

// Returns the direction of gravity (down) in the sensor's axes.
static mp_obj_t py_fusion_ahrs_gravity(mp_obj_t self_in) {
    py_fusion_ahrs_obj_t *self = MP_OBJ_TO_PTR(self_in);
    // Fusion's gravity is what the accelerometer reads at rest, which points up.
    FusionVector up = FusionAhrsGetGravity(&self->ahrs);
    float down[3] = { -up.axis.x, -up.axis.y, -up.axis.z };
    return py_fusion_tuple(down, 3);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_fusion_ahrs_gravity_obj, py_fusion_ahrs_gravity);

// bias(offset=None)
// Returns the gyroscope bias being removed, in degrees per second, or sets it to offset (3
// floats), such as the gyroscope's mean while still. It's refined slowly while still.
static mp_obj_t py_fusion_ahrs_bias(size_t n_args, const mp_obj_t *args) {
    py_fusion_ahrs_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (n_args == 2) {
        mp_obj_t *items;
        mp_obj_get_array_fixed_n(args[1], 3, &items);
        FusionVector b = {
            .axis = { mp_obj_get_float(items[0]), mp_obj_get_float(items[1]),
                      mp_obj_get_float(items[2]) }
        };
        FusionBiasSetOffset(&self->bias, b);
        return mp_const_none;
    }
    FusionVector b = FusionBiasGetOffset(&self->bias);
    return py_fusion_tuple(b.array, 3);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_fusion_ahrs_bias_obj, 1, 2, py_fusion_ahrs_bias);

// Restarts the orientation, which settles to gravity again.
static mp_obj_t py_fusion_ahrs_reset(mp_obj_t self_in) {
    py_fusion_ahrs_obj_t *self = MP_OBJ_TO_PTR(self_in);
    FusionAhrsRestart(&self->ahrs);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_fusion_ahrs_reset_obj, py_fusion_ahrs_reset);

static const mp_rom_map_elem_t py_fusion_ahrs_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR_update),   MP_ROM_PTR(&py_fusion_ahrs_update_obj) },
    { MP_ROM_QSTR(MP_QSTR_rotation), MP_ROM_PTR(&py_fusion_ahrs_rotation_obj) },
    { MP_ROM_QSTR(MP_QSTR_gravity),  MP_ROM_PTR(&py_fusion_ahrs_gravity_obj) },
    { MP_ROM_QSTR(MP_QSTR_bias),     MP_ROM_PTR(&py_fusion_ahrs_bias_obj) },
    { MP_ROM_QSTR(MP_QSTR_reset),    MP_ROM_PTR(&py_fusion_ahrs_reset_obj) },
};
static MP_DEFINE_CONST_DICT(py_fusion_ahrs_locals_dict, py_fusion_ahrs_locals_dict_table);

static MP_DEFINE_CONST_OBJ_TYPE(
    py_fusion_ahrs_type,
    MP_QSTR_AHRS,
    MP_TYPE_FLAG_NONE,
    make_new, py_fusion_ahrs_make_new,
    locals_dict, &py_fusion_ahrs_locals_dict
    );

static const mp_rom_map_elem_t py_fusion_globals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_OBJ_NEW_QSTR(MP_QSTR_fusion) },
    { MP_ROM_QSTR(MP_QSTR_AHRS),     MP_ROM_PTR(&py_fusion_ahrs_type) },
};
static MP_DEFINE_CONST_DICT(py_fusion_globals_dict, py_fusion_globals_dict_table);

const mp_obj_module_t fusion_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_t) &py_fusion_globals_dict,
};

MP_REGISTER_MODULE(MP_QSTR_fusion, fusion_module);
#endif // MICROPY_PY_FUSION
