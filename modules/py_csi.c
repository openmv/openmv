/*
 * Copyright (C) 2023-2024 OpenMV, LLC.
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
 * CSI Python module.
 */
#include <stdio.h>
#include <string.h>
#include "py/mphal.h"
#include "py/runtime.h"
#include "shared/runtime/mpirq.h"

#if MICROPY_PY_CSI

#include "omv_csi.h"
#include "omv_gpio.h"
#include "lepton.h"
#include "himax.h"
#include "genx320.h"
#include "boson.h"
#include "vbx943.h"

#include "imlib.h"
#include "py_assert.h"
#include "py_image.h"
#if MICROPY_PY_IMU
#include "py_imu.h"
#endif
#include "board_config.h"
#include "omv_i2c.h"
#include "py_helper.h"
#include "py_csi.h"
#include "framebuffer.h"
#if MICROPY_PY_ULAB
#include "ndarray.h"
#endif

#define omv_csi_raise_error(err) \
    mp_raise_msg(&mp_type_RuntimeError, (mp_rom_error_text_t) omv_csi_strerror(err))

#define omv_csi_print_error(op) \
    printf("\x1B[31mWARNING: %s control is not supported by this image sensor.\x1B[0m\n", op);

typedef struct _py_csi_obj_t {
    mp_obj_base_t base;
    omv_csi_t *csi;
    void *raw;
    mp_obj_t vsync_cb;
    mp_obj_t frame_cb;
    bool vsync_state;
} py_csi_obj_t;

const mp_obj_type_t py_csi_type;

#if MICROPY_PY_IMU
static void omv_csi_set_rotation(omv_csi_t *csi, int pitch_deadzone, int roll_activezone) {
    if (omv_csi_get_auto_rotation(csi)) {
        float pitch = py_imu_pitch_rotation();
        if (((pitch <= (90 - pitch_deadzone)) || ((90 + pitch_deadzone) < pitch))
            && ((pitch <= (270 - pitch_deadzone)) || ((270 + pitch_deadzone) < pitch))) {
            // disable when 90 or 270
            float roll = py_imu_roll_rotation();
            if (((360 - roll_activezone) <= roll) || (roll < (0 + roll_activezone)) ) {
                // center is 0/360, upright
                omv_csi_set_hmirror(csi, false);
                omv_csi_set_vflip(csi, false);
                omv_csi_set_transpose(csi, false);
            } else if (((270 - roll_activezone) <= roll) && (roll < (270 + roll_activezone))) {
                // center is 270, rotated right
                omv_csi_set_hmirror(csi, true);
                omv_csi_set_vflip(csi, false);
                omv_csi_set_transpose(csi, true);
            } else if (((180 - roll_activezone) <= roll) && (roll < (180 + roll_activezone))) {
                // center is 180, upside down
                omv_csi_set_hmirror(csi, true);
                omv_csi_set_vflip(csi, true);
                omv_csi_set_transpose(csi, false);
            } else if (((90 - roll_activezone) <= roll) && (roll < (90 + roll_activezone))) {
                // center is 90, rotated left
                omv_csi_set_hmirror(csi, false);
                omv_csi_set_vflip(csi, true);
                omv_csi_set_transpose(csi, true);
            }
        }
    }
}
#endif // MICROPY_PY_IMU

static mp_obj_t py_csi_devices() {
    mp_obj_t dev_list = mp_obj_new_list(0, NULL);

    for (size_t i = 0; i < OMV_CSI_MAX_DEVICES; i++) {
        omv_csi_t *csi = &csi_all[i];
        if (csi->detected) {
            mp_obj_list_append(dev_list, mp_obj_new_int(csi->chip_id));
        }
    }

    return dev_list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_csi_devices_obj, py_csi_devices);

static mp_obj_t py_csi_deinit(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    // Remove the callbacks, which are called with this object and would
    // otherwise be called after it's freed. The IRQs must not see half of one.
    mp_uint_t atomic_state = MICROPY_BEGIN_ATOMIC_SECTION();
    omv_csi_set_vsync_callback(self->csi, (omv_csi_cb_t) { NULL, NULL });
    omv_csi_set_frame_callback(self->csi, (omv_csi_cb_t) { NULL, NULL });
    MICROPY_END_ATOMIC_SECTION(atomic_state);
    self->vsync_cb = mp_const_none;
    self->frame_cb = mp_const_none;

    // Abort any ongoing capture.
    omv_csi_abort(self->csi, true, false);

    // Free the framebuffer for auxiliary sensors.
    if (self->csi->auxiliary) {
        framebuffer_t *fb = self->csi->fb;
        if (fb) {
            uma_free(fb->raw_base);
        }
        self->raw = NULL;
        self->csi->fb = NULL;
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_deinit_obj, py_csi_deinit);

static mp_obj_t py_csi_reset(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_hard };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_hard, MP_ARG_BOOL | MP_ARG_KW_ONLY,  {.u_bool = true} },
    };

    // Parse args.
    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    int error = omv_csi_reset(self->csi, args[ARG_hard].u_bool);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_reset_obj, 1, py_csi_reset);

static mp_obj_t py_csi_shutdown(mp_obj_t self_in, mp_obj_t enable) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    int error = omv_csi_shutdown(self->csi, mp_obj_is_true(enable));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_shutdown_obj, py_csi_shutdown);

static mp_obj_t py_csi_sleep(mp_obj_t self_in, mp_obj_t enable) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    int error = omv_csi_sleep(self->csi, mp_obj_is_true(enable));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_sleep_obj, py_csi_sleep);

static mp_obj_t py_csi_flush(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_timeout };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_timeout, MP_ARG_INT, {.u_int = 1000} },
    };

    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    image_t tmp;
    framebuffer_to_image(self->csi->fb, &tmp);
    // Block until the IDE picks the frame up, or the timeout (in ms) expires.
    // Pass timeout=0 for the old non-blocking behavior.
    framebuffer_update_preview(&tmp, IM_MAX(args[ARG_timeout].u_int, 0));

    // A manual flush supersedes any pending automatic flush of the frame buffer.
    self->csi->fb->pending = false;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_flush_obj, 1, py_csi_flush);

static mp_obj_t py_csi_snapshot(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_time, ARG_frames, ARG_blocking, ARG_image };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_time, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = -1} },
        { MP_QSTR_frames, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = -1} },
        { MP_QSTR_blocking, MP_ARG_BOOL | MP_ARG_KW_ONLY,  {.u_bool = true} },
        { MP_QSTR_image, MP_ARG_OBJ | MP_ARG_KW_ONLY,  {.u_rom_obj = MP_ROM_NONE} },
    };

    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    uint32_t flags = 0;
    image_t image = {0};
    mp_int_t time = args[ARG_time].u_int;
    mp_int_t frames = args[ARG_frames].u_int;

    if (!args[ARG_blocking].u_bool) {
        flags |= OMV_CSI_FLAG_NON_BLOCK;
    }

    if (time == -1 && frames == -1) {
        int error = omv_csi_snapshot(self->csi, &image, flags);
        if (error != 0) {
            if (error == OMV_CSI_ERROR_WOULD_BLOCK &&
                (flags & OMV_CSI_FLAG_NON_BLOCK)) {
                return mp_const_none;
            }
            omv_csi_raise_error(error);
        }

        // If an image is provided update it and return.
        if (args[ARG_image].u_obj != mp_const_none) {
            image_t *other = py_helper_arg_to_image(args[ARG_image].u_obj, ARG_IMAGE_MUTABLE);
            imlib_draw_image(other, &image, 0, 0, 1.f, 1.f, NULL, -1, 255, NULL, NULL,
                             IMAGE_HINT_SCALE_ASPECT_IGNORE, NULL, NULL, NULL, NULL);
            return mp_const_none;
        }

        #if MICROPY_PY_IMU
        // +-10 degree dead-zone around pitch 90/270.
        // +-35 degree active-zone around roll 0/90/180/270/360.
        omv_csi_set_rotation(self->csi, 10, 35);
        #endif // MICROPY_PY_IMU

        return py_image_from_struct(&image);
    } else {
        uint32_t millis = mp_hal_ticks_ms();

        while (time != -1 || frames != -1) {
            if (frames != -1 && frames-- < 0) {
                break;
            }

            if (time != -1 && mp_hal_ticks_ms() - millis > time) {
                break;
            }

            int error = omv_csi_snapshot(self->csi, &image, flags);
            if (error != 0) {
                omv_csi_raise_error(error);
            }
        }

        return mp_const_none;
    }
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_snapshot_obj, 1, py_csi_snapshot);

static mp_obj_t py_csi_width(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    return mp_obj_new_int(self->csi->resolution[self->csi->framesize][0]);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_width_obj, py_csi_width);

static mp_obj_t py_csi_height(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    return mp_obj_new_int(self->csi->resolution[self->csi->framesize][1]);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_height_obj, py_csi_height);

static mp_obj_t py_csi_cid(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    return mp_obj_new_int(self->csi->chip_id);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_cid_obj, py_csi_cid);

static mp_obj_t py_csi_readable(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    framebuffer_t *fb = self->csi->fb;

    return mp_obj_new_bool(framebuffer_readable(fb));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_readable_obj, py_csi_readable);

static mp_obj_t py_csi_pixformat(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        if (self->csi->pixformat == PIXFORMAT_INVALID) {
            omv_csi_raise_error(OMV_CSI_ERROR_INVALID_PIXFORMAT);
        }
        return mp_obj_new_int(self->csi->pixformat);
    }

    int error = omv_csi_set_pixformat(self->csi, mp_obj_get_int(args[1]));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_pixformat_obj, 1, 2, py_csi_pixformat);

static mp_obj_t py_csi_framesize(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        if (self->csi->framesize == OMV_CSI_FRAMESIZE_INVALID) {
            omv_csi_raise_error(OMV_CSI_ERROR_INVALID_FRAMESIZE);
        }
        return mp_obj_new_int(self->csi->framesize);
    }

    omv_csi_framesize_t framesize;

    if (mp_obj_is_integer(args[1])) {
        framesize = mp_obj_get_int(args[1]);
    } else if (MP_OBJ_IS_TYPE(args[1], &mp_type_tuple)) {
        mp_obj_t *arg_array;
        mp_obj_get_array_fixed_n(args[1], 2, &arg_array);

        framesize = OMV_CSI_FRAMESIZE_CUSTOM;
        self->csi->resolution[OMV_CSI_FRAMESIZE_CUSTOM][0] = mp_obj_get_int(arg_array[0]);
        self->csi->resolution[OMV_CSI_FRAMESIZE_CUSTOM][1] = mp_obj_get_int(arg_array[1]);
    } else {
        omv_csi_raise_error(OMV_CSI_ERROR_INVALID_ARGUMENT);
    }

    int error = omv_csi_set_framesize(self->csi, framesize);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_framesize_obj, 1, 2, py_csi_framesize);

static mp_obj_t py_csi_framerate(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        if (self->csi->framerate == 0) {
            omv_csi_raise_error(OMV_CSI_ERROR_INVALID_FRAMERATE);
        }

        return mp_obj_new_int(self->csi->framerate);
    }

    int error = omv_csi_set_framerate(self->csi, mp_obj_get_int(args[1]));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_framerate_obj, 1, 2, py_csi_framerate);

