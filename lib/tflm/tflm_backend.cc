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
 * TensorFlow Lite Micro ML backend.
 */
#if MICROPY_PY_ML_TFLM
#include <string.h>
#include <stdint.h>

#include "imlib_config.h"
#include "omv_common.h"

#include "tensorflow/lite/micro/micro_op_resolver.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/cortex_m_generic/debug_log_callback.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/schema/schema_generated.h"

#ifndef NDEBUG
void operator delete(void *) {

}

void operator delete(void *, unsigned int) {

}
#endif

extern "C" {
#include "py/runtime.h"
#include "py/obj.h"
#include "py/objlist.h"
#include "py/objtuple.h"
#include "py/binary.h"
#include "py/gc.h"
#include "py_ml.h"
#include "common/omv_profiler.h"

using namespace tflite;
#define TF_ARENA_EXTRA      (512)
#define TF_ARENA_ALIGN      (16)
typedef MicroMutableOpResolver<113> MicroOpsResolver;

#if OMV_TFLM_PROFILE
#include "common/omv_cycles.h"
#include "common/umalloc.h"

// Times each op of an inference with the cycle counter, and prints the time per op type after
// it (TFLM_PROFILE=1 builds, which link the TFLM library that calls the profiler per op).
class ml_backend_profiler : public MicroProfilerInterface {
public:
typedef struct {
    const char *tag;
    uint32_t count;
    uint32_t cycles;
} op_type_t;

op_type_t *types = nullptr;
uint32_t n_types = 0;
uint32_t max_types = 0;

ml_backend_profiler() {
    omv_cycles_init();
}

// The ops are merged by tag (op type) as they run, and every tag is the name of one of the
// model's operator codes, so there shouldn't be more entries than operator codes.
void Start(const Model *model) {
    n_types = 0;
    max_types = model->operator_codes()->size();
    types = (op_type_t *) uma_malloc(max_types * sizeof(op_type_t), 0);
}

void Stop() {
    uma_free(types);
    types = nullptr;
}

uint32_t BeginEvent(const char *tag) override {
    uint32_t i = 0;
    while (i < n_types && strcmp(types[i].tag, tag)) {
        i++;
    }
    if (i == n_types) {
        if (n_types == max_types) {
            mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("Too many op types"));
        }
        types[n_types++] = { tag, 0, 0 };
    }
    types[i].count++;
    // Subtract the start and add the end, so events with the same tag can nest.
    types[i].cycles -= omv_cycles_now();
    return i;
}

void EndEvent(uint32_t event) override {
    types[event].cycles += omv_cycles_now();
}

void Print(uint32_t total) {
    uint32_t ops = 0, count = 0;
    for (uint32_t i = 0; i < n_types; i++) {
        ops += types[i].cycles;
        count += types[i].count;
    }
    mp_printf(MP_PYTHON_PRINTER, "tflm profile: %lu us total, %lu us in %lu ops\n",
              omv_cycles_to_us(total), omv_cycles_to_us(ops), count);
    // Print the op types slowest first.
    for (uint32_t i = 0; i < n_types; i++) {
        uint32_t best = i;
        for (uint32_t j = i + 1; j < n_types; j++) {
            if (types[j].cycles > types[best].cycles) {
                best = j;
            }
        }
        op_type_t t = types[best];
        types[best] = types[i];
        types[i] = t;
        mp_printf(MP_PYTHON_PRINTER, "  %-24s %3lu x %8lu us %5lu.%lu%%\n", t.tag, t.count,
                  omv_cycles_to_us(t.cycles), (uint32_t) (t.cycles * 100ULL / (total ? total : 1)),
                  (uint32_t) (t.cycles * 1000ULL / (total ? total : 1) % 10));
    }
}

TF_LITE_REMOVE_VIRTUAL_DELETE
};
#endif

typedef struct ml_backend_state {
    uint8_t *arena;
    const Model *model;
    MicroOpsResolver *resolver;
    MicroInterpreter *interpreter;
    #if OMV_TFLM_PROFILE
    ml_backend_profiler *profiler;
    #endif
} ml_backend_state_t;

// Allow  ports that provide their own abort() to take precedence.
__attribute__((weak)) void abort(void) {
    while (1) {
        ;
    }
}

