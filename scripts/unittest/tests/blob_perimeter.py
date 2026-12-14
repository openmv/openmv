def unittest(data_path, temp_path):
    # Checks the perimeter, compactness and convexity of blobs against shapes whose outlines are known.
    import image
    import math

    def find(img, **kwargs):
        return img.find_blobs([(128, 255)], pixels_threshold=1, area_threshold=1, **kwargs)

    def blank():
        img = image.Image(160, 120, image.GRAYSCALE)
        img.clear()
        return img

    for connectivity in (4, 8):
        # A square's outline through the centers of its edge pixels is exact.
        img = blank()
        img.draw_rectangle((10, 10, 60, 60), color=255, fill=True)
        b = find(img, connectivity=connectivity)[0]
        if b.perimeter != 236 or image.get_convexity(b) != 1.0:
            return False
        if abs(b.compactness - (4 * math.pi * 3600) / (236 * 236)) > 0.001:
            return False

        # A disc's outline steps around its edge, so it's a little longer than its circumference.
        img = blank()
        img.draw_circle((80, 60, 30), color=255, fill=True)
        b = find(img, connectivity=connectivity)[0]
        if not (2 * math.pi * 29.5 <= b.perimeter <= 2 * math.pi * 29.5 * 1.1):
            return False
        if image.get_convexity(b) < 0.9 or not (0.8 <= b.compactness <= 1.0):
            return False

        # The outline is the same with or without keeping the contour.
        c = find(img, connectivity=connectivity, contours=True)[0]
        if c.perimeter != b.perimeter or abs(c.contours[0].arc_length - b.perimeter) > 0.5:
            return False

        # A "C" is far from convex, and its hull's outline is much shorter than its own.
        img = blank()
        img.draw_rectangle((20, 20, 60, 60), color=255, fill=True)
        img.draw_rectangle((35, 30, 45, 40), color=0, fill=True)
        b = find(img, connectivity=connectivity)[0]
        if image.get_convexity(b) > 0.8:
            return False

        # A pixel has no outline, and is convex.
        img = blank()
        img.set_pixel((5, 5), color=255)
        b = find(img, connectivity=connectivity)[0]
        if b.perimeter != 0 or image.get_convexity(b) != 1.0:
            return False

    # A 45 degree staircase is a straight line when 4-connected, as each corner is cut.
    img = blank()
    for i in range(40):
        img.draw_line((20 + i, 20 + i, 30 + i, 20 + i), color=255)
    b = find(img, connectivity=4)[0]
    if abs(b.perimeter - (2 * 10 + 2 * 39 * math.sqrt(2))) > 2:
        return False
    return True