static mp_obj_t py_csi_window(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (self->csi->framesize == OMV_CSI_FRAMESIZE_INVALID) {
        omv_csi_raise_error(OMV_CSI_ERROR_INVALID_FRAMESIZE);
    }

    if (n_args == 1) {
        return mp_obj_new_tuple(4, (mp_obj_t []) {mp_obj_new_int(self->csi->fb->x),
                                                  mp_obj_new_int(self->csi->fb->y),
                                                  mp_obj_new_int(self->csi->fb->u),
                                                  mp_obj_new_int(self->csi->fb->v)});
    }

    mp_obj_t *array;
    mp_uint_t array_len;
    mp_obj_get_array(args[1], &array_len, &array);

    rectangle_t r;
    rectangle_t t = {
        .x = 0,
        .y = 0,
        .w = self->csi->resolution[self->csi->framesize][0],
        .h = self->csi->resolution[self->csi->framesize][1],
    };

    if (array_len == 2) {
        r.w = mp_obj_get_int(array[0]);
        r.h = mp_obj_get_int(array[1]);
        r.x = (t.w / 2) - (r.w / 2);
        r.y = (t.h / 2) - (r.h / 2);
    } else if (array_len == 4) {
        r.x = mp_obj_get_int(array[0]);
        r.y = mp_obj_get_int(array[1]);
        r.w = mp_obj_get_int(array[2]);
        r.h = mp_obj_get_int(array[3]);
    } else {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected (w, h) or (x, y, w, h) tuple/list."));
    }

    if ((r.w < 1) || (r.h < 1)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Invalid ROI dimensions!"));
    }

    if (!rectangle_overlap(&r, &t)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("ROI does not overlap on the image!"));
    }

    rectangle_intersected(&r, &t);

    int error = omv_csi_set_windowing(self->csi, r.x, r.y, r.w, r.h);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_window_obj, 1, 2, py_csi_window);

static mp_obj_t py_csi_gainceiling(mp_obj_t self_in, mp_obj_t gainceiling) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    omv_csi_gainceiling_t gain;

    switch (mp_obj_get_int(gainceiling)) {
        case 2:
            gain = OMV_CSI_GAINCEILING_2X;
            break;
        case 4:
            gain = OMV_CSI_GAINCEILING_4X;
            break;
        case 8:
            gain = OMV_CSI_GAINCEILING_8X;
            break;
        case 16:
            gain = OMV_CSI_GAINCEILING_16X;
            break;
        case 32:
            gain = OMV_CSI_GAINCEILING_32X;
            break;
        case 64:
            gain = OMV_CSI_GAINCEILING_64X;
            break;
        case 128:
            gain = OMV_CSI_GAINCEILING_128X;
            break;
        default:
            omv_csi_raise_error(OMV_CSI_ERROR_INVALID_ARGUMENT);
            break;
    }

    if (omv_csi_set_gainceiling(self->csi, gain) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_gainceiling_obj, py_csi_gainceiling);

static mp_obj_t py_csi_brightness(mp_obj_t self_in, mp_obj_t brightness) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    if (omv_csi_set_brightness(self->csi, mp_obj_get_int(brightness)) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_brightness_obj, py_csi_brightness);

static mp_obj_t py_csi_contrast(mp_obj_t self_in, mp_obj_t contrast) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    if (omv_csi_set_contrast(self->csi, mp_obj_get_int(contrast)) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_contrast_obj, py_csi_contrast);

static mp_obj_t py_csi_saturation(mp_obj_t self_in, mp_obj_t saturation) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    if (omv_csi_set_saturation(self->csi, mp_obj_get_int(saturation)) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_saturation_obj, py_csi_saturation);

static mp_obj_t py_csi_quality(mp_obj_t self_in, mp_obj_t qs) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    int q = mp_obj_get_int(qs);
    PY_ASSERT_TRUE((q >= 0 && q <= 100));

    // Invert and map from 0 to 255
    q = 255 * (100 - q) / 100;

    if (omv_csi_set_quality(self->csi, q) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_quality_obj, py_csi_quality);

static mp_obj_t py_csi_colorbar(mp_obj_t self_in, mp_obj_t enable) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    if (omv_csi_set_colorbar(self->csi, mp_obj_is_true(enable)) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_colorbar_obj, py_csi_colorbar);

static mp_obj_t py_csi_auto_gain(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_enable, ARG_gain_db, ARG_gain_db_ceiling };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_enable, MP_ARG_BOOL | MP_ARG_REQUIRED },
        { MP_QSTR_gain_db, MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
        { MP_QSTR_gain_db_ceiling, MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
    };

    // Parse args.
    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    bool enable = args[ARG_enable].u_bool;
    float gain_db = py_helper_arg_to_float(args[ARG_gain_db].u_obj, NAN);
    float gain_db_ceiling = py_helper_arg_to_float(args[ARG_gain_db_ceiling].u_obj, NAN);

    int error = omv_csi_set_auto_gain(self->csi, enable, gain_db, gain_db_ceiling);
    if (error != 0) {
        if (error != OMV_CSI_ERROR_CTL_UNSUPPORTED) {
            omv_csi_raise_error(error);
        }
        omv_csi_print_error("Auto Gain");
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_auto_gain_obj, 1, py_csi_auto_gain);

static mp_obj_t py_csi_gain_db(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    float gain_db;

    int error = omv_csi_get_gain_db(self->csi, &gain_db);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_obj_new_float(gain_db);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_gain_db_obj, py_csi_gain_db);

static mp_obj_t py_csi_auto_exposure(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_enable, ARG_exposure_us };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_enable, MP_ARG_BOOL | MP_ARG_REQUIRED },
        { MP_QSTR_exposure_us, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = -1} },
    };

    // Parse args.
    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    int error = omv_csi_set_auto_exposure(self->csi, args[ARG_enable].u_bool, args[ARG_exposure_us].u_int);
    if (error != 0) {
        if (error != OMV_CSI_ERROR_CTL_UNSUPPORTED) {
            omv_csi_raise_error(error);
        }
        omv_csi_print_error("Auto Exposure");
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_auto_exposure_obj, 1, py_csi_auto_exposure);

static mp_obj_t py_csi_exposure_us(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    int exposure_us;

    int error = omv_csi_get_exposure_us(self->csi, &exposure_us);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_obj_new_int(exposure_us);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_exposure_us_obj, py_csi_exposure_us);

static mp_obj_t py_csi_auto_whitebal(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_enable, ARG_rgb_gain_db };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_enable, MP_ARG_BOOL | MP_ARG_REQUIRED },
        { MP_QSTR_rgb_gain_db, MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
    };

    // Parse args.
    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    bool enable = args[ARG_enable].u_bool;
    float rgb_gain_db[3] = {NAN, NAN, NAN};
    py_helper_arg_to_float_array(args[ARG_rgb_gain_db].u_obj, rgb_gain_db, 3);

    int error = omv_csi_set_auto_whitebal(self->csi, enable, rgb_gain_db[0], rgb_gain_db[1], rgb_gain_db[2]);
    if (error != 0) {
        if (error != OMV_CSI_ERROR_CTL_UNSUPPORTED) {
            omv_csi_raise_error(error);
        }
        omv_csi_print_error("Auto White Balance");
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_auto_whitebal_obj, 1, py_csi_auto_whitebal);

static mp_obj_t py_csi_rgb_gain_db(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    float r_gain_db = 0.0, g_gain_db = 0.0, b_gain_db = 0.0;

    int error = omv_csi_get_rgb_gain_db(self->csi, &r_gain_db, &g_gain_db, &b_gain_db);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_obj_new_tuple(3, (mp_obj_t []) {
        mp_obj_new_float(r_gain_db),
        mp_obj_new_float(g_gain_db),
        mp_obj_new_float(b_gain_db)
    });
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_rgb_gain_db_obj, py_csi_rgb_gain_db);

static mp_obj_t py_csi_auto_blc(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_enable, ARG_regs };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_enable, MP_ARG_BOOL | MP_ARG_REQUIRED },
        { MP_QSTR_regs,   MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
    };

    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    int regs[self->csi->blc_size];
    int enable = args[ARG_enable].u_bool;
    bool regs_present = args[ARG_regs].u_obj != mp_const_none;

    if (regs_present) {
        mp_obj_t *arg_array;
        mp_obj_get_array_fixed_n(args[ARG_regs].u_obj, self->csi->blc_size, &arg_array);
        for (uint32_t i = 0; i < self->csi->blc_size; i++) {
            regs[i] = mp_obj_get_int(arg_array[i]);
        }
    }

    int error = omv_csi_set_auto_blc(self->csi, enable, regs_present ? regs : NULL);
    if (error != 0) {
        if (error != OMV_CSI_ERROR_CTL_UNSUPPORTED) {
            omv_csi_raise_error(error);
        }
        omv_csi_print_error("Auto BLC");
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_auto_blc_obj, 1, py_csi_auto_blc);

static mp_obj_t py_csi_blc_regs(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    int regs[self->csi->blc_size];

    int error = omv_csi_get_blc_regs(self->csi, regs);
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    mp_obj_list_t *l = mp_obj_new_list(self->csi->blc_size, NULL);
    for (uint32_t i = 0; i < self->csi->blc_size; i++) {
        l->items[i] = mp_obj_new_int(regs[i]);
    }

    return l;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_blc_regs_obj, py_csi_blc_regs);

static mp_obj_t py_csi_hmirror(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        return mp_obj_new_bool(omv_csi_get_hmirror(self->csi));
    }

    int error = omv_csi_set_hmirror(self->csi, mp_obj_is_true(args[1]));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_hmirror_obj, 1, 2, py_csi_hmirror);

static mp_obj_t py_csi_vflip(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        return mp_obj_new_bool(omv_csi_get_vflip(self->csi));
    }

    int error = omv_csi_set_vflip(self->csi, mp_obj_is_true(args[1]));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_vflip_obj, 1, 2, py_csi_vflip);

static mp_obj_t py_csi_transpose(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        return mp_obj_new_bool(omv_csi_get_transpose(self->csi));
    }

    int error = omv_csi_set_transpose(self->csi, mp_obj_is_true(args[1]));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_transpose_obj, 1, 2, py_csi_transpose);

static mp_obj_t py_csi_auto_rotation(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        return mp_obj_new_bool(omv_csi_get_auto_rotation(self->csi));
    }

    int error = omv_csi_set_auto_rotation(self->csi, mp_obj_is_true(args[1]));
    if (error != 0) {
        omv_csi_raise_error(error);
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_auto_rotation_obj, 1, 2, py_csi_auto_rotation);

static mp_obj_t py_csi_framebuffers(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    framebuffer_t *fb = self->csi->fb;

    if (n_args == 1) {
        return mp_obj_new_int(fb->buf_count);
    }

    mp_int_t num = mp_obj_get_int(args[1]);

    if (num < 1) {
        omv_csi_raise_error(OMV_CSI_ERROR_INVALID_ARGUMENT);
    }

    // Reconfigure the FB only if changing the number of buffers.
    if (num != fb->buf_count) {
        int error = omv_csi_set_framebuffers(self->csi, num);
        if (error != 0) {
            omv_csi_raise_error(error);
        }
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_framebuffers_obj, 1, 2, py_csi_framebuffers);

static mp_obj_t py_csi_special_effect(mp_obj_t self_in, mp_obj_t sde) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    if (omv_csi_set_special_effect(self->csi, mp_obj_get_int(sde)) != 0) {
        return mp_const_false;
    }

    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_special_effect_obj, py_csi_special_effect);

