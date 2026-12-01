# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the VL53L9CX time-of-flight sensor from ST
# with a depth super-resolution model, overlaid on a color sensor.
#
# The model runs at 54x42 and predicts, for each of the 4x4 output pixels of
# a zone, blend weights over the 3x3 neighboring zones (convex upsampling).
# The output is a weighted average of the measured depths.
#
# The color image is aligned to the depth with the sensor's lens and the
# board's calibration file (/rom/vl53l9cx_calib.json). To use your own, pass
# its path to DepthSR(..., calibration="/vl53l9cx_calib.json").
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
ALPHA = 128  # Opacity of the depth overlay, 0 to 255.

# Setup the color camera sensor.
csi0 = csi.CSI(stream=False)  # the overlay is streamed instead
csi0.reset(hard=True)  # force hardware reset.
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)

tof = csi.CSI(cid=csi.VL53L9CX)
tof.reset(hard=False)  # no hardware reset - just configure the VL53L9CX
tof.framesize((54, 42))
# Read only the distance, which also raises the frame rate.
tof.ioctl(csi.IOCTL_TOF_SET_MODE, csi.TOF_MODE_PRECISION)
tof.ioctl(csi.IOCTL_TOF_SET_PLANES, csi.TOF_PLANE_DEPTH)

sr = DepthSR(tof, color=csi0)

clock = time.clock()

# The model's output, 0-255, and the overlay, twice the size.
out = image.Image(sr.out_w, sr.out_h, image.GRAYSCALE)
canvas = image.Image(sr.out_w * 2, sr.out_h * 2, image.RGB565)

while True:
    clock.tick()

    img = csi0.snapshot()
    # Reads the depth in mm, 0 where there's no return.
    depth = sr.read()

    # Map the range to 1-255 of the palette, near is low, and zones without a return
    # as far. The values are mapped before upsampling, as there are fewer.
    far = np.where(depth > 0, depth, MAX_MM)
    mapped = np.clip((far - MIN_MM) * (254 / (MAX_MM - MIN_MM)) + 1, 1, 255)

    # Upsamples the mapped depth with the weights the model predicts from the depth:
    # each output pixel is a weighted average of the 3x3 neighboring zones.
    sr.upsample(depth, mapped, out=out)

    # The color image aligned to the depth, near objects are shifted between the sensors.
    color = sr.align(depth, img)

    # Overlay the depth on the aligned color image.
    canvas.draw_image(image.Image(color * 255), 0, 0, x_scale=2, y_scale=2, hint=image.BILINEAR)
    canvas.draw_image(out, 0, 0, x_scale=2, y_scale=2, alpha=ALPHA,
                      color_palette=image.PALETTE_DEPTH, hint=image.BILINEAR | image.APPLY_COLOR_PALETTE_FIRST)

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()

    print(clock.fps())
