# Copyright (C) 2026 OpenMV, LLC.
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
from ml.utils import *
from micropython import const
from ulab import numpy as np


_NO_DETECTION = const(())


# YOLOX, with its outputs as they come out of the network: for each stride, the boxes (4
# channels), the objectness logits (1 channel) and the class logits. With more than one class,
# there's also the best class logit of each cell (1 channel), which the NPU computes, so the
# time this takes doesn't depend on the number of classes. The outputs can be in any order.
class YoloX:
    _YOLOX_TX = const(0)
    _YOLOX_TY = const(1)
    _YOLOX_TW = const(2)
    _YOLOX_TH = const(3)
    _YOLOX_BOX = const(4)

    def __init__(self, threshold=0.6, nms_threshold=0.1, nms_sigma=0.1):
        self.threshold = threshold
        self.nms_threshold = nms_threshold
        self.nms_sigma = nms_sigma
        self.heads = None

    def find_heads(self, model):
        # Groups the outputs by grid, as (boxes, first score, second score, classes) indices.
        # The score is the product of the objectness and the best class, in either order.
        grids = {}
        for i, (ob, oh, ow, oc) in enumerate(model.output_shape):
            grids.setdefault((oh, ow), []).append(i)

        self.heads = []
        for outputs in grids.values():
            scores = [i for i in outputs if model.output_shape[i][3] == 1]
            others = [i for i in outputs if model.output_shape[i][3] != 1]
            boxes = [i for i in others if model.output_shape[i][3] == _YOLOX_BOX]
            if len(boxes) == 2:
                # Four classes. The best class has the scale of the classes it's from.
                scales = [model.output_scale[i] for i in scores]
                boxes = [i for i in boxes if model.output_scale[i] not in scales]
            if len(scores) != 2 or len(boxes) != 1 or len(others) > 2:
                raise ValueError("Not a YOLOX model!")
            others.remove(boxes[0])
            self.heads.append((boxes[0], scores[0], scores[1], others[0] if others else None))

    def __call__(self, model, inputs, outputs):
        if self.heads is None:
            self.find_heads(model)

        ib, ih, iw, ic = model.input_shape[0]
        nms = NMS(iw, ih, inputs[0].roi)

        for boxes, score_a, score_b, classes in self.heads:
            ob, oh, ow, oc = model.output_shape[boxes]
            count = oh * ow

            # Both scores are at most 1, so their product is only over the threshold if both are.
            a = outputs[score_a].reshape((count, ))
            t = quantize(model, logit(self.threshold), index=score_a)
            indices = threshold(a, t, model.output_scale[score_a])
            if not len(indices):
                continue

            # Get the score information
            a = np.take(a, indices, axis=0)
            b = np.take(outputs[score_b].reshape((count, )), indices, axis=0)
            a = sigmoid(dequantize(model, a, index=score_a))
            b = sigmoid(dequantize(model, b, index=score_b))
            bb_scores = a * b
            valid = np.nonzero(bb_scores > self.threshold)[0]
            if not len(valid):
                continue
            bb_scores = np.take(bb_scores, valid, axis=0)
            indices = np.take(indices, valid, axis=0)

            # Get the bounding boxes that have a valid score
            bb = np.take(outputs[boxes].reshape((count, oc)), indices, axis=0)
            bb = dequantize(model, bb, index=boxes)

            # Get the class information
            bb_classes = None
            if classes is not None:
                class_count = model.output_shape[classes][3]
                bb_classes = np.take(outputs[classes].reshape((count, class_count)), indices, axis=0)
                bb_classes = np.argmax(bb_classes, axis=1)

            # Compute the bounding box information, in input pixels
            stride_x = iw / ow
            stride_y = ih / oh
            x_center = (bb[:, _YOLOX_TX] + (indices % ow)) * stride_x
            y_center = (bb[:, _YOLOX_TY] + (indices // ow)) * stride_y
            w_rel = np.exp(bb[:, _YOLOX_TW]) * stride_x * 0.5
            h_rel = np.exp(bb[:, _YOLOX_TH]) * stride_y * 0.5
            xmin = x_center - w_rel
            ymin = y_center - h_rel
            xmax = x_center + w_rel
            ymax = y_center + h_rel

            nms.add_bounding_boxes(xmin, ymin, xmax, ymax, bb_scores, bb_classes)

        if not len(nms):
            return _NO_DETECTION
        return nms.get_bounding_boxes(threshold=self.nms_threshold, sigma=self.nms_sigma)
