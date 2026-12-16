#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Package the 320×480 SDK Demo for Bouffalo RV32 ILP32F."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main():
    platform = Path(__file__).resolve().parents[1]
    repo = platform.parents[1]
    output = platform / "dist/guest"
    output.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    compiler = platform / "third_party/.cache/wamrc/wamrc"
    if compiler.is_file():
        env.setdefault("WAMRC", str(compiler))

    with tempfile.TemporaryDirectory(prefix="sdk-demo-", dir=output) as temporary:
        stage = Path(temporary)
        source = stage / "source"
        shutil.copytree(repo / "guest/apps/sdk-demo", source)
        with (platform / "apps/portrait-demo.patch").open("rb") as patch:
            subprocess.run(["patch", "-p1", "--batch", "--forward"], cwd=source, stdin=patch, check=True)

        bundle = stage / "sdk-demo.bundle.bin"
        subprocess.run(
            [
                sys.executable, str(repo / "tools/micropixel"), "package", str(source),
                "--aot-target", "riscv32-ilp32f", "--profile", "size",
                "--output-dir", str(stage / "build"), "--output", str(bundle),
            ],
            env=env,
            check=True,
        )
        destination = output / bundle.name
        bundle.replace(destination)
        print(destination)


if __name__ == "__main__":
    main()
