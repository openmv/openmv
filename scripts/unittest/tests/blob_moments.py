def unittest(data_path, temp_path):
    # Checks blob moments, Hu moments and match_shapes() against reference values for the same pixels.
    import image
    import math

    def blob(rects, rotate=False):
        img = image.Image(40, 40, image.GRAYSCALE)
        img.clear()
        for x, y, w, h in rects:
            if rotate:
                x, y, w, h = 39 - (y + h - 1), x, h, w
            img.draw_rectangle((x, y, w, h), color=255, fill=True)
        return img.find_blobs([(128, 255)], x_stride=1, pixels_threshold=1, area_threshold=1)[0]

    # Moments are floats, so a value that should be 0 can come out as a rounding error.
    def close(a, b, tol=1e-4):
        return abs(a - b) <= tol * max(1, abs(b))

    names = ("m00", "m10", "m01", "m20", "m11", "m02", "m30", "m21", "m12", "m03",
             "mu20", "mu11", "mu02", "mu30", "mu21", "mu12", "mu03")

    # The moments and Hu moments of these shapes, computed from their pixels in double precision.
    expected = (
        ([(5, 5, 6, 25), (5, 25, 20, 5)],
         (220, 2350, 4440, 31450, 52200, 102320, 508000, 760400, 1279100, 2523900,
          6347.727, 4772.727, 12712.73, 36446.28, 23719.01, -6508.264, -54235.54),
         (0.13115139, 0.0986100676, 0.262659654, 0.0507687554, 0.0330399837, -0.00906584919, -0.0755487432),
         (0.393811044, 0.0561902054, 0.0365878972, 0.00354612703, -3.72933176e-05, -0.000690315131,
          -1.55163846e-05)),
        ([(4, 4, 28, 6), (15, 10, 6, 20)],
         (288, 5040, 3432, 99512, 60060, 57208, 2137380, 1129128, 1001140, 1178892,
          11312, 0, 16310, 0, -56723.33, 0, 108441.7),
         (0.136381173, 0, 0.196638696, 0, -0.0402977246, 0, 0.0770397677),
         (0.333019869, 0.0036309691, 0.0391774493, 0.00134997773, 9.8176599e-06, 8.13463141e-05, 0)),
    )

    blobs = []
    for rects, m, nu, hu in expected:
        b = blob(rects)
        blobs.append(b)
        for name, value in zip(names, m):
            if not close(getattr(b.moments, name), value):
                return False
        for name, value in zip(("nu20", "nu11", "nu02", "nu30", "nu21", "nu12", "nu03"), nu):
            if not close(getattr(b.moments, name), value):
                return False
        for got, value in zip(b.moments.hu(), hu):
            if abs(got - value) > 1e-6 * max(1e-3, abs(value)) + 1e-12:
                return False
        # Values that should be 0 come out as rounding errors, whose logs aren't comparable.
        for got, value in zip(b.moments.hu(log=True), hu):
            if abs(value) > 1e-9:
                want = (-1 if value > 0 else 1) * math.log10(abs(value))
                if abs(got - want) > 1e-3:
                    return False

    # The match of the two shapes, computed the same way in double precision.
    if not close(image.match_shapes(blobs[0], blobs[1]), 1.4019478813851927, 1e-3):
        return False

    # A shape matches itself and turned a quarter turn, whatever form it's given in.
    turned = blob(expected[0][0], rotate=True)
    for a, b in ((blobs[0], blobs[0]), (blobs[0], turned), (blobs[0].moments, turned.moments.hu())):
        if image.match_shapes(a, b) > 1e-4:
            return False

    for bad in (lambda: image.match_shapes((1, 2), blobs[0]), lambda: image.match_shapes(blobs[0], 7)):
        try:
            bad()
            return False
        except (ValueError, TypeError):
            pass

    # Histograms match themselves and scaled copies, and don't match ones they don't overlap.
    if image.match_histograms([1, 2, 3], [2, 4, 6]) > 1e-3 or abs(image.match_histograms([1, 0], [0, 1]) - 1) > 1e-3:
        return False
    if abs(image.match_histograms([1, 1, 0, 0], [0, 1, 1, 0]) - math.sqrt(0.5)) > 1e-3:
        return False
    gray = image.Image(32, 32, image.GRAYSCALE)
    gray.draw_rectangle((0, 0, 16, 32), color=200, fill=True)
    color = image.Image(32, 32, image.RGB565)
    color.draw_rectangle((0, 0, 16, 32), color=(255, 0, 0), fill=True)
    if image.match_histograms(gray.get_histogram(), gray.get_histogram()) > 1e-3:
        return False
    if image.match_histograms(color.get_histogram(), color.get_histogram()) > 1e-3:
        return False
    if image.match_histograms(gray.get_histogram(), gray.get_histogram().bins()) > 1e-3:
        return False
    for bad in (lambda: image.match_histograms(gray.get_histogram(), color.get_histogram()),
                lambda: image.match_histograms([1, 2], [1, 2, 3])):
        try:
            bad()
            return False
        except (ValueError, TypeError):
            pass

    return True
