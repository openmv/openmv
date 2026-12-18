# This file is part of the OpenMV project.
#
# Copyright (c) 2013-2026 Ibrahim Abdelkader <iabdalkader@openmv.io>
# Copyright (c) 2013-2026 Kwabena W. Agyeman <kwagyeman@openmv.io>
#
# This work is licensed under the MIT license, see the file LICENSE for details.
#
# rtsp - RTSP server streaming MJPEG video (rtsp_audio adds microphone
# audio, rtsp_h264 adds H.264) over TCP-interleaved or UDP RTP.
#
# Pull: the server runs the loop and asks for frames while a client watches.
#
#   server = rtsp.rtsp_server(network_if)
#   server.stream(lambda p, s: csi0.snapshot())  # blocks
#
# Push: your loop hands the server frames, so the same loop can do other
# work too (e.g. record). write() never waits on the network: it services
# it, then queues the frame, or drops it if the client is too slow.
#
#   server.start()
#   while True:
#       server.write(csi0.snapshot())
#
# With asyncio, await stream_async() (pull), or call write() (or poll())
# from a task (push): neither waits on the network unless a frame is larger
# than buffer_size, so size it above your largest frame.
#
# One client is served at a time; a new client takes over from the previous
# one, so a client that vanished without closing its connection never
# blocks the server. Packets are assembled in a preallocated ring buffer
# that drains to the socket as fast as the client takes them, so streaming
# does not allocate per packet.

import image
import micropython
import random
import select
import socket
from array import array
from time import sleep_ms as _sleep_ms, ticks_diff as _ticks_diff, ticks_ms as _ticks_ms, ticks_us as _ticks_us

_MTU = 1400  # largest RTP payload (_pack() has it inline)
_PKT = _MTU + 16  # largest packet: $-framing + RTP header + payload
_REQUEST_MAX = 2048  # largest accepted RTSP request (headers + body)
_SESSION_TIMEOUT = 60  # seconds a UDP session outlives its control connection
_CONNECT_TIMEOUT = 10  # seconds a new connection has to send its first request


@micropython.viper
def _pack(dst: ptr8, src: ptr8, p: ptr32, aux: ptr8) -> int:
    # Packetize src[p[2]:p[3]] into interleaved RTP packets ($-framing +
    # RTP header + payload) laid back to back in dst[p[0]:p[1]], as many
    # whole packets as fit, in one call: per-packet Python allocates and
    # costs. Byte accesses only, so it is portable. p (see rtsp_server._p):
    #   0 ring offset (in/out)    1 ring end        2 source offset (in/out)
    #   3 source end              4 channel         5 sequence number (in/out)
    #   6 timestamp high 16 bits  7 timestamp low   8 ssrc
    #   9 payload type, | 0x80 to mark the last packet
    #   10 mode: 0 copy, 1 L16 (byteswap), 2 RFC 2435 JPEG, 3 H.264 FU-A
    #   11-13 mode specific: L16 source start, bytes-to-frames shift;
    #   JPEG scan start, type | w8 << 8 | h8 << 16, table bytes (aux);
    #   FU-A first fragment's offset, NAL header byte.
    o = int(p[0])
    end = int(p[1])
    i = int(p[2])
    n = int(p[3])
    seq = int(p[5])
    ts = (uint(p[6]) << 16) + uint(p[7])
    ssrc = uint(p[8])
    pt = int(p[9])
    mode = int(p[10])
    x0 = int(p[11])
    x1 = int(p[12])
    x2 = int(p[13])
    while i < n:
        pre = 0  # payload header bytes
        if mode == 2:
            pre = 8
            if i == x0:
                pre = 12 + x2
        elif mode == 3:
            pre = 2
        k = n - i
        if k > 1400 - pre:  # _MTU
            k = 1400 - pre
        if o + 16 + pre + k > end:
            break
        h = ptr8(int(dst) + o)
        h[0] = 0x24
        h[1] = int(p[4])
        h[2] = (12 + pre + k) >> 8
        h[3] = 12 + pre + k
        h[4] = 0x80
        h[5] = pt if i + k >= n else pt & 0x7F
        h[6] = seq >> 8
        h[7] = seq
        t = ts
        if mode == 1:
            t = ts + uint((i - x0) >> x1)
        h[8] = int(t >> 24)
        h[9] = int(t >> 16)
        h[10] = int(t >> 8)
        h[11] = int(t)
        h[12] = int(ssrc >> 24)
        h[13] = int(ssrc >> 16)
        h[14] = int(ssrc >> 8)
        h[15] = int(ssrc)
        q = ptr8(int(dst) + o + 16)
        if mode == 2:
            f = i - x0  # fragment offset
            q[0] = 0
            q[1] = f >> 16
            q[2] = f >> 8
            q[3] = f
            q[4] = x1
            q[5] = 255  # Q: tables in-band
            q[6] = x1 >> 8
            q[7] = x1 >> 16
            if pre > 8:
                q[8] = 0
                q[9] = 0
                q[10] = x2 >> 8
                q[11] = x2
                j = 0
                while j < x2:
                    q[12 + j] = aux[j]
                    j += 1
        elif mode == 3:
            q[0] = (x1 & 0xE0) | 28  # FU indicator
            fu = x1 & 0x1F
            if i == x0:
                fu |= 0x80
            if i + k >= n:
                fu |= 0x40
            q[1] = fu
        d = ptr8(int(q) + pre)
        s = ptr8(int(src) + i)
        j = 0
        if mode == 1:
            # L16 is big-endian, the microphone little-endian.
            while j < k:
                d[j] = s[j + 1]
                d[j + 1] = s[j]
                j += 2
        else:
            while j < k:
                d[j] = s[j]
                j += 1
        seq = (seq + 1) & 0xFFFF
        o += 16 + pre + k
        i += k
    p[0] = o
    p[2] = i
    p[5] = seq
    return o


