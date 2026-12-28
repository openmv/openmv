/*
 * Copyright (C) 2024 OpenMV, LLC.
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
 * Python Machine Learning Module.
 */
#include <stdio.h>
#include <string.h>
#include "py/runtime.h"
#include "py/obj.h"
#include "py/objlist.h"
#include "py/objtuple.h"
#include "py/binary.h"

#if MICROPY_VFS
#include "py/stream.h"
#include "extmod/vfs.h"
#endif

#include "py_helper.h"
#include "imlib_config.h"

#if MICROPY_PY_ML
#include "py_image.h"
#include "file_utils.h"
#include "py_ml.h"
#include "ulab/code/ndarray.h"

#define IMLIB_ML_MODEL_ALIGN    (OMV_CACHE_LINE_SIZE)

// Backends compiled into the firmware, probed in order.
static const ml_backend_t *const py_ml_backends[] = {
    #if MICROPY_PY_ML_TFLM
    &ml_backend_tflm,
    #endif
    #if MICROPY_PY_ML_STAI
    &ml_backend_stai,
    #endif
    #if MICROPY_PY_ML_TORCH
    &ml_backend_torch,
    #endif
};

static size_t py_ml_tuple_sum(mp_obj_tuple_t *o) {
    if (o->len < 1) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unexpected tensor shape"));
    }

    size_t size = mp_obj_get_int(o->items[0]);
    for (size_t i = 1; i < o->len; i++) {
        size *= mp_obj_get_int(o->items[i]);
    }
    return size;
}

static size_t py_ml_dtype_size(char dtype) {
    switch (dtype) {
        case 'q':
            return 8;
        case 'f':
        case 'i':
            return 4;
        case 'H':
        case 'h':
            return 2;
        default:
            return 1;
    }
}

static void py_ml_process_input(py_ml_model_obj_t *model, mp_obj_t arg) {
    mp_obj_list_t *input_list = MP_OBJ_TO_PTR(arg);

    if (input_list->len != model->inputs_size) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Expected %d inputs, got %d"),
                          (int) model->inputs_size, (int) input_list->len);
    }

    for (size_t i = 0; i < model->inputs_size; i++) {
        void *input_buffer = model->backend->get_input(model, i);
        size_t input_size = py_ml_tuple_sum(MP_OBJ_TO_PTR(model->input_shape->items[i]));
        mp_obj_tuple_t *input_shape = MP_OBJ_TO_PTR(model->input_shape->items[i]);
        float input_scale = 1.0f / mp_obj_get_float_to_f(model->input_scale->items[i]);
        int input_zero_point = mp_obj_get_int(model->input_zero_point->items[i]);
        int input_dtype = mp_obj_get_int(model->input_dtype->items[i]);
        mp_obj_t input_arg = input_list->items[i];

        if (mp_obj_is_callable(input_arg)) {
            // Input is a callable. Call the object and pass the tensor buffer and dtype.
            mp_obj_t fargs[3] = {
                mp_obj_new_bytearray_by_ref(input_size * py_ml_dtype_size(input_dtype), input_buffer),
                MP_OBJ_FROM_PTR(input_shape),
                mp_obj_new_int(input_dtype)
            };
            mp_call_function_n_kw(input_arg, 3, 0, fargs);
        } else if (MP_OBJ_IS_TYPE(input_arg, &ulab_ndarray_type)) {
            // Input is an ndarry. The input is converted and copied to the tensor buffer.
            ndarray_obj_t *input_array = MP_OBJ_TO_PTR(input_arg);

            if (input_array->ndim != input_shape->len) {
                mp_raise_msg(&mp_type_ValueError,
                             MP_ERROR_TEXT("Input shape does not match the model input shape"));
            }

            for (size_t i = 0; i < input_array->ndim; i++) {
                size_t ulab_offset = ULAB_MAX_DIMS - input_array->ndim;
                if (input_array->shape[ulab_offset + i] != mp_obj_get_int(input_shape->items[i])) {
                    mp_raise_msg(&mp_type_ValueError,
                                 MP_ERROR_TEXT("Input shape does not match the model input shape"));
                }
            }

            if (input_dtype == 'f') {
                float *model_input_float = (float *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_float[i] = value;
                }
            } else if (input_dtype == 'b') {
                int8_t *model_input_8 = (int8_t *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_8[i] = (int8_t) ((value * input_scale) + input_zero_point);
                }
            } else if (input_dtype == 'B') {
                uint8_t *model_input_8 = (uint8_t *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_8[i] = (uint8_t) ((value * input_scale) + input_zero_point);
                }
            } else if (input_dtype == 'h') {
                int16_t *model_input_16 = (int16_t *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_16[i] = (int16_t) ((value * input_scale) + input_zero_point);
                }
            } else if (input_dtype == 'H') {
                uint16_t *model_input_16 = (uint16_t *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_16[i] = (uint16_t) ((value * input_scale) + input_zero_point);
                }
            } else if (input_dtype == 'i') {
                int32_t *model_input_32 = (int32_t *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_32[i] = (int32_t) ((value * input_scale) + input_zero_point);
                }
            } else if (input_dtype == 'q') {
                int64_t *model_input_64 = (int64_t *) input_buffer;
                for (size_t i = 0; i < input_array->len; i++) {
                    float value = ndarray_get_float_index(input_array->array, input_array->dtype, i);
                    model_input_64[i] = (int64_t) ((value * input_scale) + input_zero_point);
                }
            } else {
                mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported input tensor data type"));
            }
        } else {
            mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported input type"));
        }
    }
}