static mp_obj_t py_csi_lens_correction(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_enable, ARG_radi, ARG_coef };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_enable, MP_ARG_BOOL | MP_ARG_REQUIRED },
        { MP_QSTR_radi,   MP_ARG_INT | MP_ARG_REQUIRED },
        { MP_QSTR_coef,   MP_ARG_INT | MP_ARG_REQUIRED },
    };

    py_csi_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    if (omv_csi_set_lens_correction(self->csi,
                                    args[ARG_enable].u_bool,
                                    args[ARG_radi].u_int,
                                    args[ARG_coef].u_int) != 0) {
        return mp_const_false;
    }
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_csi_lens_correction_obj, 1, py_csi_lens_correction);

static mp_obj_t py_csi_vsync(mp_obj_t self_in) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_obj_new_int(self->vsync_state);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_csi_vsync_obj, py_csi_vsync);

static void omv_csi_vsync_callback(void *data) {
    py_csi_obj_t *self = data;

    if (mp_obj_is_callable(self->vsync_cb)) {
        #ifdef OMV_CSI_VSYNC_PIN
        self->vsync_state = omv_gpio_read(OMV_CSI_VSYNC_PIN);
        #endif
        // Dispatch as a hard IRQ so an exception cannot propagate into the IRQ handler.
        if (mp_irq_dispatch(self->vsync_cb, MP_OBJ_FROM_PTR(self), true) < 0) {
            // Uncaught exception; disable the callback so that it doesn't run again.
            self->vsync_cb = mp_const_none;
            omv_csi_set_vsync_callback(self->csi, (omv_csi_cb_t) { NULL, NULL });
        }
    }
}

static mp_obj_t py_csi_vsync_callback(size_t n_args, const mp_obj_t *args) {
    omv_csi_cb_t cb;
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        return self->vsync_cb;
    }

    if (!mp_obj_is_callable(args[1])) {
        self->vsync_cb = mp_const_none;
        cb = (omv_csi_cb_t) {
            NULL, NULL
        };
    } else {
        self->vsync_cb = args[1];
        cb = (omv_csi_cb_t) {
            .fun = omv_csi_vsync_callback, .arg = self
        };
    }

    omv_csi_set_vsync_callback(self->csi, cb);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_vsync_callback_obj, 1, 2, py_csi_vsync_callback);

static void omv_csi_frame_callback(void *data) {
    py_csi_obj_t *self = data;

    if (mp_obj_is_callable(self->frame_cb)) {
        // Dispatch as a hard IRQ so an exception cannot propagate into the IRQ handler.
        if (mp_irq_dispatch(self->frame_cb, MP_OBJ_FROM_PTR(self), true) < 0) {
            // Uncaught exception; disable the callback so that it doesn't run again.
            self->frame_cb = mp_const_none;
            omv_csi_set_frame_callback(self->csi, (omv_csi_cb_t) { NULL, NULL });
        }
    }
}

static mp_obj_t py_csi_frame_callback(size_t n_args, const mp_obj_t *args) {
    omv_csi_cb_t cb;
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        return self->frame_cb;
    }

    if (!mp_obj_is_callable(args[1])) {
        self->frame_cb = mp_const_none;
        cb = (omv_csi_cb_t) {
            NULL, NULL
        };
    } else {
        self->frame_cb = args[1];
        cb = (omv_csi_cb_t) {
            .fun = omv_csi_frame_callback, .arg = self
        };
    }

    omv_csi_set_frame_callback(self->csi, cb);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_frame_callback_obj, 1, 2, py_csi_frame_callback);

// An ioctl argument is a sequence of 4-byte slots described by a format string:
// 'i' int, 'b' bool (out only), 'f' float, 'W' a window tuple expanded into four
// int slots, '_' skip a slot without consuming an argument. Arguments that were
// not passed are set to -1, so drivers can tell them from any valid value.
// Shapes that are not a sequence of slots use a handler instead.
typedef void (*py_csi_unpack_t) (py_csi_obj_t *self, size_t n_args,
                                 const mp_obj_t *args, void *arg);
typedef mp_obj_t (*py_csi_pack_t) (const void *arg);

typedef struct {
    uint16_t request;
    uint8_t min_args;
    uint8_t max_args;
    const char *in;
    const char *out;
    py_csi_unpack_t unpack;
    py_csi_pack_t pack;
} py_csi_ioctl_desc_t;

static omv_csi_window_t py_csi_arg_to_window(const mp_obj_t arg) {
    omv_csi_window_t window = {0};
    mp_obj_t *array;
    mp_uint_t array_len;
    mp_obj_get_array(arg, &array_len, &array);

    if (array_len == 4) {
        window.x = mp_obj_get_int(array[0]);
        window.y = mp_obj_get_int(array[1]);
        window.w = mp_obj_get_int(array[2]);
        window.h = mp_obj_get_int(array[3]);
    } else if (array_len == 2) {
        window.w = mp_obj_get_int(array[0]);
        window.h = mp_obj_get_int(array[1]);
    } else {
        mp_raise_msg(&mp_type_ValueError,
                     MP_ERROR_TEXT("Expected (w, h) or (x, y, w, h) tuple/list."));
    }

    return window;
}

static void py_csi_unpack_fmt(size_t n_args, const mp_obj_t *args, void *arg, const char *fmt) {
    size_t slot = 0;
    size_t index = 0;

    for (const char *f = fmt; *f; f++, slot++) {
        switch (*f) {
            case 'i': {
                ((int32_t *) arg)[slot] = (index < n_args) ? mp_obj_get_int(args[index]) : -1;
                index++;
                break;
            }
            case 'f': {
                if (index < n_args) {
                    ((float *) arg)[slot] = mp_obj_get_float_to_f(args[index]);
                }
                index++;
                break;
            }
            case 'W': {
                *((omv_csi_window_t *) &((int32_t *) arg)[slot]) = py_csi_arg_to_window(args[index]);
                // Four slots, the loop advances the fourth.
                slot += 3;
                index++;
                break;
            }
            default: {
                break;
            }
        }
    }
}

static mp_obj_t py_csi_pack_fmt(const void *arg, const char *fmt) {
    mp_obj_tuple_t *tuple = NULL;
    mp_obj_t value = mp_const_none;
    size_t count = 0;

    for (const char *f = fmt; *f; f++) {
        if (*f != '_') {
            count++;
        }
    }

    if (count == 0) {
        return mp_const_none;
    }

    if (count > 1) {
        tuple = MP_OBJ_TO_PTR(mp_obj_new_tuple(count, NULL));
    }

    size_t slot = 0;
    size_t index = 0;

    for (const char *f = fmt; *f; f++, slot++) {
        switch (*f) {
            case 'i': {
                value = mp_obj_new_int(((const int32_t *) arg)[slot]);
                break;
            }
            case 'b': {
                value = mp_obj_new_bool(((const int32_t *) arg)[slot]);
                break;
            }
            case 'f': {
                value = mp_obj_new_float(((const float *) arg)[slot]);
                break;
            }
            default: {
                continue;
            }
        }

        if (tuple != NULL) {
            tuple->items[index++] = value;
        }
    }

    return (tuple != NULL) ? MP_OBJ_FROM_PTR(tuple) : value;
}

static void py_csi_unpack_lepton_set_attr(py_csi_obj_t *self, size_t n_args,
                                          const mp_obj_t *args, void *arg) {
    lepton_ioctl_arg_t *a = arg;
    size_t data_len;

    a->attr.command = mp_obj_get_int(args[0]);
    a->attr.data = (uint16_t *) mp_obj_str_get_data(args[1], &data_len);
    a->attr.len = data_len / sizeof(uint16_t);
    PY_ASSERT_TRUE_MSG(data_len > 0, "0 bytes transferred!");
}

static void py_csi_unpack_lepton_get_attr(py_csi_obj_t *self, size_t n_args,
                                          const mp_obj_t *args, void *arg) {
    lepton_ioctl_arg_t *a = arg;
    int command = mp_obj_get_int(args[0]);
    size_t data_len = mp_obj_get_int(args[1]);

    PY_ASSERT_TRUE_MSG(data_len > 0, "0 bytes transferred!");
    a->attr.command = command;
    a->attr.data = m_malloc(data_len * sizeof(uint16_t));
    a->attr.len = data_len;
}

static mp_obj_t py_csi_pack_lepton_attr(const void *arg) {
    const lepton_ioctl_arg_t *a = arg;
    return mp_obj_new_bytearray_by_ref(a->attr.len * sizeof(uint16_t), a->attr.data);
}

#if MICROPY_PY_ULAB
static void py_csi_unpack_lepton_temps(py_csi_obj_t *self, size_t n_args,
                                       const mp_obj_t *args, void *arg) {
    lepton_ioctl_arg_t *a = arg;
    // The temperatures are written as floats, which must be the type of the array.
    _Static_assert(sizeof(mp_float_t) == sizeof(float), "ulab floats must be single precision");
    lepton_ioctl_arg_t width = {0}, height = {0};

    if (omv_csi_ioctl(self->csi, OMV_CSI_IOCTL_LEPTON_GET_WIDTH, &width) < 0 ||
        omv_csi_ioctl(self->csi, OMV_CSI_IOCTL_LEPTON_GET_HEIGHT, &height) < 0) {
        omv_csi_raise_error(OMV_CSI_ERROR_CTL_FAILED);
    }

    if (!MP_OBJ_IS_TYPE(args[0], &ulab_ndarray_type)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype float"));
    }

    ndarray_obj_t *array = MP_OBJ_TO_PTR(args[0]);

    if (array->dtype != NDARRAY_FLOAT) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype float"));
    }

    // The temperatures are laid out like the image.
    uint32_t w = self->csi->transpose ? height.ivalue : width.ivalue;
    uint32_t h = self->csi->transpose ? width.ivalue : height.ivalue;

    if (!(ndarray_is_dense(array) && (array->ndim == 2) &&
          (array->shape[ULAB_MAX_DIMS - 2] == h) &&
          (array->shape[ULAB_MAX_DIMS - 1] == w))) {
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("Expected a dense ndarray with shape (%d, %d)"), h, w);
    }

    a->temps = (float *) array->array;
}
#endif // MICROPY_PY_ULAB

#if (OMV_GENX320_ENABLE == 1)
static mp_obj_t py_csi_pack_genx320_image(const void *arg) {
    const genx320_ioctl_arg_t *a = arg;
    return py_image_from_struct((image_t *) &a->image);
}

static void py_csi_unpack_genx320_events(py_csi_obj_t *self, size_t n_args,
                                         const mp_obj_t *args, void *arg) {
    genx320_ioctl_arg_t *a = arg;

    if (!MP_OBJ_IS_TYPE(args[0], &ulab_ndarray_type)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype uint16"));
    }

    ndarray_obj_t *array = MP_OBJ_TO_PTR(args[0]);

    if (array->dtype != NDARRAY_UINT16) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype uint16"));
    }

    uint32_t expected_len = self->csi->resolution[self->csi->framesize][0] *
                            (self->csi->resolution[self->csi->framesize][1] / sizeof(uint32_t));

    if (!(ndarray_is_dense(array) && (array->ndim == 2) &&
          (array->shape[ULAB_MAX_DIMS - 2] == expected_len) &&
          (array->shape[ULAB_MAX_DIMS - 1] == EC_EVENT_SIZE))) {
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("Expected a dense ndarray with shape (%d, %d)"),
                          expected_len, EC_EVENT_SIZE);
    }

    a->events.events = array->array;
}
#endif // (OMV_GENX320_ENABLE == 1)

