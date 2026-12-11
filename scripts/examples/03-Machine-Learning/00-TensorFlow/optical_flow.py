# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Dense Optical Flow Example
#
# This example estimates dense optical flow between consecutive frames: for each part of the
# image, how far (in pixels) it moved since the last frame. It runs NanoFlowNet (160x112
# grayscale frames, flow per 4x4 pixel cell) from /rom, or pass model=<path> to OpticalFlow().
# The -s variant is smaller, for boards without an NPU (RT1060).
#
# The models also return their confidence: for each cell, how large an error they expect in
# their own flow. Areas where it's over MAX_ERROR pixels get no arrow.
#
# NanoFlowNet (MIT license): https://github.com/tudelft/nanoflownet
# Retrained for OpenMV on AutoFlow (CC BY 4.0): https://autoflow-google.github.io/
# and TartanAir (CC BY 4.0): https://theairlab.org/tartanair-dataset/

import csi
import image
import time
from ml.apps import OpticalFlow

MAX_SPEED = 6.0  # pixels of motion drawn as the longest (and brightest) arrow
MIN_SPEED = 0.5  # pixels; slower areas get no arrow
CANVAS_WIDTH = 640  # the display is drawn about this wide (smaller uses less memory)
ARROW_PIXELS = 8  # each arrow averages the flow over about this many frame pixels across

# The model, and the predicted error (pixels) above which areas get no arrow. None picks the
# first flow model in /rom. Uncomment one to choose:
MODEL, MAX_ERROR = None, 2.0
# MODEL, MAX_ERROR = "/rom/nanoflownet_s_112x160.tflite", 2.0
# MODEL, MAX_ERROR = "/rom/nanoflownet_112x160.tflite", 2.0

of = OpticalFlow(model=MODEL, max_error=MAX_ERROR)
print(of.model)

csi0 = csi.CSI()
csi0.reset()
csi0.pixformat(csi.GRAYSCALE)
# The smallest frame size the model's input fits in (sensors without QQVGA use QVGA, a
# narrower view), and the center of it as the model's input.
for size in (csi.QQVGA, csi.QVGA):
    try:
        csi0.framesize(size)
    except Exception:
        continue
    if csi0.width() >= of.width and csi0.height() >= of.height:
        break
csi0.window((of.width, of.height))

# The frame is drawn into a larger color canvas, so the arrows have room and the colors show.
s = max(1, CANVAS_WIDTH // of.width)
canvas = image.Image(of.width * s, of.height * s, image.RGB565)


def ms(t0, t1):
    return time.ticks_diff(t1, t0) / 1000


clock = time.clock()
while True:
    clock.tick()
    t0 = time.ticks_us()
    img = csi0.snapshot()
    t1 = time.ticks_us()
    flow = of.flow(img)
    t2 = time.ticks_us()
    if flow is None:
        continue

    # Arrows average blocks of cells about ARROW_PIXELS frame pixels across; MAX_SPEED pixels of
    # motion is the longest arrow. Blocks the model isn't confident about (expected error over
    # MAX_ERROR) get no arrow.
    canvas.draw_image(img, 0, 0, x_scale=s, y_scale=s, hint=image.BILINEAR)
    t3 = time.ticks_us()
    step = max(1, ARROW_PIXELS * flow.shape[1] // of.width)
    canvas.draw_flow(flow, step=step, max_speed=MAX_SPEED, min_speed=MIN_SPEED, thickness=2,
                     confidence=of.conf, min_confidence=of.min_conf)
    t4 = time.ticks_us()

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()
    t5 = time.ticks_us()

    dx, dy = of.mean(flow)
    print("%.1f fps | snapshot %.1f, flow %.1f, draw_image %.1f, draw_flow %.1f, flush %.1f ms | "
          "mean flow dx %.2f dy %.2f px" %
          (clock.fps(), ms(t0, t1), ms(t1, t2), ms(t2, t3), ms(t3, t4), ms(t4, t5), dx, dy))
