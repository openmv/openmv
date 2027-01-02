# This file is part of the OpenMV project.
#
# Copyright (c) 2013-2026 Ibrahim Abdelkader <iabdalkader@openmv.io>
# Copyright (c) 2013-2026 Kwabena W. Agyeman <kwagyeman@openmv.io>
#
# This work is licensed under the MIT license, see the file LICENSE for details.
#
# rtsp_h264 - extends the rtsp_audio server with H.264 video (RFC 6184).
# Split from rtsp.py so boards without the hardware codec do not carry this
# code in their firmware.
#
# Pull: the server runs the loop and encodes while a client watches.
#
#   server = rtsp_h264.rtsp_server(network_if)
#   server.stream_h264(encoder, lambda p, s: csi0.snapshot())  # blocks
#
# Push: your loop encodes and hands the server each access unit, so the
# same frames can also go to a recording:
#
#   server.start(encoder, audio=buf.reader())
#   while True:
#       au = encoder.encode(csi0.snapshot())
#       recording.write(au)
#       server.write(au)

from array import array
from mp4 import nal_bounds, nal_units
import rtsp_audio
from rtsp import _MTU, _PKT, _ticks_us


class rtsp_server(rtsp_audio.rtsp_server):
    def __init__(self, network_if, port=554, send_timeout=10, buffer_size=262144):  # private
        super().__init__(network_if, port, send_timeout, buffer_size)
        self._encoder = None
        self._needs_idr = True
        self._scratch = None  # H.264 Annex-B scratch, sized on first use
        self._scratch_mv = None
        self._bounds = array("I", bytes(64 * 4))
        self._sps = None
        self._pps = None
        self._h264 = False

    # ------------------------------------------------------------------ #
    # Push API
    # ------------------------------------------------------------------ #
    def start(self, encoder=None, audio=None, audio_rate=0, audio_channels=1,
              sps_pps=None, quality=90):  # public
        """Start serving clients (push mode). With an encoder (e.g. a
        codec.H264Encoder) or its sps_pps() config the stream is H.264,
        otherwise MJPEG. audio, audio_rate and audio_channels are as for
        rtsp_audio's start()."""
        self._encoder = encoder
        if encoder is not None:
            sps_pps = encoder.sps_pps()
        self._h264 = sps_pps is not None
        if self._h264:
            # Split the Annex-B config blob into SPS and PPS.
            for nal in nal_units(sps_pps):
                if nal[0] & 0x1F == 7:
                    self._sps = bytes(nal)
                elif nal[0] & 0x1F == 8:
                    self._pps = bytes(nal)
        super().start(audio, audio_rate, audio_channels, quality)

    def write(self, frame, keyframe=None, timestamp_us=None):  # public
        """Send one frame (push mode): an H.264 access unit (Annex-B)
        when started with an encoder, else an image (MJPEG). keyframe
        defaults to whether the access unit holds an IDR. timestamp_us
        (time.ticks_us() based) defaults to the encoder's last frame."""
        if not self._h264:
            return super().write(frame, timestamp_us)
        self.poll()
        if timestamp_us is None:
            enc = self._encoder
            timestamp_us = enc.timestamp_us() if enc is not None else _ticks_us()
        ts = self._timestamp(timestamp_us)
        if self._client_ready(0):
            self._send_rtp_h264(frame, keyframe, ts)
            self._drain()

    # ------------------------------------------------------------------ #
    # Pull API
    # ------------------------------------------------------------------ #
    def stream_h264(self, encoder, image_callback, audio=None):  # public
        """Stream H.264 from a codec.H264Encoder forever (blocks), calling
        image_callback(pathname, session) for each frame while a client
        watches, with L16 PCM audio from audio (see start()). The
        encoder's SPS/PPS go out in the SDP and are repeated in-band at
        every keyframe for late joiners."""
        self.start(encoder, audio)
        self._serve(lambda: self._pull_h264(encoder, image_callback))

    async def stream_h264_async(self, encoder, image_callback, audio=None):  # public
        """Coroutine form of stream_h264()."""
        self.start(encoder, audio)
        await self._serve_async(lambda: self._pull_h264(encoder, image_callback))

    def _want_idr(self):  # private
        # The client's decoder needs a keyframe to (re)start.
        self._needs_idr = True
        enc = self._encoder
        if enc is not None and not enc.request_keyframe():
            self._needs_idr = False  # rolling refresh: no keyframe comes

    def _pull_h264(self, encoder, image_callback):  # private
        # One pull-mode step; returns how long to sleep (ms).
        self.poll()
        if not self._client_ready(0):
            return 10
        if self._transport_is_tcp and self._used():
            return 1  # the client is still taking the last frame
        self.write(encoder.encode(image_callback(self._pathname, self._session)))
        return 0

    # ------------------------------------------------------------------ #
    # SDP and RTP payloader (packets assembled in place in the ring)
    # ------------------------------------------------------------------ #
    def _sdp_video(self):  # private
        if not self._h264:
            return super()._sdp_video()
        import binascii
        plid = binascii.hexlify(self._sps[1:4]).decode()
        sps = binascii.b2a_base64(self._sps)[:-1].decode()
        pps = binascii.b2a_base64(self._pps)[:-1].decode()
        return ("m=video 0 RTP/AVP 96\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "a=fmtp:96 packetization-mode=1; profile-level-id=%s; "
                "sprop-parameter-sets=%s,%s\r\n"
                "a=control:trackID=0\r\n" % (plid, sps, pps))

    def _send_rtp_h264(self, au, keyframe, timestamp):  # private
        n = len(au)
        if isinstance(au, (bytes, bytearray)):
            src = au
            smv = memoryview(au)
        else:
            # find() needs bytes/bytearray: copy memoryviews (e.g. straight
            # from the encoder) once into the scratch buffer.
            if self._scratch is None or len(self._scratch) < n:
                self._scratch = bytearray(max(n, 65536))
                self._scratch_mv = memoryview(self._scratch)
            # Store via a window: a plain slice store also moves the rest of the buffer.
            self._scratch_mv[:n][:] = au
            src = self._scratch
            smv = self._scratch_mv
        bounds = self._bounds
        nals = nal_bounds(src, bounds, n)
        if keyframe is None:
            keyframe = False
            k = 0
            while k < nals:
                if src[bounds[k * 2]] & 0x1F == 5:  # IDR slice
                    keyframe = True
                    break
                k += 1
        if self._needs_idr:
            # The client's decoder cannot use anything before a keyframe.
            if not keyframe:
                return
            self._needs_idr = False
        k = 0
        if keyframe:
            # Repeat SPS/PPS in-band so late joiners can sync, unless the
            # access unit already carries its own (a repeat would register
            # as a second access unit with the same timestamp downstream).
            while k < nals and src[bounds[k * 2]] & 0x1F == 9:
                k += 1
            k = -2 if k >= nals or src[bounds[k * 2]] & 0x1F != 7 else 0
        if not self._fits(n + (n // (_MTU - 2) + nals + 3) * 18
                          + len(self._sps) + len(self._pps) + _PKT):
            # The client is too slow: drop the frame, and with it the
            # decoder's reference chain until the next keyframe.
            self._want_idr()
            return
        while k < nals:
            if k < 0:  # injected SPS (-2) and PPS (-1)
                src = self._sps if k == -2 else self._pps
                begin = 0
                end = len(src)
            else:
                src = smv
                begin = bounds[k * 2]
                end = bounds[k * 2 + 1]
            k += 1
            if src[begin] & 0x1F == 9:  # drop access unit delimiters
                continue
            # PT 96, marker on the access unit's last packet.
            fua = end - begin > _MTU
            p = self._start(0, timestamp, 0xE0 if k == nals else 0x60, 3 if fua else 0)
            if fua:  # FU-A fragmentation (RFC 6184)
                p[11] = begin + 1
                p[12] = src[begin]
                begin += 1
            p[2] = begin
            p[3] = end
            if not self._send(0, src, src):
                self._want_idr()
                return