static mp_obj_t py_ml_process_output(py_ml_model_obj_t *model, bool deep_copy) {
    mp_obj_list_t *output_list = MP_OBJ_TO_PTR(mp_obj_new_list(model->outputs_size, NULL));
    for (size_t i = 0; i < model->outputs_size; i++) {
        void *model_output = model->backend->get_output(model, i);
        size_t size = py_ml_tuple_sum(MP_OBJ_TO_PTR(model->output_shape->items[i]));
        mp_obj_tuple_t *output_shape = MP_OBJ_TO_PTR(model->output_shape->items[i]);
        float output_scale = mp_obj_get_float_to_f(model->output_scale->items[i]);
        int output_zero_point = mp_obj_get_int(model->output_zero_point->items[i]);
        int output_dtype = mp_obj_get_int(model->output_dtype->items[i]);

        // Outputs of data types the backend can't map are returned as None.
        if (output_dtype == 0) {
            output_list->items[i] = mp_const_none;
            continue;
        }

        size_t shape[ULAB_MAX_DIMS] = {};

        if (ULAB_MAX_DIMS < output_shape->len) {
            mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Output shape has too many dimensions"));
        }

        for (size_t j = 0; j < output_shape->len; j++) {
            size_t ulab_offset = ULAB_MAX_DIMS - output_shape->len;
            shape[ulab_offset + j] = mp_obj_get_int(output_shape->items[j]);
        }

        ndarray_obj_t *ndarray;

        // ulab has no 32-bit or 64-bit integer or bool arrays, so these outputs are
        // always converted to float.
        bool ulab_dtype = strchr("bBhHf", output_dtype) != NULL;

        if (deep_copy || !ulab_dtype) {
            ndarray = ndarray_new_dense_ndarray(output_shape->len, shape, NDARRAY_FLOAT);

            if (output_dtype == 'f') {
                memcpy(ndarray->array, model_output, size * sizeof(float));
            } else if (output_dtype == 'b') {
                for (size_t j = 0; j < size; j++) {
                    float v = (((int8_t *) model_output)[j] - output_zero_point);
                    ((float *) ndarray->array)[j] = v * output_scale;
                }
            } else if (output_dtype == 'B') {
                for (size_t j = 0; j < size; j++) {
                    float v = (((uint8_t *) model_output)[j] - output_zero_point);
                    ((float *) ndarray->array)[j] = v * output_scale;
                }
            } else if (output_dtype == 'h') {
                for (size_t j = 0; j < size; j++) {
                    float v = (((int16_t *) model_output)[j] - output_zero_point);
                    ((float *) ndarray->array)[j] = v * output_scale;
                }
            } else if (output_dtype == 'H') {
                for (size_t j = 0; j < size; j++) {
                    float v = (((uint16_t *) model_output)[j] - output_zero_point);
                    ((float *) ndarray->array)[j] = v * output_scale;
                }
            } else if (output_dtype == 'i') {
                for (size_t j = 0; j < size; j++) {
                    float v = (((int32_t *) model_output)[j] - output_zero_point);
                    ((float *) ndarray->array)[j] = v * output_scale;
                }
            } else if (output_dtype == 'q') {
                for (size_t j = 0; j < size; j++) {
                    float v = (((int64_t *) model_output)[j] - output_zero_point);
                    ((float *) ndarray->array)[j] = v * output_scale;
                }
            } else if (output_dtype == '?') {
                for (size_t j = 0; j < size; j++) {
                    ((float *) ndarray->array)[j] = ((uint8_t *) model_output)[j] ? 1.0f : 0.0f;
                }
            }
        } else {
            ndarray = ndarray_new_ndarray(output_shape->len, shape, NULL, output_dtype, model_output);
        }

        output_list->items[i] = MP_OBJ_FROM_PTR(ndarray);
    }

    return MP_OBJ_FROM_PTR(output_list);
}

