# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the TMF8829 time-of-flight sensor from
# ams-OSRAM to stream a depth map, upscaled to QVGA.

import csi
import image
import time

# Initialize the sensor.
csi0 = csi.CSI(cid=csi.TMF8829)
csi0.reset(hard=False)  # no hardware reset - just boot the TMF8829
# The frame size selects the resolution: (48, 32), (32, 32), (16, 16) and (8, 8).
csi0.framesize((48, 32))

# Distances from 100 to 1500 mm are mapped to the palette (the default is 0 to 4000).
csi0.ioctl(csi.IOCTL_TOF_SET_RANGE, 100, 1500)

# The range mode (the default) sees as far as 5.7 m (11 m at 8x8), the precision
# mode is more accurate, but only sees as far as 1.4 m (5.7 m at 8x8).
# csi0.ioctl(csi.IOCTL_TOF_SET_MODE, csi.TOF_MODE_PRECISION)

# Iterations (x1024) per measurement, more raise the SNR and range, but lower
# the frame rate. The default is 586 (~600k), the minimum is 4.
# csi0.ioctl(csi.IOCTL_TMF8829_SET_ITERATIONS, 1200)

clock = time.clock()

canvas = image.Image(320, 240, image.RGB565)

while True:
    clock.tick()

    img = csi0.snapshot()
    canvas.draw_image(img, 0, 0,
                      x_scale=canvas.width() / img.width(),
                      y_scale=canvas.height() / img.height(),
                      color_palette=image.PALETTE_DEPTH,
                      hint=image.BILINEAR)

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()

    print(clock.fps())
