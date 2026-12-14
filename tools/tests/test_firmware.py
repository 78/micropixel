import argparse
from collections.abc import Iterator
import contextlib
# POSIX host only. Several tests below drive tools/*.sh through bash with a POSIX
# PATH, so this module is deliberately not importable on Windows; making it so would
# turn those into permanent failures rather than runnable coverage. firmware.py
# itself is cross-platform - see firmware._acquire_lock for the Windows lock path.
import fcntl
import hashlib
from dataclasses import replace
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

from tools import firmware
from tools.build_full_firmware_image import flash_size_bytes


def write_test_app(directory: Path, rodata: bytes, *, append_digest: bool = True) -> None:
    elf = b"test ELF"
    (directory / "micropixel.elf").write_bytes(elf)
    header = bytearray(288)
    header[0] = 0xe9
    header[1] = 1
    header[23] = int(append_digest)
    header[28:32] = (256 + len(rodata)).to_bytes(4, "little")
    header[32:36] = bytes.fromhex("32 54 cd ab")
    header[176:208] = hashlib.sha256(elf).digest()
    image = header + rodata
    checksum = 0xEF
    for byte in image[32:]:
        checksum ^= byte
    image.extend(bytes(15 - len(image) % 16))
    image.append(checksum)
    if append_digest:
        image.extend(hashlib.sha256(image).digest())
    (directory / "host.bin").write_bytes(image)
    (directory / "flasher_args.json").write_text(json.dumps({
        "app": {"offset": "0x30000", "file": "host.bin"},
        "flash_files": {"0x30000": "host.bin"},
    }))


class FlashSizeBytesTests(unittest.TestCase):
    def test_reads_board_flash_capacity(self) -> None:
        self.assertEqual(
            flash_size_bytes({"flash_settings": {"flash_size": "16MB"}}),
            16 * 1024 * 1024,
        )
        self.assertEqual(
            flash_size_bytes({"flash_settings": {"flash_size": "32MB"}}),
            32 * 1024 * 1024,
        )

    def test_rejects_missing_or_unknown_capacity(self) -> None:
        with self.assertRaisesRegex(SystemExit, "flash_settings.flash_size"):
            flash_size_bytes({})
        with self.assertRaisesRegex(SystemExit, "unsupported flash size"):
            flash_size_bytes({"flash_settings": {"flash_size": "auto"}})


