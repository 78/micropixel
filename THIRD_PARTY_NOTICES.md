# Third-party notices

Unless otherwise noted, project-authored source code, documentation, and assets are licensed under the
[Apache License 2.0](LICENSE).

## WebAssembly Micro Runtime

`firmware/espressif/components/wasm-micro-runtime/` is a Git submodule of the MicroPixel WebAssembly Micro Runtime
(WAMR) fork:

- fork: <https://github.com/78/wasm-micro-runtime>;
- branch: `wamr-host/esp-idf-psram`;
- pinned commit: `0982ec5e5ecb4ad17061d6538875417727c8b1ea`;
- upstream: <https://github.com/bytecodealliance/wasm-micro-runtime>;
- license: Apache-2.0 WITH LLVM-exception.

After submodule initialization, the applicable license, third-party attributions, and component-specific license
files are present in that directory.

## esp-http3

MicroPixel uses the [upstream esp-http3 client](https://github.com/78/esp-http3) at version 1.6.2
under the Apache-2.0 license. The version is pinned in the
[firmware component manifest](firmware/espressif/main/idf_component.yml).

## ESP-IoT-Solution

`firmware/espressif/components/esp-iot-solution/` is a Git submodule of the MicroPixel fork of Espressif's
esp-iot-solution; the build only uses its `esp_lvgl_adapter` component through `override_path`:

- fork: <https://github.com/78/esp-iot-solution>;
- branch: `codex/lvgl-monotonic-tick`;
- pinned commit: `4765b3d52ded56f40cdeb058377c9b012287046d`;
- upstream: <https://github.com/espressif/esp-iot-solution>;
- copyright: Espressif Systems (Shanghai) CO LTD;
- license: Apache-2.0.

Its `esp_lcd_touch_spd2010` component is additionally copied into
`firmware/espressif/patched_components/esp_lcd_touch_spd2010/` and changed in two places: that
component cannot read registers on ESP-IDF 6.1, because it passes `0` as
`esp_lcd_panel_io_rx_param()`'s command, which selects a zero-length command phase that 6.1 rejects
where the controller needs a read with no preceding byte; and it publishes a poll that finds no
pending report as a finger lift, which makes one tap register as two on the SenseCAP Watcher, whose
touch interrupt line is on an I/O expander rather than a GPIO and which therefore has to poll. The
copy is Apache-2.0 like the original, and its `README.md` records both divergences and how to drop the
copy once the component is fixed upstream.

- copied component: <https://github.com/espressif/esp-iot-solution/tree/master/components/display/lcd_touch/esp_lcd_touch_spd2010>;
- copy origin: the pinned submodule commit above;
- modification 1: `i2c_read` passes `-1` instead of `0` to `esp_lcd_panel_io_rx_param()`;
- modification 2: `read_data()` returns `ESP_ERR_INVALID_RESPONSE` and leaves `tp->data` untouched
  when no report frame was pending, and `read_tp_hdp()` reports a frame whose points all carry
  `weight == 0` as zero points, so that a lift is only ever published from controller data;
- license: Apache-2.0.

## LLVM libc++ in Guest applications

MicroPixel Guest applications are compiled with libc++ headers and selected static-library objects distributed by
wasi-sdk. Link-time garbage collection retains only objects referenced by each Guest:

- upstream: <https://github.com/llvm/llvm-project/tree/main/libcxx>;
- toolchain distribution: <https://github.com/WebAssembly/wasi-sdk>;
- license: Apache-2.0 WITH LLVM-exception.

The toolchain distributions contain the complete applicable license and attribution files. MicroPixel does not
copy the libc++ source tree into this repository.

## SenseCAP Watcher board power sequencing

The PCA95xx rail directions, the rail startup order and the active levels in
`firmware/espressif/main/platform/boards/sensecap-watcher/board_power.cpp` follow
the board support package published for the SenseCAP Watcher. MicroPixel drives
the expander through its own I2C device handle and keeps its own peripheral
lifecycle.

- upstream: <https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware>;
- file: `components/sensecap-watcher/sensecap-watcher.c`;
- referenced revision: `a02671cd866f91a34f3e4f63a1d8109cda4c03d0`;
- license: Apache-2.0.

The same sequence is implemented independently by the xiaozhi-esp32 board
`main/boards/sensecap-watcher/sensecap_watcher.cc`, which was used to confirm
that the vendor's direction masks are correct and its trailing comments are not.

## SenseCAP Watcher battery monitoring

The ADC channel and attenuation, the pack divider ratio, the averaging depth and
the state-of-charge curve in
`firmware/espressif/main/platform/boards/sensecap-watcher/battery_peripheral.cpp`
come from the board support package published for the SenseCAP Watcher, which is
also the authority for the expander line the board treats as charge state.
MicroPixel samples the divider through its own ADC oneshot unit, reads the line
through its own board power service, and reports the level to the Host UI.

- upstream: <https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware>;
- files: `components/sensecap-watcher/include/sensecap-watcher.h` (`BSP_BAT_ADC_CHAN`,
  `BSP_BAT_ADC_ATTEN`, `BSP_BAT_VOL_RATIO`, `BSP_PWR_VBUS_IN_DET`, `BSP_PWR_BAT_DET`);
  `components/sensecap-watcher/sensecap-watcher.c` (`bsp_battery_get_voltage()`,
  `bsp_battery_get_percent()`, `bsp_battery_is_present()`); and
  `examples/factory_firmware/main/view/view.c` for the `VBUS_IN_DET` charge convention its own UI uses;
- referenced revision: `a02671cd866f91a34f3e4f63a1d8109cda4c03d0`;
- license: Apache-2.0.

The curve is used as published, `percent = (-v² + 9016v - 19189000) / 10000` for a pack voltage `v`
in millivolts. The same division of labour appears in the xiaozhi-esp32 board
`main/boards/sensecap-watcher/sensecap_watcher.cc`, which derives a level from the divider and never
gates it on the battery-detect line.

## MetalioClaw4 board initialization and display driver

The TCA9555 startup pin directions and peripheral rail levels in
`firmware/espressif/main/platform/boards/metalio-claw4/board_io.cpp` follow
`IOExpander.hpp` and `metalio-claw-4.cc` from MetalioClaw4 revision
`ca3aa3fa027ff7dad2adf0c2d03c4f24aa838950`. MicroPixel writes output latches
before enabling output directions and retains its own peripheral lifecycle.
The source project and MIT notice below apply.

Portions of `firmware/espressif/main/platform/drivers/display/nv3051f/esp_lcd_nv3051f.c` and
`firmware/espressif/main/platform/drivers/display/nv3051f/esp_lcd_nv3051f.h`, including the panel initialization sequence, are derived
from the MetalioClaw4 project:

- upstream: <https://github.com/CloudZao/MetalioClaw4>;
- referenced revision: `5a9841fd2cbd`;
- license: MIT.

The upstream MIT notice follows:

> Copyright (c) 2025 Shenzhen Xinzhi Future Technology Co., Ltd.
>
> Copyright (c) 2025 Project Contributors
>
> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation
> the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or substantial portions of
> the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
> THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
> TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

## KSDIY P4C5 board support

The KSDIY P4C5 profile brings up its ST7102 MIPI-DSI panel, backlight, AXP2101 codec rails and ST7123 touch
controller through the `kevincoooool/ksdiy_p4c5_bsp` component (with `kevincoooool/esp_lcd_st7102` and
`kevincoooool/pmic_axp2101`) from the ESP Component Registry. The audio pin and codec-rail values in
`firmware/espressif/main/platform/boards/ksdiy-p4c5/` follow `kevincoooool/ksdiy_p4c5_audio`:

- upstream: <https://github.com/kevincoooool/ESP32P4_KSDIY> (`P4_C5_4.3_Firmware/components/`);
- copyright: Kevincoooool;
- license: Apache-2.0.

The ST7123 touch driver is `kevincoooool/esp_lcd_touch_st7123` from the ESP Component Registry, a fork of
Espressif's `esp_lcd_touch_st7123` 1.0.2 (esp-iot-solution) that reports a track ID per finger, bounds the
report count and pulls up the open-drain INT line. The fork keeps the upstream Apache-2.0 license, copyright
Espressif Systems (Shanghai) CO LTD, and its `README.md` records each change.

## Seeed reTerminal D1001 board support

The D1001 profile uses Seeed's BSP repository as a hardware reference only; it is
not a build dependency or a submodule. Seeed's repository targets ESP-IDF
v5.4.x/5.5, while MicroPixel targets ESP-IDF 6.1, so all code in
`firmware/espressif/main/platform/boards/reterminal-d1001/` and the patched
components was written or adapted for the 6.1 APIs.

- reference: <https://github.com/Seeed-Studio/reTerminal-D1001>; copyright Seeed Technology Co., Ltd;
  license Apache-2.0.
- `display/jd9365_init_data.c` copies the vendor 8-inch panel initialization table from
  `components/esp_lcd_jd9365_8` (copyright Seeed Technology Co., Ltd and Espressif Systems
  (Shanghai) CO LTD, Apache-2.0). The driver code is Espressif's
  `espressif/esp_lcd_jd9365` component from the ESP Component Registry.
- `firmware/espressif/patched_components/esp_io_expander_pca9535/` is a copy of
  `wngfra/esp_io_expander_pca9535` 1.0.1 (copyright wngfra, Apache-2.0); its `README.md`
  records the MicroPixel changes.
- The D1001 profile depends on the external `wvirgil123/esp_lcd_touch_gsl3670` component. That
  component is **GPL-2.0-or-later**: it contains Silead's `gsl_point_id.c` and configuration
  tables, plus the controller firmware image Seeed Studio supplies under Apache-2.0. The
  component is not vendored in this repository. Enabling
  `CONFIG_MICROPIXEL_D1001_ENABLE_GSL3670` links it into the D1001 firmware, which then becomes
  a combined GPL work; the MicroPixel source tree itself remains Apache-2.0.

## ESP-IDF managed components

ESP-IDF, LVGL, and components resolved from the Espressif Component Registry are build dependencies and are not
vendored in this repository. Version constraints are declared in `firmware/espressif/main/idf_component.yml`;
ESP-IDF-generated target lock files are local build outputs and are not version-controlled. Each component's own
license terms apply when it is downloaded or redistributed in a binary release.

## Espressif flasher stub

The browser firmware installer loads the ESP32-S31 RAM flasher binary from the `esp-flasher-stub` npm package:

- upstream: <https://github.com/espressif/esp-flasher-stub>;
- package/version: `esp-flasher-stub` 1.2.2;
- license: Apache-2.0 OR MIT.

The package retains the complete Apache-2.0 and MIT license texts. MicroPixel uses the unmodified ESP32-S31 JSON
artifact and implements only the Web Serial upload and protocol integration around it.

## Bosch SensorAPI

`firmware/espressif/components/bosch_sensorapi/` contains the minimal unmodified C sources and headers used for
ESP-Mosaico's BMI270 inertial sensor and two BMM150 magnetometers, and for the BMI270 on the Candis Dock:

- BMI270 SensorAPI: <https://github.com/boschsensortec/BMI270_SensorAPI>, pinned commit
  `41129fcfe39c583ee5462d79195741945d51c1fe`;
- BMM150 SensorAPI: <https://github.com/boschsensortec/BMM150_SensorAPI>, pinned commit
  `0dce0617873cda1f6d51f6b7b961fdc2641e0c7c`;
- copyright: Bosch Sensortec GmbH;
- license: BSD-3-Clause.

The complete upstream license text is retained alongside each copied driver. MicroPixel supplies only the
ESP-IDF transport callbacks and board-level scheduling wrappers.

### esp_codec_dev

ESP-Mosaico, KSDIY P4C5, ESP32-S3 ES8311/AW88298 and Candis ES8389 initialization use `espressif/esp_codec_dev`
1.6.2 from the ESP Component Registry:

- upstream: <https://components.espressif.com/components/espressif/esp_codec_dev>, Apache-2.0;
- scope: ES8311 and ES8389 codec configuration and the ESP-IDF I2S data interface; MicroPixel supplies the
  shared-I2C-executor control interface and keeps Host master-volume attenuation in its fixed-capacity audio backend.

The declared version constraint is recorded in `firmware/espressif/main/idf_component.yml`, and the downloaded
component retains its complete license file.

### esp_lcd_touch_cst9220

The CST9220 touch controller of Candis is driven with `espressif/esp_lcd_touch_cst9220`
0.1.2 from the ESP Component Registry:

- upstream: <https://components.espressif.com/components/espressif/esp_lcd_touch_cst9220>, Apache-2.0;
- source: the `esp_lcd_touch_cst9220` component of Espressif's esp-iot-solution;
- scope: controller identification and the I2C transport of the touch reports. MicroPixel decodes the raw report
  frames itself and keeps the edge-interrupt handling and the dropped-report recovery of the Candis touch controller
  in its own board code (`platform/boards/candis/touch_input.cpp`).

The declared version constraint is recorded in `firmware/espressif/main/idf_component.yml`, and the downloaded
component retains its complete license file.

### spi_nand_flash and dhara

The ESP-Mosaico App Store medium (external 128 MiB SPI NAND) is driven through `espressif/spi_nand_flash` from the
ESP Component Registry, which vendors the dhara flash translation layer via `espressif/dhara`:

- upstream: <https://components.espressif.com/components/espressif/spi_nand_flash>, Apache-2.0;
- dhara: <https://github.com/dlbeer/dhara>, ISC-style permissive licence, redistributed inside the component;
- scope: chip detection, SPI command sequencing, wear-leveling and logical-sector journaling; MicroPixel supplies the
  `device::BlockStorage` adapter (`platform/storage/spi_nand_block_storage.cpp`) and keeps BundleFS's copy-on-write
  transaction and recovery model above it. The dependency is declared only for the `esp32s31` target.

### ESP-BOX-3 board definitions

The native ESP32-S3-BOX-3 backend derives its pin assignments, controller selection and vendor display initialization
sequence from Espressif's `esp-box-3` BSP 3.2.0:

- upstream: <https://github.com/espressif/esp-bsp/tree/master/bsp/esp-box-3>, Apache-2.0;
- scope: only the board-specific I2C, display, touch and backlight facts needed by MicroPixel are maintained locally;
  the upstream BSP component is not linked, so it does not constrain the shared codec or LVGL dependency versions.

### M5Stack CoreS3 board definitions

The M5Stack CoreS3 backend derives its pin assignments, controller selection and power sequencing from Espressif's
`m5stack_core_s3` BSP:

- upstream: <https://github.com/espressif/esp-bsp/tree/master/bsp/m5stack_core_s3>, Apache-2.0;
- scope: board-specific I2C, display, touch, AW88298 audio and AXP2101/AW9523 power-control facts are maintained
  locally; the upstream BSP component is not linked.

### M5Stack Tab5 board definitions

The M5Stack Tab5 backend derives its pin assignments, IO-expander reset/power sequencing, display timings and the
ILI9881C initialization sequence from M5Stack's `M5Tab5-UserDemo` BSP component:

- upstream: <https://github.com/m5stack/M5Tab5-UserDemo> (`platforms/tab5/components/m5stack_tab5`), Apache-2.0;
- referenced revision: `b4e356bc491ca070d54004718dad789c07d5fc93`;
- copied file: `firmware/espressif/main/platform/boards/m5stack-tab5/ili9881c_init_data.c` (vendor panel
  initialization commands only; the upstream BSP component itself is not linked);
- scope: pin maps, PI4IOE5V6416 sequences, backlight and DSI/DPI configuration are re-implemented against
  MicroPixel's Platform contracts.

### micro-opus and libopus

Ogg Opus playback uses `esphome/micro-opus` 0.4.1 from the ESP Component Registry:

- wrapper and Ogg demuxer: <https://github.com/esphome-libs/micro-opus>, Apache-2.0;
- bundled Xiph.Org libopus: <https://github.com/xiph/opus>, BSD 3-Clause;
- resolved component source revision: `8354085908683c6130e32a832aeec8a7ca115c51`.

The downloaded managed component contains the complete Apache-2.0 notice and the upstream libopus copyright and
license files. MicroPixel uses its streaming Ogg Opus decoder with one shared PSRAM-backed pseudostack and does not
expose the component API to Guest applications.

### esp_tinyusb and TinyUSB

The ESP-Mosaico Type-C CDC and the Candis USB console use `espressif/esp_tinyusb` 2.2.1 and its `espressif/tinyusb`
dependency from the ESP Component Registry:

- Espressif integration: <https://github.com/espressif/esp-usb/tree/master/device/esp_tinyusb>, Apache-2.0;
- TinyUSB upstream: <https://github.com/hathach/tinyusb>, MIT.

The declared version constraints are recorded in `firmware/espressif/main/idf_component.yml`, and the downloaded
components retain their complete license files.

### NT26 UART transport dependencies

The ESP32-P4 build uses these Apache-2.0 components from the ESP Component Registry:

- `78/uart-uhci` 0.4.0: <https://github.com/78/uart-uhci>;
- `78/uart-eth-modem` 0.7.0: <https://github.com/78/uart-eth-modem>;
- `espressif/iot_eth` 1.1.0: <https://github.com/espressif/esp-iot-solution/tree/master/components/iot_eth>.

Exact versions are recorded in `firmware/espressif/main/idf_component.yml`. The UHCI package declares
Apache-2.0 in its manifest; the modem and iot_eth packages also include their upstream license texts.
MicroPixel does not maintain a copied NT26 or UHCI implementation.

## System font sources

Built-in English text, icon generation, and Host font tests use font files vendored in
`firmware/espressif/main/platform/lvgl/fonts/vendor/` so release builds do not depend on LVGL
component-archive extras:

- Montserrat Medium: SIL Open Font License 1.1; copyright 2011 The Montserrat Project Authors;
  license text in `LICENSE.Montserrat.txt`.
- DejaVu Sans: Bitstream Vera license with DejaVu changes in the public domain; license text in
  `LICENSE.DejaVuSans.txt`.
- Font Awesome 5 Free: SIL Open Font License 1.1 for the font; icons CC BY 4.0; copyright 2022
  Fonticons, Inc.; license text in `LICENSE.FontAwesome5.txt`.

MicroPixel's generated `builtin-latin-v1` semantic fonts include the public SDK symbol set from Font
Awesome 5. The prebuilt C sources in `firmware/espressif/main/platform/lvgl/fonts/builtin/` are
distributed with the font sources and licenses above. The Hall's Wi-Fi and cellular signal icons use
fixed-size alpha masks derived from its Wi-Fi and signal glyphs. Strength variants preserve each
source glyph's baseline and footprint.

The alpha masks are generated by `tools/generate_wifi_status_icons.py` and `tools/generate_cellular_status_icons.py`.
Cellular masks are generated into the build directory.

## Windows AOT compiler build dependencies

The Windows verification workflow builds pinned LLVM sources (upstream LLVM for RISC-V and
Espressif's LLVM fork for Xtensa). Exact revisions are recorded in
[the toolchain source lock](tools/windows/toolchain-sources.json). LLVM is licensed under
Apache-2.0 WITH LLVM-exception; the compiler artifact carries both LLVM and WAMR license texts.
WASI SDK is downloaded from its official release and verified against the locked SHA-256.
No third-party compiler source or binary is committed into this repository.

## Windows SDK embedded runtime

Windows SDK manager distributions bundle CPython 3.13.12 (Python Software Foundation
License Version 2 and the bundled third-party license notices) and pyserial 3.5
(BSD-3-Clause). Exact upstream archives and SHA-256 values are locked in
`tools/windows/runtime-sources.json`. Runtime archives must retain Python's
`LICENSE.txt` and pyserial's source license. Inno Setup is the build-time
installer compiler; its license does not replace the bundled components' licenses.

Windows WASI compiler deployment also includes app-local Microsoft Visual C++
Runtime 2015–2022 files, version 14.44.35211.0, from the Visual Studio 2022
redistributable directory. File hashes are pinned in `tools/windows/msvc-crt-sources.json`.
These proprietary Microsoft components are covered by the
[Microsoft runtime license](https://visualstudio.microsoft.com/license-terms/vs2022-cruntime/)
and [distributable list](https://learn.microsoft.com/en-us/visualstudio/releases/2022/redistribution),
not MicroPixel's Apache-2.0 license. The package retains a dedicated Microsoft notice.
MicroPixel updates must also deliver updates to this app-local runtime.

## System language fonts

Downloaded system language packs are subsets of Noto Sans, Noto Sans SC/TC/JP/KR, licensed under the
SIL Open Font License 1.1. Copyright and complete license texts are retained in
[`tools/fonts/licenses/NotoSans-OFL.txt`](tools/fonts/licenses/NotoSans-OFL.txt) and
[`tools/fonts/licenses/NotoCJK-OFL.txt`](tools/fonts/licenses/NotoCJK-OFL.txt), and distributed alongside the fonts.
Sources: [Noto CJK](https://github.com/notofonts/noto-cjk) and [Noto Sans](https://github.com/notofonts/latin-greek-cyrillic).
The subset generator reads the pinned [DeepSeek-V4-Flash tokenizer](https://huggingface.co/deepseek-ai/DeepSeek-V4-Flash)
(MIT) to extract Unicode character sets. Model weights and tokenizer files are not included in firmware.

The bounded CJK rasterizer includes the existing LVGL dependency's `stb_truetype_htcw.h` implementation
under its upstream MIT/public-domain license; no copy of the third-party implementation is maintained here.

## Bouffalo build inputs

`firmware/bouffalo/sdk-source.json` pins the external public
[Bouffalo SDK](https://github.com/bouffalolab/bouffalo_sdk) revision and toolchain
archive checksums. SDK components and prebuilt libraries retain their individual
licenses; consult the pinned SDK's LICENSE files before redistributing firmware.
The build tools download these inputs outside the tracked source tree.

`firmware/bouffalo/dependencies.json` pins the existing WAMR fork revision for a
separate source checkout; the WAMR license and notices above also apply there.

The Bouffalo graphics adapter uses [libpng](https://github.com/pnggroup/libpng)
(libpng-2.0), [zlib](https://github.com/madler/zlib) (Zlib), and
[stb_image_write](https://github.com/nothings/stb) (MIT or Unlicense), pinned in
the same manifest. JPEG decoding uses the public SDK's stb_image header.

The BL616CL desktop builds [micro-opus](https://github.com/esphome-libs/micro-opus)
and [micro-ogg-demuxer](https://github.com/esphome-libs/micro-ogg-demuxer) from
the Apache-2.0 sources pinned in the same manifest. It links the portable
libopus archive shipped by the pinned public SDK.

## Wio Tracker L2 display

The NV3031B QSPI driver comes from [Tactility at `63991bda`](https://github.com/TactilityProject/Tactility/tree/63991bdabfee7f7905191df163dd7c3335f458b6/Drivers/nv3031b-module).
The panel driver and public header derive from Espressif's SH8601 driver and use the
[Apache 2.0 license](firmware/espressif/patched_components/esp_lcd_nv3031b/LICENSE-Apache-2.0.md).
The LovyanGFX initialization table uses the
[BSD 2-Clause license](firmware/espressif/patched_components/esp_lcd_nv3031b/LICENSE-BSD-2-Clause.md).

The Bouffalo audio adapter uses the public SDK's wave player and codec APIs.
Their source and notices remain with the SDK.
