# BL616CL AVB V10 desktop

Follow the [Bouffalo build instructions](../README.md) to prepare the public SDK,
dependencies and toolchains. Build with:

```sh
make -C firmware/bouffalo/boards/bl616cl
```

The build places Boot2, the firmware and the two-bank partition table under
`boards/bl616cl/build/build_out/`. The firmware image is
`micropixel_bl616cl_bl616cl.bin`.

## Program the board

On Windows, run the following from the MicroPixel checkout. Set `$SdkRoot` to the
Windows-accessible path to the prepared SDK and `$Port` to the board's CH343 port.

```powershell
./firmware/bouffalo/tools/flash.ps1 -SdkRoot $SdkRoot -Port $Port -ValidateOnly
./firmware/bouffalo/tools/flash.ps1 -SdkRoot $SdkRoot -Port $Port
```

If PowerShell treats a WSL checkout as a remote location, copy the script to
a local Windows folder and pass the original board build path with
`-BuildDirectory`.

Boot2 starts at `0x000000`, the partition table at `0x00E000` and firmware
at `0x010000`. The internal BundleFS fallback occupies
`0x380000–0x3BFFFF` and the LittleFS KV volume occupies
`0x3C0000–0x3E8FFF`. Back up the existing firmware and data before migrating
a board with a different partition table.

## Board connections

- ST7796 display at 320×480, RGB565, 8-bit 8080 DBI. CS is GPIO0, WR is GPIO2,
  DC is GPIO36 and data uses GPIO12–19.
- GT911 uses I²C0 at `0x5D`, with SDA on GPIO11 and SCL on GPIO20. ES8388 on
  the same bus uses `0x10`. Access to the shared bus is serialized.
- ES8388 plays stereo PCM at 48 kHz. I²S uses MCLK 1, BCLK 4, FS 5, DI 6 and
  DO 7. The Opus worker's stack is allocated in PSRAM.
- The one-bit SD bus uses CMD 8, CLK 9 and DAT0 10. The launcher uses the
  SD BundleFS library for apps that exceed internal capacity.

At 115200 baud, the console reports `[micropixel] READY: MPX1, UART 115200`.
Use [control.py](../tools/control.py) to query device status and manage Bundles.

## Install the SDK Demo

Prepare the WASI C++ toolchain as described in the [Guest build guide](../../../guest/README.zh-CN.md)
and build the pinned AOT compiler using the [WAMR instructions](runtime.md).
From the repository root, build the portrait Demo Bundle:

```sh
python3 firmware/bouffalo/tools/build_demo.py
```

The Bundle is written to `firmware/bouffalo/dist/guest/sdk-demo.bundle.bin`.
With a writable FAT-formatted SD card mounted on the board and pyserial
installed on the computer that owns the serial port, install and start it:

```sh
python3 firmware/bouffalo/tools/control.py --port PORT app install firmware/bouffalo/dist/guest/sdk-demo.bundle.bin --start
```

The Demo decodes the three sprite atlases at half resolution when the physical
display's short edge is 320 pixels or less. The Resources page keeps the
authored sprite sizes, source rectangles, 30 animation frames and alpha blending.
