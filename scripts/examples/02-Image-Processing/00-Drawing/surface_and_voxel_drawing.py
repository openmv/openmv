# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Surface and Voxel Drawing
#
# This example shows off drawing in 3D with the GPU. On the left, a torus textured with a
# checkerboard (draw_surface). On the right, a spiral galaxy of cubes (draw_voxels), colored by
# their distance from the viewer, near to far: each cube's value (0 to 1) picks its color in
# a palette. Points are in mm on the axes of a virtual camera that sees them: x right, y down
# and z forward, and the view is a 3x4 transform from the points' axes to the virtual
# camera's.

import image
import math
import random
import time
from ulab import numpy as np

WIDTH, HEIGHT = 320, 480  # Each view's size, side by side on a 640x480 canvas.
FOCAL = 400  # The views' focal length, in pixels.
RING, TUBE = 160, 70  # The torus' ring and tube radius, in mm.
COLUMNS, ROWS = 65, 33  # The torus' grid of points (around the ring, around the tube).
CUBE = 10  # The cubes' size, in mm.
STARS = 800  # The galaxy's cubes.


def view(yaw, pitch, center, distance):
    # The transform of points turned yaw degrees around y (down), seen from distance mm away
    # from center, from above when pitch (degrees) is positive.
    cy, sy = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
    cp, sp = math.cos(math.radians(pitch)), math.sin(math.radians(pitch))
    r = ((cy, 0, sy), (sp * sy, cp, -sp * cy), (-cp * sy, sp, cp * cy))
    # The center goes to (0, 0, distance).
    t = [(distance if i == 2 else 0) - sum(r[i][k] * center[k] for k in range(3)) for i in range(3)]
    return np.array([r[0] + (t[0],), r[1] + (t[1],), r[2] + (t[2],)], dtype=np.float)


# The texture: a checkerboard, 16 squares around the ring and 8 around the tube.
texture = image.Image(256, 128, image.RGB565)
for i in range(16):
    for j in range(8):
        color = (255, 170, 0) if (i + j) % 2 else (30, 90, 200)
        texture.draw_rectangle((i * 16, j * 16, 16, 16), color=color, fill=True)

# The torus, around y, 1000 mm away: a grid of points around the ring (columns) and around the
# tube (rows), all the way, with the texture on it.
points = np.zeros((ROWS, COLUMNS, 3), dtype=np.float)
uv = np.zeros((ROWS, COLUMNS, 2), dtype=np.float)
ring = np.linspace(0, 2 * math.pi, COLUMNS)
for j in range(ROWS):
    tube = j * 2 * math.pi / (ROWS - 1)
    r = RING + TUBE * math.cos(tube)
    points[j, :, 0] = r * np.cos(ring)
    points[j, :, 1] = TUBE * math.sin(tube)
    points[j, :, 2] = 1000 + r * np.sin(ring)
    uv[j, :, 0] = np.linspace(0, 256, COLUMNS)
    uv[j, :, 1] = j * 128 / (ROWS - 1)

# The galaxy: cubes along two spiral arms, scattered more far from them, and flat.
stars = []
for i in range(STARS):
    arm = (i % 2) * math.pi
    d = random.random()
    a = arm + d * 3 * math.pi
    spread = 15 + 40 * d
    stars.append((300 * d * math.cos(a) + random.uniform(-spread, spread),
                  random.uniform(-12, 12) * (1.5 - d),
                  300 * d * math.sin(a) + random.uniform(-spread, spread)))
centers = np.array(stars, dtype=np.float)

surface_view = image.Image(WIDTH, HEIGHT, image.RGB565)
voxel_view = image.Image(WIDTH, HEIGHT, image.RGB565)
canvas = image.Image(WIDTH * 2, HEIGHT, image.RGB565)
white = (255, 255, 255)

clock = time.clock()
while True:
    clock.tick()
    t = time.ticks_ms() / 1000

    t0 = time.ticks_us()
    surface_view.draw_surface(points, uv, texture, view(t * 40, 30 + 25 * math.sin(t / 2), (0, 0, 1000), 650),
                              focal=FOCAL, cull=True, clear=True)
    t1 = time.ticks_us()
    # Near is 1 (red), far is 0 (blue): the cubes' distance from the viewer, along its z axis.
    galaxy = view(t * 25, 35, (0, 0, 0), 800)
    z = centers[:, 0] * galaxy[2, 0] + centers[:, 1] * galaxy[2, 1] + centers[:, 2] * galaxy[2, 2] + galaxy[2, 3]
    values = (np.max(z) - z) / (np.max(z) - np.min(z))
    voxel_view.draw_voxels(centers, CUBE, galaxy, focal=FOCAL, values=values, color_palette=image.PALETTE_RAINBOW,
                           clear=True)
    t2 = time.ticks_us()

    canvas.draw_image(surface_view, 0, 0)
    canvas.draw_image(voxel_view, WIDTH, 0)
    canvas.draw_string((6, 4), "draw_surface %.1f ms" % (time.ticks_diff(t1, t0) / 1000), color=white, scale=2)
    canvas.draw_string((6, 30), "%d triangles" % (2 * (COLUMNS - 1) * (ROWS - 1)), color=white, scale=2)
    canvas.draw_string((WIDTH + 6, 4), "draw_voxels %.1f ms" % (time.ticks_diff(t2, t1) / 1000),
                       color=white, scale=2)
    canvas.draw_string((WIDTH + 6, 30), "%d cubes" % STARS, color=white, scale=2)

    # Push the canvas to the jpeg buffer for the IDE to pull and display.
    canvas.flush()
    print("%.1f fps" % clock.fps())
