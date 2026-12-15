def unittest(data_path, temp_path):
    # Checks that merged blobs have the same values as one blob of all of their pixels.
    import image
    import math

    W = 80
    H = 60
    thresholds = [(90, 110), (190, 210)]

    img = image.Image(W, H, image.GRAYSCALE)
    img.clear()
    # Rectangles don't antialias, so each pixel is 0, 100 or 200.
    for x, y, w, h, c in ((2, 2, 10, 6, 100), (14, 3, 6, 8, 200), (22, 2, 5, 5, 100),
                          (40, 5, 12, 12, 200), (43, 8, 6, 6, 0), (54, 6, 4, 10, 100),
                          (5, 30, 3, 20, 200), (10, 30, 3, 20, 200), (15, 30, 3, 20, 100),
                          (30, 40, 20, 4, 100), (30, 46, 20, 4, 200), (60, 30, 15, 25, 100),
                          (63, 33, 4, 4, 0), (69, 45, 3, 6, 0), (64, 20, 2, 2, 200)):
        img.draw_rectangle((x, y, w, h), color=c, fill=True)
    r = 99
    for i in range(40):
        r = (r * 1103515245 + 12345) & 0x7FFFFFFF
        img.set_pixel((r % W, (r >> 8) % H), color=100 if (r >> 4) & 1 else 200)

    index = bytearray(W * H)  # 1 + the threshold of each pixel, or 0.
    for y in range(H):
        for x in range(W):
            p = img.get_pixel((x, y))
            for i, (lo, hi) in enumerate(thresholds):
                if lo <= p <= hi:
                    index[y * W + x] = i + 1
                    break

    steps = {
        4: ((1, 0), (-1, 0), (0, 1), (0, -1)),
        8: ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (-1, 1), (1, -1), (-1, -1)),
    }

    def components(code, connectivity):
        seen = bytearray(W * H)
        out = []
        for y in range(H):
            for x in range(W):
                if index[y * W + x] == code and not seen[y * W + x]:
                    seen[y * W + x] = 1
                    stack = [(x, y)]
                    pixels = []
                    while stack:
                        px, py = stack.pop()
                        pixels.append((px, py))
                        for dx, dy in steps[connectivity]:
                            nx = px + dx
                            ny = py + dy
                            if 0 <= nx < W and 0 <= ny < H and index[ny * W + nx] == code and not seen[ny * W + nx]:
                                seen[ny * W + nx] = 1
                                stack.append((nx, ny))
                    out.append(pixels)
        return out

    def rect_of(pixels):
        xs = [p[0] for p in pixels]
        ys = [p[1] for p in pixels]
        return (min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1)

    def near(a, b, margin):
        # Blobs merge when their hulls a and b overlap, or are within margin pixels, with touching pixels
        # 0 apart.

        def apart_on(ax, ay):
            pa = [x * ax + y * ay for x, y in a]
            pb = [x * ax + y * ay for x, y in b]
            return max(pa) < min(pb) or max(pb) < min(pa)

        def overlaps():
            # No edge's normal separates them, nor the direction of a hull that is a line.
            tested = False
            for p in (a, b):
                for i in range(len(p) if len(p) > 1 else 0):
                    dx = p[(i + 1) % len(p)][0] - p[i][0]
                    dy = p[(i + 1) % len(p)][1] - p[i][1]
                    if apart_on(-dy, dx) or (len(p) == 2 and apart_on(dx, dy)):
                        return False
                    tested = True
            return tested

        if overlaps():
            return True

        limit = (margin + 1) ** 2 + 1
        for p, q in ((a, b), (b, a)):
            for c in p:
                for j in range(len(q)):
                    s = q[j]
                    e = q[(j + 1) % len(q)]
                    ex = e[0] - s[0]
                    ey = e[1] - s[1]
                    px = c[0] - s[0]
                    py = c[1] - s[1]
                    t = px * ex + py * ey
                    n = ex * ex + ey * ey
                    if t <= 0:
                        d = px * px + py * py
                    elif t >= n:
                        d = (c[0] - e[0]) ** 2 + (c[1] - e[1]) ** 2
                    else:
                        d = (px * ey - py * ex) ** 2 / n
                    if d <= limit:
                        return True
        return False

    def hull(points):
        points = sorted(set(points), key=lambda p: (p[1], p[0]))
        if len(points) < 3:
            return points

        def cross(o, a, b):
            return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

        out = []
        for chain in (points, list(reversed(points))):
            part = []
            for p in chain:
                while len(part) >= 2 and cross(part[-2], part[-1], p) <= 0:
                    part.pop()
                part.append(p)
            out += part[:-1]
        return out

    def shoelace(points):
        n = len(points)
        s = 0
        for i in range(n):
            s += points[i][0] * points[(i + 1) % n][1] - points[(i + 1) % n][0] * points[i][1]
        return abs(s) / 2

    def gcd(a, b):
        while b:
            a, b = b, a % b
        return a

    def solidity(points, n):
        # Pick's theorem gives the number of pixels in the hull.
        boundary = 0
        for i in range(len(points)):
            p = points[i]
            q = points[(i + 1) % len(points)]
            boundary += gcd(abs(q[0] - p[0]), abs(q[1] - p[1]))
        return min(n / (shoelace(points) + boundary / 2 + 1), 1)

    def extreme(points, dx, dy):
        best = max(x * dx + y * dy for x, y in points)
        on = [(x, y) for x, y in points if x * dx + y * dy == best]
        return (sum(p[0] for p in on) // len(on), sum(p[1] for p in on) // len(on))

    def min_area(points):
        # The smallest rectangle around a convex polygon has a side on one of its edges.
        best = 0
        n = len(points)
        for i in range(n):
            ex = points[(i + 1) % n][0] - points[i][0]
            ey = points[(i + 1) % n][1] - points[i][1]
            d = math.sqrt(ex * ex + ey * ey)
            if d:
                u = [(x * ex + y * ey) / d for x, y in points]
                v = [(y * ex - x * ey) / d for x, y in points]
                area = (max(u) - min(u)) * (max(v) - min(v))
                best = area if not best else min(best, area)
        return best

    def encloses(points, corners, tolerance):
        # Every point must be on the same side of each edge, give or take tolerance.
        sides = 0
        for i in range(4):
            ax, ay = corners[i]
            bx, by = corners[(i + 1) % 4]
            length = math.sqrt((bx - ax) ** 2 + (by - ay) ** 2) or 1
            for x, y in points:
                c = ((bx - ax) * (y - ay) - (by - ay) * (x - ax)) / length
                if c > tolerance:
                    sides |= 1
                if c < -tolerance:
                    sides |= 2
        return sides != 3

    def circle(points):
        # Welzl's algorithm, without the shuffle.
        def contains(c, p):
            return (p[0] - c[0]) ** 2 + (p[1] - c[1]) ** 2 <= c[2] ** 2 + 1e-3

        def two(a, b):
            cx = (a[0] + b[0]) / 2
            cy = (a[1] + b[1]) / 2
            return (cx, cy, math.sqrt((a[0] - cx) ** 2 + (a[1] - cy) ** 2))

        def three(a, b, c):
            d = 2 * (a[0] * (b[1] - c[1]) + b[0] * (c[1] - a[1]) + c[0] * (a[1] - b[1]))
            if not d:
                return max(two(a, b), two(a, c), two(b, c), key=lambda k: k[2])
            a2 = a[0] ** 2 + a[1] ** 2
            b2 = b[0] ** 2 + b[1] ** 2
            c2 = c[0] ** 2 + c[1] ** 2
            ux = (a2 * (b[1] - c[1]) + b2 * (c[1] - a[1]) + c2 * (a[1] - b[1])) / d
            uy = (a2 * (c[0] - b[0]) + b2 * (a[0] - c[0]) + c2 * (b[0] - a[0])) / d
            return (ux, uy, math.sqrt((a[0] - ux) ** 2 + (a[1] - uy) ** 2))

        c = (points[0][0], points[0][1], 0)
        for i in range(1, len(points)):
            if not contains(c, points[i]):
                c = (points[i][0], points[i][1], 0)
                for j in range(i):
                    if not contains(c, points[j]):
                        c = two(points[i], points[j])
                        for k in range(j):
                            if not contains(c, points[k]):
                                c = three(points[i], points[j], points[k])
        return c

    def hu(pixels):
        n = len(pixels)
        cx = sum(p[0] for p in pixels) / n
        cy = sum(p[1] for p in pixels) / n

        def nu(p, q):
            return sum((x - cx) ** p * (y - cy) ** q for x, y in pixels) / n ** (1 + (p + q) / 2)

        n20, n11, n02 = nu(2, 0), nu(1, 1), nu(0, 2)
        n30, n21, n12, n03 = nu(3, 0), nu(2, 1), nu(1, 2), nu(0, 3)
        a, b, c, d = n30 + n12, n21 + n03, n30 - 3 * n12, 3 * n21 - n03
        return (n20 + n02,
                (n20 - n02) ** 2 + 4 * n11**2,
                c**2 + d**2,
                a**2 + b**2,
                c * a * (a**2 - 3 * b**2) + d * b * (3 * a**2 - b**2),
                (n20 - n02) * (a**2 - b**2) + 4 * n11 * a * b,
                d * a * (a**2 - 3 * b**2) - c * b * (3 * a**2 - b**2))

    def bins(counts, n):
        n = min(n, len(counts))
        out = [0] * n
        for i, c in enumerate(counts):
            out[i * n // len(counts)] += c
        return out

    def key(contour):
        return (contour.hole, tuple(sorted(contour)))

    for connectivity in (4, 8):
        parts = []
        for code in (1, 2):
            for pixels in components(code, connectivity):
                parts.append((code, pixels))

        singles = img.find_blobs(thresholds, x_stride=1, pixels_threshold=1, area_threshold=1, contours=True,
                                 holes=True, connectivity=connectivity)
        if len(singles) != len(parts):
            return False

        def single_of(part):
            rect = rect_of(part[1])
            match = [s for s in singles if s.pixels == len(part[1]) and s.rect == rect]
            return match[0] if len(match) == 1 else None

        for margin in (0, 2, 6):
            # Merge the parts the same way: any two whose hulls are near, until none are. The hull of two
            # groups is the hull of their hulls.
            groups = [[p] for p in parts]
            hulls = [hull(p[1]) for p in parts]
            merged = True
            while merged:
                merged = False
                for i in range(len(groups)):
                    for j in range(i + 1, len(groups)):
                        if near(hulls[i], hulls[j], margin):
                            groups[i] += groups.pop(j)
                            hulls[i] = hull(hulls[i] + hulls.pop(j))
                            merged = True
                            break
                    if merged:
                        break

            for bins_max in (W, 7, 3, 1):
                blobs = img.find_blobs(thresholds, x_stride=1, pixels_threshold=1, area_threshold=1, merge=True,
                                       margin=margin, x_hist_bins_max=bins_max, y_hist_bins_max=bins_max,
                                       contours=True, holes=True, connectivity=connectivity)
                if len(blobs) != len(groups):
                    return False

                for group in groups:
                    pixels = [q for part in group for q in part[1]]
                    rect = rect_of(pixels)
                    match = [b for b in blobs if b.rect == rect]
                    if len(match) != 1:
                        return False
                    b = match[0]

                    # The histograms are the pixels of each column and row of the rectangle, binned.
                    cols = [0] * rect[2]
                    rows = [0] * rect[3]
                    for x, y in pixels:
                        cols[x - rect[0]] += 1
                        rows[y - rect[1]] += 1
                    if list(b.x_hist_bins) != bins(cols, bins_max) or list(b.y_hist_bins) != bins(rows, bins_max):
                        return False
                    if bins_max != W:
                        continue

                    n = len(pixels)
                    code = 0
                    for part in group:
                        code |= 1 << (part[0] - 1)
                    if b.pixels != n or b.count != len(group) or b.code != code:
                        return False

                    # The perimeter is the sum of those of the parts, which are each rounded.
                    if abs(b.perimeter - sum(single_of(part).perimeter for part in group)) > len(group) / 2:
                        return False

                    cx = sum(p[0] for p in pixels) / n
                    cy = sum(p[1] for p in pixels) / n
                    if abs(b.cxf - cx) > 1e-3 or abs(b.cyf - cy) > 1e-3:
                        return False
                    mu20 = sum((x - cx) ** 2 for x, y in pixels)
                    mu11 = sum((x - cx) * (y - cy) for x, y in pixels)
                    mu02 = sum((y - cy) ** 2 for x, y in pixels)
                    mu30 = sum((x - cx) ** 3 for x, y in pixels)
                    m = b.moments
                    for got, want in ((m.mu20, mu20), (m.mu11, mu11), (m.mu02, mu02), (m.mu30, mu30)):
                        if abs(got - want) > 1e-3 * max(1, abs(want)) + 1e-2:
                            return False
                    for got, want in zip(m.hu(), hu(pixels)):
                        if abs(got - want) > 1e-3 * abs(want) + 1e-6:
                            return False
                    codes = sorted(set(part[0] for part in group))
                    if len(codes) > 1:
                        # A color code points from the centroid of its first color to that of its last.
                        first = [q for part in group if part[0] == codes[0] for q in part[1]]
                        last = [q for part in group if part[0] == codes[-1] for q in part[1]]
                        dx = sum(p[0] for p in last) / len(last) - sum(p[0] for p in first) / len(first)
                        dy = sum(p[1] for p in last) / len(last) - sum(p[1] for p in first) / len(first)
                        d = abs(b.rotation - math.atan2(dy, dx)) % (2 * math.pi)
                        if min(d, 2 * math.pi - d) > 0.02:
                            return False
                    elif (abs(mu20 - mu02) + abs(mu11)) > 0.05 * (mu20 + mu02):
                        rot = (math.atan2(2 * mu11, mu20 - mu02) / 2) % math.pi
                        d = abs(b.rotation - rot) % math.pi
                        if min(d, math.pi - d) > 0.02:
                            return False

                    h = hull(pixels)
                    if sorted(h) != sorted(list(b.hull)):
                        return False
                    h = list(b.hull)
                    sides = ((-1, 0), (0, -1), (1, 0), (0, 1))
                    if tuple(b.corners) != tuple(extreme(h, dx, dy) for dx, dy in sides):
                        return False
                    # The min corners hold the hull and are about as small as the smallest rectangle.
                    if len(h) > 2:
                        corners = list(b.min_corners)
                        if not encloses(h, corners, 1.5):
                            return False
                        if shoelace(corners) > min_area(h) + rect[2] + rect[3] + 2:
                            return False
                    if abs(image.get_solidity(b) - solidity(h, n)) > 1e-4:
                        return False
                    c = image.get_enclosing_circle(b)
                    want = circle(h)
                    if abs(c[0] - want[0]) > 1 or abs(c[1] - want[1]) > 1 or abs(c[2] - want[2]) > 1:
                        return False

                    # The contours are those of each part.
                    want = []
                    for part in group:
                        want += [key(c) for c in single_of(part).contours]
                    if sorted(want) != sorted(key(c) for c in b.contours):
                        return False

    # A merge callback can refuse merges, and a threshold callback can drop blobs.
    parts = [pixels for code in (1, 2) for pixels in components(code, 4)]
    blobs = img.find_blobs(thresholds, x_stride=1, pixels_threshold=1, area_threshold=1, merge=True,
                           margin=6, merge_cb=lambda a, b: False)
    if len(blobs) != len(parts):
        return False
    blobs = img.find_blobs(thresholds, x_stride=1, pixels_threshold=1, area_threshold=1,
                           threshold_cb=lambda b: b.pixels > 5)
    if len(blobs) != len([p for p in parts if len(p) > 5]):
        return False

    # A callback that catches an exception must not free the buffers find_blobs is using.
    def catches(b):
        try:
            raise ValueError
        except ValueError:
            pass
        return True

    want = [(b.rect, b.pixels, len(b.contours)) for b in img.find_blobs(thresholds, contours=True, holes=True)]
    for i in range(5):
        got = img.find_blobs(thresholds, contours=True, holes=True, threshold_cb=catches,
                             merge_cb=lambda a, b: catches(a))
        if [(b.rect, b.pixels, len(b.contours)) for b in got] != want:
            return False

    # The functions that take a blob need its hull.
    for b in img.find_blobs(thresholds):
        for f in (image.get_solidity, image.get_convexity, image.get_enclosing_circle):
            try:
                f(tuple(b)[:23])
                return False
            except TypeError:
                pass

    # A negative margin is the same as 0.
    def summary(blobs):
        return sorted((b.rect, b.pixels, b.code) for b in blobs)

    if summary(img.find_blobs(thresholds, merge=True, margin=-3)) != summary(img.find_blobs(thresholds, merge=True)):
        return False

    # Color codes: patches that touch merge, and ones whose rectangles overlap but whose pixels are apart
    # don't. A seam between patches needs a margin, and the rotation points from the first color to the
    # last, all the way around.
    def code_image(shapes, margin=0):
        c = image.Image(60, 60, image.GRAYSCALE)
        c.clear()
        for shape, color in shapes:
            if len(shape) == 4:
                c.draw_rectangle(shape, color=color, fill=True)
            else:
                c.draw_line(shape[:4], color=color, thickness=shape[4])
        return c.find_blobs(thresholds, pixels_threshold=1, area_threshold=1, merge=True, margin=margin)

    for (dx, dy), angle in (((1, 0), 0), ((0, 1), 90), ((-1, 0), 180), ((0, -1), 270)):
        # The second color is 10 pixels from the first, in direction (dx, dy).
        blobs = code_image((((25, 25, 10, 10), 100), ((25 + dx * 10, 25 + dy * 10, 10, 10), 200)))
        if len(blobs) != 1 or blobs[0].code != 3:
            return False
        d = abs(math.degrees(blobs[0].rotation) - angle) % 360
        if min(d, 360 - d) > 1:
            return False

    if len(code_image((((10, 10, 40, 40, 2), 100), ((15, 10, 45, 40, 2), 200)))) != 2:
        return False
    seam = (((10, 10, 10, 10), 100), ((21, 10, 10, 10), 200))
    if len(code_image(seam)) != 2 or len(code_image(seam, margin=1)) != 1:
        return False

    # A bin can hold more pixels than fit in 16 bits.
    big = image.Image(320, 240, image.BINARY)
    big.draw_rectangle((0, 0, 320, 240), color=1, fill=True)
    for merge in (False, True):
        blobs = big.find_blobs([(1, 1)], merge=merge, x_hist_bins_max=1, y_hist_bins_max=2)
        if len(blobs) != 1 or blobs[0].x_hist_bins != [76800] or blobs[0].y_hist_bins != [38400, 38400]:
            return False

    return True
