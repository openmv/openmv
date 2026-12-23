# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Blob Convex Hull Example
#
# This example shows off the convex hull of blobs, the tightest convex outline around each one, like
# a rubber band stretched around it. Comparing a blob to its hull finds dents, notches and bites,
# which is useful for inspecting solid parts that should be convex, like pills, tablets or cookies.

import csi
import image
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

while True:
    clock.tick()
    img = csi0.snapshot()
    for blob in img.find_blobs([thresholds], pixels_threshold=200, area_threshold=200):
        # The hull is always found, and is just its corners, in order.
        hull = blob.hull
        for i in range(len(hull)):
            x0, y0 = hull[i - 1]
            x1, y1 = hull[i]
            img.draw_line((x0, y0, x1, y1), color=255, thickness=2)

        # Solidity is the blob's area over its hull's area, and is 1.0 for a convex shape. A dent or a
        # bite takes area away from the blob but not from its hull. Holes take area away too.
        solidity = image.get_solidity(blob)
        if solidity < 0.95:
            img.draw_string((blob.x, blob.y - 10), "dented", color=255)
        print("solidity %.2f, %d hull corners" % (solidity, len(hull)))

    print(clock.fps())