#if (OMV_CSI_TOF_ENABLE == 1)
static void py_csi_unpack_tof_planes(py_csi_obj_t *self, size_t n_args,
                                     const mp_obj_t *args, void *arg) {
    omv_csi_tof_ioctl_arg_t *a = arg;
    // The planes are written as floats, which must be the type of the array.
    _Static_assert(sizeof(mp_float_t) == sizeof(float), "ulab floats must be single precision");
    omv_csi_tof_ioctl_arg_t enabled = {0};

    // The array holds the enabled planes.
    int error = omv_csi_ioctl(self->csi, OMV_CSI_IOCTL_TOF_GET_ENABLED_PLANES, &enabled);
    if (error < 0) {
        omv_csi_raise_error(error);
    }

    uint32_t count = __builtin_popcount(enabled.ivalue);

    if (!MP_OBJ_IS_TYPE(args[0], &ulab_ndarray_type)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype float"));
    }

    ndarray_obj_t *array = MP_OBJ_TO_PTR(args[0]);

    if (array->dtype != NDARRAY_FLOAT) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype float"));
    }

    // The planes are laid out like the image, so the array has its shape.
    framebuffer_t *fb = self->csi->fb;
    uint32_t width = self->csi->transpose ? fb->v : fb->u;
    uint32_t height = self->csi->transpose ? fb->u : fb->v;

    if (!(ndarray_is_dense(array) && (array->ndim == 3) &&
          (array->shape[ULAB_MAX_DIMS - 3] == height) &&
          (array->shape[ULAB_MAX_DIMS - 2] == width) &&
          (array->shape[ULAB_MAX_DIMS - 1] == count))) {
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("Expected a dense ndarray with shape (%d, %d, %d)"),
                          height, width, count);
    }

    a->planes = (float *) array->array;
}
#endif // (OMV_CSI_TOF_ENABLE == 1)

#if (OMV_BOSON_ENABLE == 1) && MICROPY_PY_ULAB
static void py_csi_unpack_boson_temps(py_csi_obj_t *self, size_t n_args,
                                      const mp_obj_t *args, void *arg) {
    boson_ioctl_arg_t *a = arg;

    if (!MP_OBJ_IS_TYPE(args[0], &ulab_ndarray_type)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype uint16"));
    }

    ndarray_obj_t *array = MP_OBJ_TO_PTR(args[0]);

    if (array->dtype != NDARRAY_UINT16) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Expected a ndarray with dtype uint16"));
    }

    // The native resolution, independent of the current mode's capture framesize.
    omv_csi_framesize_t framesize = (self->csi->chip_id == BOSON_640_ID) ?
                                    OMV_CSI_FRAMESIZE_VGA : OMV_CSI_FRAMESIZE_QVGA;
    uint32_t w = self->csi->resolution[framesize][0];
    uint32_t h = self->csi->resolution[framesize][1];

    if (!(ndarray_is_dense(array) && (array->ndim == 2) &&
          (array->shape[ULAB_MAX_DIMS - 2] == h) &&
          (array->shape[ULAB_MAX_DIMS - 1] == w))) {
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("Expected a dense ndarray with shape (%d, %d)"), h, w);
    }

    a->temps = array->array;
}
#endif // (OMV_BOSON_ENABLE == 1) && MICROPY_PY_ULAB

static const py_csi_ioctl_desc_t py_csi_ioctl_table[] = {
    // Common requests.
    { OMV_CSI_IOCTL_SET_READOUT_WINDOW,    1, 1, "W",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_GET_READOUT_WINDOW,    0, 0, "",   "iiii", NULL, NULL },
    { OMV_CSI_IOCTL_SET_TRIGGERED_MODE,    1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_GET_TRIGGERED_MODE,    0, 0, "",   "i",    NULL, NULL },
    { OMV_CSI_IOCTL_SET_FOV_WIDE,          1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_GET_FOV_WIDE,          0, 0, "",   "b",    NULL, NULL },
    { OMV_CSI_IOCTL_TRIGGER_AUTO_FOCUS,    0, 0, "",   "",     NULL, NULL },
    { OMV_CSI_IOCTL_PAUSE_AUTO_FOCUS,      0, 0, "",   "",     NULL, NULL },
    { OMV_CSI_IOCTL_RESET_AUTO_FOCUS,      0, 0, "",   "",     NULL, NULL },
    { OMV_CSI_IOCTL_WAIT_ON_AUTO_FOCUS,    0, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_SET_NIGHT_MODE,        1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_GET_NIGHT_MODE,        0, 0, "",   "b",    NULL, NULL },
    { OMV_CSI_IOCTL_GET_RGB_STATS,         0, 0, "",   "iiii", NULL, NULL },
    { OMV_CSI_IOCTL_SET_STROBE_MODE,       1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_GET_STROBE_MODE,       0, 0, "",   "b",    NULL, NULL },

    // FLIR Lepton.
    { OMV_CSI_IOCTL_LEPTON_GET_WIDTH,      0, 0, "",   "i",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_HEIGHT,     0, 0, "",   "i",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_RADIOMETRY, 0, 0, "",   "i",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_REFRESH,    0, 0, "",   "i",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_RESOLUTION, 0, 0, "",   "i",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_RUN_COMMAND,    1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_FPA_TEMP,   0, 0, "",   "f",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_AUX_TEMP,   0, 0, "",   "f",    NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_SET_MODE,       1, 2, "ii", "",     NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_MODE,       0, 0, "",   "bb",   NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_SET_RANGE,      2, 2, "ff", "",     NULL, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_RANGE,      0, 0, "",   "ff",   NULL, NULL },
    #if MICROPY_PY_ULAB
    { OMV_CSI_IOCTL_LEPTON_READ_TEMPS,     1, 1, NULL, "",     py_csi_unpack_lepton_temps, NULL },
    #endif
    { OMV_CSI_IOCTL_LEPTON_SET_ATTRIBUTE,  2, 2, NULL, "",     py_csi_unpack_lepton_set_attr, NULL },
    { OMV_CSI_IOCTL_LEPTON_GET_ATTRIBUTE,  2, 2, NULL, NULL,   py_csi_unpack_lepton_get_attr,
      py_csi_pack_lepton_attr },

    #if (OMV_HM01B0_ENABLE == 1)
    // Himax.
    { OMV_CSI_IOCTL_HIMAX_MD_ENABLE,       1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_HIMAX_MD_CLEAR,        0, 0, "",   "",     NULL, NULL },
    { OMV_CSI_IOCTL_HIMAX_MD_WINDOW,       1, 1, "W",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_HIMAX_MD_THRESHOLD,    1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_HIMAX_OSC_ENABLE,      1, 1, "i",  "",     NULL, NULL },
    #endif // (OMV_HM01B0_ENABLE == 1)

    #if (OMV_GENX320_ENABLE == 1)
    // Prophesee GenX320.
    { OMV_CSI_IOCTL_GENX320_SET_BIASES,    1, 1, "i",  "",     NULL, NULL },
    { OMV_CSI_IOCTL_GENX320_SET_BIAS,      2, 2, "ii", "",     NULL, NULL },
    { OMV_CSI_IOCTL_GENX320_SET_AFK,       1, 3, "iii", "",    NULL, NULL },
    { OMV_CSI_IOCTL_GENX320_SET_STC,       1, 3, "iii", "",    NULL, NULL },
    { OMV_CSI_IOCTL_GENX320_SET_MODE,      1, 2, "ii", "",     NULL, NULL },
    { OMV_CSI_IOCTL_GENX320_CALIBRATE,     2, 2, "if", "__i",  NULL, NULL },
    #if MICROPY_PY_ULAB
    { OMV_CSI_IOCTL_GENX320_READ_EVENTS,   1, 1, NULL, "_i",   py_csi_unpack_genx320_events, NULL },
    #endif // MICROPY_PY_ULAB
    { OMV_CSI_IOCTL_GENX320_READ_EVENTS_RAW, 0, 0, "", NULL,   NULL, py_csi_pack_genx320_image },
    #endif // (OMV_GENX320_ENABLE == 1)

    #if (OMV_BOSON_ENABLE == 1)
    // FLIR Boson.
    { OMV_CSI_IOCTL_BOSON_GET_SOFTWARE_REV,       0, 0, "",   "iii",      NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_FPA_TEMP,           0, 0, "",   "f",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_GAIN_MODE,          1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_GAIN_MODE,          0, 0, "",   "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_RUN_FFC,                0, 0, "",   "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_FFC_STATUS,         0, 0, "",   "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_FFC_MODE,           1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_FFC_MODE,           0, 0, "",   "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_FFC_TEMP_THRESHOLD, 1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_FFC_TEMP_THRESHOLD, 0, 0, "",   "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_FFC_FRAME_THRESHOLD, 1, 1, "i", "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_FFC_FRAME_THRESHOLD, 0, 0, "",  "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_FFC_NUM_FRAMES,     1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_FFC_NUM_FRAMES,     0, 0, "",   "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_RADIOMETRY_CAPABLE, 0, 0, "",   "b",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_TLINEAR_ENABLE,     1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_TLINEAR_ENABLE,     0, 0, "",   "b",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_TEMP_STABLE_ENABLE, 1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_TEMP_STABLE_ENABLE, 0, 0, "",   "b",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_EMISSIVITY,         1, 1, "f",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_EMISSIVITY,         0, 0, "",   "f",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_TEMP_BACKGROUND,    1, 1, "f",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_TEMP_BACKGROUND,    0, 0, "",   "f",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_SPOT_METER_ENABLE,  1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_ENABLE,  0, 0, "",   "b",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_SPOT_METER_ROI,     1, 1, "W",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_ROI,     0, 0, "",   "iiii",     NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_ROI_MAX, 0, 0, "",   "ii",       NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_SPOT_METER_MODE,    1, 1, "i",  "",         NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_MODE,    0, 0, "",   "i",        NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_STATS,   0, 0, "",   "iiiiiiii", NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_TEMP_STATS, 0, 0, "", "fffiifii", NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_TEMP_FROM_COUNTS,   2, 2, "ii", "__f",      NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_GET_RBFO,               2, 2, "ii", "__ffff",   NULL, NULL },
    { OMV_CSI_IOCTL_BOSON_SET_MODE,               1, 1, "i",  "",         NULL, NULL },
    #if MICROPY_PY_ULAB
    { OMV_CSI_IOCTL_BOSON_READ_TEMPS,             1, 1, NULL, "",         py_csi_unpack_boson_temps, NULL },
    #endif // MICROPY_PY_ULAB
    #endif // (OMV_BOSON_ENABLE == 1)

    #if (OMV_CSI_TOF_ENABLE == 1)
    // Time-of-flight sensors.
    { OMV_CSI_IOCTL_TOF_GET_PLANES,             0, 0, "",   "i",  NULL, NULL },
    { OMV_CSI_IOCTL_TOF_SET_PLANES,             1, 1, "i",  "",   NULL, NULL },
    { OMV_CSI_IOCTL_TOF_GET_ENABLED_PLANES,     0, 0, "",   "i",  NULL, NULL },
    { OMV_CSI_IOCTL_TOF_READ_PLANES,            1, 1, NULL, "",   py_csi_unpack_tof_planes, NULL },
    { OMV_CSI_IOCTL_TOF_SET_RANGE,              2, 2, "ii", "",   NULL, NULL },
    { OMV_CSI_IOCTL_TOF_GET_RANGE,              0, 0, "",   "ii", NULL, NULL },
    { OMV_CSI_IOCTL_TOF_SET_MODE,               1, 1, "i",  "",   NULL, NULL },
    { OMV_CSI_IOCTL_TOF_GET_MODE,               0, 0, "",   "i",  NULL, NULL },
    { OMV_CSI_IOCTL_TOF_GET_INTRINSICS,         0, 0, "",   "ffff", NULL, NULL },
    { OMV_CSI_IOCTL_TOF_SET_FILTER,             1, 1, "i",  "",   NULL, NULL },
    { OMV_CSI_IOCTL_TOF_GET_FILTER,             0, 0, "",   "i",  NULL, NULL },
    #endif // (OMV_CSI_TOF_ENABLE == 1)

    #if (OMV_VBX943_ENABLE == 1)
    { OMV_CSI_IOCTL_VBX943_SET_MODE,            1, 1, "i",  "",   NULL, NULL },
    { OMV_CSI_IOCTL_VBX943_GET_MODE,            0, 0, "",   "i",  NULL, NULL },
    { OMV_CSI_IOCTL_VBX943_SET_SHUTTER,         1, 1, "i",  "",   NULL, NULL },
    { OMV_CSI_IOCTL_VBX943_GET_SHUTTER,         0, 0, "",   "i",  NULL, NULL },
    #endif // (OMV_VBX943_ENABLE == 1)
};

