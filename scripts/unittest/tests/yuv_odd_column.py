def unittest(data_path, temp_path):
    import image

    seed = [54321]

    def rand8():
        seed[0] = (seed[0] * 1103515245 + 12345) & 0x7FFFFFFF
        return (seed[0] >> 16) & 0xFF

    # Pixels converted from an odd start column must match the same pixels of a whole row.
    for w, h in ((37, 3), (64, 2), (8, 2), (3, 2)):
        data = bytearray(w * h * 2)
        for i in range(len(data)):
            data[i] = rand8()

        img = image.Image(w, h, image.YUV422, buffer=data)
        ref = img.to_rgb565(copy=True)

        for y in range(h):
            for x in range(w):
                if img.get_pixel((x, y), rgbtuple=True) != ref.get_pixel((x, y), rgbtuple=True):
                    return False

        for x in range(1, min(w, 6)):
            out = img.to_rgb565(roi=(x, 0, w - x, h), copy=True)
            for y in range(h):
                for i in range(w - x):
                    if out.get_pixel((i, y)) != ref.get_pixel((x + i, y)):
                        return False

    return True
