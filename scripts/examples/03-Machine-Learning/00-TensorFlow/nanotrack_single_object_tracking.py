# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# NanoTrack Single Object Tracking Example
#
# Follows one object picked on the camera, whatever it is. Point the camera so the object is inside
# the box in the middle, and press the user switch. Press the switch again to pick another one.
#
# Uses the NanoTrack V3 models in the ROMFS (OpenMV N6).

import csi
import machine
import time
from ml.apps import NanoTrack

PICK_SIZE = 80  # the center box, in pixels
LOST_SCORE = 0.3  # under this score the object counts as lost...
LOST_MS = 1000  # ...for this long in a row, and another one can be picked

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)

switch = machine.Pin("SW", machine.Pin.IN)  # reads 0 when pressed
tracker = NanoTrack()

tracking = False
found = 0  # when the object was last found
was_pressed = False
clock = time.clock()

while True:
    clock.tick()
    img = csi0.snapshot()
    pressed = switch.value() == 0
    press = pressed and not was_pressed
    was_pressed = pressed

    if tracking and press:
        tracking = False  # pick another one
        press = False

    if not tracking:
        box = ((img.width() - PICK_SIZE) // 2, (img.height() - PICK_SIZE) // 2, PICK_SIZE, PICK_SIZE)

        if press:
            tracker.init(img, box)
            tracking, found = True, time.ticks_ms()

        img.draw_rectangle(box, color=(255, 255, 0), thickness=2)
        img.draw_string((4, 4), "Press the switch to follow", color=(255, 255, 0), scale=1.5)
        continue

    t = time.ticks_ms()
    box, score = tracker.track(img)
    now = time.ticks_ms()
    ms = time.ticks_diff(now, t)

    if score >= LOST_SCORE:
        found = now
    elif time.ticks_diff(now, found) >= LOST_MS:
        tracking = False  # lost, pick another one

    color = (0, 255, 0) if score >= LOST_SCORE else (255, 0, 0)
    img.draw_rectangle([round(v) for v in box], color=color, thickness=2)
    img.draw_string((4, 4), "score %.2f, track %d ms, %.1f fps" % (score, ms, clock.fps()), color=color, scale=1.5)
