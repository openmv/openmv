# This work is licensed under the MIT license.
# Copyright (c) 2013-2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# RTSP H.264 Stream + MP4 Recording
#
# Note: You will need an SD card to run this example.
#
# Streams H.264 video and microphone audio over RTSP while recording the
# same video and audio to an MP4 file. One loop encodes each frame once and
# hands it to both the recorder and the RTSP server.
#
# The server never waits on the network: if the viewer falls behind, frames
# are dropped from the stream (never from the recording) and the stream
# resumes at the next keyframe. A viewer joining asks the encoder for a
# keyframe, which just starts a new fragment in the recording.
#
# View with e.g.: ffplay -rtsp_transport tcp rtsp://<ip>

import audio
import audiobuffer
import codec
import csi
import machine
import mp4
import network
import rtsp_h264
import time

AUDIO_RATE = 16000
FPS = 30
RECORD_TIME = 60  # seconds

csi0 = csi.CSI(stream=False)
csi0.reset()
csi0.pixformat(csi.RGB565)
csi0.framesize(csi.VGA)
csi0.framerate(FPS)

W = csi0.width()
H = csi0.height()

# Hardware H.264 encoder: one keyframe per second, 1 Mbit/s target.
encoder = codec.H264Encoder(W, H, fps=FPS, bitrate=1000000, keyframe_interval=FPS)

# The microphone driver feeds a preallocated ring buffer. The recorder and
# the server each drain a reader of their own, so both get all the audio.
# mute_ms silences the pop the microphone makes while it settles.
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

server = rtsp_h264.rtsp_server(network_if)
server.start(encoder, audio=buf.reader())

led = machine.LED("LED_RED")
led.on()

clock = time.clock()  # Create a clock object to track the FPS.
start = time.ticks_ms()

# audio_buffer must cover one keyframe interval of wall time (the muxer
# flushes audio at keyframes): 128 KB is 4 s at 16 kHz.
with mp4.Mp4("stream_and_record.mp4", W, H, fps=FPS, audio_buffer=131072,
             audio=buf.reader(), encoder=encoder) as m:
    while time.ticks_diff(time.ticks_ms(), start) < RECORD_TIME * 1000:
        clock.tick()
        au = encoder.encode(csi0.snapshot())
        m.write(au)
        server.write(au)
        print(clock.fps())

led.off()
print("done: stream_and_record.mp4 - still streaming")

while True:
    server.write(encoder.encode(csi0.snapshot()))
