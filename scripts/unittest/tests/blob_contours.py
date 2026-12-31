def unittest(data_path, temp_path):
    # Checks blob contours and holes against the pixels at the edges of each blob, and that drawing them
    # filled gives back the blobs.
    import image
    import math

    W = 64
    H = 48

    def inside(points, x, y):
        # On an edge, or inside by the number of edges crossing the row to the right.
        result = False
        for i in range(len(points)):
            p = points[i]
            q = points[(i + 1) % len(points)]
            cross = (q[0] - p[0]) * (y - p[1]) - (q[1] - p[1]) * (x - p[0])
            if cross == 0 and min(p[0], q[0]) <= x <= max(p[0], q[0]) and min(p[1], q[1]) <= y <= max(p[1], q[1]):
                return True
            if (p[1] > y) != (q[1] > y) and x < p[0] + (y - p[1]) * (q[0] - p[0]) / (q[1] - p[1]):
                result = not result
        return result

    # The directions of the steps of a contour, clockwise from +x.
    steps = [(1, 0), (1, 1), (0, 1), (-1, 1), (-1, 0), (-1, -1), (0, -1), (1, -1)]

    src = image.Image(W, H, image.GRAYSCALE)
    src.clear()
    src.draw_rectangle((2, 2, 14, 8), color=255, fill=True)
    src.draw_circle((30, 12, 9), color=255, fill=True)
    src.draw_circle((30, 12, 4), color=0, fill=True)
    src.draw_circle((30, 12, 1), color=255, fill=True)          # An island in a hole.
    src.draw_rectangle((2, 20, 22, 22), color=255, fill=True)    # Two holes, one only split by a corner.
    src.draw_rectangle((5, 23, 6, 6), color=0, fill=True)
    src.draw_rectangle((5, 31, 6, 6), color=0, fill=True)
    src.draw_rectangle((11, 37, 6, 2), color=0, fill=True)
    src.draw_rectangle((40, 25, 18, 14), color=255, fill=True)   # A notch, which isn't a hole.
    src.draw_rectangle((45, 25, 8, 9), color=0, fill=True)
    src.draw_line((45, 2, 60, 20), color=255)
    r = 7
    for i in range(60):
        r = (r * 1103515245 + 12345) & 0x7FFFFFFF
        src.set_pixel((r % W, (r >> 8) % H), color=255)
    src.binary([(128, 255)])  # Drawing antialiases edges.

    mask = bytearray(W * H)
    for y in range(H):
        for x in range(W):
            mask[y * W + x] = src.get_pixel((x, y)) > 127

    def neighbors(conn, w):
        n = [1, -1, w, -w]
        return n + [w + 1, w - 1, -w + 1, -w - 1] if conn == 8 else n

    def label(grid, w, h, conn):
        # Labels the connected regions of the set pixels of a grid with a 1 pixel border of unset pixels.
        labels = [0] * (w * h)
        count = 0
        for i in range(w * h):
            if grid[i] and not labels[i]:
                count += 1
                labels[i] = count
                stack = [i]
                while stack:
                    j = stack.pop()
                    for d in neighbors(conn, w):
                        if grid[j + d] and not labels[j + d]:
                            labels[j + d] = count
                            stack.append(j + d)
        return labels, count

    def edges(pixels, conn):
        # The outer edge and each hole's edge, as sets of the blob's pixels next to them.
        x0 = min(p[0] for p in pixels) - 1
        y0 = min(p[1] for p in pixels) - 1
        w = max(p[0] for p in pixels) - x0 + 2
        h = max(p[1] for p in pixels) - y0 + 2
        # The background of the box, with a border of blob pixels to stop the fill.
        grid = bytearray(b"\x01" * ((w + 2) * (h + 2)))
        for x, y in pixels:
            grid[(y - y0 + 1) * (w + 2) + (x - x0 + 1)] = 0
        for i in range(w + 2):
            grid[i] = grid[(h + 1) * (w + 2) + i] = 0
        for j in range(h + 2):
            grid[j * (w + 2)] = grid[j * (w + 2) + w + 1] = 0
        labels, count = label(grid, w + 2, h + 2, 12 - conn)
        borders = [set() for i in range(count + 1)]
        for x, y in pixels:
            i = (y - y0 + 1) * (w + 2) + (x - x0 + 1)
            for d in neighbors(12 - conn, w + 2):
                borders[labels[i + d]].add((x, y))
        outer = labels[(w + 2) + 1]
        return borders[outer], [borders[i] for i in range(1, count + 1) if i != outer]

    padded = bytearray((W + 2) * (H + 2))
    for y in range(H):
        for x in range(W):
            padded[(y + 1) * (W + 2) + x + 1] = mask[y * W + x]

    for conn in (4, 8):
        blobs = src.find_blobs([(128, 255)], x_stride=1, pixels_threshold=1, area_threshold=1,
                               connectivity=conn, contours=True, holes=True)
        labels, count = label(padded, W + 2, H + 2, conn)
        regions = [[] for i in range(count + 1)]
        for i in range(len(labels)):
            if labels[i]:
                regions[labels[i]].append((i % (W + 2) - 1, i // (W + 2) - 1))
        if len(blobs) != count:
            return False

        for b in blobs:
            # The blob's pixels, by its top-left pixel, where its outer contour starts.
            x, y = list(b.contours[0])[0]
            pixels = regions[labels[(y + 1) * (W + 2) + x + 1]]
            if (len(pixels) != b.pixels) or (min(p[1] for p in pixels) != y):
                return False
            outer, holes = edges(pixels, conn)
            contours = b.contours
            if len(contours) != 1 + len(holes) or contours[0].hole or not all(c.hole for c in contours[1:]):
                return False
            if set(contours[0]) != outer:
                return False
            if sorted(sorted(c) for c in holes) != sorted(sorted(set(c)) for c in contours[1:]):
                return False
            for c in contours:
                points = list(c)
                if len(points) != len(c):
                    return False
                # Each step is to a neighbor, around and back to the start.
                dirs = []
                for i in range(len(points) if len(points) > 1 else 0):
                    dx = points[(i + 1) % len(points)][0] - points[i][0]
                    dy = points[(i + 1) % len(points)][1] - points[i][1]
                    if max(abs(dx), abs(dy)) != 1 or (conn == 4 and abs(dx) + abs(dy) != 1):
                        return False
                    dirs.append(steps.index((dx, dy)))
                # A 4-connected step that turns right, away from the blob, cuts the corner before it.
                straight = 0
                diagonal = 0
                corner = -1
                for d in dirs:
                    if conn == 8:
                        diagonal += d & 1
                        straight += 1 - (d & 1)
                    elif corner >= 0 and (d - corner) & 7 == 2:
                        diagonal += 1
                        corner = -1
                    else:
                        straight += corner >= 0
                        corner = d
                straight += corner >= 0
                if abs(straight + diagonal * math.sqrt(2) - c.arc_length) > 1e-3:
                    return False

                # The area of the polygon through the points, and the points on or inside it.
                area = 0
                for i in range(len(points)):
                    p = points[i]
                    q = points[(i + 1) % len(points)]
                    area += p[0] * q[1] - q[0] * p[1]
                if abs(abs(area) / 2 - c.area) > 1e-3:
                    return False
                if not all(c.contains(p) for p in points):
                    return False
                xs = [p[0] for p in points]
                ys = [p[1] for p in points]
                for y in range(min(ys) - 1, max(ys) + 2):
                    for x in range(min(xs) - 1, max(xs) + 2):
                        if c.contains((x, y)) != inside(points, x, y):
                            return False

        # Drawing the contours filled gives back every pixel.
        out = image.Image(W, H, image.GRAYSCALE)
        out.clear()
        for b in blobs:
            out.draw_contours(b, color=255, fill=True)
        for y in range(H):
            for x in range(W):
                if (out.get_pixel((x, y)) > 127) != mask[y * W + x]:
                    return False

    # Approximation keeps the corners of shapes, and only them.
    shapes = image.Image(W, H, image.GRAYSCALE)
    shapes.clear()
    shapes.draw_rectangle((3, 3, 20, 12), color=255, fill=True)
    for y in range(20):
        shapes.draw_line((40 + (20 - y) // 2, 5 + y, 60 - (20 - y) // 2, 5 + y), color=255)
    full = shapes.find_blobs([(128, 255)], contours=True, connectivity=8)
    # Holes and approx are settings of contours, which do nothing without it.
    if any(b.contours is not None for b in shapes.find_blobs([(128, 255)], holes=True, approx=2)):
        return False

    approx = shapes.find_blobs([(128, 255)], contours=True, approx=2, connectivity=8)
    if [len(b.contours[0]) for b in approx] != [4, 3]:
        return False
    for f, a in zip(full, approx):
        c = a.contours[0]
        if list(c) != f.contours[0].approx_poly(2) or c.arc_length != f.contours[0].arc_length:
            return False
        if c[0] != list(c)[0] or c[-1] != list(c)[-1]:
            return False

    # Contours are only there when asked for, and only approximated ones can be indexed.
    if shapes.find_blobs([(128, 255)])[0].contours is not None:
        return False
    for bad in (lambda: full[0].contours[0][0], lambda: shapes.draw_contours(shapes.find_blobs([(128, 255)])[0]),
                lambda: shapes.draw_contours([1])):
        try:
            bad()
            return False
        except (TypeError, ValueError):
            pass

    # Convexity defects: none for a square, and one for a notch, at its bottom and as deep as it is.
    shape = image.Image(W, H, image.GRAYSCALE)
    shape.clear()
    shape.draw_rectangle((10, 10, 30, 20), color=255, fill=True)
    square = shape.find_blobs([(128, 255)], contours=True)[0].contours[0]
    shape.draw_rectangle((20, 10, 6, 8), color=0, fill=True)
    notched = shape.find_blobs([(128, 255)], contours=True)[0].contours[0]
    if square.defects() or square.area != 29 * 19:
        return False
    d = notched.defects()
    if len(d) != 1 or d[0].far[1] != 18 or abs(d[0].depth - 8) > 0.01 or d[0].start[1] != 10 or d[0].end[1] != 10:
        return False
    if notched.defects(9) or not notched.contains((15, 15)) or notched.contains((22, 12)):
        return False

    return True
