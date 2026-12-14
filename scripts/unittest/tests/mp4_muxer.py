def unittest(data_path, temp_path):
    try:
        import audiobuffer
        import mp4
    except ImportError:
        return "skip"
    import gc
    import struct

    SPS = b"\x67\x4d\x40\x1e\x8d\x68\x0a\x03\xda\x10"
    PPS = b"\x68\xee\x3c\x80"

    def payload(i, n):
        # No zero bytes, so no accidental start codes.
        return bytes(((i * 7 + k) % 250) + 1 for k in range(n))

    def access_unit(i, key):
        # Keyframes: AUD + SPS + PPS + IDR with 4-byte start codes.
        # Others: AUD + P slice with 3-byte start codes.
        if key:
            nal = b"\x65" + payload(i, 1500 + i)
            au = (b"\x00\x00\x00\x01\x09\xf0" + b"\x00\x00\x00\x01" + SPS
                  + b"\x00\x00\x00\x01" + PPS + b"\x00\x00\x00\x01" + nal)
        else:
            nal = b"\x41" + payload(i, 200 + i)
            au = b"\x00\x00\x01\x09\xf0" + b"\x00\x00\x01" + nal
        return au, nal

    class Sink:
        def __init__(self):
            self.buf = bytearray()
            self.flushes = 0

        def write(self, b):
            self.buf.extend(b)
            return len(b)

        def flush(self):
            self.flushes += 1

        def close(self):
            pass

    def boxes(buf, start, end):
        out = []
        while start < end:
            size, tag = struct.unpack_from(">I4s", buf, start)
            if size < 8:
                raise ValueError("bad box")
            out.append((tag, start, size))
            start += size
        if start != end:
            raise ValueError("box overrun")
        return out

    # 35 frames, keyframe every 10, timestamps crossing the 2^30 us
    # time.ticks_us() wraparound, 133 PCM samples (8 kHz) per frame.
    N = 35
    sink = Sink()
    m = mp4.Mp4(sink, 320, 240, fps=30, audio_rate=8000, fragment_frames=60,
                buffer_size=8192, audio_buffer=4096)
    nals = []
    pcm = bytearray()
    ts = (1 << 30) - 100000
    for i in range(N):
        au, nal = access_unit(i, i % 10 == 0)
        nals.append(nal)
        m.write(au, timestamp_us=ts)
        ts = (ts + 33333) & ((1 << 30) - 1)
        a = payload(1000 + i, 266)
        pcm += a
        m.write_audio(a)
    m.close()
    m.close()  # idempotent

    buf = sink.buf
    top = boxes(buf, 0, len(buf))
    tags = [t for t, _, _ in top]
    if tags[0] != b"ftyp" or tags[1] != b"moov":
        return False
    frags = top[2:]
    if len(frags) != 8 or any(frags[k][0] != (b"moof", b"mdat")[k % 2] for k in range(8)):
        return False
    if sink.flushes != 4:  # one commit per fragment (power-loss safety)
        return False

    # avcC carries the in-band SPS/PPS.
    i = buf.find(b"avcC")
    if buf[i + 12:i + 12 + len(SPS)] != SPS:
        return False

    samples = []
    audio = bytearray()
    next_tfdt = 0
    for f in range(4):
        _, mo, mosize = frags[f * 2]
        _, md, mdsize = frags[f * 2 + 1]
        traf = mo + 24
        tsize, = struct.unpack_from(">I", buf, traf)
        tfdt, = struct.unpack_from(">Q", buf, traf + 36)
        count, off = struct.unpack_from(">Ii", buf, traf + 56)
        if tfdt != next_tfdt or off != mosize + 8:
            return False
        pos = mo + off
        for k in range(count):
            dur, size, flags = struct.unpack_from(">III", buf, traf + 64 + k * 12)
            if size == 0 or not 2999 <= dur <= 3000:
                return False
            if (flags == 0x02000000) != (k == 0):
                return False  # keyframes cut fragments
            n, = struct.unpack_from(">I", buf, pos)
            if n + 4 != size:
                return False
            samples.append(bytes(buf[pos + 4:pos + 4 + n]))
            pos += size
            next_tfdt += dur
        # Audio traf follows the video traf.
        atraf = traf + tsize
        acount, aoff = struct.unpack_from(">Ii", buf, atraf + 56)
        pos = mo + aoff
        for k in range(acount):
            dur, size = struct.unpack_from(">II", buf, atraf + 64 + k * 8)
            if size != dur * 2 or not 0 < dur <= 1024:
                return False  # PCM is grouped into chunks, not per frame
            audio += buf[pos:pos + size]
            pos += size
    if samples != nals or audio != pcm:
        return False

    # Error paths.
    m = mp4.Mp4(Sink(), 320, 240)
    try:
        m.write(b"\x00\x00\x01\x41\x11")  # no SPS/PPS seen yet
        return False
    except ValueError:
        pass
    m = mp4.Mp4(Sink(), 320, 240, sps_pps=b"\x00\x00\x00\x01" + SPS + b"\x00\x00\x00\x01" + PPS,
                buffer_size=1024, audio_rate=8000, audio_buffer=64)
    try:
        m.write(b"\x00\x00\x01\x65" + payload(0, 2000))
        return False
    except ValueError:
        pass
    try:
        m.write_audio(bytes(100))
        return False
    except ValueError:
        pass

    def drain(r):
        got = bytearray()
        c = r.read()
        while c is not None:
            got += c
            c = r.read()
        return got

    # AudioBuffer: the start-up pop is muted (100 Hz * 200 ms * 2 bytes =
    # 40 bytes of silence), keeping the timeline.
    ab = audiobuffer.AudioBuffer(100, size=256, mute_ms=200)
    r1 = ab.reader()
    ab.write(bytes(range(1, 61)))
    if drain(r1) != bytes(40) + bytes(range(41, 61)):
        return False
    # A reader that falls behind loses its oldest audio, never the newest,
    # and counts it; other readers are unaffected.
    ab = audiobuffer.AudioBuffer(16000, size=64)
    r1 = ab.reader()
    r2 = ab.reader()
    ab.write(bytes(range(1, 31)))
    if drain(r2) != bytes(range(1, 31)):
        return False
    ab.write(bytes(range(31, 61)))
    ab.write(bytes(range(61, 91)))
    if drain(r1) != bytes(range(27, 91)) or r1.overruns != 13:
        return False
    if drain(r2) != bytes(range(31, 91)) or r2.overruns:
        return False
    r3 = ab.reader()
    if r3.read() is not None or (r3.rate, r3.channels) != (16000, 1):
        return False
    # A write larger than the ring keeps its newest bytes.
    ab.write(bytes(range(100)))
    if drain(r1) != bytes(range(36, 100)) or r1.overruns != 13 + 18:
        return False
    # Positions wrap without allocating or losing alignment.
    ab = audiobuffer.AudioBuffer(16000, channels=2, size=66)
    if ab._size != 64:
        return False  # whole stereo frames
    ab._count = ab._period - 8
    r1 = ab.reader()
    ab.write(bytes(range(1, 41)))
    if drain(r1) != bytes(range(1, 41)) or ab._count != 32:
        return False
    # Overruns count samples per channel: 32 stereo bytes are 8.
    ab.write(bytes(96))
    if drain(r1) != bytes(64) or r1.overruns != 8:
        return False
    ab.write(bytes(8))
    r1.discard()
    if r1.read() is not None:
        return False
    # The buffer itself is not a reader.
    if hasattr(ab, "read"):
        return False

    # The muxer drains its reader and substitutes silence for lost audio,
    # where it was lost (before what is left). The format comes from the
    # source.
    ab = audiobuffer.AudioBuffer(16000, size=64)
    m = mp4.Mp4(Sink(), 320, 240, audio=ab.reader(), buffer_size=4096, audio_buffer=1024)
    if m.audio_rate != 16000 or m.audio_channels != 1:
        return False
    for k in range(3):
        ab.write(bytes(range(1 + k * 30, 31 + k * 30)))
    m.poll_audio()
    if m._audio_len != 90 or m._audio[:90] != bytes(26) + bytes(range(27, 91)):
        return False
    # Hard to misuse: passing the buffer instead of a reader, or one
    # reader to two consumers, fails at once. close() frees the reader.
    r1 = ab.reader()
    try:
        mp4.Mp4(Sink(), 320, 240, audio=ab, buffer_size=4096, audio_buffer=1024)
        return False
    except TypeError:
        pass
    m = mp4.Mp4(Sink(), 320, 240, audio=r1, buffer_size=4096, audio_buffer=1024)
    try:
        mp4.Mp4(Sink(), 320, 240, audio=r1, buffer_size=4096, audio_buffer=1024)
        return False
    except ValueError:
        pass
    m.close()
    mp4.Mp4(Sink(), 320, 240, audio=r1, buffer_size=4096, audio_buffer=1024).close()
    # close() trims audio running past the last frame: 3 frames end at
    # 0.1 s (1600 audio frames), 3000 were delivered.
    ab = audiobuffer.AudioBuffer(16000, size=8000)
    m = mp4.Mp4(Sink(), 320, 240, audio=ab.reader(), buffer_size=4096, audio_buffer=8192)
    for i in range(3):
        m.write(access_unit(i, i == 0)[0], timestamp_us=i * 33334)
    ab.write(bytes(6000))
    m.poll_audio()
    m._trim_tail()
    durs = m._adurs
    if m._aframes != 1600 or m._audio_len != 3200 or m._ansamples != 2:
        return False
    if (durs[0], durs[1], m._asizes[1]) != (1024, 576, 1152):
        return False
    m.close()
    # Any object with read() is a source.

    class Tone:
        def __init__(self):
            self.n = 2

        def read(self):
            self.n -= 1
            return b"\x01\x00" * 4 if self.n >= 0 else None

    m = mp4.Mp4(Sink(), 320, 240, audio=Tone(), audio_rate=8000, buffer_size=4096, audio_buffer=1024)
    m.poll_audio()
    if m._audio_len != 16:
        return False

    # Steady-state writes must stay (nearly) allocation-free: the GC pause
    # of a growing heap stutters recording.
    class NullSink:
        def write(self, b):
            return len(b)

    m = mp4.Mp4(NullSink(), 320, 240, fps=30, buffer_size=8192)
    aus = [access_unit(i, i % 10 == 0)[0] for i in range(35)]
    for i in range(15):  # past the first fragment (one-time init segment)
        m.write(aus[i])
    # Hours into a recording: absolute times are long past small ints, but
    # per-frame clocks are fragment relative, so frames still don't allocate.
    m._frag_pts90 += 1 << 40
    m._nominal_us = (1 << 30) - 50000
    gc.collect()
    gc.disable()
    try:
        before = gc.mem_alloc()
        for i in range(15, 35):
            m.write(aus[i])
        per_frame = (gc.mem_alloc() - before) // 20
    finally:
        gc.enable()
    if per_frame > 512:
        print("mp4 write allocates %d B/frame" % per_frame)
        return False
    return True
