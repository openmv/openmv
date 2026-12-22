def unittest(data_path, temp_path):
    # image.Image(buffer=...) rejects buffers that aren't aligned to the pixel size: 2 bytes for
    # RGB565 and YUV422, 4 for binary (32-bit rows). Byte formats and compressed images take any
    # address, and aligned buffers are accepted.
    import image

    w, h = 16, 8
    buf = bytearray(w * h * 2 + 8)
    mv = memoryview(buf)

    def accepted(pixformat, offset):
        try:
            image.Image(w, h, pixformat, buffer=mv[offset:])
            return True
        except ValueError:
            return False

    # 2-byte formats: even offsets only.
    for pixformat in (image.RGB565, image.YUV422):
        if not accepted(pixformat, 0) or not accepted(pixformat, 2):
            return False

        if accepted(pixformat, 1) or accepted(pixformat, 3):
            return False

    # Binary: 4-byte offsets only.
    if not accepted(image.BINARY, 0) or not accepted(image.BINARY, 4):
        return False

    for offset in (1, 2, 3):
        if accepted(image.BINARY, offset):
            return False

    # Byte formats: any offset.
    for pixformat in (image.GRAYSCALE, image.BAYER):
        for offset in (0, 1, 2, 3):
            if not accepted(pixformat, offset):
                return False

    # Compressed images are byte streams: any offset.
    if not accepted(image.JPEG, 1):
        return False

    # The ndarray path checks it too.
    try:
        from ulab import numpy as np
    except ImportError:
        return True

    a = np.zeros((h, w, 3), dtype=np.float)

    image.Image(a, buffer=mv[0:])

    try:
        image.Image(a, buffer=mv[1:])
        return False
    except ValueError:
        pass

    return True
