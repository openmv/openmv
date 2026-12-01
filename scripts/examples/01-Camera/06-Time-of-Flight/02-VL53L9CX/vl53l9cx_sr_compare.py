# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the VL53L9CX time-of-flight sensor from ST
# with a depth super-resolution model, which upscales the 54x42 depth map
# 4x to 216x168, below the sensor's depth map.
#
# The model runs at 54x42 and predicts, for each of the 4x4 output pixels of
# a zone, blend weights over the 3x3 neighboring zones (convex upsampling).
# The output is a weighted average of the measured depths.
#
# NOTE: This example requires the OpenMV N6, the model is only in its ROMFS.

import csi
import image
import time
from ml.apps import DepthSR
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

MIN_MM = 200  # Distance mapped to the start of the palette.
MAX_MM = 4000  # Distance mapped to the end of the palette.
DRAW_SCALE = 2  # The images are drawn this much larger.

# Initialize the sensor.
tof = csi.CSI(cid=csi.VL53L9CX)
tof.reset()
tof.framesize((54, 42))
# Read only the distance, which also raises the frame rate.
tof.ioctl(csi.IOCTL_TOF_SET_MODE, csi.TOF_MODE_PRECISION)
tof.ioctl(csi.IOCTL_TOF_SET_PLANES, csi.TOF_PLANE_DEPTH)

sr = DepthSR(tof)

clock = time.clock()

# The model's output, 0-255, and the sensor's depth map on top and the model's below.
out = image.Image(sr.out_w, sr.out_h, image.GRAYSCALE)
canvas = image.Image(sr.out_w * DRAW_SCALE, sr.out_h * DRAW_SCALE * 2, image.RGB565)

while True:
    clock.tick()

    # Reads the depth in mm, 0 where there's no return.
    depth = sr.read()

    # Map the range to 1-255 of the palette, near is low, and zones without a return
    # as far. The values are mapped before upsampling, as there are fewer.
    far = np.where(depth > 0, depth, MAX_MM)
    mapped = np.clip((far - MIN_MM) * (254 / (MAX_MM - MIN_MM)) + 1, 1, 255)

    # Upsamples the mapped depth with the weights the model predicts from the depth:
    # each output pixel is a weighted average of the 3x3 neighboring zones.
    sr.upsample(depth, mapped, out=out)

    zone_scale = (sr.out_w // sr.w) * DRAW_SCALE
    canvas.draw_image(image.Image(mapped), 0, 0, x_scale=zone_scale, y_scale=zone_scale,
                      color_palette=image.PALETTE_DEPTH)
    canvas.draw_image(out, 0, sr.out_h * DRAW_SCALE, x_scale=DRAW_SCALE, y_scale=DRAW_SCALE,
                      color_palette=image.PALETTE_DEPTH, hint=image.BILINEAR | image.APPLY_COLOR_PALETTE_FIRST)

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()

    print(clock.fps())