static const py_csi_ioctl_desc_t *py_csi_ioctl_find(int request) {
    for (size_t i = 0; i < MP_ARRAY_SIZE(py_csi_ioctl_table); i++) {
        if (py_csi_ioctl_table[i].request == request) {
            return &py_csi_ioctl_table[i];
        }
    }
    return NULL;
}

static mp_obj_t py_csi_ioctl(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    int request = mp_obj_get_int(args[1]);

    // Sized to the widest sensor family's argument, so one stack slot serves
    // every request. All members start at offset 0.
    union {
        omv_csi_ioctl_arg_t common;
        lepton_ioctl_arg_t lepton;
        #if (OMV_HM01B0_ENABLE == 1)
        himax_ioctl_arg_t himax;
        #endif
        #if (OMV_GENX320_ENABLE == 1)
        genx320_ioctl_arg_t genx320;
        #endif
        #if (OMV_BOSON_ENABLE == 1)
        boson_ioctl_arg_t boson;
        #endif
        #if (OMV_CSI_TOF_ENABLE == 1)
        omv_csi_tof_ioctl_arg_t tof;
        #endif
    } arg = {0};

    // Skip self + request so ioctl args start at args[0].
    args += 2;
    n_args -= 2;

    const py_csi_ioctl_desc_t *desc = py_csi_ioctl_find(request);

    if (desc == NULL) {
        omv_csi_raise_error(OMV_CSI_ERROR_CTL_UNSUPPORTED);
    }

    if ((n_args < desc->min_args) || (n_args > desc->max_args)) {
        mp_raise_msg_varg(&mp_type_TypeError,
                          MP_ERROR_TEXT("ioctl expects %d to %d argument(s)"),
                          desc->min_args, desc->max_args);
    }

    if (desc->unpack != NULL) {
        desc->unpack(self, n_args, args, &arg);
    } else {
        py_csi_unpack_fmt(n_args, args, &arg, desc->in);
    }

    int error = omv_csi_ioctl(self->csi, request, &arg);

    if (error < 0) {
        omv_csi_raise_error(error);
    }

    return (desc->pack != NULL) ? desc->pack(&arg) : py_csi_pack_fmt(&arg, desc->out);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_ioctl_obj, 2, 5, py_csi_ioctl);

static mp_obj_t py_csi_color_palette(size_t n_args, const mp_obj_t *args) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(args[0]);

    if (n_args == 1) {
        const uint16_t *palette = omv_csi_get_color_palette(self->csi);
        if (palette == rainbow_table) {
            return mp_obj_new_int(COLOR_PALETTE_RAINBOW);
        } else if (palette == ironbow_table) {
            return mp_obj_new_int(COLOR_PALETTE_IRONBOW);
        #if (MICROPY_PY_TOF == 1)
        } else if (palette == depth_table) {
            return mp_obj_new_int(COLOR_PALETTE_DEPTH);
        #endif // MICROPY_PY_TOF == 1
        #if (OMV_GENX320_ENABLE == 1)
        } else if (palette == evt_dark_table) {
            return mp_obj_new_int(COLOR_PALETTE_EVT_DARK);
        } else if (palette == evt_light_table) {
            return mp_obj_new_int(COLOR_PALETTE_EVT_LIGHT);
        #endif // OMV_GENX320_ENABLE == 1
        }
    } else {
        int palette = mp_obj_get_int(args[1]);
        switch (palette) {
            case COLOR_PALETTE_RAINBOW:
                omv_csi_set_color_palette(self->csi, rainbow_table);
                break;
            case COLOR_PALETTE_IRONBOW:
                omv_csi_set_color_palette(self->csi, ironbow_table);
                break;
            #if (MICROPY_PY_TOF == 1)
            case COLOR_PALETTE_DEPTH:
                omv_csi_set_color_palette(self->csi, depth_table);
                break;
            #endif // MICROPY_PY_TOF == 1
            #if (OMV_GENX320_ENABLE == 1)
            case COLOR_PALETTE_EVT_DARK:
                omv_csi_set_color_palette(self->csi, evt_dark_table);
                break;
            case COLOR_PALETTE_EVT_LIGHT:
                omv_csi_set_color_palette(self->csi, evt_light_table);
                break;
            #endif // OMV_GENX320_ENABLE == 1
            default:
                omv_csi_raise_error(OMV_CSI_ERROR_INVALID_ARGUMENT);
                break;
        }
    }

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_csi_color_palette_obj, 1, 2, py_csi_color_palette);

static mp_obj_t py_csi_write_reg(mp_obj_t self_in, mp_obj_t addr, mp_obj_t val) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    omv_csi_write_reg(self->csi, mp_obj_get_int(addr), mp_obj_get_int(val));

    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(py_csi_write_reg_obj, py_csi_write_reg);

static mp_obj_t py_csi_read_reg(mp_obj_t self_in, mp_obj_t addr) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);

    return mp_obj_new_int(omv_csi_read_reg(self->csi, mp_obj_get_int(addr)));
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_csi_read_reg_obj, py_csi_read_reg);

mp_obj_t py_csi_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    enum { ARG_id, ARG_delays, ARG_fflush, ARG_stream };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_cid, MP_ARG_INT | MP_ARG_KW_ONLY, {.u_int = -1 } },
        { MP_QSTR_delays, MP_ARG_BOOL | MP_ARG_KW_ONLY,  {.u_bool = true} },
        { MP_QSTR_fflush, MP_ARG_BOOL | MP_ARG_KW_ONLY,  {.u_bool = true} },
        { MP_QSTR_stream, MP_ARG_OBJ | MP_ARG_KW_ONLY,  {.u_rom_obj = MP_ROM_NONE} },
    };

    // Parse args.
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    omv_csi_t *csi = omv_csi_get(args[ARG_id].u_int);

    if (!csi || !csi->detected) {
        omv_csi_raise_error(OMV_CSI_ERROR_ISC_UNDETECTED);
    }

    // Each sensor has one object, which holds the sensor's framebuffer and is
    // passed to its callbacks, so it's returned again instead of another one.
    mp_obj_t *obj = &MP_STATE_PORT(py_csi_obj)[csi - csi_all];
    py_csi_obj_t *self = MP_OBJ_TO_PTR(*obj);

    if (*obj == MP_OBJ_NULL) {
        self = mp_obj_malloc_with_finaliser(py_csi_obj_t, &py_csi_type);
        self->csi = csi;
        self->frame_cb = mp_const_none;
        self->vsync_cb = mp_const_none;
        self->vsync_state = false;
        *obj = MP_OBJ_FROM_PTR(self);
    }

    csi->disable_delays = !args[ARG_delays].u_bool;
    csi->disable_full_flush = !args[ARG_fflush].u_bool;

    if (csi->fb == NULL) {
        csi->fb = (framebuffer_t *) m_malloc(sizeof(framebuffer_t));
        // Prevent GC from collecting the auxiliary framebuffer.
        self->raw = csi->fb;
        framebuffer_init(csi->fb, NULL, 0, true, true);
    }

    // Set the streaming source.
    framebuffer_t *stream_fb = framebuffer_get(FB_STREAM_ID);
    if (args[ARG_stream].u_obj == mp_const_none) {
        if (!csi->auxiliary) {
            stream_fb->source = csi->chip_id;
        }
    } else if (mp_obj_is_true(args[ARG_stream].u_obj)) {
        stream_fb->source = csi->chip_id;
    } else if (omv_csi_match(csi, stream_fb->source)) {
        // The sensor may still be the source, set by the IDE or an earlier
        // script, so it's cleared.
        stream_fb->source = 0;
    }

    #if MICROPY_PY_IMU
    // +-10 degree dead-zone around pitch 90/270.
    // +-45 degree active-zone around roll 0/90/180/270/360.
    omv_csi_set_rotation(self->csi, 10, 45);
    #endif // MICROPY_PY_IMU

    return MP_OBJ_FROM_PTR(self);
}

static void py_csi_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    py_csi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    omv_csi_t *csi = self->csi;

    mp_printf(print, "CSI {\n");
    mp_printf(print, "  Name                : %s\n", omv_csi_name(csi));
    mp_printf(print, "  Chip ID             : 0x%04X\n", csi->chip_id);
    mp_printf(print, "  Address             : 0x%02X\n", csi->slv_addr >> 1);
    mp_printf(print, "  Powered On          : %s\n", csi->power_on ? "true" : "false");
    mp_printf(print, "  Auxiliary           : %s\n", csi->auxiliary ? "true" : "false");
    mp_printf(print, "  Raw Output          : %s\n", csi->raw_output ? "true" : "false");
    if (csi->mipi_if) {
        mp_printf(print, "  MIPI Bitrate        : %uMbps\n", csi->mipi_brate);
    }
    mp_printf(print, "  Frame Rate          : %d\n", csi->framerate);
    mp_printf(print, "  Clock Frequency     : %luMHz\n", csi->clk_hz / 1000000);
    mp_printf(print, "  Framebuffer {\n");
    mp_printf(print, "    Dynamic           : %s\n", csi->fb->dynamic ? "true" : "false");
    mp_printf(print, "    Raw Buffer Size   : %u\n", (unsigned) csi->fb->raw_size);
    mp_printf(print, "    Raw Buffer Addr   : 0x%p\n", csi->fb->raw_base);
    mp_printf(print, "    Vbuffer Size      : %u\n", (unsigned) csi->fb->buf_size);
    mp_printf(print, "    Vbuffer Count     : %u\n", (unsigned) csi->fb->buf_count);
    mp_printf(print, "    Used Queue Size   : %u\n", queue_size(csi->fb->used_queue));
    mp_printf(print, "    Free Queue Size   : %u\n", queue_size(csi->fb->free_queue));
    mp_printf(print, "  }\n}\n");
}

