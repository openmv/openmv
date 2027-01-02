# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# RTSP Video + Audio Server
#
# This example streams MJPEG video AND the board microphone (16-bit PCM)
# over RTSP at the same time. The server drains the microphone's ring
# buffer and interleaves both streams to the client.
#
# View with e.g.: ffplay -rtsp_transport tcp rtsp://<ip>

import network
import rtsp_audio
import audio
import audiobuffer
import csi
import time

AUDIO_RATE = 16000

csi0 = csi.CSI(stream=False)
csi0.reset()
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.QVGA)

# The microphone driver feeds a preallocated ring buffer that the server
# drains through a reader of its own. mute_ms silences the pop the
# microphone makes while it settles.
buf = audiobuffer.AudioBuffer(AUDIO_RATE, mute_ms=200)
audio.init(channels=1, frequency=AUDIO_RATE, gain_db=24)
audio.start_streaming(buf.write)

# Setup Network Interface

network_if = network.WLAN(network.STA_IF)
network_if.active(True)
network_if.connect("your-ssid", "your-password")
while not network_if.isconnected():
    print("Trying to connect. Note this may take a while...")
    time.sleep_ms(1000)

# Setup RTSP Server

server = rtsp_audio.rtsp_server(network_if)


def image_callback(pathname, session):
    return csi0.snapshot()


# Stream does not return. The SDP advertises both an MJPEG video track and
# an L16 audio track; players that support audio (VLC, ffplay) will play
# both in sync.

server.stream(image_callback, quality=70, audio=buf.reader())
