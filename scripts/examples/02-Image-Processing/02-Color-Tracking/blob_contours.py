# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Blob Contours Example
#
# This example shows off finding the contours of blobs, including their holes, and approximating
# them with polygons to tell shapes apart by their number of corners.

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

names = {3: "triangle", 4: "rectangle", 5: "pentagon", 6: "hexagon"}

while True:
    clock.tick()
    img = csi0.snapshot()

    # "contours=True" traces the outer contour of each blob, and "holes=True" those of its holes.
    # "approx" replaces each contour with the corners of a polygon within that many pixels of it,
    # which keeps only a few points.
    for blob in img.find_blobs([thresholds], pixels_threshold=200, area_threshold=200,
                               contours=True, holes=True, approx=4):
        # The outer contour is first, followed by any holes.
        outer = blob.contours[0]
        holes = len(blob.contours) - 1
        img.draw_contours(blob, color=255, thickness=2)
        for x, y in outer:
            img.draw_circle((x, y, 3), color=255)
        name = names.get(len(outer), "circle" if len(outer) > 6 else "shape")
        print("%s with %d holes, %d pixels around" % (name, holes, outer.arc_length))

    print(clock.fps())
