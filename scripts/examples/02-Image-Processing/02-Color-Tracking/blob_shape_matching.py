# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Blob Shape Matching Example
#
# This example shows off matching the shapes of blobs with their Hu moments, which don't change when
# a shape moves, scales or rotates. Hold a dark shape in front of the camera when the script starts
# to learn it, and then it's found among other shapes, in any size or rotation.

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

# Learn the shape of the biggest blob. Only its 7 Hu moments need to be kept.
reference = None
while reference is None:
    blobs = csi0.snapshot().find_blobs([thresholds], pixels_threshold=500, area_threshold=500)
    if blobs:
        reference = max(blobs, key=lambda b: b.pixels).moments.hu()
print("Learned", reference)

while True:
    clock.tick()
    img = csi0.snapshot()
    for blob in img.find_blobs([thresholds], pixels_threshold=200, area_threshold=200, contours=True):
        # 0 is a perfect match. Values below about 0.1 are usually the same shape.
        score = image.match_shapes(blob, reference)
        if score < 0.1:
            img.draw_contours(blob, color=255, thickness=2)
        else:
            img.draw_rectangle(blob.rect, color=128)
    print(clock.fps())
