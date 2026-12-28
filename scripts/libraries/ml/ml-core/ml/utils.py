# Copyright (C) 2024 OpenMV, LLC.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
#
# 1. Redistributions of source code must retain the above copyright
#    notice, this list of conditions and the following disclaimer.
# 2. Redistributions in binary form must reproduce the above copyright
#    notice, this list of conditions and the following disclaimer in
#    the documentation and/or other materials provided with the
#    distribution.
# 3. Any redistribution, use, or modification in source or binary form
#    is done solely for personal benefit and not for any commercial
#    purpose or for monetary gain. For commercial licensing options,
#    please contact openmv@openmv.io
#
# THIS SOFTWARE IS PROVIDED BY THE LICENSOR AND COPYRIGHT OWNER "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
# THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
# PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE LICENSOR OR COPYRIGHT
# OWNER BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
# PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
# PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
# OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
import image as _image
from ulab import numpy as np
from uml import NMS  # noqa


def logit(x):
    return np.log(x / (1.0 - x))


def sigmoid(x):
    return 1.0 / (1.0 + np.exp(-x))


def threshold(scores, threshold, scale, find_max=False, find_max_axis=1):
    if scale > 0:
        if find_max:
            scores = np.max(scores, axis=find_max_axis)
        return np.nonzero(scores > threshold)[0]
    else:
        if find_max:
            scores = np.min(scores, axis=find_max_axis)
        return np.nonzero(scores < threshold)[0]


def quantize(model, value, index=0):
    if model.output_dtype[index] == 'f':
        return value
    return (value / model.output_scale[index]) + model.output_zero_point[index]


def dequantize(model, value, index=0):
    if model.output_dtype[index] == 'f':
        return value
    return (value - float(model.output_zero_point[index])) * model.output_scale[index]


def draw_predictions(
    image,
    boxes,
    labels,
    colors,
    scores=None,
    format="pascal_voc",
    font=None,
    text_color=(255, 255, 255),
):
    image_w = image.width()
    image_h = image.height()
    # Auto-scale font and stroke to image width so labels stay legible across
    # resolutions and survive JPEG compression on small frames.
    font_scale = min(4, max(1, image_w // 320))
    thickness = min(3, max(1, image_w // 480))
    if font is None:
        font = _image.Font()
    for i, (x, y, w, h) in enumerate(boxes):
        label = labels[i]
        if scores is not None:
            label = "%s %.2f" % (label, scores[i])
        label = label.upper()
        box_color = colors[i]
        fw, fh, _ = font.measure(label, scale=font_scale)

        if format == "pascal_voc":
            x = int(x * image_w)
            y = int(y * image_h)
            w = int(w * image_w) - x
            h = int(h * image_h) - y

        if format == "point":
            # Centerpoint detectors emit a small synthetic box centered
            # on each peak. Draw a marker at the center instead of a
            # rectangle; size auto-derived from image width so the
            # marker scales with resolution like the label fonts.
            cx = x + w // 2
            cy = y + h // 2
            radius = min(16, max(4, image_w // 60))
            image.draw_circle(
                (cx, cy, radius), color=box_color, thickness=thickness, fill=True,
            )
            ly = max(0, cy - radius - fh)
            image.draw_rectangle((cx, ly, fw, fh), fill=True, color=box_color)
            image.draw_string((cx, ly), label, text_color, font=font, scale=font_scale)
            continue

        image.draw_rectangle((x, y, w, h), color=box_color, thickness=thickness)
        image.draw_rectangle((x, y - fh, fw, fh), fill=True, color=box_color)
        image.draw_string((x, y - fh), label, text_color, font=font, scale=font_scale)


def draw_keypoints(
    image,
    keypoints,
    radius=4,
    color=(255, 0, 0),
    thickness=1,
    fill=False,
):

    if radius > 0:
        for kp in keypoints:
            image.draw_circle((int(kp[0]), int(kp[1]), radius), color=color, thickness=thickness, fill=fill)
    elif radius == 0:
        for kp in keypoints:
            image.set_pixel((int(kp[0]), int(kp[1])), color)


def draw_skeleton(
    image,
    keypoints,
    lines,
    kp_radius=4,
    kp_color=(255, 0, 0),
    kp_thickness=1,
    kp_fill=False,
    line_color=(0, 255, 0),
    line_thickness=1,
):
    draw_keypoints(image, keypoints, radius=kp_radius, color=kp_color, thickness=kp_thickness, fill=kp_fill)

    for line in lines:
        image.draw_line(
            (int(keypoints[line[0]][0]), int(keypoints[line[0]][1]),
             int(keypoints[line[1]][0]), int(keypoints[line[1]][1])),
            color=line_color, thickness=line_thickness)
