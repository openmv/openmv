def unittest(data_path, temp_path):
    import image
    import umalloc

    # Load an RGB565 image into the frame buffer
    img = image.Image(data_path + "/shapes.ppm", copy_to_fb=True)
    persist_count = umalloc.stats()[2]

    if img.format() != image.RGB565:
        return False

    # Grow it in place beyond any frame buffer: this must fail
    try:
        img.to_rgb565(x_scale=64, y_scale=64)
        return False
    except OSError:
        pass

    # The frame buffer is freed, and the image cleared
    if umalloc.stats()[2] != persist_count - 1:
        return False

    if img.width() != 0 or img.height() != 0:
        return False

    # Load the image into the frame buffer again and grow it in place within limits
    img = image.Image(data_path + "/shapes.ppm", copy_to_fb=True)
    img_copy = img.copy()
    img.to_rgb565(x_scale=2, y_scale=2)

    if umalloc.stats()[2] != persist_count:
        return False

    if img.width() != 320 or img.height() != 240:
        return False

    if img.bytearray() != img_copy.to_rgb565(x_scale=2, y_scale=2, copy=True).bytearray():
        return False

    # Compress an image into the frame buffer and decode it in place, growing the frame buffer
    img = image.Image(data_path + "/shapes.ppm").to_jpeg(copy_to_fb=True)
    img_copy = img.copy()
    img.to_rgb565(x_scale=2, y_scale=2)

    if img.width() != 320 or img.height() != 240 or img.format() != image.RGB565:
        return False

    if img.bytearray() != img_copy.to_rgb565(x_scale=2, y_scale=2, copy=True).bytearray():
        return False

    return True
