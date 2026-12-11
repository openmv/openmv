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
import os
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

try:
    import image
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
# The optical flow model's error output s gives the expected error per cell, in pixels:
# b = _FLOW_MIN_ERROR + log(1 + exp(s)).
_FLOW_MIN_ERROR = 0.1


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


class OpticalFlow:
    # Dense optical flow between consecutive frames with NanoFlowNet: 160x112 GRAYSCALE frames,
    # flow per 4x4 pixel cell (40x28).
    # flow() returns a (h, w, 2) field of (dx, dy) in pixels. Models with an error output (one
    # channel) also give their confidence (conf), one value per flow cell, higher is more
    # reliable: cells whose predicted error is over max_error pixels are below min_conf, which
    # is what draw_flow() takes as min_confidence. The outputs are told apart by their channels
    # (flow 2, error 1), not their order. The model defaults to one in ROMFS. width and height
    # are the frames the model takes, as one input with both frames per pixel, or (faster to
    # fill) as two inputs, the previous and the current frame. Every buffer is allocated once,
    # so frames don't trigger the GC.
    def __init__(self, model=None, max_error=1.0):
        if model is None:
            model = self._default_model()
        try:
            self.model = Model(model)
        except OSError as e:
            _missing(e, "Model", model, "model")
        shapes = self.model.input_shape
        _, self.height, self.width, c = shapes[0]
        self.separate = len(shapes) == 2  # one input per frame
        if self.separate:
            if tuple(shapes[1]) != tuple(shapes[0]) or c != 1:
                raise ValueError("Expected two inputs of the same gray frame size")
        elif c != 2:
            raise ValueError("Expected a model input of two gray frames")
        self.pixformat = image.GRAYSCALE
        # The model's int8 inputs must be (pixel - 128) (to_ndarray("b")): a scale of 1/128 with
        # zero point 0.
        for scale, zero in zip(self.model.input_scale, self.model.input_zero_point):
            if abs(scale * 128 - 1) > 0.01 or zero != 0:
                raise ValueError("Expected an int8 input of (pixel - 128)")

        # One frame buffer: it holds the previous frame until the current one replaces it while
        # the inputs are filled, so it holds the previous frame again for the next call.
        self.frame = bytearray(self.width * self.height)
        self.view = np.frombuffer(self.frame, dtype=np.int8)
        self.img = None  # the current frame, during predict()
        self.started = False  # a frame has been kept
        self.inputs = None  # (tensor view, frame view) pairs per frame, set on the first predict()

        # Outputs, told apart by their channels: the flow (2) and, if any, the error (1).
        shapes = self.model.output_shape
        self.i_flow = [i for i, s in enumerate(shapes) if s[-1] == 2][0]
        err = [i for i, s in enumerate(shapes) if s[-1] == 1]
        _, fh, fw, _ = shapes[self.i_flow]
        self.out = np.zeros((1, fh, fw, 2), dtype=np.float)
        self.field = self.out[0]
        self.out_scale = self.model.output_scale[self.i_flow]
        self.out_zero = self.model.output_zero_point[self.i_flow]

        # The confidence, (fh, fw), or None for a model without it. The predicted error is a
        # monotonic function of the error output s, so the confidence is -s and the threshold
        # for max_error is worked out once here.
        self.conf = None
        self.min_conf = 0.0
        if err:
            self.i_err = err[0]
            self.conf = np.zeros((fh, fw), dtype=np.float)
            self.conf_zero = self.model.output_zero_point[self.i_err]
            self.conf_scale = -self.model.output_scale[self.i_err]
            if max_error <= _FLOW_MIN_ERROR:
                raise ValueError("Expected max_error over 0.1")
            self.min_conf = -math.log(math.exp(max_error - _FLOW_MIN_ERROR) - 1)

        # Bound once, as they're passed to predict() every frame.
        self._fill = [self._fill_previous, self._fill_current] if self.separate else [self._fill_input]
        self._dequantize = self._dequantize_output

    @staticmethod
    def _default_model():
        for name in ("nanoflownet_112x160", "nanoflownet_s_112x160"):
            path = "/rom/%s.tflite" % name
            try:
                os.stat(path)
                return path
            except OSError:
                pass
        raise OSError(errno.ENOENT, "No optical flow model in /rom, update the ROMFS or pass model=<path>")

    def _fill_previous(self, buf, shape, dtype):
        # Two-input models: the previous frame into input 0 (a plain copy).
        buf[:] = self.frame

    def _fill_current(self, buf, shape, dtype):
        # Two-input models: the current frame into input 1, then kept for the next call.
        self.img.to_ndarray("b", buffer=buf)
        self.frame[:] = buf

    def _fill_input(self, buf, shape, dtype):
        # Single-input models: writes the frames into the int8 input tensor, per pixel the
        # previous frame then the current one. The previous frame is copied out of the buffer
        # before the current one is converted into it. The tensor stays at the same address, so
        # its views are made once.
        if self.inputs is None:
            t = np.frombuffer(buf, dtype=np.int8)
            self.inputs = (t[0::2], t[1::2])
        self.inputs[0][:] = self.view
        self.img.to_ndarray("b", buffer=self.frame)
        self.inputs[1][:] = self.view

    def _dequantize_output(self, model, inputs, outputs):
        # Runs in predict(), while the int8 outputs are valid.
        self.out[:] = outputs[self.i_flow]
        self.out -= self.out_zero
        self.out *= self.out_scale
        if self.conf is not None:
            self.conf[:] = outputs[self.i_err][0][:, :, 0]
            self.conf -= self.conf_zero
            self.conf *= self.conf_scale
        return self.field

    def flow(self, img):
        # Returns the flow from the previous frame to img (width x height, GRAYSCALE) as an
        # (h, w, 2) array of (dx, dy) in pixels, or None for the first frame. The array, and
        # conf, are overwritten by the next call.
        if img.width() != self.width or img.height() != self.height or img.format() != self.pixformat:
            raise ValueError("Expected a %dx%d GRAYSCALE frame" % (self.width, self.height))
        if not self.started:
            # The first frame: only kept.
            img.to_ndarray("b", buffer=self.frame)
            self.started = True
            return None
        self.img = img
        try:
            return self.model.predict(self._fill, callback=self._dequantize)
        finally:
            self.img = None  # don't keep the frame alive

    @staticmethod
    def mean(flow):
        # The global motion: the mean (dx, dy) over all cells.
        return np.mean(flow[:, :, 0]), np.mean(flow[:, :, 1])
