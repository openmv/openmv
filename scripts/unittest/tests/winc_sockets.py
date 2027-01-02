def unittest(data_path, temp_path):
    # The WINC1500 socket contract: non-blocking connect, poll() readiness, the EOF
    # latch, asyncio over plain and TLS streams, and the errno a timed-out call
    # reports. Runs only on a board with the shield, so it skips in CI (QEMU has no
    # WINC). To run it by hand, put the network next to run.py as winc_config.py:
    #
    #     SSID = "..."
    #     KEY = "..."
    #
    # and run the suite with the board on a network that reaches example.com.
    import network

    if not hasattr(network, "WINC"):
        return "skip"
    try:
        import winc_config
    except ImportError:
        return "skip"
    try:
        nic = network.WINC()
    except OSError:
        return "skip"  # no shield on this board

    import errno
    import select
    import socket
    import ssl
    import time
    import asyncio

    EINPROGRESS = getattr(errno, "EINPROGRESS", 115)
    EAGAIN = getattr(errno, "EAGAIN", 11)
    ETIMEDOUT = getattr(errno, "ETIMEDOUT", 110)
    POLLHUP = getattr(select, "POLLHUP", 16)

    HOST, REQUEST = "example.com", b"GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n"

    def wait_connected(timeout_ms=20000):
        t0 = time.ticks_ms()
        while not nic.isconnected():
            if time.ticks_diff(time.ticks_ms(), t0) > timeout_ms:
                return False
            time.sleep_ms(200)
        return True

    nic.connect(winc_config.SSID, key=winc_config.KEY)
    if not wait_connected():
        print("winc: no connection to", winc_config.SSID)
        return False

    addr = socket.getaddrinfo(HOST, 80)[0][-1]

    def connect(timeout=5):
        s = socket.socket()
        s.settimeout(timeout)
        s.connect(addr)
        return s

    def events(s, mask, timeout_ms):
        p = select.poll()
        p.register(s, mask)
        ev = p.poll(timeout_ms)
        return ev[0][1] if ev else 0

    # A WINC driver from before pollable sockets answers the poll ioctl with EIO. The ioctl
    # reaches the driver only once the socket has a NIC, so probe a connected one.
    s = connect()
    try:
        events(s, select.POLLOUT, 0)
    except OSError as e:
        if e.errno == errno.EIO:
            return "skip"
        raise
    finally:
        s.close()

    def http_blocking():
        s = connect()
        s.send(REQUEST)
        d = s.recv(64)
        s.close()
        return d.startswith(b"HTTP/1.")

    def nonblocking_connect():
        # The connect completes in the background; the socket turns writable when it has.
        s = socket.socket()
        s.setblocking(False)
        try:
            s.connect(addr)
        except OSError as e:
            if e.errno != EINPROGRESS:
                s.close()
                return False
        writable = events(s, select.POLLOUT, 5000) & select.POLLOUT
        s.setblocking(True)
        s.settimeout(5)
        s.send(REQUEST)
        d = s.recv(64)
        s.close()
        return bool(writable) and d.startswith(b"HTTP/1.")

    def poll_readable():
        # Nothing to read until the server answers; readable once it has.
        s = connect()
        early = events(s, select.POLLIN, 0) & select.POLLIN
        s.send(REQUEST)
        late = events(s, select.POLLIN, 5000) & select.POLLIN
        d = s.recv(64)
        s.close()
        return not early and bool(late) and d.startswith(b"HTTP/1.")

    def eof_latch():
        # Once the server closes, recv() keeps returning b"" and poll() keeps reporting it.
        s = connect()
        s.send(REQUEST)
        while s.recv(512):
            pass
        again = s.recv(16)
        ev = events(s, select.POLLIN, 1000)
        s.close()
        return again == b"" and bool(ev & (select.POLLIN | POLLHUP))

    async def http_async(port, ctx=None):
        r, w = await asyncio.wait_for(asyncio.open_connection(HOST, port, ssl=ctx), 10)
        w.write(REQUEST)
        await w.drain()
        line = await asyncio.wait_for(r.readline(), 10)
        w.close()
        await w.wait_closed()
        return line.startswith(b"HTTP/1.")

    def asyncio_plain():
        return asyncio.run(http_async(80))

    def asyncio_tls():
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.verify_mode = ssl.CERT_NONE
        return asyncio.run(http_async(443, ctx))

    def idle_listener():
        # A listening socket nobody dials is not readable.
        ls = socket.socket()
        ls.bind(("0.0.0.0", 7777))
        ls.listen(1)
        ev = events(ls, select.POLLIN, 500)
        ls.close()
        return ev == 0

    def recv_etimedout():
        # A timed-out call on a socket with a timeout says so (not EAGAIN, which a TLS
        # handshake takes as "no data yet" and retries forever).
        s = connect(1)
        try:
            s.recv(16)
            return False
        except OSError as e:
            return e.errno == ETIMEDOUT
        finally:
            s.close()

    def recv_eagain():
        # The same call on a non-blocking socket says EAGAIN: the caller polls and retries.
        s = connect()
        s.setblocking(False)
        try:
            s.recv(16)
            return False
        except OSError as e:
            return e.errno == EAGAIN
        finally:
            s.close()

    def reconnect():
        nic.disconnect()
        time.sleep(1)
        dropped = not nic.isconnected()
        nic.connect(winc_config.SSID, key=winc_config.KEY)
        return dropped and wait_connected() and http_blocking()

    ok = True
    for test in (http_blocking, nonblocking_connect, poll_readable, eof_latch, asyncio_plain,
                 asyncio_tls, idle_listener, recv_etimedout, recv_eagain, reconnect):
        try:
            passed = test()
        except Exception as e:
            passed = False
            print("winc:", test.__name__, "raised", repr(e))
        if not passed:
            print("winc:", test.__name__, "FAILED")
            ok = False
    return ok
