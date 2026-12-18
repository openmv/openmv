def unittest(data_path, temp_path):
    try:
        import audiobuffer
        import image
        import rtsp
        import rtsp_audio
        import rtsp_h264
    except ImportError:
        return "skip"
    import gc
    import struct

    SPS = b"\x67\x4d\x40\x1e\x8d\x68"
    PPS = b"\x68\xee\x3c\x80"
    TCP = "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n"

    class Net:
        def ifconfig(self):
            return ("10.0.0.1", "255.255.255.0", "10.0.0.254", "10.0.0.254")

    class Clock:
        # Stands in for time.ticks_ms()/sleep_ms(): sleeping advances it
        # and lets the client read more (per_ms bytes).
        def __init__(self):
            self.ms = 100000
            self.sock = None
            self.per_ms = 0

        def ticks_ms(self):
            return self.ms

        def sleep_ms(self, ms):
            self.ms += max(ms, 1)
            if self.sock is not None:
                self.sock.budget += self.per_ms * max(ms, 1)

    class Sock:
        # A non-blocking TCP socket: readinto() returns None when no data
        # is pending; write() takes at most budget bytes (None: all).
        def __init__(self, chunks=()):
            self.inq = list(chunks)
            self.eof = False
            self.out = bytearray()
            self.keep = True
            self.sent = 0
            self.budget = None
            self.closed = False

        def ready(self):
            return bool(self.inq) or self.eof

        def readinto(self, mv):
            if self.inq:
                c = self.inq.pop(0)
                n = min(len(c), len(mv))
                mv[:n] = c[:n]
                if n < len(c):
                    self.inq.insert(0, c[n:])
                return n
            return 0 if self.eof else None

        def write(self, b, off=0, n=-1):
            if n < 0:
                n = len(b) - off
            if self.budget is not None:
                n = min(n, self.budget)
                self.budget -= n
            if not n:
                return None
            if self.keep:
                self.out.extend(memoryview(b)[off:off + n])
            self.sent += n
            return n

        def close(self):
            self.closed = True

        def setblocking(self, b):
            pass

        def setsockopt(self, *args):
            pass

    class Listen:
        def __init__(self):
            self.pending = []
            self.closed = False

        def ready(self):
            return bool(self.pending)

        def accept(self):
            if not self.pending:
                raise OSError(11)
            return self.pending.pop(0), ("10.0.0.2", 40000)

        def close(self):
            self.closed = True

    class Udp:
        def __init__(self):
            self.packets = []

        def sendto(self, b, addr):
            self.packets.append((bytes(b), addr))

        def setblocking(self, b):
            pass

        def close(self):
            pass

    class Poller:
        def __init__(self):
            self.objs = []

        def register(self, o, ev=0):
            self.objs.append(o)

        def unregister(self, o):
            self.objs.remove(o)

        def ipoll(self, timeout=0):
            for o in self.objs:
                if o.ready():
                    return [(o, 1) for o in self.objs if o.ready()]
            return ()  # nothing ready: no allocation

    class Enc:
        def __init__(self, rolling=False):
            self.requests = 0
            self.rolling = rolling
            self.ts = 5000

        def sps_pps(self):
            return b"\x00\x00\x00\x01" + SPS + b"\x00\x00\x00\x01" + PPS

        def request_keyframe(self):
            self.requests += 1
            return not self.rolling

        def timestamp_us(self):
            return self.ts

    def server(buffer_size=32768):
        gc.collect()  # the previous server's ring
        srv = rtsp_h264.rtsp_server(Net(), buffer_size=buffer_size)
        srv._lsock = Listen()  # start() then skips the real socket
        srv._poller = Poller()
        srv._poller.register(srv._lsock)
        return srv

    def request(method, seq, url="rtsp://10.0.0.1/", extra=""):
        return ("%s %s RTSP/1.0\r\nCSeq: %d\r\n%s\r\n" % (method, url, seq, extra)).encode()

    def connect(srv, chunks=()):
        s = Sock(chunks)
        srv._lsock.pending.append(s)
        srv.poll()
        return s

    def play(srv, s, audio=False):
        s.inq.append(request("SETUP", 1, "rtsp://10.0.0.1/trackID=0", TCP))
        if audio:
            s.inq.append(request("SETUP", 2, "rtsp://10.0.0.1/trackID=1",
                                 "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n"))
        while s.inq:
            srv.poll()
        s.inq.append(request("PLAY", 3, extra="Session: %d\r\n" % srv._session))
        srv.poll()
        if not srv._playing:
            raise ValueError("not playing")
        s.out = bytearray()

    def frames(out):
        # Split a TCP byte stream into RTSP responses (ch None) and
        # interleaved packets (ch, payload); fails on any torn frame.
        res = []
        pos = 0
        while pos < len(out):
            if out[pos] == 0x24:
                n = (out[pos + 2] << 8) | out[pos + 3]
                if pos + 4 + n > len(out):
                    raise ValueError("torn packet")
                res.append((out[pos + 1], bytes(out[pos + 4:pos + 4 + n])))
                pos += 4 + n
            else:
                e = out.find(b"\r\n\r\n", pos) + 4
                head = bytes(out[pos:e])
                i = head.find(b"Content-Length: ")
                size = int(head[i + 16:head.find(b"\r\n", i)]) if i >= 0 else 0
                res.append((None, bytes(out[pos:e + size])))
                pos = e + size
        return res

    def responses(out):
        res = []
        for ch, p in frames(out):
            if ch is None:
                i = p.find(b"CSeq: ")
                seq = int(p[i + 6:p.find(b"\r\n", i)]) if i >= 0 else None
                res.append((int(p[9:12]), seq))
        return res

    def depacketize(out, ch=0):
        # H.264 RTP packets -> [(timestamp, [nal, ...])], checking sequence
        # numbers and that the marker ends each access unit.
        aus = []
        fu = None
        last_seq = None
        done = True
        for c, p in frames(out):
            if c != ch:
                continue
            v, pt, seq, ts = struct.unpack_from(">BBHI", p, 0)
            if v != 0x80 or pt & 0x7F != 96:
                raise ValueError("header")
            if last_seq is not None and (seq - last_seq) & 0xFFFF != 1:
                raise ValueError("sequence")
            last_seq = seq
            if done:
                aus.append((ts, []))
            elif aus[-1][0] != ts:
                raise ValueError("torn access unit")
            pay = p[12:]
            if pay[0] & 0x1F == 28:  # FU-A
                if pay[1] & 0x80:
                    fu = bytearray([(pay[0] & 0xE0) | (pay[1] & 0x1F)])
                fu += pay[2:]
                if pay[1] & 0x40:
                    aus[-1][1].append(bytes(fu))
            else:
                aus[-1][1].append(pay)
            done = bool(pt & 0x80)
        if not done:
            raise ValueError("unterminated access unit")
        return aus

    def body(i, n):
        return bytes(((i * 7 + k) % 250) + 1 for k in range(n))

    def idr(i, n=3000):
        return (b"\x00\x00\x00\x01\x09\xf0" + b"\x00\x00\x00\x01\x06" + body(i, 40)
                + b"\x00\x00\x01\x65" + body(i, n))

    def pframe(i, n=900):
        return b"\x00\x00\x01\x41" + body(i, n)

    clk = Clock()
    saved = (rtsp._ticks_ms, rtsp._sleep_ms)
    rtsp._ticks_ms = clk.ticks_ms
    rtsp._sleep_ms = clk.sleep_ms
    try:
        # -------------------------------------------------------------- #
        # Protocol: error codes, pipelining, byte dribbling, interleaved
        # RTCP between requests, request bodies, and the session lifecycle.
        # -------------------------------------------------------------- #
        events = []
        srv = server()
        srv.register_teardown_cb(lambda p, s: events.append("teardown"))
        srv.start()
        rtcp = b"$\x01\x00\x08" + bytes(8)
        reqs = (request("OPTIONS", 1) + request("RECORD", 2) + request("PLAY", 3)
                + b"OPTIONS * RTSP/2.0\r\nCSeq: 4\r\n\r\n" + b"OPTIONS *\r\nCSeq: 5\r\n\r\n"
                + request("SETUP", 6, "rtsp://10.0.0.1/trackID=0", "Transport: RTP/AVP;multicast\r\n")
                + request("SETUP", 7, "rtsp://10.0.0.1/trackID=1", TCP)
                + request("SETUP", 8, "rtsp://10.0.0.1/trackID=0", TCP)
                + rtcp + request("PLAY", 9, extra="Session: 1\r\n")
                + b"SET_PARAMETER * RTSP/1.0\r\nCSeq: 10\r\nContent-Length: 5\r\n\r\nx: y\n"
                + request("DESCRIBE", 11))
        # Split into awkward pieces, including inside the RTCP frame.
        s = connect(srv, [reqs[i:i + 7] for i in range(0, len(reqs), 7)])
        while s.inq:
            srv.poll()
        s.eof = True
        srv.poll()
        got = responses(s.out)
        want = [(200, 1), (501, 2), (455, 3), (505, 4), (400, None), (461, 6),
                (404, 7), (200, 8), (454, 9), (200, 10), (200, 11)]
        if got != want or not s.closed or srv._sock is not None:
            print("rtsp responses", got)
            return False
        if b"m=video 0 RTP/AVP 26" not in s.out:
            return False

        # SETUP + PLAY, then the connection drops: TCP streaming ends.
        events.clear()
        s = connect(srv)
        play(srv, s)
        s.eof = True
        srv.poll()
        if srv._playing or events != ["teardown"]:
            return False

        # An oversized request is refused without growing the buffer.
        s = connect(srv, [b"A" * 5000])
        srv.poll()
        if len(s.out) or not s.closed:
            return False

        # A connection that never sends a request is reaped (lost FINs);
        # after a request it gets the session timeout.
        s = connect(srv)
        clk.ms += 9000
        srv.poll()
        if s.closed:
            return False
        clk.ms += 2000
        srv.poll()
        if not s.closed:
            return False
        s = connect(srv, [request("OPTIONS", 1)])
        srv.poll()
        clk.ms += 30000
        srv.poll()
        if s.closed:
            return False

        # The newest client takes over.
        s2 = connect(srv)
        if not s.closed or srv._sock is not s2:
            return False

        # -------------------------------------------------------------- #
        # H.264 push: SPS/PPS in the SDP and injected at keyframes, AUD
        # dropped, FU-A fragmentation, marker on the last packet only, and
        # nothing before a keyframe once a client starts playing.
        # -------------------------------------------------------------- #
        enc = Enc()
        srv = server()
        srv.start(enc)
        s = connect(srv, [request("DESCRIBE", 1)])
        srv.poll()
        if b"a=rtpmap:96 H264/90000" not in s.out or b"sprop-parameter-sets=" not in s.out:
            return False
        s.out = bytearray()
        play(srv, s)
        if enc.requests != 1:
            return False  # a joining client asks for a keyframe
        srv.write(pframe(0))  # dropped: the decoder needs a keyframe first
        if len(s.out):
            return False
        enc.ts += 33333
        srv.write(idr(1))
        enc.ts += 33333
        srv.write(pframe(2))
        aus = depacketize(s.out)
        sei = b"\x06" + body(1, 40)
        if [nals for _, nals in aus] != [[SPS, PPS, sei, b"\x65" + body(1, 3000)],
                                         [b"\x41" + body(2, 900)]]:
            return False
        if not 2999 <= (aus[1][0] - aus[0][0]) & 0xFFFFFFFF <= 3000:
            return False
        # An access unit carrying its own SPS is not given a second copy.
        s.out = bytearray()
        own = b"\x00\x00\x00\x01" + SPS + b"\x00\x00\x00\x01" + PPS + b"\x00\x00\x01\x65" + body(3, 100)
        srv.write(memoryview(own))
        if s.out.count(SPS) != 1:
            return False

        # A rolling-refresh encoder makes no keyframes: no waiting for one.
        enc = Enc(rolling=True)
        srv = server()
        srv.start(enc)
        s = connect(srv)
        play(srv, s)
        srv.write(pframe(0))
        if len(depacketize(s.out)) != 1:
            return False

        # -------------------------------------------------------------- #
        # Back-pressure (push): a slow client never blocks write(); whole
        # access units are dropped and the stream resumes at a keyframe,
        # with every byte intact across many ring wraps.
        # -------------------------------------------------------------- #
        enc = Enc()
        srv = server(buffer_size=8192)
        srv.start(enc)
        s = connect(srv)
        play(srv, s)
        sent = []
        dropped = 0
        for i in range(120):
            au = idr(i, 2000 + i * 7) if i % 10 == 0 else pframe(i, 600 + i * 13)
            # The client reads in bursts, and stalls now and then.
            s.budget = 0 if (i // 7) % 3 == 2 else 2500
            before = enc.requests
            enc.ts += 33333
            srv.write(au)
            if enc.requests != before:
                dropped += 1
            sent.append(au)
        s.budget = None
        srv.poll()
        aus = depacketize(s.out)
        if not dropped or len(aus) >= 120 or len(aus) < 40:
            print("rtsp back-pressure", dropped, len(aus))
            return False
        # Each received access unit is an intact copy of one written, and
        # after a gap the stream restarts at a keyframe.
        k = 0
        last = -1
        for ts, nals in aus:
            data = nals[-1]
            while k < len(sent) and not sent[k].endswith(data[1:]):
                k += 1
            if k == len(sent):
                return False
            if k != last + 1 and data[0] & 0x1F != 5:
                return False  # resumed without a keyframe
            last = k
            k += 1

        # A client that stops reading for send_timeout is dropped.
        s.budget = 0
        for i in range(20):
            srv.write(pframe(i, 1300))
        clk.ms += 11000
        srv.poll()
        if not s.closed or srv._playing:
            return False

        # A frame larger than the whole ring still goes out (waiting for
        # the client), even in push mode.
        enc = Enc()
        srv = server(buffer_size=8192)
        srv.start(enc)
        s = connect(srv)
        play(srv, s)
        s.budget = 0
        clk.sock = s
        clk.per_ms = 3000
        srv.write(idr(7, 30000))
        clk.sock = None
        s.budget = None
        srv.poll()
        if [n[-1] for _, n in depacketize(s.out)] != [b"\x65" + body(7, 30000)]:
            return False

        # Pull mode never drops for a slow client, and never waits inside
        # a step (so stream_async() never stalls the event loop): it only
        # makes the next frame once the client took the last one.
        s.out = bytearray()
        s.budget = 0
        clk.sock = s
        clk.per_ms = 500
        made = []

        class Pull:
            def encode(self, img):
                made.append(img)
                return pframe(len(made), 4000)

        sleeps = 0
        while len(made) < 5:
            t0 = clk.ms
            ms = srv._pull_h264(Pull(), lambda p, sess: None)
            if clk.ms != t0:
                return False  # a step waited
            sleeps += ms
            clk.sleep_ms(ms)
        clk.sock = None
        s.budget = None
        srv.poll()
        if len(depacketize(s.out)) != 5 or not sleeps:
            return False

        # -------------------------------------------------------------- #
        # L16 audio from an audiobuffer reader: big-endian samples,
        # timestamps advance by samples, and skip lost audio.
        # -------------------------------------------------------------- #
        ab = audiobuffer.AudioBuffer(16000, size=4000)
        enc = Enc()
        srv = server()
        srv.start(enc, audio=ab.reader())
        s = connect(srv, [request("DESCRIBE", 1)])
        srv.poll()
        if b"a=rtpmap:97 L16/16000/1" not in s.out:
            return False
        s.out = bytearray()
        play(srv, s, audio=True)
        pcm = bytearray()
        for k in range(1000):
            pcm += struct.pack("<h", k - 500)
        ab.write(pcm)
        srv.poll()
        samples = []
        stamps = []
        for ch, p in frames(s.out):
            if ch != 2:
                return False
            stamps.append(struct.unpack_from(">I", p, 4)[0])
            for k in range(12, len(p), 2):
                samples.append(struct.unpack_from(">h", p, k)[0])
        if samples != list(range(-500, 500)) or (stamps[1] - stamps[0]) & 0xFFFFFFFF != 700:
            return False
        s.out = bytearray()
        ab.write(bytes(3000))
        ab.write(bytes(2000))  # 1000 bytes (500 samples) lost from the ring
        srv.poll()
        got = [struct.unpack_from(">I", p, 4)[0] for _, p in frames(s.out)]
        if (got[0] - stamps[0]) & 0xFFFFFFFF != 1000 + 500:
            return False
        # The buffer itself is refused, and so is a reader that another
        # consumer holds; close() and restarting with it are fine.
        try:
            server().start(enc, audio=ab)
            return False
        except TypeError:
            pass
        r = srv._asrc
        other = server()
        try:
            other.start(enc, audio=r)
            return False
        except ValueError:
            pass
        srv.start(enc, audio=r)
        srv.close()
        other.start(enc, audio=r)
        other.close()
        try:
            server().write_audio(pcm)  # no audio configured
            return False
        except ValueError:
            pass

        # -------------------------------------------------------------- #
        # MJPEG (RFC 2435): only the scan is sent, with the quantization
        # tables in-band in the first packet (Q=255); the type follows the
        # chroma subsampling.
        # -------------------------------------------------------------- #
        class Jpeg(bytearray):
            def width(self):
                return 64

            def height(self):
                return 48

            def size(self):
                return len(self)

            def format(self):
                return image.JPEG

        tables = bytes(range(1, 129))
        scan = bytes((k % 250) + 1 for k in range(3000)) + b"\xff\xd9"
        sof = b"\xff\xc0\x00\x11\x08\x00\x30\x00\x40\x03\x01\x22\x00\x02\x11\x01\x03\x11\x01"
        jpeg = Jpeg(b"\xff\xd8\xff\xe0\x00\x10" + bytes(14)
                    + b"\xff\xdb\x00\x84\x00" + tables[:64] + b"\x01" + tables[64:]
                    + sof + b"\xff\xda\x00\x0c" + bytes(10) + scan)
        srv = server()
        srv.start()
        s = connect(srv)
        play(srv, s)
        srv.write(jpeg)
        data = bytearray()
        for ch, p in frames(s.out):
            off = (p[13] << 16) | (p[14] << 8) | p[15]
            jtype, q, w8, h8 = p[16], p[17], p[18], p[19]
            b = 20
            if off == 0:
                if p[b + 2:b + 4] != b"\x00\x80" or p[b + 4:b + 132] != tables:
                    return False
                b += 132
            if jtype != 1 or q != 255 or w8 != 8 or h8 != 6 or off != len(data):
                return False
            data += p[b:]
        if data != scan:
            return False

        # -------------------------------------------------------------- #
        # The layers: the base server is video only (an audio track is
        # Not Found); rtsp_audio adds L16 audio next to MJPEG.
        # -------------------------------------------------------------- #
        for cls in (rtsp.rtsp_server, rtsp_audio.rtsp_server):
            gc.collect()
            srv = cls(Net(), buffer_size=16384)
            srv._lsock = Listen()
            srv._poller = Poller()
            srv._poller.register(srv._lsock)
            audio = cls is rtsp_audio.rtsp_server
            ab = audiobuffer.AudioBuffer(16000, size=4000)
            if audio:
                srv.start(audio=ab.reader())
            else:
                srv.start()
            s = connect(srv, [request("DESCRIBE", 1)])
            srv.poll()
            if b"RTP/AVP 26" not in s.out or (b"L16/16000/1" in s.out) != audio:
                return False
            s.out = bytearray()
            s.inq.append(request("SETUP", 2, "rtsp://10.0.0.1/trackID=1",
                                 "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n"))
            srv.poll()
            if not s.out.startswith(b"RTSP/1.0 200" if audio else b"RTSP/1.0 404"):
                return False
            if audio:
                s.out = bytearray()
                play(srv, s)
                s.out = bytearray()
                ab.write(bytes(640))
                srv.write(jpeg)
                if sorted(set(ch for ch, _ in frames(s.out))) != [0, 2]:
                    return False
            srv.close()

        # -------------------------------------------------------------- #
        # UDP: packets go straight out (never queued), and a session
        # without a control connection expires.
        # -------------------------------------------------------------- #
        events.clear()
        enc = Enc()
        srv = server()
        srv.register_teardown_cb(lambda p, s: events.append("teardown"))
        srv.start(enc)
        srv._udp_sock = Udp()
        s = connect(srv, [request("SETUP", 1, "rtsp://10.0.0.1/trackID=0",
                                  "Transport: RTP/AVP;unicast;client_port=5000-5001\r\n")])
        srv.poll()
        s.inq.append(request("PLAY", 2, extra="Session: %d\r\n" % srv._session))
        srv.poll()
        srv.write(idr(1))
        pk = srv._udp_sock.packets
        if len(pk) < 4 or pk[0][1] != ("10.0.0.2", 5000) or pk[0][0][12:] != SPS or srv._used():
            return False
        s.eof = True
        srv.poll()  # the control connection drops; UDP keeps going
        n = len(pk)
        srv.write(pframe(2))
        if len(pk) != n + 1 or events:
            return False
        clk.ms += (rtsp._SESSION_TIMEOUT + 1) * 1000
        srv.write(pframe(3))
        if len(pk) != n + 1 or srv._playing or events != ["teardown"]:
            return False

        # Stereo L16 over UDP: several packets per chunk, an odd sample
        # count, and the 32-bit RTP clock wrapping mid-chunk.
        ab = audiobuffer.AudioBuffer(16000, channels=2, size=16000)
        sa = server()
        sa.start(enc, audio=ab.reader())
        sa._udp_sock = Udp()
        s = connect(sa, [request("SETUP", 1, "rtsp://10.0.0.1/trackID=1",
                                  "Transport: RTP/AVP;unicast;client_port=6000-6001\r\n")])
        sa.poll()
        s.inq.append(request("PLAY", 2, extra="Session: %d\r\n" % sa._session))
        sa.poll()
        sa._ts_hi[1] = 0xFFFF
        sa._audio_samples = 0xFFFF - 300
        pcm = bytearray()
        for k in range(1501):  # stereo frames
            pcm += struct.pack("<hh", k, -k)
        ab.write(pcm)
        sa.poll()
        pk = [b for b, a in sa._udp_sock.packets if a == ("10.0.0.2", 6000)]
        got = []
        stamps = []
        for b in pk:
            stamps.append(struct.unpack_from(">I", b, 4)[0])
            for k in range(12, len(b), 4):
                got.append(struct.unpack_from(">hh", b, k))
        if got != [(k, -k) for k in range(1501)] or len(pk) != 5:
            return False
        # 350 frames per packet; the clock wraps between the first two.
        if stamps != [(0xFFFFFFFF - 300 + 350 * k) & 0xFFFFFFFF for k in range(5)]:
            return False
        sa.close()
        # close() releases everything.
        s = connect(srv)
        lsock = srv._lsock
        srv.close()
        if not (s.closed and lsock.closed) or srv._poller is not None:
            return False
        try:
            srv.poll()
            return False
        except OSError:
            pass

        # The RTP clock survives time.ticks_us() wraparound, and its
        # small-int fold (2^28) and the 32-bit wrap, staying continuous.
        def rtp_ts(t):
            return ((srv._ts_hi[0] << 16) + t) & 0xFFFFFFFF

        now = (1 << 30) - 50000
        srv._last_us = now
        srv._ts_hi[0] = 0xEFFF
        srv._last_ts = (1 << 28) - 15000
        last = rtp_ts(srv._timestamp(now))
        for k in range(10):
            now = (now + 33333) & ((1 << 30) - 1)
            ts = rtp_ts(srv._timestamp(now))
            if not 2999 <= (ts - last) & 0xFFFFFFFF <= 3000:
                return False
            last = ts
        if srv._last_ts >= 1 << 28 or srv._ts_hi[0] != 0xFFFF:
            return False

        # -------------------------------------------------------------- #
        # Steady-state push writes stay (nearly) allocation-free: the GC
        # pause of a growing heap stutters the camera loop.
        # -------------------------------------------------------------- #
        enc = Enc()
        srv = server()
        srv.start(enc)
        s = connect(srv)
        play(srv, s)
        s.keep = False
        aus = [idr(0)] + [pframe(i, 3000) for i in range(1, 30)]
        for i in range(10):
            srv.write(aus[i])
        # Run the media clock across its fold: still no long ints.
        srv._ts_hi[0] = 0xFFFF
        srv._last_ts = (1 << 28) - 10
        gc.collect()
        gc.disable()
        try:
            before = gc.mem_alloc()
            for i in range(10, 30):
                srv.write(aus[i])
            per_frame = (gc.mem_alloc() - before) // 20
        finally:
            gc.enable()
        if per_frame > 512 or s.sent < 20 * 3000:
            print("rtsp write allocates %d B/frame" % per_frame)
            return False
    finally:
        rtsp._ticks_ms, rtsp._sleep_ms = saved
    return True
