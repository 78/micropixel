# SPDX-License-Identifier: Apache-2.0
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("g++"), "requires a native C++ compiler")
class SceneTransaction(unittest.TestCase):
    def test_scene_retry(self):
        repo = Path(__file__).resolve().parents[4]
        host = repo / "firmware/espressif/main"
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "guest-scene-test"
            subprocess.run(
                ["g++", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-DTEST_BOUFFALO_SCENE_REFERENCES",
                 "-I" + str(host), "-I" + str(repo / "guest"),
                 "-I" + str(repo / "firmware/bouffalo/common"),
                 str(repo / "tools/tests/test_guest_scene.cpp"),
                 str(host / "platform/graphics/guest_scene.cpp"),
                 str(host / "device/text.cpp"), "-o", str(binary)],
                check=True,
            )
            subprocess.run([str(binary)], check=True)
