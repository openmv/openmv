# This work is licensed under the MIT license.
# Copyright (c) 2026 OpenMV LLC. All rights reserved.
# https://github.com/openmv/openmv/blob/master/LICENSE
#
# Speech-to-text example. Transcribes English speech from the microphone as it is spoken,
# using Arm's Conformer model running on the NPU. Speak close to the board: each sentence is
# printed word by word, and ends with a newline after a short pause.
from ml.apps import Conformer

conformer = Conformer()

print("Listening...")
for text, final in conformer.listen():
    print(text, end="\n" if final else "")
