# This file is part of the OpenMV project.
#
# Copyright (c) 2013-2026 Ibrahim Abdelkader <iabdalkader@openmv.io>
# Copyright (c) 2013-2026 Kwabena W. Agyeman <kwagyeman@openmv.io>
#
# This work is licensed under the MIT license, see the file LICENSE for details.
#
# rtsp_audio - extends the rtsp server with an L16 PCM audio track (e.g.
# from the microphone). Split from rtsp.py so boards without a microphone
# do not carry this code in their firmware.
#
#   buf = audiobuffer.AudioBuffer(16000, mute_ms=200)
#   audio.init(channels=1, frequency=16000)
#   audio.start_streaming(buf.write)
#
#   server = rtsp_audio.rtsp_server(network_if)
#   server.stream(lambda p, s: csi0.snapshot(), audio=buf.reader())  # blocks
#
# or push: server.start(audio=buf.reader()), then server.write(img) in your
# loop; write() (or poll()) also sends the pending audio.

import random
from audiobuffer import release_audio, take_audio
import rtsp
from rtsp import _MTU, _PKT


class rtsp_server(rtsp.rtsp_server):
    def __init__(self, network_if, port=554, send_timeout=10, buffer_size=16384):  # private
        super().__init__(network_if, port, send_timeout, buffer_size)
        self._audio_samples = random.getrandbits(16)
        self._audio_rate = 0
        self._audio_channels = 1
        self._asrc = None  # audio source drained by poll()
        self._aover = 0

    # ------------------------------------------------------------------ #
    # Push API
    # ------------------------------------------------------------------ #
    def start(self, audio=None, audio_rate=0, audio_channels=1, quality=90):  # public
        """Start serving clients (push mode). audio is a PCM source drained
        by poll() - anything with read() returning pending PCM or None,
        e.g. an audiobuffer reader; or set audio_rate/audio_channels and
        call write_audio()."""
        take_audio(audio, self)
        if self._asrc is not audio:
            release_audio(self._asrc, self)
        if audio is not None and not audio_rate:
            audio_rate = getattr(audio, "rate", 0)
            audio_channels = getattr(audio, "channels", audio_channels)
        if audio is not None and not audio_rate:
            raise ValueError("audio_rate is 0")
        self._asrc = audio
        self._aover = getattr(audio, "overruns", 0)
        self._audio_rate = audio_rate
        self._audio_channels = audio_channels
        self._tracks = 2 if audio_rate else 1
        super().start(quality)

    def close(self):  # public
        """Stop serving and release the sockets and the audio source."""
        super().close()
        release_audio(self._asrc, self)
        self._asrc = None

    def poll(self):  # public
        """Service the network and send pending audio. write() calls this."""
        super().poll()
        src = self._asrc
        while src is not None:
            pcm = src.read()
            lost = getattr(src, "overruns", 0) - self._aover
            if lost:
                # The source lost audio before this chunk: skip its
                # duration so the audio stays in sync with the video.
                self._aover += lost
                self._audio_samples = self._fold(1, self._audio_samples + lost)
            if pcm is None:
                return
            self.write_audio(pcm)

    def write_audio(self, pcm):  # public
        """Send signed 16-bit little-endian PCM (push mode)."""
        if not self._audio_rate:
            raise ValueError("audio_rate is 0")
        n = len(pcm) >> 1  # samples
        ts = self._audio_samples
        self._audio_samples = self._fold(1, ts + n // self._audio_channels)
        if n and self._client_ready(1):
            self._send_rtp_l16(pcm, n, ts)
            self._drain()

    # ------------------------------------------------------------------ #
    # Pull API
    # ------------------------------------------------------------------ #
    def stream(self, image_callback, quality=90, audio=None):  # public
        """Stream MJPEG video forever (blocks), with L16 PCM audio from
        audio (see start())."""
        self.start(audio=audio, quality=quality)
        self._serve(lambda: self._pull(image_callback))

    async def stream_async(self, image_callback, quality=90, audio=None):  # public
        """Coroutine form of stream()."""
        self.start(audio=audio, quality=quality)
        await self._serve_async(lambda: self._pull(image_callback))

    # ------------------------------------------------------------------ #
    # SDP and RTP payloader
    # ------------------------------------------------------------------ #
    def _sdp_media(self):  # private
        sdp = self._sdp_video()
        if self._audio_rate:
            sdp += ("m=audio 0 RTP/AVP 97\r\n"
                    "a=rtpmap:97 L16/%d/%d\r\n"
                    "a=control:trackID=1\r\n"
                    % (self._audio_rate, self._audio_channels))
        return sdp

    def _send_rtp_l16(self, pcm, n, timestamp):  # private
        if not self._fits(n * 2 + (n // (_MTU >> 1) + 1) * 16 + _PKT):
            return  # the client is too slow: drop the audio
        p = self._start(1, timestamp, 97, 1)  # PT 97, byteswapped
        p[2] = 0
        p[3] = n * 2
        p[11] = 0
        p[12] = 1 if self._audio_channels == 1 else 2  # bytes to frames
        self._send(1, pcm, pcm)