// TF Model Object.
static const mp_obj_type_t py_ml_model_type;

mp_obj_t py_ml_layout_obj(const char *layout) {
    if (layout == NULL) {
        return mp_const_none;
    }
    return MP_OBJ_NEW_QSTR(strcmp(layout, "NCHW") == 0 ? MP_QSTR_NCHW : MP_QSTR_NHWC);
}

static mp_obj_t py_ml_dtype_char_tuple(const mp_obj_tuple_t *dtype) {
    mp_obj_tuple_t *r = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(dtype->len, NULL));
    for (size_t i = 0; i < dtype->len; i++) {
        char d = mp_obj_get_int(dtype->items[i]);
        r->items[i] = d ? mp_obj_new_str(&d, 1) : mp_const_none;
    }
    return r;
}

static void py_ml_model_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    py_ml_model_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "{ model_size: %d, model_addr: 0x%x, ram_size: %d, ram_addr: 0x%x",
              self->size, (uint32_t) self->data, self->memory_size, self->memory_addr);
    mp_printf(print, ", input_shape: ");
    mp_obj_print_helper(print, self->input_shape, kind);
    mp_printf(print, ", input_scale: ");
    mp_obj_print_helper(print, self->input_scale, kind);
    mp_printf(print, ", input_zero_point: ");
    mp_obj_print_helper(print, self->input_zero_point, kind);
    mp_printf(print, ", input_dtype: ");
    mp_obj_print_helper(print, py_ml_dtype_char_tuple(self->input_dtype), kind);
    mp_printf(print, ", input_layout: ");
    mp_obj_print_helper(print, self->input_layout, kind);
    mp_printf(print, ", output_shape: ");
    mp_obj_print_helper(print, self->output_shape, kind);
    mp_printf(print, ", output_scale: ");
    mp_obj_print_helper(print, self->output_scale, kind);
    mp_printf(print, ", output_zero_point: ");
    mp_obj_print_helper(print, self->output_zero_point, kind);
    mp_printf(print, ", output_dtype: ");
    mp_obj_print_helper(print, py_ml_dtype_char_tuple(self->output_dtype), kind);
    mp_printf(print, " }");
}

static mp_obj_t py_ml_model_predict(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_callback };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_callback, MP_ARG_OBJ | MP_ARG_KW_ONLY, {.u_rom_obj = MP_ROM_NONE} },
    };

    // Parse args.
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 2, pos_args + 2, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    py_ml_model_obj_t *model = MP_OBJ_TO_PTR(pos_args[0]);

    if (!MP_OBJ_IS_TYPE(pos_args[1], &mp_type_list)) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported input type. Expected a list"));
    }

    bool callback = args[ARG_callback].u_obj != mp_const_none;
    bool postprocess = model->postprocess != mp_const_none || callback;

    // Hold the transient pool, if any, from writing the inputs until the outputs have been used,
    // as it can be the NPU's RAM. If an exception skips the release, the next acquire re-uses it.
    uma_transient_acquire();
    py_ml_process_input(model, pos_args[1]);
    model->backend->run_inference(model);

    mp_obj_t output = py_ml_process_output(model, !postprocess);

    if (postprocess) {
        // Pass model, inputs, outputs to the post-processing callback.
        mp_obj_t fargs[3] = { MP_OBJ_FROM_PTR(model), pos_args[1], output };
        output = mp_call_function_n_kw(callback ? args[ARG_callback].u_obj : model->postprocess, 3, 0, fargs);
    }

    uma_transient_release();
    return output;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_ml_model_predict_obj, 2, py_ml_model_predict);

