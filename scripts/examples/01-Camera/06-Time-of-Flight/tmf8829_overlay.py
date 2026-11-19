# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the TMF8829 multizone ToF sensor
# as an auxiliary sensor, overlaying its depth map on top of a
# color sensor. Near objects are bright, far or no target is black.

import time
import csi
import image

# Setup the color camera sensor.
csi0 = csi.CSI()
csi0.reset(hard=True)  # force hardware reset.
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)

csi1 = csi.CSI(cid=csi.TMF8829)
csi1.reset(hard=False)  # no hardware reset - boots the TMF8829 firmware.
csi1.pixformat(csi.GRAYSCALE)
csi1.framesize(csi.QVGA)

# Optional mode, measurement period (ms) and depth range (mm) controls.
# csi1.ioctl(csi.IOCTL_TMF8829_SET_MODE, csi.TMF8829_16X16, 50)
# csi1.ioctl(csi.IOCTL_TMF8829_SET_RANGE, 100, 2000)
print("Resolution", csi1.ioctl(csi.IOCTL_TMF8829_GET_RESOLUTION))

clock = time.clock()

img1 = image.Image(csi1.width(), csi1.height(), csi1.pixformat())

while True:
    clock.tick()
    img0 = csi0.snapshot()
    csi1.snapshot(blocking=False, image=img1)
    img0.draw_image(img1, 0, 0, color_palette=image.PALETTE_DEPTH, alpha=128)
    # Raw depth in mm of the last measurement, as a (height, width) uint16 ndarray.
    # depth = csi1.ioctl(csi.IOCTL_TMF8829_READ_DEPTH)
    print(clock.fps())