static const mp_rom_map_elem_t py_csi_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),            MP_ROM_QSTR(MP_QSTR_CSI) },
    { MP_ROM_QSTR(MP_QSTR___del__),             MP_ROM_PTR(&py_csi_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR_reset),               MP_ROM_PTR(&py_csi_reset_obj) },
    { MP_ROM_QSTR(MP_QSTR_shutdown),            MP_ROM_PTR(&py_csi_shutdown_obj) },
    { MP_ROM_QSTR(MP_QSTR_sleep),               MP_ROM_PTR(&py_csi_sleep_obj) },
    { MP_ROM_QSTR(MP_QSTR_flush),               MP_ROM_PTR(&py_csi_flush_obj) },
    { MP_ROM_QSTR(MP_QSTR_snapshot),            MP_ROM_PTR(&py_csi_snapshot_obj) },
    { MP_ROM_QSTR(MP_QSTR_width),               MP_ROM_PTR(&py_csi_width_obj) },
    { MP_ROM_QSTR(MP_QSTR_height),              MP_ROM_PTR(&py_csi_height_obj) },
    { MP_ROM_QSTR(MP_QSTR_cid),                 MP_ROM_PTR(&py_csi_cid_obj) },
    { MP_ROM_QSTR(MP_QSTR_readable),            MP_ROM_PTR(&py_csi_readable_obj) },
    { MP_ROM_QSTR(MP_QSTR_pixformat),           MP_ROM_PTR(&py_csi_pixformat_obj) },
    { MP_ROM_QSTR(MP_QSTR_framesize),           MP_ROM_PTR(&py_csi_framesize_obj) },
    { MP_ROM_QSTR(MP_QSTR_framerate),           MP_ROM_PTR(&py_csi_framerate_obj) },
    { MP_ROM_QSTR(MP_QSTR_window),              MP_ROM_PTR(&py_csi_window_obj) },
    { MP_ROM_QSTR(MP_QSTR_gainceiling),         MP_ROM_PTR(&py_csi_gainceiling_obj) },
    { MP_ROM_QSTR(MP_QSTR_contrast),            MP_ROM_PTR(&py_csi_contrast_obj) },
    { MP_ROM_QSTR(MP_QSTR_brightness),          MP_ROM_PTR(&py_csi_brightness_obj) },
    { MP_ROM_QSTR(MP_QSTR_saturation),          MP_ROM_PTR(&py_csi_saturation_obj) },
    { MP_ROM_QSTR(MP_QSTR_quality),             MP_ROM_PTR(&py_csi_quality_obj) },
    { MP_ROM_QSTR(MP_QSTR_colorbar),            MP_ROM_PTR(&py_csi_colorbar_obj) },
    { MP_ROM_QSTR(MP_QSTR_auto_gain),           MP_ROM_PTR(&py_csi_auto_gain_obj) },
    { MP_ROM_QSTR(MP_QSTR_gain_db),             MP_ROM_PTR(&py_csi_gain_db_obj) },
    { MP_ROM_QSTR(MP_QSTR_auto_exposure),       MP_ROM_PTR(&py_csi_auto_exposure_obj) },
    { MP_ROM_QSTR(MP_QSTR_exposure_us),         MP_ROM_PTR(&py_csi_exposure_us_obj) },
    { MP_ROM_QSTR(MP_QSTR_auto_whitebal),       MP_ROM_PTR(&py_csi_auto_whitebal_obj) },
    { MP_ROM_QSTR(MP_QSTR_rgb_gain_db),         MP_ROM_PTR(&py_csi_rgb_gain_db_obj) },
    { MP_ROM_QSTR(MP_QSTR_auto_blc),            MP_ROM_PTR(&py_csi_auto_blc_obj) },
    { MP_ROM_QSTR(MP_QSTR_blc_regs),            MP_ROM_PTR(&py_csi_blc_regs_obj) },
    { MP_ROM_QSTR(MP_QSTR_hmirror),             MP_ROM_PTR(&py_csi_hmirror_obj) },
    { MP_ROM_QSTR(MP_QSTR_vflip),               MP_ROM_PTR(&py_csi_vflip_obj) },
    { MP_ROM_QSTR(MP_QSTR_transpose),           MP_ROM_PTR(&py_csi_transpose_obj) },
    { MP_ROM_QSTR(MP_QSTR_auto_rotation),       MP_ROM_PTR(&py_csi_auto_rotation_obj) },
    { MP_ROM_QSTR(MP_QSTR_framebuffers),        MP_ROM_PTR(&py_csi_framebuffers_obj) },
    { MP_ROM_QSTR(MP_QSTR_lens_correction),     MP_ROM_PTR(&py_csi_lens_correction_obj) },
    { MP_ROM_QSTR(MP_QSTR_special_effect),      MP_ROM_PTR(&py_csi_special_effect_obj) },
    { MP_ROM_QSTR(MP_QSTR_vsync),               MP_ROM_PTR(&py_csi_vsync_obj) },
    { MP_ROM_QSTR(MP_QSTR_vsync_callback),      MP_ROM_PTR(&py_csi_vsync_callback_obj) },
    { MP_ROM_QSTR(MP_QSTR_frame_callback),      MP_ROM_PTR(&py_csi_frame_callback_obj) },
    { MP_ROM_QSTR(MP_QSTR_ioctl),               MP_ROM_PTR(&py_csi_ioctl_obj) },
    { MP_ROM_QSTR(MP_QSTR_color_palette),       MP_ROM_PTR(&py_csi_color_palette_obj) },
    { MP_ROM_QSTR(MP_QSTR___write_reg),         MP_ROM_PTR(&py_csi_write_reg_obj) },
    { MP_ROM_QSTR(MP_QSTR___read_reg),          MP_ROM_PTR(&py_csi_read_reg_obj) },
};
MP_DEFINE_CONST_DICT(py_csi_locals_dict, py_csi_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    py_csi_type,
    MP_QSTR_CSI,
    MP_TYPE_FLAG_NONE,
    make_new, py_csi_make_new,
    print, py_csi_print,
    locals_dict, &py_csi_locals_dict
    );