class rtsp_server:
    _tracks = 1  # video only; rtsp_audio adds an audio track

    def __init__(self, network_if, port=554, send_timeout=10, buffer_size=16384):  # private
        self._send_timeout_ms = int(send_timeout * 1000)
        self._myip = network_if.ifconfig()[0]
        self._port = port
        self._setup_cb = None
        self._play_cb = None
        self._pause_cb = None
        self._teardown_cb = None
        self._pathname = ""
        self._session = random.getrandbits(30)
        self._transport_is_tcp = False
        self._playing = False
        self._playing_session = 0
        self._seq = [random.getrandbits(16), random.getrandbits(16)]
        self._ssrc = random.getrandbits(29)  # + track stays a small int
        self._lsock = None
        self._poller = None
        self._sock = None
        self._client_addr = ("0.0.0.0", 0)
        self._last_request = _ticks_ms()
        self._last_rx = self._last_request
        self._timeout = _CONNECT_TIMEOUT
        self._quality = 90
        self._spin = False  # the frame being sent waits for the client
        # RTP timestamps are 32-bit, past MicroPython's small ints (which
        # would allocate on every packet): media clocks are kept as small
        # ints below 2^28 (see _fold()), plus a per-track high half.
        self._ts_hi = [random.getrandbits(16), random.getrandbits(16)]
        self._last_ts = random.getrandbits(16)
        self._last_us = _ticks_us()
        # Per track (0=video, 1=audio): interleaved channel or UDP address.
        self._channels = [0, 2]
        self._udp_addr = [None, None]
        self._udp_sock = None
        self._track_setup = [False, False]
        # Outgoing ring of ready-to-send bytes (RTSP responses and
        # interleaved RTP packets), drained to the socket by poll(). A
        # packet is assembled in place, so it never wraps: data is
        # [tail, wrap) + [0, head) once the head has wrapped (wrap >= 0).
        self._size = max(buffer_size, 4 * _PKT)
        self._ring = bytearray(self._size)
        self._ring_mv = memoryview(self._ring)
        self._reset_ring()
        # Requests are accumulated in a fixed buffer, so a client sending
        # garbage or an endless line cannot grow the heap.
        self._rx = bytearray(_REQUEST_MAX)
        self._rx_mv = memoryview(self._rx)
        self._rx_n = 0
        self._rx_skip = 0  # bytes of an interleaved frame still to discard
        self._dqt = memoryview(bytearray(128))  # MJPEG quantization tables
        self._p = array("I", bytes(14 * 4))  # _pack() parameters
        print("IP Address:Port %s:%d\nRunning..." % (self._myip, port))

    def register_setup_cb(self, cb):  # public
        self._setup_cb = cb

    def register_play_cb(self, cb):  # public
        self._play_cb = cb

    def register_pause_cb(self, cb):  # public
        self._pause_cb = cb

    def register_teardown_cb(self, cb):  # public
        self._teardown_cb = cb

    # ------------------------------------------------------------------ #
    # Push API
    # ------------------------------------------------------------------ #
    def start(self, quality=90):  # public
        """Start serving clients (push mode): then call write() with each
        frame, or poll() when there is none, to keep the server running.
        quality is used to JPEG-compress frames that are not JPEG yet."""
        self._quality = quality
        if self._lsock is None:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            if hasattr(socket, "SO_REUSEADDR"):
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind(("0.0.0.0", self._port))
            s.listen(2)
            s.setblocking(False)
            self._lsock = s
            self._poller = select.poll()
            self._poller.register(s, select.POLLIN)

    def close(self):  # public
        """Stop serving and release the sockets."""
        self._drop_client()
        self._end_session()
        for s in (self._lsock, self._udp_sock):
            if s is not None:
                s.close()
        self._lsock = None
        self._udp_sock = None
        self._poller = None

    def poll(self):  # public
        """Service the network: accept clients, answer their requests and
        send queued packets. write() calls this."""
        if self._poller is None:
            raise OSError("call start() first")
        accept = False
        recv = False
        # ipoll() reuses its result tuple, so this does not allocate.
        for s, ev in self._poller.ipoll(0):
            if s is self._lsock:
                accept = True
            else:
                recv = True
        if accept:
            self._accept()
        if recv and self._sock is not None:
            self._recv()
        if self._sock is not None:
            if (not (self._playing and self._transport_is_tcp)
                    and _ticks_diff(_ticks_ms(), self._last_rx) > self._timeout * 1000):
                # The client must keep sending requests (e.g. keepalives)
                # unless interleaved RTP proves the connection is alive.
                # This also reaps connections whose close was lost:
                # MicroPython's lwIP binding drops a FIN that arrives
                # before the connection is accepted, and with only a few
                # TCP connections available, such zombies would soon lock
                # every client out.
                self._drop_client()
            else:
                self._drain()

    def write(self, img, timestamp_us=None):  # public
        """Send one frame (push mode). Images that are not JPEG yet are
        compressed in place. timestamp_us (time.ticks_us() based) defaults
        to now."""
        self.poll()
        ts = self._timestamp(_ticks_us() if timestamp_us is None else timestamp_us)
        if self._client_ready(0):
            if img.format() != image.JPEG:
                img = img.to_jpeg(quality=self._quality,
                                  subsampling=image.JPEG_SUBSAMPLING_422)
            self._send_rtp_jpeg(img, ts)
            self._drain()

    # ------------------------------------------------------------------ #
    # Pull API
    # ------------------------------------------------------------------ #
    def stream(self, image_callback, quality=90):  # public
        """Stream MJPEG video forever (blocks), calling image_callback(
        pathname, session) for each frame while a client watches."""
        self.start(quality=quality)
        self._serve(lambda: self._pull(image_callback))

    async def stream_async(self, image_callback, quality=90):  # public
        """Coroutine form of stream(): other tasks run between frames and
        while the client takes each one."""
        self.start(quality=quality)
        await self._serve_async(lambda: self._pull(image_callback))

    def _pull(self, image_callback):  # private
        # One pull-mode step; returns how long to sleep (ms). The next
        # frame is only made once the client has taken the last one, so
        # pull mode never drops a frame and never waits inside write().
        self.poll()
        if not self._client_ready(0):
            return 10
        if self._transport_is_tcp and self._used():
            return 1
        self.write(image_callback(self._pathname, self._session))
        return 0

    def _serve(self, step):  # private
        while True:
            _sleep_ms(step())

    async def _serve_async(self, step):  # private
        import asyncio
        while True:
            await asyncio.sleep_ms(step())

    # ------------------------------------------------------------------ #
    # Session state
    # ------------------------------------------------------------------ #
    def _end_session(self):  # private
        # Stop streaming and forget the client's transport setup.
        if self._playing:
            self._playing = False
            if self._teardown_cb:
                self._teardown_cb(self._pathname, self._playing_session)
        self._track_setup[0] = False
        self._track_setup[1] = False
        self._udp_addr[0] = None
        self._udp_addr[1] = None

    def _want_idr(self):  # overridden by rtsp_h264
        pass  # every JPEG frame is a keyframe

    def _accept(self):  # private
        try:
            s, addr = self._lsock.accept()
        except OSError:
            return
        # The newest client takes over: a previous client that went away
        # without closing its connection must not lock everyone out.
        self._drop_client()
        s.setblocking(False)
        try:
            # Interleaved RTP is latency sensitive: send segments as queued
            # rather than letting Nagle hold trailing fragments.
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except (OSError, AttributeError):
            pass
        self._sock = s
        self._poller.register(s, select.POLLIN)
        self._client_addr = addr
        self._rx_n = 0
        self._rx_skip = 0
        self._timeout = _CONNECT_TIMEOUT
        self._last_rx = _ticks_ms()
        if not (self._playing and not self._transport_is_tcp):
            # Don't disturb a live UDP session (surviving a control-connection
            # drop): its RTP stream keeps the old ssrc until a SETUP.
            self._session = random.getrandbits(30)
            self._ssrc = random.getrandbits(29)

    def _drop_client(self):  # private
        # Close the control connection. Interleaved RTP dies with it; a UDP
        # session keeps streaming (e.g. through a radio fade) until an
        # explicit TEARDOWN, a new SETUP, or _SESSION_TIMEOUT.
        s = self._sock
        if s is None:
            return
        self._sock = None
        self._reset_ring()
        try:
            self._poller.unregister(s)
        except (OSError, AttributeError):
            pass
        try:
            s.close()
        except OSError:
            pass
        if self._transport_is_tcp:
            self._end_session()

    # ------------------------------------------------------------------ #
    # Outgoing ring
    # ------------------------------------------------------------------ #
    def _reset_ring(self):  # private
        self._head = 0
        self._tail = 0
        self._wrap = -1
        self._tx_ms = _ticks_ms()  # when the ring last made progress

    def _used(self):  # private
        if self._wrap >= 0:
            return self._wrap - self._tail + self._head
        return self._head - self._tail

    def _alloc(self, n):  # private
        # Offset of n contiguous free bytes, or -1.
        h = self._head
        t = self._tail
        if self._wrap < 0:
            if h == t:  # empty: restart at the front
                self._reset_ring()
                h = 0
                t = 0
            if self._size - h >= n:
                return h
            if t > n:
                self._wrap = h
                self._head = 0
                return 0
            return -1
        return h if t - h > n else -1

    def _reserve(self, n, block):  # private
        # _alloc(), waiting for the client to drain the ring if block.
        o = self._alloc(n)
        while o < 0 and block and self._sock is not None:
            self._drain()  # drops the client after send_timeout
            if self._sock is None:
                return -1
            o = self._alloc(n)
            if o < 0:
                _sleep_ms(1)
        return o

    def _drain(self):  # private
        # Send as much of the ring as the socket takes, without waiting.
        s = self._sock
        while s is not None:
            t = self._tail
            end = self._wrap if self._wrap >= 0 else self._head
            if t == end:
                if self._wrap < 0:
                    self._tx_ms = _ticks_ms()
                    return
                self._tail = 0
                self._wrap = -1
                continue
            try:
                r = s.write(self._ring_mv, t, end - t)
            except OSError:
                self._drop_client()
                return
            if not r:
                # The link made no progress for send_timeout: the client
                # is effectively unreachable. Drop it so it can reconnect;
                # holding on would wedge everything behind it.
                if _ticks_diff(_ticks_ms(), self._tx_ms) > self._send_timeout_ms:
                    self._drop_client()
                return
            self._tail = t + r
            self._tx_ms = _ticks_ms()

    def _fits(self, bound):  # private
        # Decide whether a frame of at most bound bytes is sent or dropped.
        # A frame larger than the ring waits for the client even in push
        # mode: it could never be queued whole.
        self._spin = bound >= self._size
        if self._spin or not self._transport_is_tcp:
            return True
        # Up to one packet of the free space may be lost to the wrap.
        if self._size - 1 - self._used() < bound:
            self._drain()
        return self._size - 1 - self._used() >= bound

    def _start(self, track, timestamp, pt, mode):  # private
        # Fill the _pack() parameters common to a frame's packets.
        p = self._p
        p[4] = self._channels[track]
        p[5] = self._seq[track]
        p[6] = self._ts_hi[track]
        p[7] = timestamp
        p[8] = self._ssrc + track
        p[9] = pt
        p[10] = mode
        return p

    def _send(self, track, src, aux):  # private
        # Packetize the source range set up in _p into the ring, a
        # contiguous run of whole packets per _pack() call; False if the
        # client went away or is too slow (the rest is dropped).
        p = self._p
        tcp = self._transport_is_tcp
        ok = True
        while p[2] < p[3]:
            if tcp and self._sock is None:
                ok = False
                break
            # Room for at least the next packet (header bytes included).
            o = self._reserve(156 + min(p[3] - p[2], _MTU), self._spin)
            if o < 0:
                ok = False
                break
            p[0] = o
            p[1] = self._size if self._wrap < 0 else self._tail - 1
            end = _pack(self._ring, src, p, aux)
            if tcp:
                self._head = end
                continue
            addr = self._udp_addr[track]
            ring = self._ring
            while addr is not None and o < end:
                n = (ring[o + 2] << 8) | ring[o + 3]
                try:
                    self._udp_sock.sendto(self._ring_mv[o + 4:o + 4 + n], addr)
                except OSError:
                    pass  # drop, never stall the camera loop
                o += 4 + n
        self._seq[track] = p[5]
        return ok

    def _timestamp(self, now):  # private
        # 90 kHz media clock accumulated from tick deltas, so it survives
        # tick wraparound; strictly increasing so back-to-back frames (e.g.
        # sent in a burst after a stall) never share a timestamp.
        d = _ticks_diff(now, self._last_us) * 9 // 100
        self._last_us = now
        self._last_ts = self._fold(0, self._last_ts + (d if d > 0 else 1))
        return self._last_ts

    def _fold(self, track, t):  # private
        # Carry 2^28 of the media clock t into the track's high half.
        if t >= 0x10000000:
            t -= 0x10000000
            self._ts_hi[track] = (self._ts_hi[track] + 0x1000) & 0xFFFF
        return t

    # ------------------------------------------------------------------ #
    # RTSP control protocol (requests are rare: plain allocation is fine)
    # ------------------------------------------------------------------ #
    def _recv(self):  # private
        s = self._sock
        buf = self._rx
        mv = self._rx_mv
        n = self._rx_n
        try:
            r = s.readinto(mv[n:])
        except OSError:
            r = 0
        if r is None:
            return
        if not r:  # closed by the client
            self._drop_client()
            return
        self._last_rx = _ticks_ms()
        skip = self._rx_skip
        if skip:
            d = min(skip, r)
            skip -= d
            r -= d
            mv[n:n + r] = mv[n + d:n + d + r]
        n += r
        try:
            while n and self._sock is s:
                if buf[0] == 0x24:  # interleaved RTCP from the client
                    if n < 4:
                        break
                    size = 4 + ((buf[2] << 8) | buf[3])
                    d = min(size, n)
                    skip = size - d
                else:
                    end = buf.find(b"\r\n\r\n", 0, n)
                    if end < 0:
                        if n == len(buf):
                            raise ValueError  # request too large
                        break
                    end += 4
                    # Skip any body (e.g. SET_PARAMETER): "ngth:" matches
                    # Content-Length in either case, the only such header.
                    d = end
                    i = buf.find(b"ngth:", 0, end)
                    if i >= 0:
                        size = int(bytes(mv[i + 5:buf.find(b"\r\n", i, end)]))
                        d += size
                        if size < 0 or d > len(buf):
                            raise ValueError  # request too large
                    if d > n:
                        break
                    self._last_request = _ticks_ms()
                    self._timeout = _SESSION_TIMEOUT
                    self._parse_rtsp_request(mv[:end])
                mv[0:n - d] = mv[d:n]
                n -= d
        except ValueError:
            self._drop_client()
            return
        self._rx_n = n
        self._rx_skip = skip

    def _respond(self, code, name, seq=None, extra=""):  # private
        cseq = "" if seq is None else "CSeq: %d\r\n" % seq
        data = ("RTSP/1.0 %d %s\r\n%s%s\r\n" % (code, name, cseq, extra)).encode()
        n = len(data)
        o = self._reserve(n, True)
        if o >= 0:
            # Store via a window: a plain slice store also moves the rest of the buffer.
            self._ring_mv[o:o + n][:] = data
            self._head = o + n
            self._drain()

    def _sdp_video(self):  # overridden by rtsp_h264
        return "m=video 0 RTP/AVP 26\r\na=control:trackID=0\r\n"

    def _sdp_media(self):  # overridden by rtsp_audio
        return self._sdp_video()

    def _sdp(self):  # private
        return ("v=0\r\no=- %d %d IN IP4 %s\r\ns=OpenMV Video\r\nt=0 0\r\n" % (
            random.getrandbits(30), random.getrandbits(30), self._myip)) + self._sdp_media()

    def _setup_transport(self, track, transport):  # private
        # Pick the first offered transport that is supported. Returns the
        # Transport response header, or None (461 Unsupported Transport).
        for spec in transport.split(","):
            params = spec.strip().split(";")
            proto = params[0].upper()
            if "multicast" in params:
                continue
            port = -1
            for p in params[1:]:
                kv = p.split("=", 1)
                if len(kv) == 2 and kv[0] in ("client_port", "interleaved"):
                    port = int(kv[1].split("-")[0])
            if proto == "RTP/AVP/TCP" and 0 <= port <= 254:
                self._transport_is_tcp = True
                self._channels[track] = port
                return "RTP/AVP/TCP;unicast;interleaved=%d-%d" % (port, port + 1)
            if proto in ("RTP/AVP", "RTP/AVP/UDP") and 0 < port < 65535:
                self._transport_is_tcp = False
                self._udp_addr[track] = (self._client_addr[0], port)
                if self._udp_sock is None:
                    self._udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                    self._udp_sock.setblocking(False)
                return "RTP/AVP;unicast;client_port=%d-%d;ssrc=%08X" % (
                    port, port + 1, self._ssrc + track)
        return None

    def _parse_rtsp_request(self, data):  # private
        try:
            lines = bytes(data).decode().split("\r\n")
            request, url, version = lines[0].split(" ")
            hdr = {}
            for line in lines[1:]:
                kv = line.split(":", 1)
                if len(kv) == 2:
                    hdr[kv[0].strip().lower()] = kv[1].strip()
            seq = int(hdr["cseq"])
            session = hdr.get("session")
            if session is not None:
                session = int(session.split(";")[0])
            # rtsp://host[:port]/path -> /path
            if url.startswith("rtsp"):
                i = url.find("/", url.find("//") + 2)
                url = url[i:] if i >= 0 else "/"
            track = 1 if url.endswith("trackID=1") else 0
            if url != "/" and url.endswith("/"):
                url = url[:-1]
        except (UnicodeError, ValueError, IndexError, KeyError):
            self._respond(400, "Bad Request")
            return
        self._pathname = url
        code = 200
        name = "OK"
        extra = "Session: %d;timeout=%d\r\n" % (self._session, _SESSION_TIMEOUT)
        cb = None
        if version != "RTSP/1.0":
            code = 505
            name = "RTSP Version Not Supported"
        elif session is not None and session != self._session:
            code = 454
            name = "Session Not Found"
        elif request == "OPTIONS":
            extra = ("Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, "
                     "GET_PARAMETER, SET_PARAMETER\r\n")
        elif request == "DESCRIBE":
            payload = self._sdp()
            extra = ("Content-Type: application/sdp\r\nContent-Length: %d\r\n\r\n%s"
                     % (len(payload) + 2, payload))
        elif request == "SETUP":
            transport = hdr.get("transport")
            reply = None
            if track >= self._tracks:
                code = 404
                name = "Not Found"
            elif transport:
                reply = self._setup_transport(track, transport)
            if code == 200 and reply is None:
                code = 461
                name = "Unsupported Transport"
            elif reply is not None:
                self._track_setup[track] = True
                extra = "Transport: %s\r\n%s" % (reply, extra)
                cb = self._setup_cb
        elif request == "PLAY":
            if not (self._track_setup[0] or self._track_setup[1]):
                code = 455
                name = "Method Not Valid In This State"
            else:
                self._playing = True
                self._playing_session = self._session
                self._want_idr()
                cb = self._play_cb
        elif request == "PAUSE":
            self._playing = False
            cb = self._pause_cb
        elif request == "TEARDOWN":
            extra = ""
            # _end_session() calls the teardown callback if playing.
            cb = None if self._playing else self._teardown_cb
        elif request not in ("GET_PARAMETER", "SET_PARAMETER"):
            # GET/SET_PARAMETER are keepalives: they hold the session open.
            code = 501
            name = "Not Implemented"
        self._respond(code, name, seq, extra if code == 200 else "")
        if request == "TEARDOWN":
            self._end_session()
        if code == 200 and cb:
            cb(self._pathname, self._session)

    # ------------------------------------------------------------------ #
    # RTP payloaders (packets assembled in place in the ring)
    # ------------------------------------------------------------------ #
    def _client_ready(self, track):  # private
        if not (self._playing and self._track_setup[track]):
            return False
        if self._sock is not None:
            return True
        # A UDP session outlives its control connection for a while (e.g. a
        # radio fade), but not forever: a client that vanished without a
        # TEARDOWN must not be streamed to indefinitely.
        if _ticks_diff(_ticks_ms(), self._last_request) > _SESSION_TIMEOUT * 1000:
            self._end_session()
            return False
        return self._udp_addr[track] is not None

    def _send_rtp_jpeg(self, img, timestamp):  # private
        w8 = img.width() // 8
        h8 = img.height() // 8
        if w8 >= 256 or h8 >= 256:
            raise ValueError("Maximum size is 2040x2040")
        # RFC 2435 carries only the entropy-coded scan: the receiver rebuilds
        # the JPEG headers. Walk the header segments to find the scan and
        # the quantization tables, which are sent in-band (Q=255) so the
        # receiver doesn't have to derive them from a quality factor.
        mv = memoryview(img)
        size = img.size()
        dqt = self._dqt
        ntables = 0
        jtype = 0  # 4:2:2
        i = 2  # skip SOI
        while True:
            # Image memoryviews are signed: mask each byte.
            if i + 4 > size or mv[i] & 0xFF != 0xFF:
                raise ValueError("Invalid JPEG")
            marker = mv[i + 1] & 0xFF
            seg = ((mv[i + 2] & 0xFF) << 8) | (mv[i + 3] & 0xFF)
            if marker == 0xDB:  # DQT: one or more (Pq/Tq, 64 bytes) tables
                j = i + 4
                while j < i + 2 + seg and ntables < 2:
                    dqt[ntables * 64:ntables * 64 + 64] = mv[j + 1:j + 65]
                    ntables += 1
                    j += 65
            elif marker == 0xC0:  # SOF0: luma vertical sampling 2 = 4:2:0
                jtype = 1 if mv[i + 11] & 0x0F == 2 else 0
            elif marker == 0xDA:  # SOS: the scan data follows
                begin = i + 2 + seg
                break
            i += 2 + seg
        if not self._fits(size + (size // (_MTU - 140) + 2) * 24 + 132 + _PKT):
            return  # the client is too slow: drop the frame
        p = self._start(0, timestamp, 0x9A, 2)  # PT 26, marker on the last
        p[2] = begin
        p[3] = size
        p[11] = begin
        p[12] = jtype | (w8 << 8) | (h8 << 16)
        p[13] = ntables * 64  # the first packet carries the tables
        self._send(0, img, dqt)
