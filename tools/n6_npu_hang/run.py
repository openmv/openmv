# Runs the N6 NPU hang reproducer (see gen.py). The control model runs; the reshape + conv1d
# model never returns from predict() (the NPU epoch never completes).
import time
from ml import Model


def fill(buf, shape, dtype):
    for i in range(0, len(buf), 61):
        buf[i] = i & 0x7F


for name in ("n6_hang_control", "n6_hang_reshape_conv1d"):
    m = Model("/rom/%s.tflite" % name)
    print("running", name, m.input_shape, "->", m.output_shape)
    t = time.ticks_us()
    m.predict([fill])
    print("  ok %.1f ms" % (time.ticks_diff(time.ticks_us(), t) / 1000))
print("no hang")
