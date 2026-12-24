def unittest(data_path, temp_path):
    import image
    import time

    # Exceptions caught by callbacks that run while find_blobs() holds its UMA
    # blocks must not free them.
    img = image.Image(320, 240, image.GRAYSCALE)
    for x in range(0, 320, 16):
        img.draw_rectangle((x, 0, 8, 240), color=255, fill=True)

    ref = len(img.find_blobs([(128, 255)], merge=False))

    def threshold_cb(blob):
        try:
            raise ValueError
        except ValueError:
            pass
        return True

    for i in range(20):
        if len(img.find_blobs([(128, 255)], merge=False, threshold_cb=threshold_cb)) != ref:
            return False

    # The same for the truth value of a callback's result.
    class Truthy:
        def __bool__(self):
            return threshold_cb(None)

    for i in range(20):
        if len(img.find_blobs([(128, 255)], merge=False, threshold_cb=lambda b: Truthy())) != ref:
            return False

    try:
        from machine import Timer
        timer = Timer(-1, freq=1000, callback=lambda t: threshold_cb(None))
    except Exception:
        return True  # No soft timers on this port.

    try:
        t0 = time.ticks_ms()
        while time.ticks_diff(time.ticks_ms(), t0) < 2000:
            if len(img.find_blobs([(128, 255)], merge=False)) != ref:
                return False
    finally:
        timer.deinit()

    # Blocks leaked by exceptions caught in callbacks must still be collected.
    import umalloc

    def raise_cb(blob):
        raise ValueError

    def leak_cb(t):
        try:
            img.find_blobs([(128, 255)], threshold_cb=raise_cb)
        except ValueError:
            pass

    used = umalloc.stats()[0]
    timer = Timer(-1, freq=200, callback=leak_cb)
    try:
        t0 = time.ticks_ms()
        while time.ticks_diff(time.ticks_ms(), t0) < 2000:
            time.sleep_ms(1)
    finally:
        timer.deinit()

    # The collect runs on the VM's next branch after the callback.
    for i in range(10):
        time.sleep_ms(1)

    return umalloc.stats()[0] == used
