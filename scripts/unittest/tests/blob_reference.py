def unittest(data_path, temp_path):
    # Checks find_blobs() against a reference computed from the pixels of each blob.
    import image
    import math

    W = 80
    H = 60

    def scene(img):
        img.clear()
        img.draw_rectangle((4, 4, 20, 9), color=255, fill=True)
        img.draw_circle((45, 18, 11), color=255, fill=True)
        img.draw_circle((45, 18, 4), color=0, fill=True)
        img.draw_ellipse((20, 40, 15, 6, 30), color=255, fill=True)
        img.draw_line((60, 3, 75, 40), color=255)
        img.draw_rectangle((55, 45, 20, 12), color=255, fill=True)
        img.draw_rectangle((60, 45, 10, 8), color=0, fill=True)
        r = 4321
        for i in range(120):
            r = (r * 1103515245 + 12345) & 0x7FFFFFFF
            img.set_pixel((r % W, (r >> 8) % H), color=255)

    def components(mask, roi, conn):
        rx, ry, rw, rh = roi
        seen = bytearray(W * H)
        offsets = [(1, 0), (-1, 0), (0, 1), (0, -1)]
        if conn == 8:
            offsets += [(1, 1), (1, -1), (-1, 1), (-1, -1)]
        out = []
        for y in range(ry, ry + rh):
            for x in range(rx, rx + rw):
                if mask[y * W + x] and not seen[y * W + x]:
                    seen[y * W + x] = 1
                    stack = [(x, y)]
                    pixels = []
                    while stack:
                        px, py = stack.pop()
                        pixels.append((px, py))
                        for dx, dy in offsets:
                            nx = px + dx
                            ny = py + dy
                            if rx <= nx < rx + rw and ry <= ny < ry + rh:
                                i = ny * W + nx
                                if mask[i] and not seen[i]:
                                    seen[i] = 1
                                    stack.append((nx, ny))
                    out.append(pixels)
        return out

    def hull(points):
        points = sorted(set(points), key=lambda p: (p[1], p[0]))
        if len(points) < 3:
            return points

        def cross(o, a, b):
            return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

        lower = []
        for p in points:
            while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
                lower.pop()
            lower.append(p)
        upper = []
        for p in reversed(points):
            while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
                upper.pop()
            upper.append(p)
        return lower[:-1] + upper[:-1]

    def roundness(a, b, c):
        div = math.sqrt(b * b + (a - c) * (a - c))
        s = b / div if div else 0
        k = (a - c) / div if div else 0
        add = (a + c) / 2
        r = [add + k * (a - c) / 2 + s * b / 2, add + k * (a - c) / 2 - s * b / 2,
             add - k * (a - c) / 2 + s * b / 2, add - k * (a - c) / 2 - s * b / 2]
        return min(r) / max(r) if max(r) else 0

    def close(a, b, tol):
        return abs(a - b) <= tol * max(1, abs(b))

    def check(blob, pixels):
        xs = [p[0] for p in pixels]
        ys = [p[1] for p in pixels]
        n = len(pixels)
        if blob.pixels != n or blob.rect != (min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1):
            return False
        cx = sum(xs) / n
        cy = sum(ys) / n
        if not (close(blob.cxf, cx, 1e-4) and close(blob.cyf, cy, 1e-4)):
            return False
        if abs(blob.cx - cx) > 0.51 or abs(blob.cy - cy) > 0.51:
            return False
        # Central moments, which are exact sums here.
        mu = {}
        for p, q in ((2, 0), (1, 1), (0, 2), (3, 0), (2, 1), (1, 2), (0, 3)):
            mu[(p, q)] = sum(((x - cx) ** p) * ((y - cy) ** q) for x, y in pixels)
        m = blob.moments
        for (p, q), v in mu.items():
            if not close(getattr(m, "mu%d%d" % (p, q)), v, 1e-3 if p + q == 2 else 1e-2):
                if abs(getattr(m, "mu%d%d" % (p, q)) - v) > 1e-2 * max(1, n ** (1 + (p + q) / 2)):
                    return False
        if not close(blob.roundness, roundness(mu[(2, 0)], mu[(1, 1)], mu[(0, 2)]), 1e-3):
            return False
        # The rotation is only defined for shapes longer one way than the other.
        if abs(mu[(2, 0)] - mu[(0, 2)]) + abs(mu[(1, 1)]) > 0.05 * (mu[(2, 0)] + mu[(0, 2)]):
            r = (math.atan2(2 * mu[(1, 1)], mu[(2, 0)] - mu[(0, 2)]) / 2) % math.pi
            d = abs(blob.rotation - r) % math.pi
            if min(d, math.pi - d) > 0.02:
                return False
        h = hull(pixels)
        if sorted(h) != sorted(list(blob.hull)):
            return False
        # The extreme points, in the middle of a flat side.
        for i, (dx, dy) in enumerate(((-1, 0), (0, -1), (1, 0), (0, 1))):
            best = max(p[0] * dx + p[1] * dy for p in h)
            side = [p for p in h if p[0] * dx + p[1] * dy == best]
            if blob.corners[i] != (sum(p[0] for p in side) // len(side), sum(p[1] for p in side) // len(side)):
                return False
        return True

    gray = image.Image(W, H, image.GRAYSCALE)
    scene(gray)
    gray.binary([(128, 255)])  # Drawing antialiases edges.
    mask = bytearray(W * H)
    for y in range(H):
        for x in range(W):
            mask[y * W + x] = gray.get_pixel((x, y)) > 127

    images = (
        (gray, [(128, 255)]),
        (gray.to_rgb565(copy=True), [(50, 100, -128, 127, -128, 127)]),
        (gray.to_bitmap(copy=True), [(1, 1)]),
    )

    for img, thresholds in images:
        for conn in (4, 8):
            for roi in ((0, 0, W, H), (7, 5, 60, 45)):
                for x_stride, y_stride in ((1, 1), (3, 2)):
                    blobs = img.find_blobs(thresholds, roi=roi, x_stride=x_stride, y_stride=y_stride,
                                           pixels_threshold=1, area_threshold=1, connectivity=conn)
                    expected = []
                    for pixels in components(mask, roi, conn):
                        # Only blobs with a pixel on the stride grid are found.
                        for x, y in pixels:
                            if ((y - roi[1]) % y_stride == 0) and ((x - roi[0] - (y % x_stride)) % x_stride == 0):
                                expected.append(pixels)
                                break
                    if len(blobs) != len(expected):
                        return False
                    # Every value is checked once per image and connectivity, the others only need the
                    # right blobs.
                    deep = (x_stride == 1) and (roi[2] == W)
                    for blob in blobs:
                        match = [p for p in expected if min(q[1] for q in p) == blob.y
                                 and min(q[0] for q in p) == blob.x and len(p) == blob.pixels]
                        if not match or (deep and not check(blob, match[0])):
                            return False
    return True