static void py_ml_model_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    py_ml_model_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (dest[0] == MP_OBJ_NULL) {
        // Load attribute.
        switch (attr) {
            case MP_QSTR_len:
                dest[0] = mp_obj_new_int(self->size);
                break;
            case MP_QSTR_ram:
                dest[0] = mp_obj_new_int(self->memory_size);
                break;
            case MP_QSTR_input_shape:
                dest[0] = MP_OBJ_FROM_PTR(self->input_shape);
                break;
            case MP_QSTR_input_dtype:
                dest[0] = py_ml_dtype_char_tuple(self->input_dtype);
                break;
            case MP_QSTR_input_layout:
                dest[0] = MP_OBJ_FROM_PTR(self->input_layout);
                break;
            case MP_QSTR_input_scale:
                dest[0] = MP_OBJ_FROM_PTR(self->input_scale);
                break;
            case MP_QSTR_input_zero_point:
                dest[0] = MP_OBJ_FROM_PTR(self->input_zero_point);
                break;
            case MP_QSTR_output_shape:
                dest[0] = MP_OBJ_FROM_PTR(self->output_shape);
                break;
            case MP_QSTR_output_dtype:
                dest[0] = py_ml_dtype_char_tuple(self->output_dtype);
                break;
            case MP_QSTR_output_scale:
                dest[0] = MP_OBJ_FROM_PTR(self->output_scale);
                break;
            case MP_QSTR_output_zero_point:
                dest[0] = MP_OBJ_FROM_PTR(self->output_zero_point);
                break;
            case MP_QSTR_postprocess:
                dest[0] = self->postprocess;
                break;
            default:
                // Continue lookup in locals_dict.
                dest[1] = MP_OBJ_SENTINEL;
                break;
        }
    }
}

mp_obj_t py_ml_model_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    enum { ARG_path, ARG_postprocess };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_path, MP_ARG_REQUIRED | MP_ARG_OBJ },
        { MP_QSTR_postprocess, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE} },
    };

    // Parse args.
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    //const char *path = mp_obj_str_get_str(args[ARG_path].u_obj);
    py_ml_model_obj_t *model = mp_obj_malloc_with_finaliser(py_ml_model_obj_t, &py_ml_model_type);
    model->postprocess = args[ARG_postprocess].u_obj;
    // Set by the backend, but the finaliser can run before that on failure.
    model->state = NULL;
    model->backend = NULL;

    #if MICROPY_VFS
    mp_obj_t file_args[2] = {
        args[ARG_path].u_obj,
        MP_OBJ_NEW_QSTR(MP_QSTR_rb),
    };

    mp_buffer_info_t bufinfo;
    mp_obj_t file = mp_vfs_open(MP_ARRAY_SIZE(file_args), file_args, (mp_map_t *) &mp_const_empty_map);

    if (mp_get_buffer(file, &bufinfo, MP_BUFFER_READ)) {
        // Memory-mapped image, never written through the CPU's caches.
        model->size = bufinfo.len;
        model->data = bufinfo.buf;
        model->_raw = NULL;
        model->managed = true;
        model->mmapped = true;
    } else {
        int error;
        model->mmapped = false;
        // Get file size
        mp_off_t res = mp_stream_seek(file, 0, MP_SEEK_END, &error);
        if (res == (mp_off_t) -1) {
            mp_raise_OSError(error);
        }
        if (mp_stream_seek(file, 0, MP_SEEK_SET, &error) == (mp_off_t) -1) {
            mp_raise_OSError(error);
        }

        model->size = res;
        // Align size and memory and keep a reference to the GC block.
        size_t size = OMV_ALIGN_TO(model->size, IMLIB_ML_MODEL_ALIGN);
        // Try allocating model using GC memory (typically fast SRAM).
        model->_raw = m_malloc_maybe(size + IMLIB_ML_MODEL_ALIGN - 1);

        if (model->_raw) {
            model->managed = true;
            model->data = (void *) OMV_ALIGN_TO(model->_raw, IMLIB_ML_MODEL_ALIGN);
        } else {
            // Try allocating model using UMA (raises on OOM).
            model->_raw = NULL;
            model->managed = false;
            model->data = uma_malign(model->size, IMLIB_ML_MODEL_ALIGN, UMA_FAST | UMA_PERSIST);
        }

        // Read file data.
        mp_stream_read_exactly(file, model->data, model->size, &error);
        if (error != 0) {
            mp_raise_OSError(error);
        }
    }
    mp_stream_close(file);
    #else
    mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("File I/O is not supported"));
    #endif

    // Select the first backend that accepts the model.
    for (size_t i = 0; i < MP_ARRAY_SIZE(py_ml_backends); i++) {
        if (py_ml_backends[i]->probe(model->data, model->size)) {
            model->backend = py_ml_backends[i];
            break;
        }
    }

    if (model->backend == NULL) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported model format"));
    }

    // Free the backend's memory right away if initialization fails, instead of when
    // the model is collected.
    model->input_layout = NULL;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        model->backend->init_model(model);
        nlr_pop();
    } else {
        model->backend->deinit_model(model);
        model->backend = NULL;
        nlr_jump(nlr.ret_val);
    }

    // Backends that don't set the input layout use NHWC for 4D inputs.
    if (model->input_layout == NULL) {
        model->input_layout = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->inputs_size, NULL));
        for (size_t i = 0; i < model->inputs_size; i++) {
            mp_obj_tuple_t *shape = MP_OBJ_TO_PTR(model->input_shape->items[i]);
            model->input_layout->items[i] = py_ml_layout_obj((shape->len == 4) ? "NHWC" : NULL);
        }
    }
    return MP_OBJ_FROM_PTR(model);
}

