# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off using the VL53L9CX time-of-flight sensor from ST
# with a color sensor in triggered mode, where each snapshot of the color
# sensor triggers both sensors, so their frames are paired and in sync. The
# color sensor is triggered by a command, and outputs its exposure on the
# frame sync pin, which triggers the VL53L9CX.

import csi
import time
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

# Setup the color camera sensor.
csi0 = csi.CSI()
csi0.reset(hard=True)  # force hardware reset.
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.VGA)
csi0.ioctl(csi.IOCTL_SET_TRIGGERED_MODE, csi.TRIGGER_SOFT)
csi0.ioctl(csi.IOCTL_SET_STROBE_MODE, True)

csi1 = csi.CSI(cid=csi.VL53L9CX)
csi1.reset(hard=False)  # no hardware reset - just configure the VL53L9CX
# Supported frame sizes: (54, 42), (24, 20), (18, 14), (12, 10), (8, 6) and (4, 4).
csi1.framesize((54, 42))

# Read only the distance, which also raises the frame rate.
csi1.ioctl(csi.IOCTL_TOF_SET_PLANES, csi.TOF_PLANE_DEPTH)

# Set the triggered mode last, other settings stop the sensor until the next
# snapshot, so it would miss the first trigger.
csi1.ioctl(csi.IOCTL_SET_TRIGGERED_MODE, csi.TRIGGER_IN)

# Stores the enabled planes of each zone
# Shape: (height, width, 1), the same as the image, so windowed and transposed too.
# Planes:
#   [0]  Distance in mm, 0 when there is no valid return
planes = np.zeros((csi1.height(), csi1.width(), 1), dtype=np.float)

clock = time.clock()

while True:
    clock.tick()
    img0 = csi0.snapshot()
    csi1.ioctl(csi.IOCTL_TOF_READ_PLANES, planes)
    print(planes[csi1.height() // 2, csi1.width() // 2, 0], clock.fps())
