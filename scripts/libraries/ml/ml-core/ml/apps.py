# Copyright (C) 2024 OpenMV, LLC.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
#
# 1. Redistributions of source code must retain the above copyright
#    notice, this list of conditions and the following disclaimer.
# 2. Redistributions in binary form must reproduce the above copyright
#    notice, this list of conditions and the following disclaimer in
#    the documentation and/or other materials provided with the
#    distribution.
# 3. Any redistribution, use, or modification in source or binary form
#    is done solely for personal benefit and not for any commercial
#    purpose or for monetary gain. For commercial licensing options,
#    please contact openmv@openmv.io
#
# THIS SOFTWARE IS PROVIDED BY THE LICENSOR AND COPYRIGHT OWNER "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
# THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
# PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE LICENSOR OR COPYRIGHT
# OWNER BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
# PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
# PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
# OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
import errno
import math
import struct
import time
from ml import Model
from micropython import const
from ulab import numpy as np

try:
    import audio
except (ImportError, AttributeError):
    pass

try:
    from uml import convex_upsample, depth_to_space, grid_sample
except (ImportError, AttributeError):
    pass

try:
    import csi
except (ImportError, AttributeError):
    pass


class MicroSpeech:
    _SLICE_SIZE = const(40)
    _SLICE_COUNT = const(49)
    _SLICE_TIME_MS = const(30)
    _AUDIO_FREQUENCY = const(16000)
    _SAMPLES_PER_STEP = const(10 * (_AUDIO_FREQUENCY // 1000))  # 10ms * 16 Samples/ms
    _CATEGORY_COUNT = const(4)
    _AVERAGE_WINDOW_SAMPLES = const(1020 // _SLICE_TIME_MS)

    def __init__(self, preprocessor=None, micro_speech=None, labels=None, **kwargs):
        self.preprocessor = preprocessor
        if preprocessor is None:
            self.preprocessor = Model("/rom/audio_preprocessor.tflite")
        self.labels, self.micro_speech = (labels, micro_speech)
        if micro_speech is None:
            self.micro_speech = Model("/rom/micro_speech.tflite")
            self.labels = self.micro_speech.labels
        # 16 samples/1ms
        self.audio_buffer = np.zeros((1, _SAMPLES_PER_STEP * 3), dtype=np.int16)
        self.spectrogram = np.zeros((1, _SLICE_COUNT * _SLICE_SIZE), dtype=np.int8)
        self.pred_history = np.zeros((_AVERAGE_WINDOW_SAMPLES, _CATEGORY_COUNT), dtype=np.float)
        self.audio_started = False
        audio.init(channels=1, frequency=_AUDIO_FREQUENCY, samples=_SAMPLES_PER_STEP * 2, **kwargs)

    def audio_callback(self, buf):
        # Roll the audio buffer to the left, and add the new samples.
        self.audio_buffer = np.roll(self.audio_buffer, -(_SAMPLES_PER_STEP * 2), axis=1)
        self.audio_buffer[0, _SAMPLES_PER_STEP:] = np.frombuffer(buf, dtype=np.int16)

        # Roll the spectrogram to the left and add the new slice.
        self.spectrogram = np.roll(self.spectrogram, -_SLICE_SIZE, axis=1)
        self.spectrogram[0, -_SLICE_SIZE:] = self.preprocessor.predict([self.audio_buffer])

        # Roll the prediction history and add the new prediction.
        self.pred_history = np.roll(self.pred_history, -1, axis=0)
        self.pred_history[-1] = self.micro_speech.predict([self.spectrogram])[0]

    def start_audio_streaming(self):
        if self.audio_started is False:
            self.spectrogram[:] = 0
            self.pred_history[:] = 0
            audio.start_streaming(self.audio_callback)
            self.audio_started = True

    def stop_audio_streaming(self):
        audio.stop_streaming()
        self.audio_started = False

    def listen(self, timeout=0, callback=None, threshold=0.65, filter=["Yes", "No"]):
        self.start_audio_streaming()
        stat_ms = time.ticks_ms()
        while True:
            average_scores = np.mean(self.pred_history, axis=0)
            max_score_index = np.argmax(average_scores)
            max_score = average_scores[max_score_index]
            label = self.labels[max_score_index]
            if max_score > threshold and label in filter:
                self.pred_history[:] = 0
                self.spectrogram[:] = 0
                if callback is None:
                    if timeout != -1:  # non-blocking mode
                        self.stop_audio_streaming()
                    return (label, average_scores)
                callback(label, average_scores)
            if timeout == -1:  # non-blocking mode
                return (None, average_scores)
            if timeout != 0 and (time.ticks_ms() - stat_ms) > timeout:
                self.stop_audio_streaming()
                return (None, average_scores)
            time.sleep_ms(1)


# Convex upsampling super-resolution: 4x, and the logit scale and offset the models were
# trained with.
_SR_SCALE = const(4)
_SR_LOGIT_SCALE = const(2)
_SR_LOGIT_OFFSET = const(3)
# The depth model's log depth range in mm, and its step scale.
_DEPTH_LOG_MIN = const(100)
_DEPTH_LOG_MAX = const(10000)
_DEPTH_SLOPE = const(8)
# The thermal model's smallest temperature std, in Celsius.
_THERMAL_MIN_STD = 0.5


def _tof_files(tof, model, calibration):
    # The model and calibration files, by default the sensor's in ROMFS.
    names = {"VL53L9CX": "vl53l9cx"}
    name = None
    for sensor in names:
        if getattr(csi, sensor, None) == tof.cid():
            name = names[sensor]
    if name is None and model is None:
        raise ValueError("No model for this sensor, pass model=<path>")
    if model is None:
        model = "/rom/%s_sr.tflite" % name
    if calibration is None and name is not None:
        calibration = "/rom/%s_calib.json" % name
    return model, calibration


def _missing(e, what, path, arg):
    # A clear error for a file that isn't there, other errors are raised as they are.
    if e.errno != errno.ENOENT:
        raise e
    if path.startswith("/rom/"):
        how = "update the ROMFS or pass %s=<path>" % arg
    else:
        how = "check the path passed as %s=" % arg
    raise OSError(errno.ENOENT, "%s %s not found, %s" % (what, path, how))


class _ConvexSR:
    # A super-resolution model that predicts, for each output pixel, blend weights over the
    # 3x3 neighboring input pixels: the output is a weighted average of the measured values.
    # The int8 weights are used as they are, so their scale and offset are the output's.
    def __init__(self, model, w, h):
        try:
            self.model = Model(model)
        except OSError as e:
            _missing(e, "Model", model, "model")
        self.w, self.h = w, h
        self.out_w, self.out_h = w * _SR_SCALE, h * _SR_SCALE
        self.weight_scale = self.model.output_scale[0] * _SR_LOGIT_SCALE
        self.weight_offset = self.model.output_zero_point[0] + _SR_LOGIT_OFFSET / self.model.output_scale[0]
        self._planes = self._out = None
        # Bound once, as it's passed to predict() every frame.
        self._callback = self._upsample

    def _upsample(self, model, inputs, outputs):
        # Runs in predict(), while the model's output (the weights) is valid: it's in
        # memory that's reused once predict() returns.
        weights = outputs[0][0]
        return [convex_upsample(p, weights, _SR_SCALE, scale=self.weight_scale,
                                offset=self.weight_offset, out=o)
                for p, o in zip(self._planes, self._out)]

    def upsample(self, values, *planes, out=None):
        # Upsamples each (h, w) plane (e.g. the signal, or a copy mapped for drawing, or
        # without planes, values) with the weights the model predicts from values (a frame
        # from read()). Each call runs the model, so pass all of a frame's planes in one
        # call. Returns a (h * 4, w * 4) float array per plane, or with out= (a GRAYSCALE
        # image or None per plane), writes into the images (rounded and clamped to 0-255).
        # Returns one plane's result, or a tuple of them.
        if not planes:
            planes = (values,)
        if len(planes) == 1:
            out = (out,)
        elif out is None:
            out = (None,) * len(planes)
        elif len(out) != len(planes):
            raise ValueError("Expected an out per plane")
        self._planes, self._out = planes, out
        try:
            result = self.model.predict([self._features(values)], callback=self._callback)
        finally:
            # Don't keep the planes and images alive.
            self._planes = self._out = None
        return result[0] if len(planes) == 1 else tuple(result)


class DepthSR(_ConvexSR):
    # Upscales a time-of-flight sensor's depth 4x (the VL53L9CX's 54x42 zones to 216x168)
    # with a depth super-resolution model. tof is the sensor, with the depth plane enabled.
    # With color (a color sensor), align() aligns its images to the upscaled depth, using
    # tof's intrinsics (IOCTL_TOF_GET_INTRINSICS) and the calibration file (JSON): the
    # color image's size the calibration was made at, its focal length in pixels, its
    # rotation from tof (a rotation vector, radians) and its translation from tof (x and
    # y, mm). The model and calibration default to the sensor's in ROMFS
    # (/rom/<sensor>_sr.tflite and /rom/<sensor>_calib.json).
    def __init__(self, tof, color=None, model=None, calibration=None):
        model, calibration = _tof_files(tof, model, calibration)
        if color is not None and calibration is None:
            raise ValueError("No calibration for this sensor, pass calibration=<path>")
        super().__init__(model, tof.width(), tof.height())
        self.tof = tof
        enabled = tof.ioctl(csi.IOCTL_TOF_GET_ENABLED_PLANES)
        if not enabled & csi.TOF_PLANE_DEPTH:
            raise ValueError("Enable the depth plane")
        planes = sum((enabled >> i) & 1 for i in range(32))
        self.planes = np.zeros((self.h, self.w, planes), dtype=np.float)
        self.depth = np.zeros((self.h, self.w), dtype=np.float)
        self.features = np.zeros((1, self.h, self.w, 3), dtype=np.float)
        if color is not None:
            import json

            try:
                with open(calibration) as f:
                    cal = json.load(f)
            except OSError as e:
                _missing(e, "Calibration file", calibration, "calibration")
            self._build_grid(color, cal)

    def read(self):
        # Reads a frame. Returns the depth (h, w) in mm, 0 where there's no return, in an
        # array the next read() overwrites. Pass it to upsample(), with the planes to
        # upsample (e.g. a copy mapped for drawing), and to align().
        self.tof.ioctl(csi.IOCTL_TOF_READ_PLANES, self.planes)
        self.depth[:] = self.planes[:, :, 0]
        return self.depth

    def _features(self, depth):
        # The model sees zones without a return as far: log depth, and its steps from the
        # left and upper zones.
        far = np.where(depth > 0, depth, _DEPTH_LOG_MAX)
        logd = np.log(np.clip(far, _DEPTH_LOG_MIN, _DEPTH_LOG_MAX) / _DEPTH_LOG_MIN)
        logd = logd / math.log(_DEPTH_LOG_MAX / _DEPTH_LOG_MIN)
        f = self.features
        f[0, :, :, 0] = logd
        f[0, :, 1:, 1] = np.clip((logd[:, 1:] - logd[:, :-1]) * _DEPTH_SLOPE, -0.99, 0.99)
        f[0, 1:, :, 2] = np.clip((logd[1:, :] - logd[:-1, :]) * _DEPTH_SLOPE, -0.99, 0.99)
        return f

    def _build_grid(self, color, cal):
        # The color pixel of each upscaled pixel for far objects (gx, gy), and the shift of
        # near objects, which is divided by the distance (kx, ky). The calibration is scaled
        # to the color sensor's resolution.
        cx, cy, focal, distortion = self.tof.ioctl(csi.IOCTL_TOF_GET_INTRINSICS)
        cal_w, cal_h = cal["size"]
        sx, sy = color.width() / cal_w, color.height() / cal_h
        f = cal["focal"]
        tx, ty = cal["translation"]
        # The rotation matrix from the rotation vector.
        rx, ry, rz = cal["rotation"]
        angle = math.sqrt(rx * rx + ry * ry + rz * rz)
        x, y, z = (rx / angle, ry / angle, rz / angle) if angle else (0.0, 0.0, 1.0)
        c, s = math.cos(angle), math.sin(angle)
        r = ((c + x * x * (1 - c), x * y * (1 - c) - z * s, x * z * (1 - c) + y * s),
             (y * x * (1 - c) + z * s, c + y * y * (1 - c), y * z * (1 - c) - x * s),
             (z * x * (1 - c) - y * s, z * y * (1 - c) + x * s, c + z * z * (1 - c)))
        oh, ow = self.out_h, self.out_w
        self.gx = np.zeros((oh, ow), dtype=np.float)
        self.gy = np.zeros((oh, ow), dtype=np.float)
        self.kx = np.zeros((oh, ow), dtype=np.float)
        self.ky = np.zeros((oh, ow), dtype=np.float)
        self.grid = np.zeros((oh, ow, 2), dtype=np.float)
        self.aligned = np.zeros((oh, ow, 3), dtype=np.float)
        self.ones = np.ones((1, 1, _SR_SCALE * _SR_SCALE), dtype=np.float)
        # The zone coordinates of the upscaled pixels' centers, from the optical center.
        X = (np.arange(ow, dtype=np.float) + 0.5) / _SR_SCALE - 0.5 - cx
        for j in range(oh):
            Y = (j + 0.5) / _SR_SCALE - 0.5 - cy
            # The pixel's direction through the lens, the distance is along it.
            d = (X * X + Y * Y) * distortion + 1
            u, v = X / (focal * d), Y / (focal * d)
            n = 1 / np.sqrt(u * u + v * v + 1)
            qx = (u * r[0][0] + v * r[0][1] + r[0][2]) * n
            qy = (u * r[1][0] + v * r[1][1] + r[1][2]) * n
            qz = (u * r[2][0] + v * r[2][1] + r[2][2]) * n
            # The color pixel centers are integers.
            self.gx[j] = (qx / qz * f + cal_w / 2) * sx - 0.5
            self.gy[j] = (qy / qz * f + cal_h / 2) * sy - 0.5
            self.kx[j] = (f * tx * sx) / qz
            self.ky[j] = (f * ty * sy) / qz

    def align(self, depth, img):
        # Aligns a color image to depth (a frame from read()), upscaled. Returns a
        # (h * 4, w * 4, 3) float array of 0 to 1. Near objects are shifted between the
        # sensors, by the inverse of their distance; zones without a return count as far.
        far = np.where(depth > 0, depth, _DEPTH_LOG_MAX)
        inverse = depth_to_space((1 / far).reshape((self.h, self.w, 1)) * self.ones, _SR_SCALE)
        self.grid[:, :, 0] = self.gx + self.kx * inverse
        self.grid[:, :, 1] = self.gy + self.ky * inverse
        grid_sample(img, self.grid, self.aligned)
        return self.aligned


class ThermalSR(_ConvexSR):
    # Upscales a FLIR Lepton's temperatures 4x (160x120 to 640x480) with the thermal
    # super-resolution model. lepton is the sensor, in measurement mode.
    def __init__(self, lepton, model="/rom/lepton_sr.tflite"):
        super().__init__(model, lepton.width(), lepton.height())
        self.lepton = lepton
        self.temps = np.zeros((self.h, self.w), dtype=np.float)
        self.features = np.zeros((1, self.h, self.w, 1), dtype=np.float)
        # The first frames after reset() aren't all valid temperatures.
        lepton.snapshot(frames=2)

    def read(self):
        # Reads a frame. Returns the temperatures (h, w) in Celsius. Pass them to upsample(),
        # with the planes to upsample, e.g. a copy mapped for drawing.
        self.lepton.ioctl(csi.IOCTL_LEPTON_READ_TEMPS, self.temps)
        return self.temps

    def _features(self, temps):
        # The temperatures normalized by the frame's mean and std, the model computes the
        # steps between pixels itself.
        k = 1 / (4 * max(np.std(temps), _THERMAL_MIN_STD))
        self.features[0, :, :, 0] = np.clip((temps - np.mean(temps)) * k, -1, 1)
        return self.features


# Speech-to-text with Arm's Conformer-S (int8, ExecuTorch, Ethos-U85).
#
# The model takes up to 7 s of audio as 700 frames of 80 log-mel features (25 ms window,
# 10 ms hop, padded with -20), and returns CTC logits over 129 tokens (0 = blank) for every
# ~4 input frames.
_CF_N_FFT = const(512)
_CF_HOP = const(160)
_CF_N_MELS = const(80)
_CF_FRAMES = const(700)
_CF_PAD = const(-20)
_CF_MAX_SAMPLES = const((_CF_FRAMES - 1) * _CF_HOP + _CF_N_FFT)


class Conformer:
    def __init__(self, path="/rom/conformer.pte"):
        from ml import LogMel  # Only on boards with the ML ops.

        self.model = Model(path)
        self.labels = self.model.labels
        self.logmel = LogMel(_CF_N_MELS, n_fft=_CF_N_FFT, hop=_CF_HOP)
        self.feats = np.full((_CF_FRAMES, _CF_N_MELS), _CF_PAD, dtype=np.float)
        self.wav_raw = None
        self.wav_pcm = None

    def _pad(self, n):
        # Pads the features from frame n. Skipped when full: an empty slice is not assigned.
        if n < _CF_FRAMES:
            self.feats[n:, :] = _CF_PAD

    def _keep(self, n, keep):
        # Moves the last keep of n frames to the start. Returns the frames kept.
        keep = min(keep, n)
        if keep and n > keep:
            self.feats[:keep] = self.feats[n - keep:n]
        return keep

    def _infer(self):
        # Runs the model on the features, and returns the best token of each output frame.
        out = self.model.predict([self.feats.reshape((1, _CF_FRAMES, _CF_N_MELS)),
                                  lambda b, s, d: struct.pack_into("<i", b, 0, _CF_FRAMES)])
        return [int(t) for t in np.argmax(out[0].reshape((-1, len(self.labels))), axis=1)]

    def _decode(self, ids, end=None):
        # Greedy CTC: collapses repeats and drops blanks, up to output frame end.
        text, prev = [], 0
        for t in ids[:end]:
            if t != 0 and t != prev:
                text.append(self.labels[t])
            prev = t
        return "".join(text).strip()

    def transcribe(self, pcm):
        # Transcribes up to 7 s of 16 kHz float PCM samples in [-1, 1).
        self._pad(self.logmel(pcm, self.feats))
        return self._decode(self._infer())

    def transcribe_wav(self, path):
        # Transcribes a 16 kHz mono 16-bit PCM WAV file, up to 7 s.
        if self.wav_raw is None:
            self.wav_raw = bytearray(_CF_MAX_SAMPLES * 2)
            self.wav_pcm = np.zeros(_CF_MAX_SAMPLES, dtype=np.float)
        with open(path, "rb") as f:
            f.seek(12)
            while True:
                chunk, size = struct.unpack("<4sI", f.read(8))
                if chunk == b"data":
                    break
                f.seek(size, 1)
            n = f.readinto(memoryview(self.wav_raw)[:min(size, _CF_MAX_SAMPLES * 2)]) // 2
        pcm = self.wav_pcm[:n]
        pcm[:] = np.frombuffer(self.wav_raw, dtype=np.int16, count=n)
        pcm *= 1 / 32768
        return self.transcribe(pcm)

    def listen(self, every=50, endpoint=0.5, context=30, stable=3, target=0.5, max_gain=8,
               frequency=16000, gain_db=24):
        # Transcribes speech from the microphone as it is spoken. Yields (text, final) tuples:
        # text is the next words of the current sentence, and final is True when the sentence
        # is complete, so printing text, with a newline when final, shows the transcript.
        #
        # Features are computed every 10 ms into the current segment, and the model runs on
        # the segment every `every` frames. The model decides where speech is: a segment ends
        # when it has text followed by `endpoint` seconds of blank output, and the next starts
        # fresh. Without text, only the last `context` frames are kept. When the segment fills
        # the 7 s window, it ends at the last pause and the rest starts the next segment. Words
        # are yielded once `stable` consecutive runs agree on them; words are not revised once
        # yielded.
        #
        # The level is normalized: the gain brings the recent peak (decaying ~40% per second)
        # to `target`, limited to `max_gain`, so speech is not amplified far beyond the level
        # the model was trained on. The model was trained on clean, close-mic speech.
        #
        # The mic is sampled at `frequency` (16 kHz, or a multiple of it, which is decimated to
        # 16 kHz by averaging). Buffers are pulled with get_buffer(), which returns every buffer
        # in order, one 10 ms hop each.
        decim = frequency // 16000
        audio.init(channels=1, frequency=frequency, gain_db=gain_db, highpass=0.9883,
                   samples=decim * _CF_HOP, buffers=64, overflow=False)
        win = np.zeros(_CF_N_FFT, dtype=np.float)
        rate = None  # Input frames per output frame.
        tail = None  # Output frames of blank that end a segment.
        n = 0  # Frames in the segment.
        count = 0
        peak = 1e-4
        partials, sent = [], ""
        audio.start_streaming(None)
        try:
            while True:
                pcm = np.frombuffer(audio.get_buffer(timeout=1000), dtype=np.int16)
                x = np.mean(pcm.reshape((_CF_HOP, decim)), axis=1) / 32768.0
                count += 1
                if count < 50:
                    continue  # Skips the first 0.5 s: capture start transient.
                peak = max(peak * 0.995, np.max(abs(x)))
                gain = min(target / peak, max_gain)
                win[:_CF_N_FFT - _CF_HOP] = win[_CF_HOP:]
                win[_CF_N_FFT - _CF_HOP:] = x * gain
                self.logmel(win, self.feats, n)
                n += 1
                if n % every and n < _CF_FRAMES:
                    continue

                self._pad(n)
                ids = self._infer()
                if rate is None:
                    rate = _CF_FRAMES / len(ids)
                    tail = int(endpoint * 100 / rate)
                used = min(int(n / rate) + 1, len(ids))  # Output frames covering the segment.
                last = -1
                for i in range(used):
                    if ids[i]:
                        last = i

                if last < 0:
                    # Nothing said: keeps the last frames as context for the next words.
                    n = self._keep(n, context)
                    continue

                end = None
                if used - 1 - last >= tail:
                    # Text followed by silence: the sentence is complete. The next one starts
                    # fresh: the silence can still hold the end of the last word, which would
                    # be recognized again.
                    end = last + 1
                    n = 0
                elif n >= _CF_FRAMES:
                    # Window full: ends at the last pause, and continues from there.
                    end = last
                    while end > 2 and (ids[end] or ids[end - 1] or ids[end - 2]):
                        end -= 1
                    if end <= 2:
                        end = last + 1
                    n = self._keep(n, n - min(int(end * rate), n))

                if end is not None:
                    text = self._decode(ids, end)
                    partials, rest = [], _rest(text, sent)
                    if sent or len(text) >= 3:  # Lone fragments are usually noise.
                        yield rest, True
                    sent = ""
                    continue

                partials = (partials + [self._decode(ids, used)])[-stable:]
                if len(partials) == stable:
                    words = _stable_words(partials)
                    if len(words) > len(sent) and words.startswith(sent):
                        yield words[len(sent):], False
                        sent = words
        finally:
            audio.stop_streaming()


def _stable_words(partials):
    # The words common to the partial transcripts, except the last word of the newest, which
    # is often incomplete.
    text = partials[-1]
    i = 0
    while i < len(text) and all(i < len(p) and p[i] == text[i] for p in partials):
        i += 1
    return text[:text.rfind(" ", 0, i) + 1]


def _rest(text, sent):
    # The final transcript after the words already yielded. Yielded words are kept even if
    # the model revised them.
    if text.startswith(sent):
        return text[len(sent):]
    return " ".join(text.split()[len(sent.split()):])


# Keyword spotting with Arm's Keyword Transformer (KWT-1, A16W8, ExecuTorch, Ethos-U85).
#
# The model recognizes 10 words (yes, no, up, down, left, right, on, off, stop, go), plus
# silence and unknown words, in 1 s of 16 kHz audio. It takes 98 frames of 80 log-mel features
# (TensorFlow style: 30 ms window in a 512-point FFT, 10 ms hop, magnitude, 20 Hz to 7.6 kHz),
# and returns 12 logits. The features' DCT to MFCCs is part of the model.
_KWT_WIN = const(480)
_KWT_HOP = const(160)
_KWT_N_MELS = const(80)
_KWT_FRAMES = const(98)
_KWT_SAMPLES = const((_KWT_FRAMES - 1) * _KWT_HOP + _KWT_WIN)


class KWT:
    def __init__(self, path="/rom/kwt.pte"):
        from ml import LogMel  # Only on boards with the ML ops.

        self.model = Model(path)
        self.labels = self.model.labels
        self.logmel = LogMel(_KWT_N_MELS, n_fft=512, hop=_KWT_HOP, win_length=_KWT_WIN, power=1,
                             f_min=20, f_max=7600, tf=True)
        self.feats = np.zeros((_KWT_FRAMES, _KWT_N_MELS), dtype=np.float)

    def _scores(self):
        # Runs the model on the features, and returns the probabilities of the labels.
        x = self.model.predict([self.feats.reshape((1, _KWT_FRAMES, _KWT_N_MELS))])[0].flatten()
        x = np.exp(x - np.max(x))
        return x / np.sum(x)

    def predict(self, pcm):
        # Returns the probabilities of the labels for 1 s of 16 kHz float PCM samples in [-1, 1).
        if len(pcm) < _KWT_SAMPLES:
            raise ValueError("pcm must be at least %d samples" % _KWT_SAMPLES)
        self.logmel(pcm, self.feats)
        return self._scores()

    def listen(self, threshold=0.8, every=20, holdoff=1.0, gain_db=24):
        # Listens to the microphone, and yields (label, score) when a word is heard.
        #
        # Features are computed every 10 ms over the last 1 s of audio, and the model runs every
        # `every` frames. A word is reported when its probability is at least `threshold`;
        # after that, words are not reported for `holdoff` seconds, so a word is reported once.
        audio.init(channels=1, frequency=16000, gain_db=gain_db, highpass=0.9883,
                   samples=_KWT_HOP, buffers=64, overflow=False)
        win = np.zeros(_KWT_WIN, dtype=np.float)
        count = 0
        quiet = 0
        audio.start_streaming(None)
        try:
            while True:
                x = np.frombuffer(audio.get_buffer(timeout=1000), dtype=np.int16) / 32768.0
                count += 1
                if count < 50:
                    continue  # Skips the first 0.5 s: capture start transient.
                win[:_KWT_WIN - _KWT_HOP] = win[_KWT_HOP:]
                win[_KWT_WIN - _KWT_HOP:] = x
                self.feats[:-1] = self.feats[1:]
                self.logmel(win, self.feats, _KWT_FRAMES - 1)
                if quiet:
                    quiet -= 1
                if count % every or count < 50 + _KWT_FRAMES:
                    continue
                scores = self._scores()
                best = int(np.argmax(scores))
                if best >= 2 and scores[best] >= threshold and not quiet:
                    quiet = int(holdoff * 100)
                    yield self.labels[best], float(scores[best])
        finally:
            audio.stop_streaming()
