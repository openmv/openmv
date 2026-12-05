def unittest(data_path, temp_path):
    import image
    import umalloc

    # Load an RGB565 image into the frame buffer
    img = image.Image(data_path + "/shapes.ppm", copy_to_fb=True)
    img_copy = img.copy()
    persist_count = umalloc.stats()[2]

    if img.format() != image.RGB565:
        return False

    # Grow it in place beyond any frame buffer: this must fail
    try:
        img.to_rgb565(x_scale=64, y_scale=64)
        return False
    except OSError:
        pass

    # The frame buffer must still hold the image
    if umalloc.stats()[2] != persist_count:
        return False

    if img.width() != 160 or img.height() != 120 or img.format() != image.RGB565:
        return False

    if img.bytearray() != img_copy.bytearray():
        return False

    # Grow it in place within limits
    img.to_rgb565(x_scale=2, y_scale=2)

    if img.width() != 320 or img.height() != 240:
        return False

    return True
