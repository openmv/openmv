# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the TMF8829 time-of-flight sensor from
# ams-OSRAM with a depth super-resolution model, which fills small holes
# and upscales the 48x32 depth map 4x to 192x128.
#
# The model runs at 48x32 and predicts, for each of the 4x4 output pixels of
# a zone, blend weights over the 3x3 neighboring zones (convex upsampling),
# a target mask, and a low resolution depth to fill the holes. The output is
# a weighted average of the measured depths, computed in float.

import csi
import image
import ml
import time
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

MIN_MM = 100  # Distance mapped to the start of the palette.
MAX_MM = 1500  # Distance mapped to the end of the palette.

# The model's input normalization and output scales.
INPUT_MM = 6000
BASE_MM = 1000
LOGIT_SCALE = 2
SCALE = 4
ZH, ZW = 32, 48

# Initialize the sensor.
csi0 = csi.CSI(cid=csi.TMF8829)
csi0.reset(hard=False)  # no hardware reset - just boot the TMF8829
csi0.framesize((ZW, ZH))

# The model only uses the distance, and was trained for the range mode.
csi0.ioctl(csi.IOCTL_TOF_SET_MODE, csi.TOF_MODE_RANGE)
csi0.ioctl(csi.IOCTL_TOF_SET_PLANES, csi.TOF_PLANE_DEPTH)

model = ml.Model("/rom/tmf8829_sr.tflite")
print(model)

# Distance in mm of each zone, 0 without a target.
planes = np.zeros((ZH, ZW, 1), dtype=np.float)
# Model input: depth / INPUT_MM (0 without a target) and the valid zone mask.
x = np.zeros((1, ZH, ZW, 2), dtype=np.float)

clock = time.clock()

canvas = image.Image(320, 240, image.RGB565)


while True:
    clock.tick()

    csi0.ioctl(csi.IOCTL_TOF_READ_PLANES, planes)

    depth = planes[:, :, 0]
    valid = np.where(depth > 0, 1.0, 0.0)
    x[0, :, :, 0] = depth / INPUT_MM
    x[0, :, :, 1] = valid

    outputs = model.predict([x])

    # The outputs have 1 (base), 16 (mask) and 144 (weights) channels.
    base, mask, weights = sorted(outputs, key=lambda o: o.shape[-1])

    # Measured depths, and the model's depth for the zones without a target.
    src = np.where(valid > 0, depth, base[0, :, :, 0] * BASE_MM)

    # Each output pixel is a weighted average of the 3x3 neighboring zones.
    depth_out = ml.convex_upsample(src, weights[0], SCALE, scale=LOGIT_SCALE, offset=3.0)

    mask_out = ml.depth_to_space(mask[0], SCALE)

    # Map the range to 1-255 of the palette, near is low, no target is 0.
    scaled = np.clip((depth_out - MIN_MM) * (254 / (MAX_MM - MIN_MM)) + 1, 1, 255)
    img = image.Image(np.where(mask_out > 3.0, scaled, 0.0))

    canvas.draw_image(img, 0, 0,
                      x_scale=canvas.width() / img.width(),
                      y_scale=canvas.height() / img.height(),
                      color_palette=image.PALETTE_DEPTH,
                      hint=image.BILINEAR)

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()

    print(clock.fps())