void ml_backend_log_handler(const char *s) {
    if (strcmp(s, "\r\n")) {
        mp_printf(MP_PYTHON_PRINTER, "tflm_backend: %s\n", s);
    }
}

static bool ml_backend_valid_dataype(TfLiteType type) {
    return (type == kTfLiteUInt8 ||
            type == kTfLiteInt8 ||
            type == kTfLiteUInt16 ||
            type == kTfLiteInt16 ||
            type == kTfLiteFloat32);
}

static char ml_backend_map_dtype(TfLiteType type) {
    if (type == kTfLiteUInt8) {
        return 'B';
    } else if (type == kTfLiteInt8) {
        return 'b';
    } else if (type == kTfLiteUInt16) {
        return 'H';
    } else if (type == kTfLiteInt16) {
        return 'h';
    } else {
        return 'f';
    }
}

static void ml_backend_init_ops_resolver(MicroOpsResolver *resolver) {
    // MICROPY_PY_ML_TFLM_SMALL excludes rarely used ops (comparisons, SelectV2 and
    // SquaredDifference) to save flash on boards with small flash.
    resolver->AddAbs();
    resolver->AddAdd();
    resolver->AddAddN();
    resolver->AddArgMax();
    resolver->AddArgMin();
    resolver->AddAssignVariable();
    resolver->AddAveragePool2D();
    resolver->AddBatchMatMul();
    resolver->AddBatchToSpaceNd();
    resolver->AddBroadcastArgs();
    resolver->AddBroadcastTo();
    resolver->AddCallOnce();
    resolver->AddCast();
    resolver->AddCeil();
    resolver->AddCircularBuffer();
    resolver->AddConcatenation();
    resolver->AddConv2D();
    resolver->AddCos();
    resolver->AddCumSum();
    resolver->AddDelay();
    resolver->AddDepthToSpace();
    resolver->AddDepthwiseConv2D();
    resolver->AddDequantize();
    //resolver->AddDetectionPostprocess();
    resolver->AddDiv();
    resolver->AddElu();
    resolver->AddEmbeddingLookup();
    resolver->AddEnergy();
    #if !MICROPY_PY_ML_TFLM_SMALL
    resolver->AddEqual();
    #endif
    #ifdef ETHOS_U
    resolver->AddEthosU();
    #endif
    resolver->AddExp();
    resolver->AddExpandDims();
    resolver->AddFftAutoScale();
    resolver->AddFill();
    resolver->AddFilterBank();
    resolver->AddFilterBankLog();
    resolver->AddFilterBankSpectralSubtraction();
    resolver->AddFilterBankSquareRoot();
    resolver->AddFloor();
    resolver->AddFloorDiv();
    resolver->AddFloorMod();
    resolver->AddFramer();
    resolver->AddFullyConnected();
    resolver->AddGather();
    resolver->AddGatherNd();
    #if !MICROPY_PY_ML_TFLM_SMALL
    resolver->AddGreater();
    resolver->AddGreaterEqual();
    #endif
    resolver->AddHardSwish();
    resolver->AddIf();
    resolver->AddIrfft();
    resolver->AddL2Normalization();
    resolver->AddL2Pool2D();
    resolver->AddLeakyRelu();
    #if !MICROPY_PY_ML_TFLM_SMALL
    resolver->AddLess();
    resolver->AddLessEqual();
    #endif
    resolver->AddLog();
    resolver->AddLogSoftmax();
    resolver->AddLogicalAnd();
    resolver->AddLogicalNot();
    resolver->AddLogicalOr();
    resolver->AddLogistic();
    resolver->AddMaxPool2D();
    resolver->AddMaximum();
    resolver->AddMean();
    resolver->AddMinimum();
    resolver->AddMirrorPad();
    resolver->AddMul();
    resolver->AddNeg();
    #if !MICROPY_PY_ML_TFLM_SMALL
    resolver->AddNotEqual();
    #endif
    resolver->AddOverlapAdd();
    resolver->AddPCAN();
    resolver->AddPack();
    resolver->AddPad();
    resolver->AddPadV2();
    resolver->AddPrelu();
    resolver->AddQuantize();
    resolver->AddReadVariable();
    resolver->AddReduceMax();
    resolver->AddRelu();
    resolver->AddRelu6();
    resolver->AddReshape();
    resolver->AddResizeBilinear();
    resolver->AddResizeNearestNeighbor();
    resolver->AddRfft();
    resolver->AddRound();
    resolver->AddRsqrt();
    #if !MICROPY_PY_ML_TFLM_SMALL
    resolver->AddSelectV2();
    #endif
    resolver->AddShape();
    resolver->AddSin();
    resolver->AddSlice();
    resolver->AddSoftmax();
    resolver->AddSpaceToBatchNd();
    resolver->AddSpaceToDepth();
    resolver->AddSplit();
    resolver->AddSplitV();
    resolver->AddSqrt();
    resolver->AddSquare();
    #if !MICROPY_PY_ML_TFLM_SMALL
    resolver->AddSquaredDifference();
    #endif
    resolver->AddSqueeze();
    resolver->AddStacker();
    resolver->AddStridedSlice();
    resolver->AddSub();
    resolver->AddSum();
    resolver->AddSvdf();
    resolver->AddTanh();
    resolver->AddTranspose();
    resolver->AddTransposeConv();
    resolver->AddUnidirectionalSequenceLSTM();
    resolver->AddUnpack();
    resolver->AddVarHandle();
    resolver->AddWhile();
    resolver->AddWindow();
    resolver->AddZerosLike();
}

