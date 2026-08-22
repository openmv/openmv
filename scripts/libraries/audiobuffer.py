# This file is part of the OpenMV project.
#
# Copyright (c) 2026 OpenMV, LLC.
#
# This work is licensed under the MIT license, see the file LICENSE for details.
#
# audiobuffer - a preallocated PCM ring buffer between an audio producer
# (e.g. the microphone driver) and the code consuming its audio (e.g. the
# MP4 recorder and the RTSP server).
#
#   buf = audiobuffer.AudioBuffer(16000, mute_ms=200)
#   audio.init(channels=1, frequency=16000)
#   audio.start_streaming(buf.write)  # the producer gets buf.write
#   m = mp4.Mp4(..., audio=buf.reader())  # each consumer gets a reader
#   server.start(encoder, audio=buf.reader())
#
# Each consumer drains its own reader, so all of them get all of the
# audio. A reader belongs to one consumer at a time: passing the buffer
# itself, or a reader already in use, raises an error.


def take_audio(audio, owner):
    """Check an audio= source and claim it for owner (a consumer)."""
    if audio is not None:
        if not hasattr(audio, "read"):
            raise TypeError("audio= needs a reader, e.g. buf.reader()")
        if hasattr(audio, "_claim"):
            audio._claim(owner)
    return audio


def release_audio(audio, owner):
    """Undo take_audio()."""
    if hasattr(audio, "_release"):
        audio._release(owner)


class _Reader:
    """A read position in an AudioBuffer. Consumers only need read(), and
    use rate/channels/overruns when present, so anything with a read()
    method returning PCM (or None) can stand in for a reader."""

    def __init__(self, src):
        self._src = src
        self.rate = src.rate
        self.channels = src.channels
        self.overruns = 0  # samples (per channel) lost; only ever increases
        self._cnt = src._count
        self._owner = None

    def _claim(self, owner):
        # Called by a consumer taking this reader: two consumers sharing
        # one reader would each get only part of the audio.
        if self._owner is not None and self._owner is not owner:
            raise ValueError("reader in use: give each consumer its own buf.reader()")
        self._owner = owner

    def _release(self, owner):
        if self._owner is owner:
            self._owner = None

    def read(self):
        """One contiguous chunk of pending PCM as a memoryview, or None.
        The chunk is only valid until the next read()."""
        src = self._src
        # One load: write() may run (from a callback) between any two lines.
        count = src._count
        size = src._size
        lag = (count - self._cnt) % src._period
        if not lag:
            return None
        if lag > size:
            # The writer lapped this reader: the oldest audio is gone.
            self.overruns += (lag - size) // (2 * self.channels)
            self._cnt = (count - size) % src._period
            lag = size
        pos = self._cnt % size
        k = min(lag, size - pos)
        self._cnt = (self._cnt + k) % src._period
        return src._mv[pos:pos + k]

    def discard(self):
        """Drop all pending audio (e.g. what arrived before recording)."""
        self._cnt = self._src._count


class AudioBuffer:
    """Preallocated PCM ring buffer. A producer calls write() (pass it to
    audio.start_streaming()); each consumer drains its own reader() with
    read(). Neither side allocates in steady state.

    A consumer that falls behind by more than size bytes (e.g. during a
    slow SD card write) loses its oldest audio, never the newest, and its
    overruns counts the samples (per channel) lost so it can stay in
    sync (the MP4 recorder substitutes silence). Counting samples, not
    bytes, keeps the meaning the same for compressed sources. One slow
    consumer never holds up the others.

    mute_ms replaces the start of the audio with silence, e.g. the pop a
    microphone makes while its filters settle. Silence (rather than
    dropped audio) keeps the timeline intact."""

    def __init__(self, rate=16000, channels=1, size=32768, mute_ms=0):
        self.rate = rate
        self.channels = channels
        size -= size % (2 * channels)  # whole PCM frames
        self._buf = bytearray(size)
        self._mv = memoryview(self._buf)
        self._size = size
        # Positions count bytes modulo a multiple of size that stays a
        # small int, so the counters never allocate and never jump.
        self._period = size * (0x3FFFFFFF // size)
        self._count = 0  # bytes written
        mute = (rate * mute_ms // 1000) * 2 * channels
        self._mute = memoryview(bytes(mute)) if mute else None

    def reader(self):
        """A new reader for one consumer, starting with the next audio
        written."""
        return _Reader(self)

    def write(self, pcm):
        """Append signed 16-bit PCM (whole frames)."""
        mv = memoryview(pcm)
        n = len(mv)
        if self._mute is not None:
            # Still muting: substitute leading silence.
            k = min(n, len(self._mute))
            self._put(self._mute, k)
            self._mute = self._mute[k:] if k < len(self._mute) else None
            mv = mv[k:]
            n -= k
        if n:
            self._put(mv, n)

    def _put(self, mv, n):
        size = self._size
        count = self._count
        if n > size:  # only the newest size bytes can be kept
            mv = mv[n - size:]
            count = (count + n - size) % self._period
            n = size
        pos = count % size
        first = min(n, size - pos)
        # Store via a window: a plain slice store also moves the rest of the buffer.
        self._mv[pos:pos + first][:] = mv if len(mv) == first else mv[:first]
        if first < n:
            self._mv[:n - first][:] = mv[first:n]
        self._count = (count + n) % self._period
