# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the TMF8829 time-of-flight sensor from
# ams-OSRAM to read the planes of each zone: the distance and SNR.

import csi
import time
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

# Initialize the sensor.
csi0 = csi.CSI(cid=csi.TMF8829)
csi0.reset(hard=False)  # no hardware reset - just boot the TMF8829
# The frame size selects the resolution: (48, 32), (32, 32), (16, 16) and (8, 8).
csi0.framesize((48, 32))

# The planes have the same units on every time-of-flight sensor, and each
# sensor supports some of them, this one supports:
#   TOF_PLANE_DEPTH    Distance in mm, 0 when there is no valid return
#   TOF_PLANE_SNR      Signal to noise ratio
supported = csi0.ioctl(csi.IOCTL_TOF_GET_PLANES)

# Enable the planes to read (all the supported ones are enabled by default).
enabled = supported & (csi.TOF_PLANE_DEPTH | csi.TOF_PLANE_SNR)
csi0.ioctl(csi.IOCTL_TOF_SET_PLANES, enabled)

# Stores the enabled planes of each zone, in the order above.
# Shape: (height, width, enabled planes), the same as the image, so windowed
# and transposed too.
count = bin(enabled).count("1")
planes = np.zeros((csi0.height(), csi0.width(), count), dtype=np.float)

clock = time.clock()

while True:
    clock.tick()

    # Reads the enabled planes of a new measurement.
    csi0.ioctl(csi.IOCTL_TOF_READ_PLANES, planes)

    center = planes[csi0.height() // 2, csi0.width() // 2]
    print("Center: %d mm SNR: %d FPS: %.1f" % (center[0], center[1], clock.fps()))