static int ml_backend_init_model(py_ml_model_obj_t *model) {
    RegisterDebugLogCallback(ml_backend_log_handler);

    // Parse the model's data.
    const Model *tflite_model = GetModel(model->data);
    if (tflite_model->version() != TFLITE_SCHEMA_VERSION) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported model schema"));
    }

    // Initialize a temporary op resolver.
    MicroOpsResolver resolver;
    ml_backend_init_ops_resolver(&resolver);

    gc_info_t info;
    gc_info(&info);
    // Allocate a temporary interpreter to get the optimal arena size.
    size_t arena_size = info.max_free * MICROPY_BYTES_PER_GC_BLOCK;
    uint8_t *arena_memory = m_new(uint8_t, arena_size);
    MicroInterpreter interpreter(tflite_model, resolver, arena_memory, arena_size);
    if (interpreter.AllocateTensors() != kTfLiteOk) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Failed to allocate tensors"));
    }
    // Round up the optimal arena size to a multiple of the alignment.
    arena_size = OMV_ALIGN_TO(interpreter.arena_used_bytes(), TF_ARENA_ALIGN) + TF_ARENA_EXTRA;
    m_free(arena_memory);

    // Allocate the persistent model state and interpreter.
    ml_backend_state_t *state = m_new0(ml_backend_state_t, 1);
    state->model = GetModel(model->data);
    state->arena = m_new(uint8_t, arena_size);
    state->resolver = new(m_new0(MicroOpsResolver, 1)) MicroOpsResolver();
    ml_backend_init_ops_resolver(state->resolver);
    #if OMV_TFLM_PROFILE
    state->profiler = new(m_new0(ml_backend_profiler, 1)) ml_backend_profiler();
    state->interpreter = new(m_new0(MicroInterpreter, 1)) MicroInterpreter(state->model,
                                                                           *state->resolver,
                                                                           state->arena,
                                                                           arena_size,
                                                                           nullptr,
                                                                           state->profiler);
    #else
    state->interpreter = new(m_new0(MicroInterpreter, 1)) MicroInterpreter(state->model,
                                                                           *state->resolver,
                                                                           state->arena,
                                                                           arena_size);
    #endif
    if (state->interpreter->AllocateTensors() != kTfLiteOk) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Failed to allocate tensors"));
    }

    // Initialize the model's state.
    model->state = state;
    model->memory_addr = (uint32_t) state->arena;
    model->memory_size = arena_size;

    // Initialize the model's inputs.
    model->inputs_size = state->interpreter->inputs_size();
    model->input_shape = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->inputs_size, NULL));
    model->input_scale = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->inputs_size, NULL));
    model->input_zero_point = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->inputs_size, NULL));
    model->input_dtype = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->inputs_size, NULL));

    for (size_t i = 0; i < model->inputs_size; i++) {
        TfLiteTensor *input = state->interpreter->input(i);

        // Check input data type.
        if (!ml_backend_valid_dataype(input->type)) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported input data type %d"), input->type);
        }

        mp_obj_tuple_t *o = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(input->dims->size, NULL));
        for (int j = 0; j < input->dims->size; j++) {
            o->items[j] = mp_obj_new_int(input->dims->data[j]);
        }

        float input_scale = input->params.scale;
        model->input_shape->items[i] = MP_OBJ_FROM_PTR(o);
        model->input_scale->items[i] = mp_obj_new_float((input_scale == 0.0f) ? 1.0f : input_scale);
        model->input_zero_point->items[i] = mp_obj_new_int(input->params.zero_point);
        model->input_dtype->items[i] = mp_obj_new_int(ml_backend_map_dtype(input->type));
    }

    // Initialize the model's outputs.
    model->outputs_size = state->interpreter->outputs_size();
    model->output_shape = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->outputs_size, NULL));
    model->output_scale = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->outputs_size, NULL));
    model->output_zero_point = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->outputs_size, NULL));
    model->output_dtype = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(model->outputs_size, NULL));

    for (size_t i = 0; i < model->outputs_size; i++) {
        TfLiteTensor *output = state->interpreter->output(i);

        // Check output data type.
        if (!ml_backend_valid_dataype(output->type)) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Unsupported output data type %d"), output->type);
        }

        mp_obj_tuple_t *o = (mp_obj_tuple_t *) MP_OBJ_TO_PTR(mp_obj_new_tuple(output->dims->size, NULL));
        for (int j = 0; j < output->dims->size; j++) {
            o->items[j] = mp_obj_new_int(output->dims->data[j]);
        }

        float output_scale = output->params.scale;
        model->output_shape->items[i] = MP_OBJ_FROM_PTR(o);
        model->output_scale->items[i] = mp_obj_new_float((output_scale == 0.0f) ? 1.0f : output_scale);
        model->output_zero_point->items[i] = mp_obj_new_int(output->params.zero_point);
        model->output_dtype->items[i] = mp_obj_new_int(ml_backend_map_dtype(output->type));
    }

    return 0;
}

