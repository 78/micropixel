# SPDX-License-Identifier: Apache-2.0
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("g++"), "requires a native C++ compiler")
class AudioStartup(unittest.TestCase):
    def test_counting_sink(self):
        test = Path(__file__).resolve().parent
        repo = test.parents[3]
        host = repo / "firmware/espressif/main"
        audio = host / "platform/audio"
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "audio-startup-test"
            subprocess.run(
                ["g++", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread", "-DDRAM_ATTR=", "-DxPortGetCoreID()=0",
                 "-I" + str(repo / "tools/tests/firmware_stubs"), "-I" + str(host), "-I" + str(repo / "guest"),
                 str(test / "audio_startup_test.cpp"), str(audio / "audio_engine.cpp"),
                 str(audio / "audio_mixer.cpp"), "-o", str(binary)],
                check=True,
            )
            for mode in ("success", "failure"):
                subprocess.run([str(binary), mode], check=True, timeout=5)
