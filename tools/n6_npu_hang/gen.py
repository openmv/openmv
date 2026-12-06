# Generates the N6 NPU hang reproducer models (full-INT8 TFLite):
#
# - n6_hang_reshape_conv1d.tflite: ECA-style channel attention as written in TensorFlow:
#   MEAN over H, W -> RESHAPE [1,1,1,C] to [1,1,C,1] -> CONV_2D 1x3 ("same", 1 filter).
#   ST Edge AI compiles it with no errors and no software epochs; on the N6 the NPU never
#   finishes (LL_ATON_RT_RunEpochBlock keeps returning WFE).
# - n6_hang_control.tflite: the same function without the reshape: MEAN -> CONV_2D 1x1 with a
#   banded C x C kernel (W[ci, co] = k[ci - co + 1]). This one runs.
#
#   python gen.py <output dir>
import os
import sys

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "2")
import numpy as np
import tensorflow as tf

H, W, C = 10, 13, 256
rng = np.random.default_rng(0)
k = rng.normal(0, 1, (1, 3, 1, 1)).astype(np.float32)
b = np.float32(-0.35)
band = np.zeros((1, 1, C, C), np.float32)
for co in range(C):
    for j in range(3):
        ci = co + j - 1
        if 0 <= ci < C:
            band[0, 0, ci, co] = k[0, j, 0, 0]


@tf.function(input_signature=[tf.TensorSpec([1, H, W, C], tf.float32)])
def reshape_conv1d(x):
    m = tf.reduce_mean(x, axis=[1, 2], keepdims=True)
    m = tf.reshape(m, [1, 1, C, 1])
    return tf.nn.conv2d(m, k, 1, "SAME") + b


@tf.function(input_signature=[tf.TensorSpec([1, H, W, C], tf.float32)])
def control(x):
    m = tf.reduce_mean(x, axis=[1, 2], keepdims=True)
    return tf.nn.conv2d(m, band, 1, "VALID") + b


def convert(fn):
    conv = tf.lite.TFLiteConverter.from_concrete_functions([fn.get_concrete_function()], fn)
    conv.optimizations = [tf.lite.Optimize.DEFAULT]
    conv.representative_dataset = lambda: ([rng.uniform(0, 4, (1, H, W, C)).astype(np.float32)] for _ in range(64))
    conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    conv.inference_input_type = tf.int8
    conv.inference_output_type = tf.int8
    return conv.convert()


out = sys.argv[1]
for name, fn in (("n6_hang_reshape_conv1d", reshape_conv1d), ("n6_hang_control", control)):
    raw = convert(fn)
    path = os.path.join(out, name + ".tflite")
    open(path, "wb").write(raw)
    it = tf.lite.Interpreter(model_content=raw)
    print(path, len(raw), "bytes, ops", sorted({d["op_name"] for d in it._get_ops_details()}))
