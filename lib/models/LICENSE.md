# Model licenses

The models in this directory are not all covered by the MIT license of the rest of the repository. Each model is licensed as listed below. The full license texts are in `licenses/`.

## OpenMV models

| File | Source | Copyright | License |
|:-----|:-------|:----------|:--------|
| `lepton_sr.tflite` | [openmv-ml](https://github.com/openmv/openmv-ml/tree/main/thermal_sr) Lepton 3.5 thermal super-resolution | OpenMV, LLC | MIT |
| `vl53l9cx_sr.tflite`, `vl53l9cx_calib.json` | [openmv-ml](https://github.com/openmv/openmv-ml/tree/main/depth_sr/vl53l9cx) VL53L9CX depth super-resolution | OpenMV, LLC | MIT |
| `force_int_quant.tflite` | Regression example and test model | OpenMV, LLC | MIT |
| `torch_*.pte` | [tools/torch_test_models.py](../../tools/torch_test_models.py) ExecuTorch unit test models | OpenMV, LLC | MIT |

## Third-party models

| File | Source | Copyright | License |
|:-----|:-------|:----------|:--------|
| `person_detect.tflite` | [TensorFlow Lite Micro](https://github.com/tensorflow/tflite-micro) person detection example | The TensorFlow Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `micro_speech.tflite` | [TensorFlow Lite Micro](https://github.com/tensorflow/tflite-micro) micro speech example | The TensorFlow Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `audio_preprocessor.tflite` | [TensorFlow Lite Micro](https://github.com/tensorflow/tflite-micro) micro speech example | The TensorFlow Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `blazeface_front_128.tflite` | [MediaPipe](https://github.com/google-ai-edge/mediapipe) BlazeFace (short range), quantized to int8 | The MediaPipe Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `face_landmarks_192.tflite` | [MediaPipe](https://github.com/google-ai-edge/mediapipe) Face Mesh, quantized to int8 | The MediaPipe Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `palm_detection_full_192.tflite` | [MediaPipe](https://github.com/google-ai-edge/mediapipe) Hand Tracking (full) palm detector, quantized to int8 | The MediaPipe Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `hand_landmarks_full_224.tflite` | [MediaPipe](https://github.com/google-ai-edge/mediapipe) Hand Tracking (full) landmark model, quantized to int8 | The MediaPipe Authors | [Apache-2.0](licenses/Apache-2.0.txt) |
| `movenet_singlepose_192.tflite` | Google MoveNet SinglePose Lightning, quantized to int8 | Google LLC | [Apache-2.0](licenses/Apache-2.0.txt) |
| `yolox_nano_p25_person_256.tflite` | [YOLOX](https://github.com/Megvii-BaseDetection/YOLOX) YOLOX-Nano, tuned on COCO persons, 25% pruned and trained for int8 by OpenMV | Megvii Inc., OpenMV, LLC | [Apache-2.0](licenses/Apache-2.0.txt) |
| `yolox_nano_p50_person_256.tflite` | [YOLOX](https://github.com/Megvii-BaseDetection/YOLOX) YOLOX-Nano, tuned on COCO persons, 50% pruned and trained for int8 by OpenMV | Megvii Inc., OpenMV, LLC | [Apache-2.0](licenses/Apache-2.0.txt) |
| `yolox_nano_coco_256.tflite` | [YOLOX](https://github.com/Megvii-BaseDetection/YOLOX) YOLOX-Nano, modified and trained for int8 by OpenMV | Megvii Inc., OpenMV, LLC | [Apache-2.0](licenses/Apache-2.0.txt) |
| `nanotrack_template.tflite`, `nanotrack_track.tflite` | [SiamTrackers](https://github.com/HonglinChu/SiamTrackers) NanoTrack V3, converted to int8 by OpenMV | Honglin Chu, OpenMV, LLC | [Apache-2.0](licenses/Apache-2.0.txt) |
| `fomo_face_detection.tflite` | Edge Impulse FOMO face detection model | Edge Impulse | Provided by Edge Impulse and redistributed with their permission |
| `yolo_lc_192.tflite` | [STM32 AI model zoo](https://github.com/STMicroelectronics/stm32ai-modelzoo) `st_yololcv1`, COCO person | STMicroelectronics | [SLA0044](licenses/SLA0044.txt) |
