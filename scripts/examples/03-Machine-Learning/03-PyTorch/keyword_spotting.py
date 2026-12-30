# This work is licensed under the MIT license.
# Copyright (c) 2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Keyword spotting example. Listens for 10 spoken commands (yes, no, up, down, left, right, on,
# off, stop, go) with Arm's Keyword Transformer running on the NPU, and prints each one heard.
from ml.apps import KWT

kwt = KWT()

print("Listening...")
for label, score in kwt.listen():
    print("Heard: %s (%.0f%%)" % (label, score * 100))