class FirmwareProfileTest(unittest.TestCase):
    def setUp(self) -> None:
        self.profiles = firmware.load_profiles(environ={})

    @contextlib.contextmanager
    def handover(
        self, info: firmware.SerialPortInfo, rom_info: firmware.SerialPortInfo
    ) -> Iterator[None]:
        """A finished USB handover: the application was selected, its loader appeared."""
        with (
            mock.patch.object(firmware, "_resolve_port", return_value=(info.device, info)),
            mock.patch.object(
                firmware, "serial_port_infos", side_effect=[[info], [rom_info]]
            ),
            mock.patch.object(firmware, "_request_usb_auto_download"),
            mock.patch.object(firmware, "_wait_for_rom_port", return_value=rom_info.device),
        ):
            yield

    def test_expected_board_profiles_are_declared(self) -> None:
        self.assertEqual(
            set(self.profiles),
            {
                "metalio-claw4",
                "m5stack-tab5",
                "reterminal-d1001",
                "ksdiy-p4c5",
                "ksdiy-p4c5-landscape",
                "p4-null",
                "candis",
                "esp-mosaico",
                "s31-null",
                "s3-null",
                "esp-box-3",
                "szpi-esp32s3",
                "m5stack-cores3",
                "sensecap-watcher",
                "wio-tracker-l2",
            },
        )
        self.assertTrue(self.profiles["metalio-claw4"].flash)
        self.assertTrue(self.profiles["m5stack-tab5"].flash)
        self.assertTrue(self.profiles["m5stack-tab5"].monitor)
        tab5_defaults = ";".join(
            str(path) for path in self.profiles["m5stack-tab5"].sdkconfig_defaults
        )
        self.assertIn("sdkconfig.m5stack-tab5.defaults", tab5_defaults)
        self.assertTrue(self.profiles["reterminal-d1001"].flash)
        self.assertTrue(self.profiles["reterminal-d1001"].monitor)
        d1001_defaults = ";".join(
            str(path) for path in self.profiles["reterminal-d1001"].sdkconfig_defaults
        )
        self.assertIn("sdkconfig.p4-d1001.defaults", d1001_defaults)
        self.assertTrue(self.profiles["ksdiy-p4c5"].flash)
        self.assertTrue(self.profiles["ksdiy-p4c5-landscape"].flash)
        self.assertEqual(
            self.profiles["ksdiy-p4c5-landscape"].sdkconfig_defaults[:-1],
            self.profiles["ksdiy-p4c5"].sdkconfig_defaults,
        )
        self.assertTrue(self.profiles["esp-mosaico"].flash)
        self.assertTrue(self.profiles["esp-mosaico"].monitor)
        self.assertEqual(self.profiles["esp-mosaico"].flash_before, "no-reset")
        self.assertEqual(
            self.profiles["esp-mosaico"].application_usb_products,
            ("MicroPixel ESP-Mosaico",),
        )
        self.assertEqual(
            self.profiles["esp-mosaico"].rom_usb_products,
            ("ESP32-S31",),
        )
        self.assertTrue(self.profiles["candis"].flash)
        self.assertTrue(self.profiles["candis"].monitor)
        self.assertEqual(self.profiles["candis"].flash_before, "no-reset")
        candis_defaults = ";".join(
            str(path) for path in self.profiles["candis"].sdkconfig_defaults
        )
        self.assertTrue(candis_defaults.endswith("sdkconfig.candis.defaults"))
        self.assertEqual(
            self.profiles["candis"].application_usb_products,
            ("MicroPixel Candis",),
        )
        self.assertEqual(
            self.profiles["candis"].rom_usb_products,
            ("ESP32-S31",),
        )
        self.assertFalse(self.profiles["p4-null"].monitor)
        self.assertTrue(self.profiles["esp-box-3"].flash)
        self.assertTrue(self.profiles["esp-box-3"].monitor)
        self.assertTrue(self.profiles["szpi-esp32s3"].flash)
        self.assertTrue(self.profiles["szpi-esp32s3"].monitor)
        self.assertTrue(self.profiles["m5stack-cores3"].flash)
        self.assertTrue(self.profiles["m5stack-cores3"].monitor)
        self.assertTrue(self.profiles["sensecap-watcher"].flash)
        self.assertTrue(self.profiles["sensecap-watcher"].monitor)

    def test_p4_command_uses_non_preview_target_and_defaults(self) -> None:
        profile = self.profiles["metalio-claw4"]
        command = firmware.idf_command(profile, Path("/idf/idf.py"), ("build",))
        self.assertNotIn("--preview", command)
        self.assertIn("IDF_TARGET=esp32p4", command)
        defaults = next(item for item in command if item.startswith("SDKCONFIG_DEFAULTS="))
        self.assertIn("sdkconfig.p4.defaults", defaults)
        self.assertEqual(command[-1], "build")

    def test_p4_config_uses_target_lvgl_pool_for_fresh_and_existing_builds(self) -> None:
        script = (firmware.FIRMWARE_DIR.parents[1] / "tools/p4.sh").read_text()
        prepare = script.split("prepare_host_config() {", 1)[1].split("\nidf_host() {", 1)[0]
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "sdkconfig.defaults").write_text("")
            (root / "sdkconfig.p4.defaults").write_text("CONFIG_LV_MEM_SIZE=1572864\n")
            command = """set -euo pipefail
firmware_dir="$1"
host_build_dir="$1/build"
sdkconfig_path="$host_build_dir/sdkconfig.release"
sdkconfig_defaults="$firmware_dir/sdkconfig.defaults"
host_config_prepared=false
common_max_task_name_len=32
""" + "prepare_host_config() {" + prepare + "\nprepare_host_config\n"
            config = root / "build/sdkconfig.release"
            for existing in (False, True):
                with self.subTest(existing=existing):
                    if existing:
                        config.write_text('CONFIG_LV_MEM_SIZE_KILOBYTES=96\nCONFIG_LV_ASSERT_HANDLER_INCLUDE="assert.h"\n')
                    subprocess.run(["bash", "-c", command, "test", temporary], check=True,
                                   env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True)
                    generated = (root / "build/sdkconfig.env.defaults").read_text()
                    self.assertIn("CONFIG_LV_MEM_SIZE=1572864\n", generated)
                    if existing:
                        self.assertIn("CONFIG_LV_MEM_SIZE=1572864\n", config.read_text())
                        self.assertNotIn("CONFIG_LV_MEM_SIZE_KILOBYTES=", config.read_text())
                        self.assertNotIn("CONFIG_LV_ASSERT_HANDLER_INCLUDE=", config.read_text())

    def test_s31_retires_old_kv_defaults_but_keeps_custom_quotas(self) -> None:
        script = (firmware.WORKSPACE_ROOT / "tools/s31.sh").read_text()
        prepare = script.split("prepare_host_config() {", 1)[1].split("\nbuild_profile() {", 1)[0]
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "build").mkdir()
            config = root / "build/sdkconfig.release"
            command = """set -euo pipefail
host_build_dir="$1/build"
sdkconfig_path="$host_build_dir/sdkconfig.release"
sdkconfig_defaults="$1/sdkconfig.defaults"
host_config_prepared=false
common_max_task_name_len=32
lv_mem_size_bytes=1572864
""" + "prepare_host_config() {" + prepare + "\nprepare_host_config\n"
            for total, value in ((2048, 512), (8192, 4096), (16384, 4096), (12288, 1024)):
                with self.subTest(total=total, value=value):
                    config.write_text(f"CONFIG_MICROPIXEL_KV_MAX_BYTES={total}\n"
                                      f"CONFIG_MICROPIXEL_KV_MAX_VALUE_BYTES={value}\n")
                    subprocess.run(["bash", "-c", command, "test", temporary], check=True,
                                   env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True)
                    if total in (2048, 8192):
                        self.assertNotIn("CONFIG_MICROPIXEL_KV_MAX_BYTES=", config.read_text())
                    else:
                        self.assertIn(f"CONFIG_MICROPIXEL_KV_MAX_BYTES={total}\n", config.read_text())
                    if value == 512:
                        self.assertNotIn("CONFIG_MICROPIXEL_KV_MAX_VALUE_BYTES=", config.read_text())
                    else:
                        self.assertIn(f"CONFIG_MICROPIXEL_KV_MAX_VALUE_BYTES={value}\n", config.read_text())

    def test_lvgl_capacity_matches_chip_family(self) -> None:
        for name, profile in self.profiles.items():
            with self.subTest(profile=name):
                values = [line.split("=", 1)[1] for path in profile.sdkconfig_defaults
                          for line in path.read_text().splitlines()
                          if line.startswith("CONFIG_LV_MEM_SIZE=")]
                self.assertEqual(values, ["1048576" if profile.target == "esp32p4" else "786432"])

    def test_every_profile_layers_shared_defaults_first(self) -> None:
        shared_defaults = firmware.FIRMWARE_DIR / "sdkconfig.defaults"
        shared_config = {
            line.split("=", 1)[0]: line.split("=", 1)[1]
            for line in shared_defaults.read_text(encoding="utf-8").splitlines()
            if line.startswith("CONFIG_") and "=" in line
        }
        shared_keys = set(shared_config)
        shared_keys.update(
            line.removeprefix("# ").removesuffix(" is not set")
            for line in shared_defaults.read_text(encoding="utf-8").splitlines()
            if line.startswith("# CONFIG_") and line.endswith(" is not set")
        )
        self.assertEqual(
            shared_config["CONFIG_FREERTOS_MAX_TASK_NAME_LEN"],
            "32",
        )
        self.assertEqual(shared_config["CONFIG_WAMR_AOT_CODE_IN_PSRAM"], "y")
        self.assertEqual(shared_config["CONFIG_MICROPIXEL_MAX_BITMAPS"], "128")
        self.assertEqual(
            shared_config["CONFIG_OPUS_NONTHREADSAFE_PSEUDOSTACK"],
            "y",
        )
        for name, profile in self.profiles.items():
            with self.subTest(profile=name):
                self.assertEqual(profile.sdkconfig_defaults[0], shared_defaults)

        for target_defaults in (
            "sdkconfig.p4.defaults",
            "sdkconfig.s31.defaults",
            "sdkconfig.s3.defaults",
        ):
            target_keys = {
                line.split("=", 1)[0]
                for line in (firmware.FIRMWARE_DIR / target_defaults)
                .read_text(encoding="utf-8")
                .splitlines()
                if line.startswith("CONFIG_") and "=" in line
            }
            target_keys.update(
                line.removeprefix("# ").removesuffix(" is not set")
                for line in (firmware.FIRMWARE_DIR / target_defaults)
                .read_text(encoding="utf-8")
                .splitlines()
                if line.startswith("# CONFIG_") and line.endswith(" is not set")
            )
            self.assertTrue(shared_keys.isdisjoint(target_keys))

    def test_s31_command_uses_preview_and_composed_null_defaults(self) -> None:
        profile = self.profiles["s31-null"]
        command = firmware.idf_command(profile, Path("/idf/idf.py"), ("build",))
        self.assertEqual(command[1], "--preview")
        self.assertIn("IDF_TARGET=esp32s31", command)
        defaults = next(item for item in command if item.startswith("SDKCONFIG_DEFAULTS="))
        self.assertIn("sdkconfig.s31.defaults", defaults)
        self.assertIn("sdkconfig.s31-null.defaults", defaults)

    def test_s3_profiles_use_xtensa_target_and_preview_defaults(self) -> None:
        compile_profile = self.profiles["s3-null"]
        compile_command = firmware.idf_command(
            compile_profile, Path("/idf/idf.py"), ("build",)
        )
        self.assertNotIn("--preview", compile_command)
        self.assertIn("IDF_TARGET=esp32s3", compile_command)
        compile_defaults = next(
            item for item in compile_command if item.startswith("SDKCONFIG_DEFAULTS=")
        )
        self.assertIn("sdkconfig.s3-null.defaults", compile_defaults)

        preview_defaults = ";".join(
            str(path) for path in self.profiles["esp-box-3"].sdkconfig_defaults
        )
        self.assertIn("sdkconfig.s3-box-3.defaults", preview_defaults)
        self.assertNotIn("sdkconfig.s3-null.defaults", preview_defaults)
        szpi_defaults = ";".join(
            str(path) for path in self.profiles["szpi-esp32s3"].sdkconfig_defaults
        )
        self.assertIn("sdkconfig.s3-szpi.defaults", szpi_defaults)
        self.assertNotIn("sdkconfig.s3-null.defaults", szpi_defaults)
        cores3_defaults = ";".join(
            str(path) for path in self.profiles["m5stack-cores3"].sdkconfig_defaults
        )
        self.assertIn("sdkconfig.s3-cores3.defaults", cores3_defaults)
        self.assertNotIn("sdkconfig.s3-null.defaults", cores3_defaults)

    def test_environment_can_override_profile_paths(self) -> None:
        profile = firmware.load_profiles(
            environ={
                "P4_HOST_BUILD_DIR": "/tmp/micropixel-p4",
                "P4_SDKCONFIG_DEFAULTS": "/tmp/base;/tmp/board",
            }
        )["metalio-claw4"]
        self.assertEqual(profile.build_dir, Path("/tmp/micropixel-p4").resolve())
        self.assertEqual(
            profile.sdkconfig, Path("/tmp/micropixel-p4/sdkconfig.release").resolve()
        )
        self.assertEqual(
            profile.sdkconfig_defaults,
            (Path("/tmp/base").resolve(), Path("/tmp/board").resolve()),
        )

    def test_build_dir_cli_override_moves_default_sdkconfig(self) -> None:
        args = argparse.Namespace(
            build_dir="build/alternate",
            sdkconfig=None,
            sdkconfig_defaults=None,
        )
        profile = firmware.with_overrides(self.profiles["metalio-claw4"], args)
        self.assertEqual(
            profile.sdkconfig,
            firmware.WORKSPACE_ROOT / "build" / "alternate" / "sdkconfig.release",
        )

    def test_compile_only_profiles_reject_flash_and_monitor(self) -> None:
        for name in ("p4-null", "s31-null", "s3-null"):
            with self.subTest(profile=name):
                with self.assertRaises(firmware.FirmwareToolError):
                    firmware.ensure_action_allowed(self.profiles[name], "flash")
                with self.assertRaises(firmware.FirmwareToolError):
                    firmware.ensure_action_allowed(self.profiles[name], "monitor")

    def test_chip_probe_matches_only_declared_soc(self) -> None:
        profile = self.profiles["metalio-claw4"]
        self.assertTrue(firmware.chip_matches(profile, "Chip is ESP32-P4 (revision v1.3)"))
        self.assertFalse(firmware.chip_matches(profile, "Chip is ESP32-S31"))

    def test_explicit_port_is_still_chip_verified(self) -> None:
        profile = self.profiles["metalio-claw4"]
        with tempfile.NamedTemporaryFile() as serial_port:
            with mock.patch.object(
                firmware, "probe_port", return_value=(False, "Chip is ESP32-S31")
            ):
                with self.assertRaisesRegex(
                    firmware.FirmwareToolError, "not the metalio-claw4 target"
                ):
                    firmware.resolve_port(profile, serial_port.name, environ={})

    def test_known_application_cdc_port_does_not_run_destructive_probe(self) -> None:
        profile = self.profiles["esp-mosaico"]
        with tempfile.NamedTemporaryFile() as serial_port:
            info = firmware.SerialPortInfo(serial_port.name, profile.application_usb_products[0], "usb-1")
            with (
                mock.patch.object(firmware, "serial_port_infos", return_value=[info]),
                mock.patch.object(firmware, "probe_port") as probe,
            ):
                selected = firmware.resolve_port(
                    profile, serial_port.name, environ={}
                )
        self.assertEqual(selected, serial_port.name)
        probe.assert_not_called()

    def test_successful_probe_follows_usb_node_at_same_location(self) -> None:
        profile = self.profiles["esp-box-3"]
        with tempfile.NamedTemporaryFile() as serial_port:
            info = firmware.SerialPortInfo(
                device=serial_port.name,
                product="USB JTAG/serial debug unit",
                location="usb-1",
            )
            with (
                mock.patch.object(firmware, "serial_port_infos", return_value=[info]),
                mock.patch.object(
                    firmware, "probe_port", return_value=(True, "Chip is ESP32-S3")
                ),
                mock.patch.object(
                    firmware,
                    "_settle_probed_port",
                    return_value="/dev/cu.usbmodem-new",
                ) as settle,
            ):
                selected = firmware.resolve_port(
                    profile, serial_port.name, environ={}
                )
        self.assertEqual(selected, "/dev/cu.usbmodem-new")
        settle.assert_called_once_with(serial_port.name, "usb-1")

    def test_macos_tty_profile_port_matches_enumerated_cu_usb_identity(self) -> None:
        info = firmware.SerialPortInfo(
            device="/dev/cu.usbmodem1234",
            product="MicroPixel ESP-Mosaico",
            location="usb-1",
        )
        with (
            mock.patch.object(firmware, "serial_port_infos", return_value=[info]),
            mock.patch.object(firmware, "_validate_requested_port"),
            mock.patch.object(firmware, "probe_port") as probe,
        ):
            matched = firmware._serial_port_info("/dev/tty.usbmodem1234")
            selected = firmware.resolve_port(
                self.profiles["esp-mosaico"], "/dev/tty.usbmodem1234", environ={}
            )
        self.assertEqual(matched, info)
        self.assertEqual(selected, "/dev/tty.usbmodem1234")
        probe.assert_not_called()

    def test_flash_port_hands_application_cdc_over_to_rom(self) -> None:
        profile = self.profiles["esp-mosaico"]
        application_port = "/dev/application"
        rom_port = "/dev/rom"
        info = firmware.SerialPortInfo(
            device=application_port,
            product="MicroPixel ESP-Mosaico",
            location="usb-1",
            serial_number="02BEEF123456",
        )
        # The loader publishes the factory MAC of its chip with colons and in lower case.
        rom_info = firmware.SerialPortInfo(
            device=rom_port, product="ESP32-S31", location="usb-1", serial_number="02:be:ef:12:34:56"
        )
        with (
            mock.patch.object(firmware, "_validate_requested_port"),
            mock.patch.object(firmware, "serial_port_infos", side_effect=[[info], [info], [rom_info]]),
            mock.patch.object(firmware, "_request_usb_auto_download") as request,
            mock.patch.object(
                firmware, "_wait_for_rom_port", return_value=rom_port
            ) as wait,
        ):
            selected = firmware.resolve_flash_port(profile, application_port, {})
        self.assertEqual(selected, rom_port)
        request.assert_called_once_with(application_port)
        wait.assert_called_once_with(
            profile, application_port, "usb-1", application_mac="02BEEF123456", existing_rom_ports=frozenset()
        )

    def test_flash_handover_refuses_the_download_port_of_another_board(self) -> None:
        # Candis and ESP-Mosaico are the same chip and present the same ROM USB product,
        # so a handover that fails can leave the other board as the only new download
        # port. The image checks describe the image, not the chip it is written to.
        profile = self.profiles["candis"]
        info = firmware.SerialPortInfo(
            device="/dev/application",
            product="MicroPixel Candis",
            location="",
            serial_number="02A1B2C3D4E5",
        )
        rom_info = firmware.SerialPortInfo(
            device="/dev/other-rom", product="ESP32-S31", location="", serial_number="06:91:82:73:64:55"
        )
        with self.handover(info, rom_info):
            with self.assertRaisesRegex(
                firmware.FirmwareToolError, "not the candis board"
            ):
                firmware.resolve_flash_port(profile, None, {})

    def test_flash_handover_compares_the_factory_mac_of_both_devices(self) -> None:
        # Synthetic locally administered MAC in the formats reported by the app and ROM.
        profile = self.profiles["candis"]
        for serial_number in ("02:a1:b2:c3:d4:e5", "02-A1-B2-C3-D4-E5", "02a1b2c3d4e5"):
            info = firmware.SerialPortInfo(
                device="/dev/application",
                product="MicroPixel Candis",
                location="",
                serial_number="02A1B2C3D4E5",
            )
            rom_info = firmware.SerialPortInfo(
                device="/dev/rom", product="ESP32-S31", location="", serial_number=serial_number
            )
            with (
                self.subTest(serial_number=serial_number),
                self.handover(info, rom_info),
            ):
                self.assertEqual(firmware.resolve_flash_port(profile, None, {}), "/dev/rom")
        # One digit apart is another chip.
        with self.handover(info, replace(rom_info, serial_number="02:a1:b2:c3:d4:e6")):
            with self.assertRaisesRegex(
                firmware.FirmwareToolError, "not the candis board"
            ):
                firmware.resolve_flash_port(profile, None, {})

    def test_flash_handover_never_opens_the_download_port(self) -> None:
        # A loader session that ends leaves the chip in a state where it returns to the
        # application, so the write that follows finds no download port. The identity of
        # the download port comes from its enumeration alone.
        profile = self.profiles["candis"]
        info = firmware.SerialPortInfo(
            device="/dev/application",
            product="MicroPixel Candis",
            location="",
            serial_number="02A1B2C3D4E5",
        )
        rom_info = firmware.SerialPortInfo(
            device="/dev/rom", product="ESP32-S31", location="", serial_number="02:a1:b2:c3:d4:e5"
        )
        with (
            self.handover(info, rom_info),
            mock.patch.object(firmware, "probe_port") as probe,
            mock.patch.object(firmware.subprocess, "run") as run,
        ):
            self.assertEqual(firmware.resolve_flash_port(profile, None, {}), "/dev/rom")
        probe.assert_not_called()
        run.assert_not_called()

    def test_flash_handover_needs_a_named_port_when_identity_is_unverifiable(self) -> None:
        profile = self.profiles["candis"]
        cases = [
            ("", "02:be:ef:12:34:56"),  # the application published no MAC
            ("02BEEF123456", ""),  # the download device was not enumerated with one
            ("not-a-mac", "02:be:ef:12:34:56"),  # a serial number that is no MAC
            ("02BEEF123456", "not-a-mac"),
        ]
        for serial_number, rom_serial_number in cases:
            info = firmware.SerialPortInfo(
                device="/dev/application",
                product="MicroPixel Candis",
                location="",
                serial_number=serial_number,
            )
            rom_info = firmware.SerialPortInfo(
                device="/dev/rom",
                product="ESP32-S31",
                location="",
                serial_number=rom_serial_number,
            )
            with (
                self.subTest(serial_number=serial_number, rom_serial_number=rom_serial_number),
                self.handover(info, rom_info),
            ):
                with self.assertRaisesRegex(firmware.FirmwareToolError, "pass --port"):
                    firmware.resolve_flash_port(profile, None, {})

    def test_flash_handover_accepts_the_same_physical_port_without_a_mac(self) -> None:
        # A location ties the application and the download port together on its own.
        profile = self.profiles["candis"]
        for serial_number, rom_serial_number in (
            ("", "02:be:ef:12:34:56"),
            ("02BEEF123456", ""),
        ):
            info = firmware.SerialPortInfo(
                device="/dev/application",
                product="MicroPixel Candis",
                location="usb-1",
                serial_number=serial_number,
            )
            rom_info = firmware.SerialPortInfo(
                device="/dev/rom",
                product="ESP32-S31",
                location="usb-1",
                serial_number=rom_serial_number,
            )
            with (
                self.subTest(serial_number=serial_number, rom_serial_number=rom_serial_number),
                self.handover(info, rom_info),
            ):
                self.assertEqual(
                    firmware.resolve_flash_port(profile, None, {}), "/dev/rom"
                )

    def test_flash_handover_rechecks_the_current_rom_entry(self) -> None:
        for name in ("candis", "esp-mosaico"):
            profile = self.profiles[name]
            app = firmware.SerialPortInfo(
                device="/dev/application", product=profile.application_usb_products[0], location="usb-1"
            )
            rom = firmware.SerialPortInfo(
                device="/dev/rom", product=profile.rom_usb_products[0], location="usb-1"
            )
            for current in (
                [],
                [replace(rom, location="")],
                [replace(rom, location="usb-2")],
                [replace(rom, product=app.product)],
            ):
                with (
                    self.subTest(profile=name, current=current),
                    mock.patch.object(firmware, "_resolve_port", return_value=(app.device, app)),
                    mock.patch.object(firmware, "serial_port_infos", side_effect=[[app], [rom], current]),
                    mock.patch.object(firmware, "_request_usb_auto_download"),
                ):
                    with self.assertRaisesRegex(firmware.FirmwareToolError, "pass --port"):
                        firmware.resolve_flash_port(profile, None, {})

    def test_flash_rejects_a_port_changed_since_selection(self) -> None:
        for name in ("candis", "esp-mosaico"):
            profile = self.profiles[name]
            app = firmware.SerialPortInfo(
                "/dev/application", profile.application_usb_products[0], "usb-1", "02A1B2C3D4E5"
            )
            other_rom = replace(app, product=profile.rom_usb_products[0], location="usb-2")
            for selected, current in (
                (app, []),
                (app, [other_rom]),
                (app, [replace(app, serial_number="02A1B2C3D4E6")]),
                (replace(app, product=profile.rom_usb_products[0]), [other_rom]),
            ):
                with (
                    self.subTest(profile=name, selected=selected, current=current),
                    mock.patch.object(firmware, "_validate_requested_port"),
                    mock.patch.object(firmware, "serial_port_infos", side_effect=[[selected], current]),
                    mock.patch.object(firmware, "_request_usb_auto_download") as request,
                    mock.patch.object(firmware, "probe_port") as probe,
                ):
                    with self.assertRaisesRegex(firmware.FirmwareToolError, "changed after selecting"):
                        firmware.resolve_flash_port(profile, selected.device, {})
                request.assert_not_called()
                probe.assert_not_called()

    def test_probe_can_preserve_one_shot_rom_download_state(self) -> None:
        profile = self.profiles["esp-mosaico"]
        result = mock.Mock(returncode=0, stdout="Chip is ESP32-S31")
        with mock.patch.object(firmware.subprocess, "run", return_value=result) as run:
            matched, _ = firmware.probe_port(
                profile, "/dev/rom", before="no-reset"
            )
        self.assertTrue(matched)
        command = run.call_args.args[0]
        self.assertEqual(command[command.index("--before") + 1], "no-reset")

    def test_rom_handoff_uses_usb_identity_without_opening_port(self) -> None:
        profile = self.profiles["esp-mosaico"]
        rom_info = firmware.SerialPortInfo(
            device="/dev/rom", product="ESP32-S31", location="usb-1"
        )
        with (
            mock.patch.object(
                firmware, "serial_port_infos", return_value=[rom_info]
            ),
            mock.patch.object(firmware, "probe_port") as probe,
        ):
            selected = firmware._wait_for_rom_port(
                profile, "/dev/application", "usb-1", timeout_seconds=0.1
            )
        self.assertEqual(selected, "/dev/rom")
        probe.assert_not_called()

    def test_flash_refuses_the_build_of_another_board_on_the_same_chip(self) -> None:
        # Candis and ESP-Mosaico share the ESP32-S31, so the chip on the port says
        # nothing about the image: the build directory has to be the profile's board.
        with tempfile.TemporaryDirectory() as build:
            header = Path(build) / "config" / "sdkconfig.h"
            header.parent.mkdir()
            for text, board in (
                ("#define CONFIG_MICROPIXEL_BOARD_CANDIS 1\n", "candis"),
                ("#define CONFIG_MICROPIXEL_BOARD_ESP_MOSAICO 1\n", "esp-mosaico"),
            ):
                with self.subTest(board=board):
                    header.write_text(text, encoding="utf-8")
                    write_test_app(Path(build), b"MPXBOARD\0" + board.encode() + b"\0")
                    other = "esp-mosaico" if board == "candis" else "candis"
                    firmware.ensure_built_board(
                        replace(self.profiles[board], build_dir=Path(build))
                    )
                    with self.assertRaisesRegex(
                        firmware.FirmwareToolError, "not for the"
                    ):
                        firmware.ensure_built_board(
                            replace(self.profiles[other], build_dir=Path(build))
                        )

    def test_app_image_and_legacy_elf_are_checked_independently_of_config(self) -> None:
        with tempfile.TemporaryDirectory() as build:
            directory = Path(build)
            profile = replace(self.profiles["candis"], build_dir=directory)
            (directory / "config").mkdir()
            (directory / "config/sdkconfig.h").write_text("#define CONFIG_MICROPIXEL_BOARD_CANDIS 1\n")
            write_test_app(directory, b"MPXBOARD\0esp-mosaico\0")
            with self.assertRaisesRegex(firmware.FirmwareToolError, "verified candis image"):
                firmware.ensure_built_board(profile)
            write_test_app(directory, b"MPXBOARD\0candis\0")
            binary = directory / "host.bin"
            with binary.open("ab") as signed:
                signed.write(bytes(4096))  # Secure-boot padding follows the image digest.
            firmware.ensure_built_board(profile)
            with binary.open("r+b") as damaged:
                damaged.seek(280)
                damaged.write(b"X")
            with self.assertRaisesRegex(firmware.FirmwareToolError, "digest does not match"):
                firmware.ensure_built_board(profile)
            legacy = b"\0candis\0MicroPixel Candis\0"
            write_test_app(directory, legacy)
            firmware.ensure_built_board(profile)
            (directory / "micropixel.elf").write_bytes(b"unrelated ELF")
            with self.assertRaisesRegex(firmware.FirmwareToolError, "application and ELF do not match"):
                firmware.ensure_built_board(profile)
            write_test_app(directory, legacy + b"\0esp-mosaico\0MicroPixel ESP-Mosaico\0")
            with self.assertRaisesRegex(firmware.FirmwareToolError, "verified candis image"):
                firmware.ensure_built_board(profile)

    def test_app_without_appended_digest_checks_its_segment_checksum(self) -> None:
        with tempfile.TemporaryDirectory() as build:
            directory = Path(build)
            profile = replace(self.profiles["candis"], build_dir=directory)
            write_test_app(directory, b"MPXBOARD\0candis\0payload", append_digest=False)
            firmware._verify_app_image(profile)
            binary = directory / "host.bin"
            image = bytearray(binary.read_bytes())
            image[image.index(b"payload")] ^= 1
            binary.write_bytes(image)
            with self.assertRaisesRegex(firmware.FirmwareToolError, "checksum does not match"):
                firmware._verify_app_image(profile)

    def test_flash_built_cli_checks_the_image_before_opening_a_port(self) -> None:
        with tempfile.TemporaryDirectory() as build:
            directory = Path(build)
            (directory / "config").mkdir()
            (directory / "config/sdkconfig.h").write_text("#define CONFIG_MICROPIXEL_BOARD_CANDIS 1\n")
            write_test_app(directory, b"MPXBOARD\0esp-mosaico\0")
            for overrides in ([], ["--build-dir", build]):
                error = io.StringIO()
                with (
                    self.subTest(overrides=overrides),
                    mock.patch.dict(os.environ, {"CANDIS_HOST_BUILD_DIR": build}),
                    mock.patch.object(firmware, "locate_idf_py", return_value=Path("idf.py")),
                    mock.patch.object(firmware, "resolve_flash_port") as resolve,
                    mock.patch.object(firmware, "run_esptool_flash") as flash,
                    contextlib.redirect_stderr(error),
                ):
                    self.assertEqual(firmware.main(["candis", "flash-built", *overrides]), 2)
                    self.assertIn("verified candis image", error.getvalue())
                    resolve.assert_not_called()
                    flash.assert_not_called()

    def test_unidentified_same_chip_device_requires_explicit_port(self) -> None:
        for infos in ([], [firmware.SerialPortInfo("tty1", "USB UART Bridge", "")]):
            with (
                self.subTest(infos=infos),
                mock.patch.object(firmware, "serial_port_infos", return_value=infos),
                mock.patch.object(firmware, "candidate_ports", return_value=["tty1"]),
                mock.patch.object(firmware, "probe_port") as probe,
            ):
                with self.assertRaisesRegex(firmware.FirmwareToolError, "pass --port"):
                    firmware.resolve_port(self.profiles["candis"], None, environ={})
                probe.assert_not_called()

    def test_rom_handover_excludes_existing_devices_and_requires_one_new_port(self) -> None:
        p = self.profiles["candis"]
        app = firmware.SerialPortInfo("app", p.application_usb_products[0], "")
        old = firmware.SerialPortInfo("old", p.rom_usb_products[0], "")
        new = firmware.SerialPortInfo("new", p.rom_usb_products[0], "")
        extra = replace(new, device="extra")
        existing = frozenset({old.device})
        cases = [
            ([old], "did not appear"),
            ([app, old, new], "did not appear"),
            ([old, new, extra], "multiple new ROM"),
        ]
        for infos, reason in cases:
            with (
                self.subTest(reason=reason, infos=infos),
                mock.patch.object(firmware, "serial_port_infos", return_value=infos),
                mock.patch.object(firmware.time, "monotonic", side_effect=[0.0, 1.0]),
            ):
                with self.assertRaisesRegex(firmware.FirmwareToolError, reason):
                    firmware._wait_for_rom_port(p, app.device, "", existing_rom_ports=existing, timeout_seconds=0.2)
        with (
            mock.patch.object(firmware, "serial_port_infos", return_value=[old, new]),
            mock.patch.object(firmware.time, "monotonic", side_effect=[0.0, 1.0]),
        ):
            self.assertEqual(
                firmware._wait_for_rom_port(p, app.device, "", existing_rom_ports=existing, timeout_seconds=0.2),
                new.device,
            )
        with (
            mock.patch.object(firmware, "serial_port_infos", side_effect=[[old, new], [old, extra]]),
            mock.patch.object(firmware.time, "monotonic", side_effect=[0.0, 0.0, 1.0]),
            mock.patch.object(firmware.time, "sleep"),
        ):
            with self.assertRaisesRegex(firmware.FirmwareToolError, "multiple new ROM"):
                firmware._wait_for_rom_port(p, app.device, "", existing_rom_ports=existing, timeout_seconds=0.2)

    def test_rom_handover_matches_mac_without_usb_location(self) -> None:
        p = self.profiles["candis"]
        new = firmware.SerialPortInfo("new", p.rom_usb_products[0], "", "02:be:ef:12:34:56")
        extra = replace(new, device="extra", serial_number="02:00:00:00:00:01")
        with (
            mock.patch.object(firmware, "serial_port_infos", return_value=[new, extra]) as scan,
            mock.patch.object(firmware.time, "sleep") as sleep,
        ):
            selected = firmware._wait_for_rom_port(p, "app", "", application_mac="02BEEF123456")
        self.assertEqual(selected, new.device)
        scan.assert_called_once_with()
        sleep.assert_not_called()

    def test_port_of_another_board_is_taken_only_when_named(self) -> None:
        profile = self.profiles["candis"]
        with tempfile.NamedTemporaryFile() as serial_port:
            info = firmware.SerialPortInfo(
                device=serial_port.name,
                product="MicroPixel ESP-Mosaico",
                location="usb-1",
            )
            with (
                mock.patch.object(firmware, "serial_port_infos", return_value=[info]),
                mock.patch.object(
                    firmware, "candidate_ports", return_value=[serial_port.name]
                ),
                mock.patch.object(firmware, "probe_port") as probe,
            ):
                with self.assertRaisesRegex(
                    firmware.FirmwareToolError, "runs the esp-mosaico firmware"
                ):
                    firmware.resolve_port(profile, None, environ={})
                # A named port is the caller saying which board is at it.
                with mock.patch.object(
                    firmware, "_settle_probed_port", return_value=serial_port.name
                ):
                    probe.return_value = (True, "Chip is ESP32-S31")
                    self.assertEqual(
                        firmware.resolve_port(profile, serial_port.name, environ={}),
                        serial_port.name,
                    )
            probe.assert_called_once()

    def test_shared_download_port_is_taken_only_when_named(self) -> None:
        profile = self.profiles["candis"]
        with tempfile.NamedTemporaryFile() as serial_port:
            info = firmware.SerialPortInfo(
                device=serial_port.name, product="ESP32-S31", location="usb-1"
            )
            with (
                mock.patch.object(firmware, "serial_port_infos", return_value=[info]),
                mock.patch.object(
                    firmware, "candidate_ports", return_value=[serial_port.name]
                ),
                mock.patch.object(firmware, "probe_port") as probe,
            ):
                with self.assertRaisesRegex(
                    firmware.FirmwareToolError, "present alike"
                ):
                    firmware.resolve_port(profile, None, environ={})
                self.assertEqual(
                    firmware.resolve_port(profile, serial_port.name, environ={}),
                    serial_port.name,
                )
            probe.assert_not_called()

    def test_port_running_the_profile_firmware_is_taken_unnamed(self) -> None:
        profile = self.profiles["candis"]
        with tempfile.NamedTemporaryFile() as serial_port:
            info = firmware.SerialPortInfo(
                device=serial_port.name,
                product="MicroPixel Candis",
                location="usb-1",
            )
            with (
                mock.patch.object(firmware, "serial_port_infos", return_value=[info]),
                mock.patch.object(
                    firmware, "candidate_ports", return_value=[serial_port.name]
                ),
                mock.patch.object(firmware, "probe_port") as probe,
            ):
                self.assertEqual(
                    firmware.resolve_port(profile, None, environ={}), serial_port.name
                )
            probe.assert_not_called()

    def test_direct_flash_uses_profile_reset_mode_and_stub_supported_optimizations(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            build_dir = Path(directory)
            (build_dir / "bootloader").mkdir()
            (build_dir / "bootloader" / "bootloader.bin").write_bytes(b"new")
            (build_dir / "bootloader" / "bootloader_flashed.bin").write_bytes(
                b"old"
            )
            (build_dir / "flasher_args.json").write_text(
                json.dumps(
                    {
                        "write_flash_args": ["--flash-size", "16MB"],
                        "flash_files": {
                            "0x2000": "bootloader/bootloader.bin"
                        },
                        "extra_esptool_args": {
                            "after": "hard-reset",
                            "stub": False,
                        },
                    }
                ),
                encoding="utf-8",
            )
            profile = replace(
                self.profiles["esp-mosaico"], build_dir=build_dir
            )
            with mock.patch.object(firmware.subprocess, "run", return_value=mock.Mock(returncode=0)) as run:
                firmware.run_esptool_flash(profile, "/dev/rom", 460800)
                command = run.call_args.args[0]
                self.assertEqual(command[command.index("--before") + 1], "no-reset")
                self.assertIn("--no-stub", command)
                self.assertNotIn("--diff-with", command)
                self.assertIn("--skip-flashed", command)
                manifest = build_dir / "flasher_args.json"
                config = json.loads(manifest.read_text(encoding="utf-8"))
                config["extra_esptool_args"]["stub"] = True
                manifest.write_text(json.dumps(config), encoding="utf-8")
                firmware.run_esptool_flash(profile, "/dev/rom", 460800)
                self.assertIn("--diff-with", run.call_args.args[0])
                self.assertIn("bootloader/bootloader_flashed.bin", run.call_args.args[0])

    def test_monitor_does_not_reset_or_probe_an_explicit_port(self) -> None:
        profile = self.profiles["metalio-claw4"]
        with tempfile.NamedTemporaryFile() as serial_port:
            with mock.patch.object(firmware, "probe_port") as probe:
                selected = firmware.resolve_monitor_port(
                    profile, serial_port.name, environ={}
                )
        self.assertEqual(selected, serial_port.name)
        probe.assert_not_called()

    def test_monitor_reset_is_explicit(self) -> None:
        default_args = firmware._parser().parse_args(["esp-mosaico", "monitor"])
        reset_args = firmware._parser().parse_args(
            ["esp-mosaico", "monitor", "--reset"]
        )
        self.assertFalse(default_args.reset)
        self.assertTrue(reset_args.reset)

    def test_prebuilt_board_verified_profiles_lock_only_their_build_output(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            directory = root / "external"
            directory.mkdir()
            (directory / "micropixel.elf").touch()
            read_only = root / "source"
            read_only.mkdir()
            with (
                mock.patch.object(firmware, "SHARED_IDF_LOCK_PATH", read_only / "managed.lock"),
                mock.patch.dict(os.environ, {"XDG_CACHE_HOME": str(root / "cache")}),
                mock.patch.object(firmware, "locate_idf_py", return_value=Path("idf.py")),
                mock.patch.object(firmware, "ensure_built_board"),
                mock.patch.object(firmware, "resolve_flash_port", return_value="selected"),
            ):
                def check_lock(profile, _port, _baud):
                    lock_path = firmware._build_output_lock(profile.build_dir)
                    self.assertTrue(lock_path.is_relative_to(root / "cache"))
                    if profile.board_config is None:
                        self.assertFalse(lock_path.exists())
                    else:
                        with lock_path.open("r+b", buffering=0) as contender:
                            self.assertFalse(firmware._acquire_lock(contender, blocking=False))

                for name in ("m5stack-tab5", "esp-box-3", "candis", "esp-mosaico"):
                    with self.subTest(profile=name), mock.patch.object(
                        firmware, "run_esptool_flash", side_effect=check_lock
                    ) as flash:
                        self.assertEqual(firmware.main([name, "flash-built", "--build-dir", str(directory)]), 0)
                        flash.assert_called_once()
                self.assertEqual(list(read_only.iterdir()), [])

    def test_flash_built_is_a_distinct_no_build_action(self) -> None:
        args = firmware._parser().parse_args(["esp-mosaico", "flash-built"])
        self.assertEqual(args.action, "flash-built")
        firmware.ensure_action_allowed(self.profiles["esp-mosaico"], args.action)
        with self.assertRaises(firmware.FirmwareToolError):
            firmware.ensure_action_allowed(self.profiles["s31-null"], args.action)

    def test_flash_baud_must_be_positive(self) -> None:
        with self.assertRaisesRegex(firmware.FirmwareToolError, "positive integer"):
            firmware.resolve_baud(self.profiles["metalio-claw4"], 0, environ={})

    def test_profile_listing_needs_no_esp_idf_environment(self) -> None:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = firmware.main(["list"])
        self.assertEqual(result, 0)
        self.assertIn("metalio-claw4", output.getvalue())
        self.assertIn("esp-mosaico", output.getvalue())

    def test_shared_idf_lock_serializes_managed_component_mutations(self) -> None:
        profile = self.profiles["esp-mosaico"]
        with tempfile.TemporaryDirectory() as directory:
            lock_path = Path(directory) / "firmware.lock"
            with firmware.shared_idf_lock(
                profile, "build", lock_path=lock_path
            ):
                self.assertIn("profile=esp-mosaico", lock_path.read_text())
                with lock_path.open("a+") as contender:
                    with self.assertRaises(BlockingIOError):
                        fcntl.flock(
                            contender.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB
                        )
            with lock_path.open("a+") as contender:
                fcntl.flock(contender.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                fcntl.flock(contender.fileno(), fcntl.LOCK_UN)

    def test_shared_idf_lock_records_the_holder_on_every_platform(self) -> None:
        """The holder record survives whichever storage layout the host uses.

        Read through an unbuffered handle: Windows cannot read a byte that the
        byte-range lock covers, and a buffered reader would pull it in.
        """

        profile = self.profiles["esp-mosaico"]
        with tempfile.TemporaryDirectory() as directory:
            lock_path = Path(directory) / "firmware.lock"
            with firmware.shared_idf_lock(profile, "build", lock_path=lock_path):
                with lock_path.open("rb", buffering=0) as handle:
                    holder = firmware._lock_holder(handle)
        self.assertEqual(holder, f"pid={os.getpid()} profile=esp-mosaico action=build")

    def test_shared_idf_lock_excludes_and_releases_a_second_holder(self) -> None:
        profile = self.profiles["esp-mosaico"]
        with tempfile.TemporaryDirectory() as directory:
            lock_path = Path(directory) / "firmware.lock"
            lock_path.touch()
            with lock_path.open("r+b", buffering=0) as contender:
                with firmware.shared_idf_lock(profile, "build", lock_path=lock_path):
                    self.assertFalse(firmware._acquire_lock(contender, blocking=False))
                self.assertTrue(firmware._acquire_lock(contender, blocking=False))
                firmware._release_lock(contender)

    def test_idf_path_without_the_idf_script_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            script = Path(directory) / "idf.py"
            with mock.patch.object(
                firmware.shutil, "which", return_value=str(script)
            ):
                with self.assertRaises(firmware.FirmwareToolError) as raised:
                    firmware.locate_idf_py({"IDF_PATH": directory})
        self.assertIn("does not contain tools/idf.py", str(raised.exception))

    def test_windows_exe_launcher_is_accepted_only_on_windows(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "tools").mkdir()
            (root / "tools" / "idf.py").write_text("", encoding="utf-8")
            launcher = root / "idf.py.exe"
            launcher.write_text("", encoding="utf-8")
            with mock.patch.object(
                firmware.shutil, "which", return_value=str(launcher)
            ):
                if os.name == "nt":
                    self.assertEqual(
                        firmware.locate_idf_py({"IDF_PATH": directory}),
                        launcher.resolve(),
                    )
                else:
                    with self.assertRaises(firmware.FirmwareToolError):
                        firmware.locate_idf_py({"IDF_PATH": directory})


class Tab5WrapperPrecedenceTest(unittest.TestCase):
    """tools/tab5.sh loads the repository .env, and explicit caller values win.

    The reviewed revision sourced .env after saving only IDF path, port and baud,
    so an explicitly supplied Control host, ALLOW_UNVERIFIED_TLS or SDKCONFIG
    default was silently replaced by the .env value. This drives the real wrapper
    in a sandbox and reads back what the firmware entry point received.
    """

    _KEYS = (
        "IDF_PATH",
        "TAB5_HOST_BUILD_DIR",
        "TAB5_SDKCONFIG",
        "TAB5_SDKCONFIG_DEFAULTS",
        "TAB5_PORT",
        "TAB5_BAUD",
        "MICROPIXEL_REMOTE_CONTROL_HOST",
        "MICROPIXEL_REMOTE_CONTROL_PORT",
        "MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS",
        "MICROPIXEL_REMOTE_CONTROL_TRUSTED_CA_DER_BASE64",
    )

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / "tools").mkdir()
        (self.root / "tools/tab5.sh").write_text((firmware.WORKSPACE_ROOT / "tools/tab5.sh").read_text())
        for name in ("idf-env", "idf-explicit"):
            (self.root / name / "tools").mkdir(parents=True)
            (self.root / name / "export.sh").write_text("export MICROPIXEL_TEST_IDF_ACTIVATED=1\n")
            (self.root / name / "tools/idf.py").write_text("")
        self.env_values = {
            "IDF_PATH": str(self.root / "idf-env"),
            "TAB5_HOST_BUILD_DIR": str(self.root / "build-env"),
            "TAB5_SDKCONFIG": str(self.root / "sdkconfig-env"),
            "TAB5_SDKCONFIG_DEFAULTS": str(self.root / "defaults-env"),
            "TAB5_PORT": "/dev/ttyENV",
            "TAB5_BAUD": "111111",
            "MICROPIXEL_REMOTE_CONTROL_HOST": "env.example",
            "MICROPIXEL_REMOTE_CONTROL_PORT": "4443",
            "MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS": "y",
            "MICROPIXEL_REMOTE_CONTROL_TRUSTED_CA_DER_BASE64": "ZW52",
        }
        (self.root / ".env").write_text("".join(f"{key}={value}\n" for key, value in self.env_values.items()))
        recorder = "\n".join(
            (
                "import json, os, sys",
                f"keys = {list(self._KEYS)!r}",
                "record = os.environ['MICROPIXEL_TEST_RECORD']",
                "with open(record, 'w') as handle:",
                "    json.dump({'argv': sys.argv[1:],"
                " 'env': {key: os.environ.get(key, '') for key in keys}}, handle)",
            )
        )
        (self.root / "tools/firmware.py").write_text(recorder + "\n")

    def _run(self, explicit: dict[str, str]) -> dict:
        record = self.root / "record.json"
        environment = {"PATH": "/usr/bin:/bin", "MICROPIXEL_TEST_RECORD": str(record)}
        environment.update(explicit)
        subprocess.run(
            ["bash", str(self.root / "tools/tab5.sh"), "build-host"],
            check=True,
            env=environment,
            capture_output=True,
            text=True,
        )
        return json.loads(record.read_text())

    def test_env_file_supplies_values_when_the_caller_sets_nothing(self) -> None:
        recorded = self._run({})
        self.assertEqual(recorded["argv"], ["m5stack-tab5", "build"])
        for key, value in self.env_values.items():
            self.assertEqual(recorded["env"][key], value, key)

    def test_explicit_variables_beat_the_env_file(self) -> None:
        explicit = {
            "IDF_PATH": str(self.root / "idf-explicit"),
            "TAB5_HOST_BUILD_DIR": "/tmp/explicit-build",
            "TAB5_SDKCONFIG": "/tmp/explicit-sdkconfig",
            "TAB5_SDKCONFIG_DEFAULTS": "/tmp/explicit-defaults",
            "TAB5_PORT": "/dev/ttyEXPLICIT",
            "TAB5_BAUD": "222222",
            "MICROPIXEL_REMOTE_CONTROL_HOST": "explicit.example",
            "MICROPIXEL_REMOTE_CONTROL_PORT": "8443",
            "MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS": "n",
            "MICROPIXEL_REMOTE_CONTROL_TRUSTED_CA_DER_BASE64": "ZXhwbGljaXQ=",
        }
        recorded = self._run(explicit)
        self.assertEqual(recorded["argv"], ["m5stack-tab5", "build"])
        for key, value in explicit.items():
            self.assertEqual(recorded["env"][key], value, key)
        self.assertNotEqual(recorded["env"]["MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS"], "y")


if __name__ == "__main__":
    unittest.main()
