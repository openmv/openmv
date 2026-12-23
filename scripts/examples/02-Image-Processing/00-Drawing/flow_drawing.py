# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Flow Drawing
#
# This example shows off drawing flow fields (motion vectors) on the OpenMV Cam.
#
# draw_flow() takes a (h, w, 2) float ndarray of (dx, dy) per cell, covering the image or a
# roi, like the output of an optical flow model, and draws it as arrows. Each arrow is the mean
# of step x step cells. On RGB565 images the arrows are colored by direction (red right, yellow
# down, cyan left, blue up) and brighter when faster; on others they're white, or color= sets one.
#
# Here the field is made up: a mix of rotation and zoom that changes over time. The example
# cycles through a few styles.

import csi
import math
import time
from ulab import numpy as np

FLOW_W, FLOW_H = 40, 30  # flow cells
MAX_SPEED = 8.0  # pixels of motion drawn as the longest (and brightest) arrow
STYLE_SECONDS = 4

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.RGB565)  # or GRAYSCALE...
csi0.framesize(csi.QVGA)  # or QQVGA...
csi0.snapshot(time=2000)

# Cell positions relative to the center, -1 to 1.
x = (np.arange(FLOW_W, dtype=np.float) + 0.5) / FLOW_W * 2 - 1
y = (np.arange(FLOW_H, dtype=np.float) + 0.5) / FLOW_H * 2 - 1
X = np.zeros((FLOW_H, FLOW_W), dtype=np.float) + x
Y = np.zeros((FLOW_H, FLOW_W), dtype=np.float) + y.reshape((FLOW_H, 1))
flow = np.zeros((FLOW_H, FLOW_W, 2), dtype=np.float)

clock = time.clock()
start = time.ticks_ms()

while True:
    clock.tick()
    img = csi0.snapshot()

    # Rotation (dx = -y, dy = x) and zoom (dx = x, dy = y), in pixels.
    t = time.ticks_diff(time.ticks_ms(), start) / 1000
    rot = math.cos(t * 0.5) * MAX_SPEED
    zoom = math.sin(t * 0.3) * MAX_SPEED
    flow[:, :, 0] = rot * -Y + zoom * X
    flow[:, :, 1] = rot * X + zoom * Y

    style = int(t // STYLE_SECONDS) % 3
    if style == 0:
        # The defaults: about 16 pixels between arrows, scaled to the fastest motion.
        img.draw_flow(flow, max_speed=MAX_SPEED, min_speed=0.5, thickness=2)
    elif style == 1:
        # An arrow per cell, drawn at the true length of the motion (1 pixel per pixel).
        img.draw_flow(flow, step=1, scale=1.0, min_speed=0.5, outline=False)
    else:
        # One color, sparse, in the center of the image only.
        roi = (img.width() // 4, img.height() // 4, img.width() // 2, img.height() // 2)
        img.draw_flow(flow, roi=roi, step=5, max_speed=MAX_SPEED, color=(255, 255, 0), thickness=3)

    print(clock.fps())
