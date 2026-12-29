def unittest(data_path, temp_path):
    # Tests the post-processing with made up network outputs, so it doesn't need a model.
    try:
        from ml.postprocessing.yolox import YoloX
    except ImportError:
        return "skip"

    import math
    from ulab import numpy as np

    SIZE = 64
    BOX_SCALE, LOGIT_SCALE, LOGIT_ZERO = 0.05, 0.1, 10

    class Input:
        roi = (0, 0, SIZE * 2, SIZE)

    class Model:
        # objects: a list of (grid, column, row, dx, dy, log(w), log(h), class), in int8.
        def __init__(self, objects, classes):
            self.input_shape = ((1, SIZE, SIZE, 3), )
            self.outputs, self.output_shape = [], []
            for grid in (8, 4, 2):
                count = grid * grid
                boxes = np.zeros(count * 4, dtype=np.int8)
                obj, best = np.zeros(count, dtype=np.int8) - 100, np.zeros(count, dtype=np.int8) - 100
                logits = np.zeros(count * classes, dtype=np.int8) - 100
                for g, x, y, dx, dy, w, h, label in objects:
                    if g == grid:
                        i = y * grid + x
                        for k, v in enumerate((dx, dy, w, h)):
                            boxes[i * 4 + k] = v
                        obj[i], best[i], logits[i * classes + label] = 50, 40, 40
                self.add(best, grid, 1)
                self.add(boxes, grid, 4)
                if classes > 1:
                    self.add(logits, grid, classes)
                self.add(obj, grid, 1)
            self.output_scale = [BOX_SCALE if s[3] == 4 else LOGIT_SCALE for s in self.output_shape]
            self.output_zero_point = [0 if s[3] == 4 else LOGIT_ZERO for s in self.output_shape]
            self.output_dtype = ["b"] * len(self.outputs)

        def add(self, data, grid, channels):
            self.output_shape.append((1, grid, grid, channels))
            self.outputs.append(data.reshape(self.output_shape[-1]))

    def sigmoid(x):
        return 1 / (1 + math.exp(-x))

    def rect(grid, x, y, dx, dy, w, h, label):
        # The expected box, in the ROI, which is twice as wide as the input.
        stride = SIZE / grid
        w, h = math.exp(w * BOX_SCALE) * stride, math.exp(h * BOX_SCALE) * stride
        x, y = (x + dx * BOX_SCALE) * stride - w / 2, (y + dy * BOX_SCALE) * stride - h / 2
        return x * 2, y, w * 2, h

    score = sigmoid((50 - LOGIT_ZERO) * LOGIT_SCALE) * sigmoid((40 - LOGIT_ZERO) * LOGIT_SCALE)
    objects = [(8, 1, 6, 10, 8, 5, 3, 2), (4, 3, 0, 5, 12, -6, 2, 0), (2, 0, 0, 12, 14, -4, -7, 2)]

    for classes in (1, 3):
        expected = [o[:7] + (o[7] if classes > 1 else 0, ) for o in objects]
        model = Model(expected, classes)
        output = YoloX(threshold=0.6)(model, [Input()], model.outputs)

        if sum(len(boxes) for boxes in output) != len(expected):
            return False
        for o in expected:
            # Coordinates are rounded down to a pixel of the input, which is 2 wide here.
            if not any(all(abs(a - b) <= 2 for a, b in zip(box[0], rect(*o))) and
                       abs(box[1] - score) < 0.001 for box in output[o[7]]):
                return False

        # Nothing is over the threshold.
        if len(YoloX(threshold=0.95)(model, [Input()], model.outputs)):
            return False
    return True