static const mp_rom_map_elem_t globals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),        MP_ROM_QSTR(MP_QSTR_csi) },
    { MP_ROM_QSTR(MP_QSTR_CSI),             MP_ROM_PTR(&py_csi_type) },
    { MP_ROM_QSTR(MP_QSTR_devices),         MP_ROM_PTR(&py_csi_devices_obj) },

    // Pixel Formats
    { MP_ROM_QSTR(MP_QSTR_BINARY),          MP_ROM_INT(PIXFORMAT_BINARY) },      /* 1BPP/BINARY*/
    { MP_ROM_QSTR(MP_QSTR_GRAYSCALE),       MP_ROM_INT(PIXFORMAT_GRAYSCALE) },   /* 1BPP/GRAYSCALE*/
    { MP_ROM_QSTR(MP_QSTR_RGB565),          MP_ROM_INT(PIXFORMAT_RGB565) },      /* 2BPP/RGB565*/
    { MP_ROM_QSTR(MP_QSTR_BAYER),           MP_ROM_INT(PIXFORMAT_BAYER) },       /* 1BPP/RAW*/
    { MP_ROM_QSTR(MP_QSTR_YUV422),          MP_ROM_INT(PIXFORMAT_YUV422) },      /* 2BPP/YUV422*/
    { MP_ROM_QSTR(MP_QSTR_JPEG),            MP_ROM_INT(PIXFORMAT_JPEG) },        /* JPEG/COMPRESSED*/

    // Image Sensors
    { MP_ROM_QSTR(MP_QSTR_OV2640),          MP_ROM_INT(OV2640_ID) },
    { MP_ROM_QSTR(MP_QSTR_OV5640),          MP_ROM_INT(OV5640_ID) },
    { MP_ROM_QSTR(MP_QSTR_OV7670),          MP_ROM_INT(OV7670_ID) },
    { MP_ROM_QSTR(MP_QSTR_OV7690),          MP_ROM_INT(OV7690_ID) },
    { MP_ROM_QSTR(MP_QSTR_OV7725),          MP_ROM_INT(OV7725_ID) },
    { MP_ROM_QSTR(MP_QSTR_OV9650),          MP_ROM_INT(OV9650_ID) },
    { MP_ROM_QSTR(MP_QSTR_MT9V022),         MP_ROM_INT(MT9V0X2_ID) },
    { MP_ROM_QSTR(MP_QSTR_MT9V024),         MP_ROM_INT(MT9V0X4_ID) },
    { MP_ROM_QSTR(MP_QSTR_MT9V032),         MP_ROM_INT(MT9V0X2_ID) },
    { MP_ROM_QSTR(MP_QSTR_MT9V034),         MP_ROM_INT(MT9V0X4_ID) },
    { MP_ROM_QSTR(MP_QSTR_MT9M114),         MP_ROM_INT(MT9M114_ID) },
    { MP_ROM_QSTR(MP_QSTR_BOSON320),        MP_ROM_INT(BOSON_320_ID) },
    { MP_ROM_QSTR(MP_QSTR_BOSON640),        MP_ROM_INT(BOSON_640_ID) },
    { MP_ROM_QSTR(MP_QSTR_LEPTON),          MP_ROM_INT(LEPTON_ID) },
    { MP_ROM_QSTR(MP_QSTR_HM01B0),          MP_ROM_INT(HM01B0_ID) },
    { MP_ROM_QSTR(MP_QSTR_HM0360),          MP_ROM_INT(HM0360_ID) },
    { MP_ROM_QSTR(MP_QSTR_GC2145),          MP_ROM_INT(GC2145_ID) },
    { MP_ROM_QSTR(MP_QSTR_GENX320ES),       MP_ROM_INT(GENX320_ID_ES) },
    { MP_ROM_QSTR(MP_QSTR_GENX320),         MP_ROM_INT(GENX320_ID_MP) },
    { MP_ROM_QSTR(MP_QSTR_PAG7920),         MP_ROM_INT(PAG7920_ID) },
    { MP_ROM_QSTR(MP_QSTR_PAG7936),         MP_ROM_INT(PAG7936_ID) },
    { MP_ROM_QSTR(MP_QSTR_PAJ6100),         MP_ROM_INT(PAJ6100_ID) },
    { MP_ROM_QSTR(MP_QSTR_VL53L9CX),        MP_ROM_INT(VL53L9CX_ID) },
    { MP_ROM_QSTR(MP_QSTR_VB1943),          MP_ROM_INT(VB1943_ID) },
    { MP_ROM_QSTR(MP_QSTR_VB5943),          MP_ROM_INT(VB5943_ID) },
    { MP_ROM_QSTR(MP_QSTR_FROGEYE2020),     MP_ROM_INT(FROGEYE2020_ID) },
    { MP_ROM_QSTR(MP_QSTR_SOFTCSI),         MP_ROM_INT(SOFTCSI_ID) },

    // Special effects
    { MP_ROM_QSTR(MP_QSTR_NORMAL),          MP_ROM_INT(OMV_CSI_SDE_NORMAL) },    /* Normal/No SDE */
    { MP_ROM_QSTR(MP_QSTR_NEGATIVE),        MP_ROM_INT(OMV_CSI_SDE_NEGATIVE) },  /* Negative image */

    // Custom Resolution
    { MP_ROM_QSTR(MP_QSTR_CUSTOM),          MP_ROM_INT(OMV_CSI_FRAMESIZE_CUSTOM) },   /* WxH       */

    // C/SIF Resolutions
    { MP_ROM_QSTR(MP_QSTR_QCIF),            MP_ROM_INT(OMV_CSI_FRAMESIZE_QCIF) },     /* 176x144   */
    { MP_ROM_QSTR(MP_QSTR_CIF),             MP_ROM_INT(OMV_CSI_FRAMESIZE_CIF) },      /* 352x288   */
    { MP_ROM_QSTR(MP_QSTR_QSIF),            MP_ROM_INT(OMV_CSI_FRAMESIZE_QSIF) },     /* 176x120   */
    { MP_ROM_QSTR(MP_QSTR_SIF),             MP_ROM_INT(OMV_CSI_FRAMESIZE_SIF) },      /* 352x240   */
    // VGA Resolutions
    { MP_ROM_QSTR(MP_QSTR_QQQVGA),          MP_ROM_INT(OMV_CSI_FRAMESIZE_QQQVGA) },   /* 80x60     */
    { MP_ROM_QSTR(MP_QSTR_QQVGA),           MP_ROM_INT(OMV_CSI_FRAMESIZE_QQVGA) },    /* 160x120   */
    { MP_ROM_QSTR(MP_QSTR_QVGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_QVGA) },     /* 320x240   */
    { MP_ROM_QSTR(MP_QSTR_VGA),             MP_ROM_INT(OMV_CSI_FRAMESIZE_VGA) },      /* 640x480   */
    { MP_ROM_QSTR(MP_QSTR_HQVGA),           MP_ROM_INT(OMV_CSI_FRAMESIZE_HQVGA) },    /* 240x160   */
    { MP_ROM_QSTR(MP_QSTR_HVGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_HVGA) },     /* 480x320   */
    // Other Resolutions
    { MP_ROM_QSTR(MP_QSTR_WVGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_WVGA) },     /* 720x480   */
    { MP_ROM_QSTR(MP_QSTR_WVGA2),           MP_ROM_INT(OMV_CSI_FRAMESIZE_WVGA2) },    /* 752x480   */
    { MP_ROM_QSTR(MP_QSTR_SVGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_SVGA) },     /* 800x600   */
    { MP_ROM_QSTR(MP_QSTR_XGA),             MP_ROM_INT(OMV_CSI_FRAMESIZE_XGA) },      /* 1024x768  */
    { MP_ROM_QSTR(MP_QSTR_WXGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_WXGA) },     /* 1280x768  */
    { MP_ROM_QSTR(MP_QSTR_SXGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_SXGA) },     /* 1280x1024 */
    { MP_ROM_QSTR(MP_QSTR_SXGAM),           MP_ROM_INT(OMV_CSI_FRAMESIZE_SXGAM) },    /* 1280x960  */
    { MP_ROM_QSTR(MP_QSTR_UXGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_UXGA) },     /* 1600x1200 */
    { MP_ROM_QSTR(MP_QSTR_HD),              MP_ROM_INT(OMV_CSI_FRAMESIZE_HD) },       /* 1280x720  */
    { MP_ROM_QSTR(MP_QSTR_FHD),             MP_ROM_INT(OMV_CSI_FRAMESIZE_FHD) },      /* 1920x1080 */
    { MP_ROM_QSTR(MP_QSTR_QHD),             MP_ROM_INT(OMV_CSI_FRAMESIZE_QHD) },      /* 2560x1440 */
    { MP_ROM_QSTR(MP_QSTR_QXGA),            MP_ROM_INT(OMV_CSI_FRAMESIZE_QXGA) },     /* 2048x1536 */
    { MP_ROM_QSTR(MP_QSTR_WQXGA),           MP_ROM_INT(OMV_CSI_FRAMESIZE_WQXGA) },    /* 2560x1600 */
    { MP_ROM_QSTR(MP_QSTR_WQXGA2),          MP_ROM_INT(OMV_CSI_FRAMESIZE_WQXGA2) },   /* 2592x1944 */

    // Triggered modes
    { MP_ROM_QSTR(MP_QSTR_TRIGGER_OFF),     MP_ROM_INT(OMV_CSI_TRIGGER_OFF) },
    { MP_ROM_QSTR(MP_QSTR_TRIGGER_OUT),     MP_ROM_INT(OMV_CSI_TRIGGER_OUT) },
    { MP_ROM_QSTR(MP_QSTR_TRIGGER_IN),      MP_ROM_INT(OMV_CSI_TRIGGER_IN) },
    { MP_ROM_QSTR(MP_QSTR_TRIGGER_SOFT),    MP_ROM_INT(OMV_CSI_TRIGGER_SOFT) },

    // OMV_CSI_IOCTLs
    { MP_ROM_QSTR(MP_QSTR_IOCTL_SET_READOUT_WINDOW),    MP_ROM_INT(OMV_CSI_IOCTL_SET_READOUT_WINDOW) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GET_READOUT_WINDOW),    MP_ROM_INT(OMV_CSI_IOCTL_GET_READOUT_WINDOW) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_SET_TRIGGERED_MODE),    MP_ROM_INT(OMV_CSI_IOCTL_SET_TRIGGERED_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GET_TRIGGERED_MODE),    MP_ROM_INT(OMV_CSI_IOCTL_GET_TRIGGERED_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_SET_STROBE_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_SET_STROBE_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GET_STROBE_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_GET_STROBE_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_SET_FOV_WIDE),          MP_ROM_INT(OMV_CSI_IOCTL_SET_FOV_WIDE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GET_FOV_WIDE),          MP_ROM_INT(OMV_CSI_IOCTL_GET_FOV_WIDE) },
    #if (OMV_OV5640_AF_ENABLE == 1)
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TRIGGER_AUTO_FOCUS),    MP_ROM_INT(OMV_CSI_IOCTL_TRIGGER_AUTO_FOCUS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_PAUSE_AUTO_FOCUS),      MP_ROM_INT(OMV_CSI_IOCTL_PAUSE_AUTO_FOCUS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_RESET_AUTO_FOCUS),      MP_ROM_INT(OMV_CSI_IOCTL_RESET_AUTO_FOCUS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_WAIT_ON_AUTO_FOCUS),    MP_ROM_INT(OMV_CSI_IOCTL_WAIT_ON_AUTO_FOCUS) },
    #endif
    { MP_ROM_QSTR(MP_QSTR_IOCTL_SET_NIGHT_MODE),        MP_ROM_INT(OMV_CSI_IOCTL_SET_NIGHT_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GET_NIGHT_MODE),        MP_ROM_INT(OMV_CSI_IOCTL_GET_NIGHT_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_WIDTH),      MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_WIDTH) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_HEIGHT),     MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_HEIGHT) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_RADIOMETRY), MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_RADIOMETRY) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_REFRESH),    MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_REFRESH) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_RESOLUTION), MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_RESOLUTION) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_RUN_COMMAND),    MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_RUN_COMMAND) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_SET_ATTRIBUTE),  MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_SET_ATTRIBUTE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_ATTRIBUTE),  MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_ATTRIBUTE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_FPA_TEMP),   MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_FPA_TEMP) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_AUX_TEMP),   MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_AUX_TEMP) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_SET_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_SET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_SET_RANGE),      MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_SET_RANGE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_GET_RANGE),      MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_GET_RANGE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_LEPTON_READ_TEMPS),     MP_ROM_INT(OMV_CSI_IOCTL_LEPTON_READ_TEMPS) },
    #if (OMV_HM01B0_ENABLE == 1)
    { MP_ROM_QSTR(MP_QSTR_IOCTL_HIMAX_MD_ENABLE),       MP_ROM_INT(OMV_CSI_IOCTL_HIMAX_MD_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_HIMAX_MD_WINDOW),       MP_ROM_INT(OMV_CSI_IOCTL_HIMAX_MD_WINDOW) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_HIMAX_MD_THRESHOLD),    MP_ROM_INT(OMV_CSI_IOCTL_HIMAX_MD_THRESHOLD) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_HIMAX_MD_CLEAR),        MP_ROM_INT(OMV_CSI_IOCTL_HIMAX_MD_CLEAR) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_HIMAX_OSC_ENABLE),      MP_ROM_INT(OMV_CSI_IOCTL_HIMAX_OSC_ENABLE) },
    #endif
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GET_RGB_STATS),         MP_ROM_INT(OMV_CSI_IOCTL_GET_RGB_STATS) },

    #if (OMV_GENX320_ENABLE == 1)
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_SET_BIASES),     MP_ROM_INT(OMV_CSI_IOCTL_GENX320_SET_BIASES) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIASES_DEFAULT),       MP_ROM_INT(OMV_CSI_GENX320_BIASES_DEFAULT) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIASES_LOW_LIGHT),     MP_ROM_INT(OMV_CSI_GENX320_BIASES_LOW_LIGHT) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIASES_ACTIVE_MARKER), MP_ROM_INT(OMV_CSI_GENX320_BIASES_ACTIVE_MARKER) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIASES_LOW_NOISE),     MP_ROM_INT(OMV_CSI_GENX320_BIASES_LOW_NOISE) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIASES_HIGH_SPEED),    MP_ROM_INT(OMV_CSI_GENX320_BIASES_HIGH_SPEED) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_SET_BIAS),       MP_ROM_INT(OMV_CSI_IOCTL_GENX320_SET_BIAS) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIAS_DIFF_OFF),        MP_ROM_INT(OMV_CSI_GENX320_BIAS_DIFF_OFF) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIAS_DIFF_ON),         MP_ROM_INT(OMV_CSI_GENX320_BIAS_DIFF_ON) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIAS_FO),              MP_ROM_INT(OMV_CSI_GENX320_BIAS_FO) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIAS_HPF),             MP_ROM_INT(OMV_CSI_GENX320_BIAS_HPF) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_BIAS_REFR),            MP_ROM_INT(OMV_CSI_GENX320_BIAS_REFR) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_SET_AFK),        MP_ROM_INT(OMV_CSI_IOCTL_GENX320_SET_AFK) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_SET_STC),        MP_ROM_INT(OMV_CSI_IOCTL_GENX320_SET_STC) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_STC_DISABLE),          MP_ROM_INT(OMV_CSI_GENX320_STC_DISABLE) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_STC_ONLY),             MP_ROM_INT(OMV_CSI_GENX320_STC_ONLY) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_STC_TRAIL_ONLY),       MP_ROM_INT(OMV_CSI_GENX320_STC_TRAIL_ONLY) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_STC_TRAIL),            MP_ROM_INT(OMV_CSI_GENX320_STC_TRAIL) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_SET_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_GENX320_SET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_MODE_HISTO),           MP_ROM_INT(OMV_CSI_GENX320_MODE_HISTO) },
    { MP_ROM_QSTR(MP_QSTR_GENX320_MODE_EVENT),           MP_ROM_INT(OMV_CSI_GENX320_MODE_EVENT) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_READ_EVENTS),    MP_ROM_INT(OMV_CSI_IOCTL_GENX320_READ_EVENTS)},
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_CALIBRATE),      MP_ROM_INT(OMV_CSI_IOCTL_GENX320_CALIBRATE)},
    { MP_ROM_QSTR(MP_QSTR_IOCTL_GENX320_READ_EVENTS_RAW), MP_ROM_INT(OMV_CSI_IOCTL_GENX320_READ_EVENTS_RAW)},
    { MP_ROM_QSTR(MP_QSTR_PIX_OFF_EVENT),                MP_ROM_INT(EC_PIX_OFF_EVENT)},
    { MP_ROM_QSTR(MP_QSTR_PIX_ON_EVENT),                 MP_ROM_INT(EC_PIX_ON_EVENT)},
    { MP_ROM_QSTR(MP_QSTR_RST_TRIGGER_RISING),           MP_ROM_INT(EC_RST_TRIGGER_RISING)},
    { MP_ROM_QSTR(MP_QSTR_RST_TRIGGER_FALLING),          MP_ROM_INT(EC_RST_TRIGGER_FALLING)},
    { MP_ROM_QSTR(MP_QSTR_EXT_TRIGGER_RISING),           MP_ROM_INT(EC_EXT_TRIGGER_RISING)},
    { MP_ROM_QSTR(MP_QSTR_EXT_TRIGGER_FALLING),          MP_ROM_INT(EC_EXT_TRIGGER_FALLING)},
    #endif

    #if (OMV_BOSON_ENABLE == 1)
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SOFTWARE_REV),          MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SOFTWARE_REV) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_FPA_TEMP),              MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_FPA_TEMP) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_GAIN_MODE),             MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_GAIN_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_GAIN_MODE),             MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_GAIN_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_RUN_FFC),                   MP_ROM_INT(OMV_CSI_IOCTL_BOSON_RUN_FFC) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_FFC_STATUS),            MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_FFC_STATUS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_FFC_MODE),              MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_FFC_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_FFC_MODE),              MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_FFC_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_FFC_TEMP_THRESHOLD),    MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_FFC_TEMP_THRESHOLD) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_FFC_TEMP_THRESHOLD),    MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_FFC_TEMP_THRESHOLD) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_FFC_FRAME_THRESHOLD),   MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_FFC_FRAME_THRESHOLD) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_FFC_FRAME_THRESHOLD),   MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_FFC_FRAME_THRESHOLD) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_FFC_NUM_FRAMES),        MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_FFC_NUM_FRAMES) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_FFC_NUM_FRAMES),        MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_FFC_NUM_FRAMES) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_RADIOMETRY_CAPABLE),    MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_RADIOMETRY_CAPABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_TLINEAR_ENABLE),        MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_TLINEAR_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_TLINEAR_ENABLE),        MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_TLINEAR_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_TEMP_STABLE_ENABLE),    MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_TEMP_STABLE_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_TEMP_STABLE_ENABLE),    MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_TEMP_STABLE_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_EMISSIVITY),            MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_EMISSIVITY) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_EMISSIVITY),            MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_EMISSIVITY) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_TEMP_BACKGROUND),       MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_TEMP_BACKGROUND) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_TEMP_BACKGROUND),       MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_TEMP_BACKGROUND) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_SPOT_METER_ENABLE),     MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_SPOT_METER_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SPOT_METER_ENABLE),     MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_ENABLE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_SPOT_METER_ROI),        MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_SPOT_METER_ROI) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SPOT_METER_ROI),        MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_ROI) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SPOT_METER_ROI_MAX),    MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_ROI_MAX) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_SPOT_METER_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_SPOT_METER_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SPOT_METER_MODE),       MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SPOT_METER_STATS),      MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_STATS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_SPOT_METER_TEMP_STATS), MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_SPOT_METER_TEMP_STATS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_TEMP_FROM_COUNTS),      MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_TEMP_FROM_COUNTS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_GET_RBFO),                  MP_ROM_INT(OMV_CSI_IOCTL_BOSON_GET_RBFO) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_SET_MODE),                  MP_ROM_INT(OMV_CSI_IOCTL_BOSON_SET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_MODE_AGC),                        MP_ROM_INT(OMV_CSI_BOSON_MODE_AGC) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_MODE_RAW),                        MP_ROM_INT(OMV_CSI_BOSON_MODE_RAW) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_BOSON_READ_TEMPS),                MP_ROM_INT(OMV_CSI_IOCTL_BOSON_READ_TEMPS) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_GAIN_HIGH),                       MP_ROM_INT(OMV_CSI_BOSON_GAIN_HIGH) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_GAIN_LOW),                        MP_ROM_INT(OMV_CSI_BOSON_GAIN_LOW) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_GAIN_AUTO),                       MP_ROM_INT(OMV_CSI_BOSON_GAIN_AUTO) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_MANUAL),                      MP_ROM_INT(OMV_CSI_BOSON_FFC_MANUAL) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_AUTO),                        MP_ROM_INT(OMV_CSI_BOSON_FFC_AUTO) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_EXTERNAL),                    MP_ROM_INT(OMV_CSI_BOSON_FFC_EXTERNAL) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_STATUS_NONE),                 MP_ROM_INT(OMV_CSI_BOSON_FFC_STATUS_NONE) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_STATUS_IMMINENT),             MP_ROM_INT(OMV_CSI_BOSON_FFC_STATUS_IMMINENT) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_STATUS_RUNNING),              MP_ROM_INT(OMV_CSI_BOSON_FFC_STATUS_RUNNING) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_FFC_STATUS_COMPLETE),             MP_ROM_INT(OMV_CSI_BOSON_FFC_STATUS_COMPLETE) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_RBFO_DEFAULT),                    MP_ROM_INT(OMV_CSI_BOSON_RBFO_DEFAULT) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_RBFO_FACTORY),                    MP_ROM_INT(OMV_CSI_BOSON_RBFO_FACTORY) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_SPOT_METER_CELSIUS),              MP_ROM_INT(OMV_CSI_BOSON_SPOT_METER_CELSIUS) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_SPOT_METER_FAHRENHEIT),           MP_ROM_INT(OMV_CSI_BOSON_SPOT_METER_FAHRENHEIT) },
    { MP_ROM_QSTR(MP_QSTR_BOSON_SPOT_METER_KELVIN),               MP_ROM_INT(OMV_CSI_BOSON_SPOT_METER_KELVIN) },
    #endif

    #if (OMV_CSI_TOF_ENABLE == 1)
    // Time-of-flight sensors.
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_GET_PLANES),             MP_ROM_INT(OMV_CSI_IOCTL_TOF_GET_PLANES) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_SET_PLANES),             MP_ROM_INT(OMV_CSI_IOCTL_TOF_SET_PLANES) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_GET_ENABLED_PLANES),     MP_ROM_INT(OMV_CSI_IOCTL_TOF_GET_ENABLED_PLANES) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_READ_PLANES),            MP_ROM_INT(OMV_CSI_IOCTL_TOF_READ_PLANES) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_SET_RANGE),              MP_ROM_INT(OMV_CSI_IOCTL_TOF_SET_RANGE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_GET_RANGE),              MP_ROM_INT(OMV_CSI_IOCTL_TOF_GET_RANGE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_SET_MODE),               MP_ROM_INT(OMV_CSI_IOCTL_TOF_SET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_GET_MODE),               MP_ROM_INT(OMV_CSI_IOCTL_TOF_GET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_GET_INTRINSICS),         MP_ROM_INT(OMV_CSI_IOCTL_TOF_GET_INTRINSICS) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_SET_FILTER),             MP_ROM_INT(OMV_CSI_IOCTL_TOF_SET_FILTER) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_TOF_GET_FILTER),             MP_ROM_INT(OMV_CSI_IOCTL_TOF_GET_FILTER) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_DEPTH),                  MP_ROM_INT(OMV_CSI_TOF_PLANE_DEPTH) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_SIGNAL),                 MP_ROM_INT(OMV_CSI_TOF_PLANE_SIGNAL) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_AMBIENT),                MP_ROM_INT(OMV_CSI_TOF_PLANE_AMBIENT) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_SPADS),                  MP_ROM_INT(OMV_CSI_TOF_PLANE_SPADS) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_SNR),                    MP_ROM_INT(OMV_CSI_TOF_PLANE_SNR) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_SIGMA),                  MP_ROM_INT(OMV_CSI_TOF_PLANE_SIGMA) },
    { MP_ROM_QSTR(MP_QSTR_TOF_PLANE_STATUS),                 MP_ROM_INT(OMV_CSI_TOF_PLANE_STATUS) },
    { MP_ROM_QSTR(MP_QSTR_TOF_MODE_PRECISION),               MP_ROM_INT(OMV_CSI_TOF_MODE_PRECISION) },
    { MP_ROM_QSTR(MP_QSTR_TOF_MODE_RANGE),                   MP_ROM_INT(OMV_CSI_TOF_MODE_RANGE) },
    #endif
    #if (OMV_VBX943_ENABLE == 1)
    { MP_ROM_QSTR(MP_QSTR_IOCTL_VBX943_SET_MODE),            MP_ROM_INT(OMV_CSI_IOCTL_VBX943_SET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_VBX943_GET_MODE),            MP_ROM_INT(OMV_CSI_IOCTL_VBX943_GET_MODE) },
    { MP_ROM_QSTR(MP_QSTR_VBX943_MODE_RGB),                  MP_ROM_INT(OMV_CSI_VBX943_MODE_RGB) },
    { MP_ROM_QSTR(MP_QSTR_VBX943_MODE_NIR),                  MP_ROM_INT(OMV_CSI_VBX943_MODE_NIR) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_VBX943_SET_SHUTTER),         MP_ROM_INT(OMV_CSI_IOCTL_VBX943_SET_SHUTTER) },
    { MP_ROM_QSTR(MP_QSTR_IOCTL_VBX943_GET_SHUTTER),         MP_ROM_INT(OMV_CSI_IOCTL_VBX943_GET_SHUTTER) },
    { MP_ROM_QSTR(MP_QSTR_VBX943_SHUTTER_ROLLING),           MP_ROM_INT(OMV_CSI_VBX943_SHUTTER_ROLLING) },
    { MP_ROM_QSTR(MP_QSTR_VBX943_SHUTTER_ROLLING_HDR),       MP_ROM_INT(OMV_CSI_VBX943_SHUTTER_ROLLING_HDR) },
    { MP_ROM_QSTR(MP_QSTR_VBX943_SHUTTER_GLOBAL),            MP_ROM_INT(OMV_CSI_VBX943_SHUTTER_GLOBAL) },
    #endif // (OMV_VBX943_ENABLE == 1)
};
static MP_DEFINE_CONST_DICT(globals_dict, globals_dict_table);

const mp_obj_module_t csi_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_t) &globals_dict,
};

void py_csi_init0(void) {
    // Clear root pointers after a soft-reset, as the objects were freed with the heap.
    memset(MP_STATE_PORT(py_csi_obj), 0, sizeof(MP_STATE_PORT(py_csi_obj)));
}

MP_REGISTER_ROOT_POINTER(mp_obj_t py_csi_obj[OMV_CSI_MAX_DEVICES]);
MP_REGISTER_MODULE(MP_QSTR_csi, csi_module);
#endif // MICROPY_PY_CSI
