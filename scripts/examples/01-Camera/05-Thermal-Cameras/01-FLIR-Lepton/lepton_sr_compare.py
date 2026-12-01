# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the FLIR Lepton 3.5 with a thermal
# super-resolution model, which upscales the 160x120 temperatures 4x to
# 640x480, below the Lepton's frame.
#
# The model runs at 160x120 and predicts, for each of the 4x4 output pixels of
# a Lepton pixel, blend weights over the 3x3 neighboring pixels (convex
# upsampling). The output is a weighted average of the measured temperatures.
#
# The model was trained on the PBVS and Tau2-101 thermal datasets from CIDIS,
# ESPOL. The training code is at https://github.com/openmv/openmv-ml
#
# NOTE: This example requires the OpenMV N6, the model is only in its ROMFS.

import csi
import image
import time
from ml.apps import ThermalSR
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

# Initialize the Lepton (by its ID, as a color sensor may be attached too).
lepton = csi.CSI(cid=csi.LEPTON)
lepton.reset()
lepton.pixformat(csi.GRAYSCALE)
lepton.framesize(csi.QQVGA)
# Measurement mode: the frames are temperatures.
lepton.ioctl(csi.IOCTL_LEPTON_SET_MODE, True)

sr = ThermalSR(lepton)

clock = time.clock()

# The model's output, 0-255, and the Lepton's frame on top and the model's below.
out = image.Image(sr.out_w, sr.out_h, image.GRAYSCALE)
canvas = image.Image(sr.out_w, sr.out_h * 2, image.RGB565)

while True:
    clock.tick()

    # Reads the temperatures in Celsius.
    temps = sr.read()

    # Map the frame's range to 0-255 of the palette. The values are mapped before
    # upsampling, as there are fewer.
    lo, hi = np.min(temps), np.max(temps)
    mapped = (temps - lo) * (255 / max(hi - lo, 0.1))

    # Upsamples the mapped temperatures with the weights the model predicts from the
    # temperatures: each output pixel is a weighted average of the 3x3 neighboring pixels.
    sr.upsample(temps, mapped, out=out)

    scale = sr.out_w // sr.w
    canvas.draw_image(image.Image(mapped), 0, 0, x_scale=scale, y_scale=scale,
                      color_palette=image.PALETTE_IRONBOW, hint=image.BILINEAR | image.APPLY_COLOR_PALETTE_FIRST)
    canvas.draw_image(out, 0, sr.out_h, color_palette=image.PALETTE_IRONBOW)

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()

    print("%.1f fps, %.1f to %.1f C" % (clock.fps(), lo, hi))
