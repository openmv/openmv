# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# This example shows off estimating the camera's orientation from its IMU with the fusion
# module. The IMU batches its samples in its FIFO, and each update uses all of them. Like a
# drone's display, the horizon is drawn over the image where it is, with a line every 10
# degrees up and down, and marks along it every 10 degrees of heading. The cross in the
# middle is where the camera points: tilt the camera and the drawn horizon stays level with
# the room's, turn it and the marks move past.
#
# Hold the camera still for a few seconds after starting: the gyroscope's bias (what it
# reads while still) is measured first, then the tilt settles to gravity. Without a
# magnetometer the heading can't be measured, so the heading after settling is shown as 0.

import csi
import fusion
import imu
import math
import time
# https://micropython-ulab.readthedocs.io/en/latest/index.html
from ulab import numpy as np

RATE = 416  # IMU samples per second.
BIAS_MS = 2000  # Time to measure the gyroscope's bias, holding the camera still.
SETTLE_MS = 3000  # Then time for the orientation to settle, after which the heading is kept.
# The color sensor's focal length in pixels at QVGA, across and down (the image is scaled
# from 640x400, by 0.5 across and 0.6 down).
FX, FY = 228, 274
COLOR = (0, 255, 0)

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)
CX, CY = csi0.width() / 2, csi0.height() / 2

imu.config(rate=RATE, fifo=True)
ahrs = fusion.AHRS(RATE)

# The gyroscope reads a little even while still (its bias, about 1 degree per second), which
# would turn the orientation. Measure it while still, and remove it from now on.
print("Hold the camera still...")
total, count = np.zeros(3), 0
start = time.ticks_ms()
while time.ticks_diff(time.ticks_ms(), start) < BIAS_MS:
    samples = imu.read()
    if samples.shape[0]:
        total += np.sum(samples[:, 0:3], axis=0)
        count += samples.shape[0]
    time.sleep_ms(50)
ahrs.bias(tuple(total / count))
print("gyro bias %5.2f %5.2f %5.2f deg/s" % tuple(ahrs.bias()))


def project(r, heading, elevation):
    # Returns where a direction of the earth (heading in degrees from north, elevation in
    # degrees up) is in the image, or None if it's more than 60 degrees from where the
    # camera points (always out of the image). r takes the camera's axes (x right, y down
    # and z forward) to the earth's (north, east and down), its transpose takes them back.
    h, e = math.radians(heading), math.radians(elevation)
    n, east, d = math.cos(e) * math.cos(h), math.cos(e) * math.sin(h), -math.sin(e)
    x = r[0] * n + r[3] * east + r[6] * d
    y = r[1] * n + r[4] * east + r[7] * d
    z = r[2] * n + r[5] * east + r[8] * d
    if z < 0.5:
        return None
    return int(CX + FX * x / z), int(CY + FY * y / z)


def line(img, a, b):
    if a and b:
        img.draw_line((a[0], a[1], b[0], b[1]), color=COLOR, thickness=2)


def draw(img, r, ahead):
    # The horizon, with a mark every 10 degrees of heading, and the heading every 30.
    lens = math.degrees(math.atan2(r[5], r[2]))
    last = None
    for a in range(-180, 185, 5):
        p = project(r, ahead + a, 0)
        line(img, last, p)
        last = p
        if p and a % 10 == 0 and a < 180:
            line(img, project(r, ahead + a, -1.5), project(r, ahead + a, 1.5))
            if a % 30 == 0:
                img.draw_string((p[0] - 8, p[1] - 20), "%d" % (a % 360), color=COLOR)

    # A line every 10 degrees up and down, in front of the camera, of the same size at any
    # elevation, with a gap in the middle.
    for e in range(-80, 90, 10):
        if e == 0:
            continue
        w = 8 / math.cos(math.radians(e))
        g = 3 / math.cos(math.radians(e))
        left, right = project(r, lens - w, e), project(r, lens + w, e)
        line(img, left, project(r, lens - g, e))
        line(img, project(r, lens + g, e), right)
        if right:
            img.draw_string((right[0] + 4, right[1] - 6), "%d" % e, color=COLOR)

    # Where the camera points.
    x, y = int(CX), int(CY)
    for a, b in (((x - 24, y), (x - 8, y)), ((x + 8, y), (x + 24, y)), ((x, y - 8), (x, y + 8))):
        img.draw_line((a[0], a[1], b[0], b[1]), color=(255, 160, 0), thickness=2)


frame = 0
start = time.ticks_ms()
ahead = None
while True:
    img = csi0.snapshot()
    samples = imu.read()
    ahrs.update(samples)
    r = ahrs.rotation()

    # The lens heading, kept as 0 once the orientation has settled.
    heading = math.degrees(math.atan2(r[5], r[2]))
    if ahead is None and time.ticks_diff(time.ticks_ms(), start) > SETTLE_MS:
        ahead = heading
    draw(img, r, heading if ahead is None else ahead)

    frame += 1
    if frame % 10 == 0:
        # The lens direction on the earth's axes gives the heading and the tilt.
        turned = heading - (heading if ahead is None else ahead)
        tilt = math.degrees(math.asin(max(-1, min(1, -r[8]))))
        bias = ahrs.bias()
        print("%d samples, turned %4.0f deg, lens %4.0f deg up, gyro bias %5.2f %5.2f %5.2f deg/s" %
              (len(samples), (turned + 180) % 360 - 180, tilt, bias[0], bias[1], bias[2]))
