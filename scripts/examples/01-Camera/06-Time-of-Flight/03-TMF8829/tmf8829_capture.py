# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example captures TMF8829 frames to a file, as raw uint16 planes of
# shape (frames, 32, 48, 2): the distance in mm and SNR of each zone.

import csi
import time
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

FRAMES = 30
INTERVAL_MS = 300
PATH = "tmf8829_frames.bin"

csi0 = csi.CSI(cid=csi.TMF8829)
csi0.reset(hard=False)  # no hardware reset - just boot the TMF8829
csi0.framesize((48, 32))

# Enable the planes to read, which are stored in the order below.
#   [0]  TOF_PLANE_DEPTH    Distance in mm, 0 when there is no valid return
#   [1]  TOF_PLANE_SNR      Signal to noise ratio
csi0.ioctl(csi.IOCTL_TOF_SET_PLANES, csi.TOF_PLANE_DEPTH | csi.TOF_PLANE_SNR)

planes = np.zeros((csi0.height(), csi0.width(), 2), dtype=np.float)

with open(PATH, "wb") as f:
    for i in range(FRAMES):
        csi0.ioctl(csi.IOCTL_TOF_READ_PLANES, planes)
        f.write(np.array(np.clip(planes, 0, 65535), dtype=np.uint16).tobytes())
        valid = np.sum(planes[:, :, 0] > 0)
        print("frame %d/%d: %d/%d zones valid" % (i + 1, FRAMES, valid, csi0.width() * csi0.height()))
        time.sleep_ms(INTERVAL_MS)

print("saved", PATH)
