def unittest(data_path, temp_path):
    try:
        from ml.utils import NMS
    except ImportError:
        return "skip"

    import math
    from ulab import numpy as np

    def same(output, expected):
        # Compares lists of (rect, score) per label.
        if len(output) != len(expected):
            return False
        for boxes, expected_boxes in zip(output, expected):
            if len(boxes) != len(expected_boxes):
                return False
            for box, (rect, score) in zip(boxes, expected_boxes):
                if box[0] != rect or abs(box[1] - score) > 0.001:
                    return False
        return True

    def raises(function, *args):
        try:
            function(*args)
        except ValueError:
            return True
        return False

    roi = (0, 0, 100, 100)
    a, b, c = (10, 10, 50, 50), (20, 10, 60, 50), (70, 70, 90, 90)
    rect_a, rect_b, rect_c = [10, 10, 40, 40], [20, 10, 40, 40], [70, 70, 20, 20]

    # The intersection over union of a and b is 0.6, and c doesn't overlap them.
    score_b = 0.8 * math.exp(-0.6 * 0.6 / 0.5)

    # The score of a box is lowered by how much it overlaps a better one.
    nms = NMS(100, 100, roi)
    if nms or len(nms):
        return False
    nms.add_bounding_box(*b, 0.8, 0)
    nms.add_bounding_box(*c, 0.5, 0)
    nms.add_bounding_box(*a, 0.9, 0)
    if not nms or len(nms) != 3:
        return False
    if not same(nms.get_bounding_boxes(threshold=0.1, sigma=0.5),
                [[(rect_a, 0.9), (rect_c, 0.5), (rect_b, score_b)]]):
        return False

    # This removes the boxes.
    if len(nms) or nms.get_bounding_boxes() != [[]]:
        return False

    # A box under the threshold is dropped. Adding the boxes from arrays is the same.
    boxes = np.array([b, c, a], dtype=np.float)
    scores = np.array([0.8, 0.5, 0.9], dtype=np.float)
    columns = [boxes[:, i] for i in range(4)]
    nms.add_bounding_boxes(*columns, scores)
    if not same(nms.get_bounding_boxes(threshold=0.4, sigma=0.5), [[(rect_a, 0.9), (rect_c, 0.5)]]):
        return False

    # There's a list per label, also for the ones without boxes.
    nms.add_bounding_boxes(*columns, scores, np.array([0, 3, 1], dtype=np.uint8))
    if not same(nms.get_bounding_boxes(threshold=0.1, sigma=0.5),
                [[(rect_b, score_b)], [(rect_a, 0.9)], [], [(rect_c, 0.5)]]):
        return False

    # Boxes are clipped to the window. Empty ones and invalid scores are ignored.
    nms.add_bounding_box(-20, 90, 30, 120, 0.7, 0)
    nms.add_bounding_box(110, 10, 120, 20, 0.7, 0)
    nms.add_bounding_box(30, 30, 20, 40, 0.7, 0)
    nms.add_bounding_box(float("nan"), 60, float("nan"), 80, 0.7, 0)
    for score in (-0.1, 1.1, float("nan")):
        nms.add_bounding_box(*c, score, 0)
    if not same(nms.get_bounding_boxes(), [[([0, 90, 30, 10], 0.7)]]):
        return False

    # Boxes and keypoints are mapped to the ROI.
    nms = NMS(100, 100, (30, 40, 200, 50))
    keypoints = np.array([[10, 20], [50, 60]], dtype=np.float)
    nms.add_bounding_box(*a, 0.9, 0, keypoints=keypoints)
    output = nms.get_bounding_boxes()
    if not same(output, [[([50, 45, 80, 20], 0.9)]]):
        return False
    if output[0][0][2].tolist() != [[50.0, 50.0], [130.0, 70.0]]:
        return False

    # Invalid arguments.
    if not raises(NMS, 0, 100, roi) or not raises(NMS, 100, 100, (0, 0, 0, 100)):
        return False
    if not raises(nms.add_bounding_box, *a, 0.9, -1):
        return False
    if not raises(nms.add_bounding_boxes, *columns, scores[:2]):
        return False
    for label in (-1, float("nan"), float("inf")):
        if not raises(nms.add_bounding_boxes, *columns, scores, np.array([label] * 3, dtype=np.float)):
            return False
    return True
