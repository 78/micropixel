# SPDX-License-Identifier: Apache-2.0
# Sourced by the project Host runner with build_and_run and workspace_root in scope.
# TG28-ESP register decoding and encoding against the codes of its datasheet.
build_and_run tg28_esp_driver \
    -iquote "$workspace_root/tools/tests/device_stubs" \
    -DESP_ERR_INVALID_RESPONSE=0x108 \
    -DESP_ERR_NOT_SUPPORTED=0x106 \
    "$workspace_root/tools/tests/test_tg28_esp_driver.cpp" \
    "$workspace_root/tools/tests/device_stubs/fake_i2c_bus.cpp" \
    "$workspace_root/firmware/espressif/main/platform/drivers/power/tg28_esp.cpp"

build_and_run candis_charge_policy \
    -iquote "$workspace_root/tools/tests/device_stubs" \
    -idirafter "$workspace_root/tools/tests/st7123_stubs" \
    -DESP_ERR_INVALID_RESPONSE=0x108 -DESP_ERR_NOT_SUPPORTED=0x106 \
    "$workspace_root/tools/tests/test_candis_charge_policy.cpp" \
    "$workspace_root/tools/tests/device_stubs/fake_i2c_bus.cpp" \
    "$workspace_root/firmware/espressif/main/platform/boards/candis/battery_peripheral.cpp" \
    "$workspace_root/firmware/espressif/main/platform/boards/candis/pmic.cpp" \
    "$workspace_root/firmware/espressif/main/platform/drivers/power/tg28_esp.cpp"

# The Candis board's two decoders: the Dock descriptor EEPROM and the CST9220 report.
build_and_run candis_dock_descriptor \
    "$workspace_root/tools/tests/test_dock_descriptor.cpp"

build_and_run candis_touch_report \
    "$workspace_root/tools/tests/test_touch_report.cpp"

# The Candis CDC control-line detector: a plain port open/close must not reset the board.
build_and_run candis_usb_reset_detector \
    "$workspace_root/tools/tests/test_usb_download_reset_detector.cpp"