static void ml_backend_deinit_model(py_ml_model_obj_t *model) {
}

static int ml_backend_run_inference(py_ml_model_obj_t *model) {
    OMV_PROFILER_ENTER(ml_backend_run_inference);

    RegisterDebugLogCallback(ml_backend_log_handler);
    ml_backend_state_t *state = (ml_backend_state_t *) model->state;

    #if OMV_TFLM_PROFILE
    state->profiler->Start(state->model);
    uint32_t t = omv_cycles_now();
    #endif

    if (state->interpreter->Invoke() != kTfLiteOk) {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Invoke failed"));
    }

    #if OMV_TFLM_PROFILE
    state->profiler->Print(omv_cycles_now() - t);
    state->profiler->Stop();
    #endif

    OMV_PROFILER_EXIT(ml_backend_run_inference);
    return 0;
}

static void *ml_backend_get_input(py_ml_model_obj_t *model, size_t index) {
    ml_backend_state_t *state = (ml_backend_state_t *) model->state;
    if (index < state->interpreter->inputs_size()) {
        return state->interpreter->input(index)->data.data;
    }
    mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Invalid input tensor index"));
}

static void *ml_backend_get_output(py_ml_model_obj_t *model, size_t index) {
    ml_backend_state_t *state = (ml_backend_state_t *) model->state;
    if (index < state->interpreter->outputs_size()) {
        return state->interpreter->output(index)->data.data;
    }
    mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Invalid output tensor index"));
}

static bool ml_backend_probe(const uint8_t *data, size_t size) {
    // TFLite flatbuffers carry the "TFL3" identifier at offset 4.
    return size >= 8 && ModelBufferHasIdentifier(data);
}

const ml_backend_t ml_backend_tflm = {
    "tflm",
    ml_backend_probe,
    ml_backend_init_model,
    ml_backend_deinit_model,
    ml_backend_run_inference,
    ml_backend_get_input,
    ml_backend_get_output,
};
} // extern "C"
#endif // MICROPY_PY_ML_TFLM

