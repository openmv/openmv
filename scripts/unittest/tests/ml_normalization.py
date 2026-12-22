def unittest(data_path, temp_path):
    # Normalization converts the input image in place, in the model's input tensor. Check that it
    # gives the same tensor as a conversion into a separate buffer, also for odd by odd RGB inputs,
    # where its RGB565 image has to be moved to stay 2-byte aligned.
    try:
        import image
        from ml.preprocessing import Normalization
    except ImportError:
        return "skip"

    hints = image.BILINEAR | image.CENTER | image.SCALE_ASPECT_IGNORE | image.BLACK_BACKGROUND

    for w, h in ((127, 127), (31, 17), (5, 3), (64, 64)):
        # Every pixel different, so a shift or a lost pixel shows.
        src = image.Image(w, h, image.RGB565)

        for y in range(h):
            for x in range(w):
                src.set_pixel((x, y), ((x * 7) & 255, (y * 5) & 255, ((x + y) * 3) & 255))

        for dtype in (ord('B'), ord('b')):
            # The input tensor, exactly the size of the model's.
            tensor = bytearray(w * h * 3)
            Normalization()(src)(tensor, (1, h, w, 3), dtype)

            ref_img = image.Image(w, h, image.RGB565)
            ref_img.draw_image(src, 0, 0, roi=(0, 0, w, h), hint=hints)
            ref = bytearray(w * h * 3)
            ref_img.to_ndarray(dtype, buffer=ref)

            if tensor != ref:
                return False

    return True