static mp_obj_t py_ml_model_deinit(mp_obj_t self_in) {
    py_ml_model_obj_t *model = MP_OBJ_TO_PTR(self_in);
    if (model->backend) {
        model->backend->deinit_model(model);
    }
    if (!model->managed) {
        uma_free(model->data);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_ml_model_deinit_obj, py_ml_model_deinit);

static const mp_rom_map_elem_t py_ml_model_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___del__),             MP_ROM_PTR(&py_ml_model_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR_predict),             MP_ROM_PTR(&py_ml_model_predict_obj) },
};

static MP_DEFINE_CONST_DICT(py_ml_model_locals_dict, py_ml_model_locals_dict_table);

static MP_DEFINE_CONST_OBJ_TYPE(
    py_ml_model_type,
    MP_QSTR_ml_model,
    MP_TYPE_FLAG_NONE,
    attr, py_ml_model_attr,
    print, py_ml_model_print,
    make_new, py_ml_model_make_new,
    locals_dict, &py_ml_model_locals_dict
    );

extern const mp_obj_type_t py_ml_nms_type;
#if MICROPY_PY_ML_OPS
extern const mp_obj_fun_builtin_var_t py_ml_convex_upsample_obj;
extern const mp_obj_fun_builtin_fixed_t py_ml_depth_to_space_obj;
extern const mp_obj_fun_builtin_fixed_t py_ml_grid_sample_obj;
extern const mp_obj_type_t py_ml_logmel_type;
#endif

static const mp_rom_map_elem_t py_ml_globals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),            MP_OBJ_NEW_QSTR(MP_QSTR_ml) },
    { MP_ROM_QSTR(MP_QSTR_Model),               MP_ROM_PTR(&py_ml_model_type) },
    { MP_ROM_QSTR(MP_QSTR_NMS),                 MP_ROM_PTR(&py_ml_nms_type) },
    #if MICROPY_PY_ML_OPS
    { MP_ROM_QSTR(MP_QSTR_convex_upsample),     MP_ROM_PTR(&py_ml_convex_upsample_obj) },
    { MP_ROM_QSTR(MP_QSTR_depth_to_space),      MP_ROM_PTR(&py_ml_depth_to_space_obj) },
    { MP_ROM_QSTR(MP_QSTR_grid_sample),         MP_ROM_PTR(&py_ml_grid_sample_obj) },
    { MP_ROM_QSTR(MP_QSTR_LogMel),              MP_ROM_PTR(&py_ml_logmel_type) },
    #endif
};

static MP_DEFINE_CONST_DICT(py_ml_globals_dict, py_ml_globals_dict_table);

const mp_obj_module_t ml_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_t) &py_ml_globals_dict
};

// Alias for backwards compatibility
MP_REGISTER_EXTENSIBLE_MODULE(MP_QSTR_tf, ml_module);
MP_REGISTER_EXTENSIBLE_MODULE(MP_QSTR_ml, ml_module);
#endif // MICROPY_PY_ML
