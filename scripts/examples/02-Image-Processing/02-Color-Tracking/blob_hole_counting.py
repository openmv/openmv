# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Blob Hole Counting Example
#
# This example shows off counting the holes in blobs, which tells apart shapes with the same outline,
# like a washer and a coin, the letters "O" and "B", or a part missing a drilled hole.

import csi
import time

# Color Tracking Thresholds (Grayscale Min, Grayscale Max)
# Finds dark shapes on a light background.
thresholds = (0, 64)

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.GRAYSCALE)
csi0.framesize(csi.QVGA)
csi0.snapshot(time=2000)
csi0.auto_gain(False)  # must be turned off for color tracking
csi0.auto_whitebal(False)  # must be turned off for color tracking
clock = time.clock()

# Holes smaller than this many pixels around are noise.
min_hole_length = 20

while True:
    clock.tick()
    img = csi0.snapshot()

    # "contours=True" traces the outer contour of each blob, and "holes=True" the contours of its holes
    # after it.
    for blob in img.find_blobs([thresholds], pixels_threshold=200, area_threshold=200, contours=True, holes=True):
        holes = [c for c in blob.contours if c.hole and c.arc_length >= min_hole_length]

        # Filling the contours leaves the holes empty, so only the blob's own pixels are painted.
        img.draw_contours(blob, color=128, fill=True)
        img.draw_contours(holes, color=255, thickness=2)
        img.draw_string((blob.cx, blob.cy), str(len(holes)), color=255, scale=2)

    print(clock.fps())
