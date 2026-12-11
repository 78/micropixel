#!/usr/bin/env python3
"""Profile-driven ESP-IDF build, flash, and monitor entry point."""

from __future__ import annotations

import argparse
from collections.abc import Iterator
from contextlib import contextmanager, nullcontext
import glob
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, replace
from typing import Any, IO, Mapping, Sequence


# Windows has no fcntl; msvcrt provides the byte-range lock used below.
if os.name == "nt":  # pragma: no cover - selected by the host platform
    import msvcrt
else:  # pragma: no cover - selected by the host platform
    import fcntl


WORKSPACE_ROOT = Path(__file__).resolve().parents[1]
FIRMWARE_DIR = WORKSPACE_ROOT / "firmware" / "espressif"
DEFAULT_PROFILES_PATH = Path(__file__).with_name("firmware_profiles.json")
SHARED_IDF_LOCK_PATH = WORKSPACE_ROOT / "build" / ".esp-idf-managed-components.lock"
# Windows holds the shared lock as a byte range, so the holder record is
# rewritten in place inside this fixed region instead of truncating the file.
# The locked byte sits after the record, because a locked byte cannot be read.
LOCK_RECORD_BYTES = 256
LOCK_FILE_BYTES = LOCK_RECORD_BYTES + 1
SERIAL_GLOBS = (
    "/dev/cu.usbmodem*",
    "/dev/cu.usbserial*",
    "/dev/ttyACM*",
    "/dev/ttyUSB*",
)


class FirmwareToolError(RuntimeError):
    """A user-actionable firmware tooling error."""


def _lock_holder(lock_file: IO[bytes]) -> str:
    lock_file.seek(0)
    return lock_file.read(LOCK_RECORD_BYTES).decode("utf-8", "replace").strip()


def _acquire_lock(lock_file: IO[bytes], *, blocking: bool) -> bool:
    """Take the cross-process lock; return False when another holder has it."""

    if os.name != "nt":
        flags = fcntl.LOCK_EX if blocking else fcntl.LOCK_EX | fcntl.LOCK_NB
        try:
            fcntl.flock(lock_file.fileno(), flags)
            return True
        except BlockingIOError:
            return False

    # Truncating the file would silently drop the byte-range lock, and a locked
    # byte cannot be read, so the record region is created up front and the lock
    # is taken on the byte that follows it.
    lock_file.seek(0, os.SEEK_END)
    if lock_file.tell() < LOCK_FILE_BYTES:
        lock_file.write(b" " * LOCK_FILE_BYTES)
    while True:
        lock_file.seek(LOCK_RECORD_BYTES)
        try:
            msvcrt.locking(lock_file.fileno(), msvcrt.LK_NBLCK, 1)
            return True
        except OSError:
            if not blocking:
                return False
            time.sleep(0.2)


def _release_lock(lock_file: IO[bytes]) -> None:
    if os.name != "nt":
        fcntl.flock(lock_file.fileno(), fcntl.LOCK_UN)
        return
    lock_file.seek(LOCK_RECORD_BYTES)
    msvcrt.locking(lock_file.fileno(), msvcrt.LK_UNLCK, 1)


def _write_lock_record(lock_file: IO[bytes], record: str) -> None:
    encoded = record.encode("utf-8")
    lock_file.seek(0)
    if os.name == "nt":
        # Never shorten the file: that would release the byte-range lock.
        lock_file.write(encoded.ljust(LOCK_RECORD_BYTES, b" ")[:LOCK_RECORD_BYTES])
    else:
        lock_file.truncate()
        lock_file.write(encoded)


def _clear_lock_record(lock_file: IO[bytes]) -> None:
    if os.name == "nt":
        lock_file.seek(0)
        lock_file.write(b" " * LOCK_RECORD_BYTES)
        return
    lock_file.seek(0)
    lock_file.truncate()


@contextmanager
def shared_idf_lock(
    profile: "Profile",
    action: str,
    *,
    lock_path: Path = SHARED_IDF_LOCK_PATH,
    label: str = "Shared ESP-IDF",
) -> Iterator[None]:
    """Serialize access to the managed components or to one build directory."""

    lock_path.parent.mkdir(parents=True, exist_ok=True)
    lock_path.touch(exist_ok=True)
    # Unbuffered binary I/O: a buffered text read would pull in the locked byte
    # that follows the holder record, and Windows cannot read a locked byte.
    with lock_path.open("r+b", buffering=0) as lock_file:
        if not _acquire_lock(lock_file, blocking=False):
            holder = _lock_holder(lock_file) or "another firmware command"
            print(f"==> Waiting for {label} lock ({holder})", flush=True)
            _acquire_lock(lock_file, blocking=True)

        _write_lock_record(
            lock_file, f"pid={os.getpid()} profile={profile.name} action={action}"
        )
        print(
            f"==> {label} lock acquired: {profile.name} {action}",
            flush=True,
        )
        try:
            yield
        finally:
            _clear_lock_record(lock_file)
            _release_lock(lock_file)


@dataclass(frozen=True)
class Profile:
    name: str
    description: str
    target: str
    build_dir: Path
    sdkconfig: Path
    sdkconfig_defaults: tuple[Path, ...]
    preview: bool
    flash: bool
    monitor: bool
    chip_markers: tuple[str, ...]
    port_env: str | None
    baud_env: str | None
    default_baud: int | None
    flash_before: str
    application_usb_products: tuple[str, ...]
    rom_usb_products: tuple[str, ...]
    # The Kconfig symbol that must be set in the build directory for an image to be this
    # board's. Two boards on one chip take each other's image without complaint.
    board_config: str | None = None


@dataclass(frozen=True)
class SerialPortInfo:
    device: str
    product: str
    location: str
    # Both S31 boards publish their factory MAC as the USB serial number, and so does the
    # loader they hand over to; that is what ties an application port to its download port.
    serial_number: str = ""


def _optional_env_name(raw: Mapping[str, Any], key: str) -> str | None:
    value = raw.get(key)
    if value is None:
        return None
    if not isinstance(value, str) or not re.fullmatch(r"[A-Z][A-Z0-9_]*", value):
        raise FirmwareToolError(f"profile field '{key}' must be an env name")
    return value


def _resolve_path(value: str, workspace_root: Path) -> Path:
    path = Path(value).expanduser()
    if not path.is_absolute():
        path = workspace_root / path
    return path.resolve()


def _env_or_default(
    raw: Mapping[str, Any], key: str, environ: Mapping[str, str]
) -> str:
    env_name = _optional_env_name(raw, f"{key}_env")
    if env_name and environ.get(env_name):
        return environ[env_name]
    value = raw.get(key)
    if not isinstance(value, str) or not value:
        raise FirmwareToolError(f"profile field '{key}' must be a non-empty string")
    return value


def load_profiles(
    profiles_path: Path = DEFAULT_PROFILES_PATH,
    *,
    workspace_root: Path = WORKSPACE_ROOT,
    environ: Mapping[str, str] | None = None,
) -> dict[str, Profile]:
    environ = os.environ if environ is None else environ
    try:
        raw_profiles = json.loads(profiles_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise FirmwareToolError(f"cannot read profile file {profiles_path}: {error}") from error
    if not isinstance(raw_profiles, dict) or not raw_profiles:
        raise FirmwareToolError("firmware profile file must contain a non-empty object")

    profiles: dict[str, Profile] = {}
    for name, raw in raw_profiles.items():
        if not isinstance(name, str) or not re.fullmatch(r"[a-z0-9][a-z0-9-]*", name):
            raise FirmwareToolError(f"invalid profile name: {name!r}")
        if not isinstance(raw, dict):
            raise FirmwareToolError(f"profile '{name}' must be an object")

        target = raw.get("target")
        if not isinstance(target, str) or not re.fullmatch(r"esp32[a-z0-9]+", target):
            raise FirmwareToolError(f"profile '{name}' has invalid ESP-IDF target")
        build_dir = _resolve_path(
            _env_or_default(raw, "build_dir", environ), workspace_root
        )
        sdkconfig_env = _optional_env_name(raw, "sdkconfig_env")
        sdkconfig_value = environ.get(sdkconfig_env, "") if sdkconfig_env else ""
        if sdkconfig_value:
            sdkconfig = _resolve_path(sdkconfig_value, workspace_root)
        else:
            sdkconfig_name = raw.get("sdkconfig_name", "sdkconfig")
            if not isinstance(sdkconfig_name, str) or not sdkconfig_name:
                raise FirmwareToolError(
                    f"profile '{name}' has invalid sdkconfig_name"
                )
            sdkconfig = build_dir / sdkconfig_name

        defaults_env = _optional_env_name(raw, "sdkconfig_defaults_env")
        defaults_value = environ.get(defaults_env, "") if defaults_env else ""
        if defaults_value:
            defaults_raw: Sequence[str] = tuple(
                item for item in defaults_value.split(";") if item
            )
        else:
            defaults_config = raw.get("sdkconfig_defaults")
            if not isinstance(defaults_config, list) or not defaults_config:
                raise FirmwareToolError(
                    f"profile '{name}' needs at least one sdkconfig default"
                )
            defaults_raw = defaults_config
        if not all(isinstance(item, str) and item for item in defaults_raw):
            raise FirmwareToolError(
                f"profile '{name}' has invalid sdkconfig default paths"
            )
        defaults = tuple(
            _resolve_path(item, workspace_root) for item in defaults_raw
        )

        flash = raw.get("flash", False)
        monitor = raw.get("monitor", False)
        preview = raw.get("preview", False)
        if not all(isinstance(value, bool) for value in (flash, monitor, preview)):
            raise FirmwareToolError(
                f"profile '{name}' preview/flash/monitor fields must be booleans"
            )
        markers_raw = raw.get("chip_markers", [])
        if not isinstance(markers_raw, list) or not all(
            isinstance(marker, str) and marker for marker in markers_raw
        ):
            raise FirmwareToolError(f"profile '{name}' has invalid chip_markers")
        chip_markers = tuple(markers_raw)
        if (flash or monitor) and not chip_markers:
            raise FirmwareToolError(
                f"serial-enabled profile '{name}' needs chip_markers"
            )

        default_baud = raw.get("default_baud")
        if default_baud is not None and (
            not isinstance(default_baud, int)
            or isinstance(default_baud, bool)
            or default_baud <= 0
        ):
            raise FirmwareToolError(f"profile '{name}' has invalid default_baud")
        if flash and default_baud is None:
            raise FirmwareToolError(
                f"flashable profile '{name}' needs a default_baud"
            )
        description = raw.get("description", "")
        if not isinstance(description, str):
            raise FirmwareToolError(f"profile '{name}' has invalid description")
        flash_before = raw.get("flash_before", "default-reset")
        if flash_before not in ("default-reset", "no-reset"):
            raise FirmwareToolError(f"profile '{name}' has invalid flash_before")
        products_raw = raw.get("application_usb_products", [])
        if not isinstance(products_raw, list) or not all(
            isinstance(product, str) and product for product in products_raw
        ):
            raise FirmwareToolError(
                f"profile '{name}' has invalid application_usb_products"
            )
        rom_products_raw = raw.get("rom_usb_products", [])
        if not isinstance(rom_products_raw, list) or not all(
            isinstance(product, str) and product for product in rom_products_raw
        ):
            raise FirmwareToolError(f"profile '{name}' has invalid rom_usb_products")
        if products_raw and not rom_products_raw:
            raise FirmwareToolError(
                f"profile '{name}' needs rom_usb_products for USB auto-download"
            )
        board_config = raw.get("board_config")
        if board_config is not None and (
            not isinstance(board_config, str)
            or not re.fullmatch(r"CONFIG_MICROPIXEL_BOARD_[A-Z0-9_]+", board_config)
        ):
            raise FirmwareToolError(f"profile '{name}' has an invalid board_config")
        profiles[name] = Profile(
            name=name,
            description=description,
            target=target,
            build_dir=build_dir,
            sdkconfig=sdkconfig.resolve(),
            sdkconfig_defaults=defaults,
            preview=preview,
            flash=flash,
            monitor=monitor,
            chip_markers=chip_markers,
            port_env=_optional_env_name(raw, "port_env"),
            baud_env=_optional_env_name(raw, "baud_env"),
            default_baud=default_baud,
            flash_before=flash_before,
            application_usb_products=tuple(products_raw),
            rom_usb_products=tuple(rom_products_raw),
            board_config=board_config,
        )
    return profiles


def with_overrides(profile: Profile, args: argparse.Namespace) -> Profile:
    build_dir = (
        _resolve_path(args.build_dir, WORKSPACE_ROOT)
        if args.build_dir
        else profile.build_dir
    )
    if args.sdkconfig:
        sdkconfig = _resolve_path(args.sdkconfig, WORKSPACE_ROOT)
    elif args.build_dir and profile.sdkconfig.parent == profile.build_dir:
        sdkconfig = build_dir / profile.sdkconfig.name
    else:
        sdkconfig = profile.sdkconfig
    if args.sdkconfig_defaults:
        defaults = tuple(
            _resolve_path(item, WORKSPACE_ROOT)
            for item in args.sdkconfig_defaults.split(";")
            if item
        )
        if not defaults:
            raise FirmwareToolError("--sdkconfig-defaults cannot be empty")
    else:
        defaults = profile.sdkconfig_defaults
    return replace(profile, build_dir=build_dir, sdkconfig=sdkconfig, sdkconfig_defaults=defaults)


# Match the public endpoint in Kconfig and the board wrappers, including when
# refreshing an existing build directory. Environment variables override it;
# an explicitly empty hostname keeps a development build offline.
REMOTE_CONTROL_ENV_DEFAULTS_NAME = "sdkconfig.env.defaults"
REMOTE_CONTROL_HOST_ENV = "MICROPIXEL_REMOTE_CONTROL_HOST"
REMOTE_CONTROL_PORT_ENV = "MICROPIXEL_REMOTE_CONTROL_PORT"
REMOTE_CONTROL_TLS_ENV = "MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS"
REMOTE_CONTROL_CA_ENV = "MICROPIXEL_REMOTE_CONTROL_TRUSTED_CA_DER_BASE64"


def _kconfig_symbol(line: str) -> str | None:
    stripped = line.strip()
    if stripped.startswith("# CONFIG_") and stripped.endswith(" is not set"):
        return stripped.split()[1]
    if stripped.startswith("CONFIG_"):
        return stripped.split("=", 1)[0]
    return None


def _upsert_kconfig_lines(text: str, updates: Sequence[str]) -> str:
    """Replace managed symbols in a Kconfig text block and append missing ones."""

    pending: dict[str, str] = {}
    for entry in updates:
        symbol = _kconfig_symbol(entry)
        if symbol is None:
            raise FirmwareToolError(f"invalid sdkconfig line: {entry}")
        pending[symbol] = entry

    written: set[str] = set()
    output: list[str] = []
    for line in text.splitlines():
        symbol = _kconfig_symbol(line)
        if symbol in pending:
            if symbol not in written:
                output.append(pending[symbol])
                written.add(symbol)
            continue
        output.append(line)
    for symbol, entry in pending.items():
        if symbol not in written:
            output.append(entry)
    return "\n".join(output) + "\n"


def remote_control_env_defaults(
    environ: Mapping[str, str],
) -> tuple[tuple[str, ...], str]:
    """Build the Remote Control Kconfig lines from the environment.

    Returns the lines plus a ``host:port`` summary, using the public endpoint
    when no override is supplied.
    """

    host = environ.get(REMOTE_CONTROL_HOST_ENV, "quic.micropixel.ai").strip()
    if host and not re.fullmatch(r"[A-Za-z0-9._:-]+", host):
        raise FirmwareToolError(
            f"{REMOTE_CONTROL_HOST_ENV} contains unsupported characters: {host}"
        )
    port = environ.get(REMOTE_CONTROL_PORT_ENV, "").strip() or "443"
    if not re.fullmatch(r"[0-9]{1,5}", port) or not 1 <= int(port) <= 65535:
        raise FirmwareToolError(
            f"{REMOTE_CONTROL_PORT_ENV} must be between 1 and 65535: {port}"
        )
    allow_unverified = environ.get(REMOTE_CONTROL_TLS_ENV, "").strip().casefold() or "y"
    if allow_unverified in {"y", "yes", "true", "1"}:
        unverified_lines = ("CONFIG_MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS=y",)
    elif allow_unverified in {"n", "no", "false", "0"}:
        unverified_lines = (
            "# CONFIG_MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS is not set",
        )
    else:
        raise FirmwareToolError(
            f"{REMOTE_CONTROL_TLS_ENV} must be y or n: {allow_unverified}"
        )
    trusted_ca = environ.get(REMOTE_CONTROL_CA_ENV, "").strip()
    if trusted_ca and not re.fullmatch(r"[A-Za-z0-9+/=]+", trusted_ca):
        raise FirmwareToolError(f"{REMOTE_CONTROL_CA_ENV} is not valid base64 text")
    if unverified_lines[0].startswith("#") and not trusted_ca:
        raise FirmwareToolError(
            f"strict Remote Control TLS requires {REMOTE_CONTROL_CA_ENV}"
        )
    return (
        (
            f'CONFIG_MICROPIXEL_REMOTE_CONTROL_HOST="{host}"',
            f"CONFIG_MICROPIXEL_REMOTE_CONTROL_PORT={port}",
            *unverified_lines,
            f'CONFIG_MICROPIXEL_REMOTE_CONTROL_TRUSTED_CA_DER_BASE64="{trusted_ca}"',
        ),
        f"{host}:{port}",
    )


def _replace_text(path: Path, text: str) -> None:
    """Write text through a temporary sibling so a crash cannot truncate it."""

    temporary = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    temporary.write_text(text, encoding="utf-8")
    os.replace(temporary, path)


def apply_remote_control_env(
    profile: Profile, *, environ: Mapping[str, str] | None = None
) -> Profile:
    """Fold the Remote Control environment into a profile before building.

    ``sdkconfig`` defaults never override a value the generated file already
    materialized, so the reused build directory is refreshed in place as well:
    editing ``.env`` must not require a full clean.
    """

    environ = os.environ if environ is None else environ
    updates, summary = remote_control_env_defaults(environ)

    env_defaults = profile.build_dir / REMOTE_CONTROL_ENV_DEFAULTS_NAME
    previous_defaults = (
        env_defaults.read_text(encoding="utf-8") if env_defaults.is_file() else ""
    )
    merged_defaults = _upsert_kconfig_lines(previous_defaults, updates)
    if merged_defaults != previous_defaults:
        env_defaults.parent.mkdir(parents=True, exist_ok=True)
        _replace_text(env_defaults, merged_defaults)
    if profile.sdkconfig.is_file():
        previous_sdkconfig = profile.sdkconfig.read_text(encoding="utf-8")
        merged_sdkconfig = _upsert_kconfig_lines(previous_sdkconfig, updates)
        if merged_sdkconfig != previous_sdkconfig:
            _replace_text(profile.sdkconfig, merged_sdkconfig)
    print(f"==> Remote Control endpoint: {summary}", flush=True)

    resolved = {path.resolve() for path in profile.sdkconfig_defaults}
    if env_defaults.resolve() not in resolved:
        profile = replace(
            profile,
            sdkconfig_defaults=(*profile.sdkconfig_defaults, env_defaults.resolve()),
        )
    return profile


def _is_windows_idf_launcher(executable: Path) -> bool:
    """Recognize the ``idf-exe`` launcher ESP-IDF installs on Windows.

    ``idf.py.exe`` is not the IDF script itself: it runs
    ``$IDF_PATH/tools/idf.py`` from the environment, so it still targets the
    active IDF tree.
    """

    return os.name == "nt" and executable.suffix.casefold() == ".exe"


def locate_idf_py(environ: Mapping[str, str] | None = None) -> Path:
    environ = os.environ if environ is None else environ
    executable = shutil.which("idf.py")
    if not executable:
        raise FirmwareToolError(
            "idf.py is unavailable; activate ESP-IDF or use the board shell wrapper"
        )
    idf_path = environ.get("IDF_PATH")
    if idf_path:
        expected = Path(idf_path) / "tools" / "idf.py"
        if not expected.is_file():
            raise FirmwareToolError(
                f"IDF_PATH does not contain tools/idf.py: {idf_path}"
            )
        expected = expected.resolve()
        actual = Path(executable).resolve()
        if actual != expected and not _is_windows_idf_launcher(actual):
            raise FirmwareToolError(
                f"idf.py comes from {actual}, not the active IDF_PATH {expected}"
            )
    return Path(executable).resolve()


def idf_command(
    profile: Profile, idf_py: Path, idf_arguments: Sequence[str]
) -> list[str]:
    command = [str(idf_py)]
    # ESP-IDF target opt-in (required by S31), not MicroPixel board support status.
    if profile.preview:
        command.append("--preview")
    command.extend(
        (
            "-C",
            str(FIRMWARE_DIR),
            "-B",
            str(profile.build_dir),
            "-D",
            f"SDKCONFIG={profile.sdkconfig}",
            "-D",
            "SDKCONFIG_DEFAULTS="
            + ";".join(str(path) for path in profile.sdkconfig_defaults),
            "-D",
            f"IDF_TARGET={profile.target}",
        )
    )
    command.extend(idf_arguments)
    return command


def chip_matches(profile: Profile, probe_output: str) -> bool:
    folded_output = probe_output.casefold()
    return any(marker.casefold() in folded_output for marker in profile.chip_markers)


def _reset_after_mismatched_probe(port: str) -> None:
    try:
        subprocess.run(
            [
                sys.executable,
                "-m",
                "esptool",
                "--port",
                port,
                "--before",
                "no-reset",
                "--after",
                "hard-reset",
                "run",
            ],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=10,
        )
    except (OSError, subprocess.TimeoutExpired):
        pass


def probe_port(
    profile: Profile, port: str, *, before: str = "default-reset"
) -> tuple[bool, str]:
    try:
        result = subprocess.run(
            [
                sys.executable,
                "-m",
                "esptool",
                "--port",
                port,
                "--before",
                before,
                "--after",
                "no-reset",
                "chip-id",
            ],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=20,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        return False, str(error)
    matched = chip_matches(profile, result.stdout)
    if not matched and "esp32" in result.stdout.casefold():
        _reset_after_mismatched_probe(port)
    return matched, result.stdout


def serial_port_infos() -> list[SerialPortInfo]:
    try:
        from serial.tools import list_ports  # type: ignore[import-not-found]

        return [
            SerialPortInfo(
                device=port.device,
                product=port.product or "",
                location=port.location or "",
                serial_number=port.serial_number or "",
            )
            for port in list_ports.comports()
        ]
    except ImportError:
        return []


def candidate_ports(infos: Sequence[SerialPortInfo] | None = None) -> list[str]:
    candidates = {port.device for port in (serial_port_infos() if infos is None else infos)}
    for pattern in SERIAL_GLOBS:
        candidates.update(glob.glob(pattern))
    return sorted(candidates)


def _serial_port_info(port: str, infos: Sequence[SerialPortInfo] | None = None) -> SerialPortInfo | None:
    aliases = {port}
    # macOS exposes the same USB serial interface through paired callout (cu)
    # and terminal (tty) device nodes. Environment files often retain the tty
    # spelling while pyserial enumerates the cu spelling; preserve the selected
    # node for I/O but use either alias for USB identity matching.
    for source, destination in (("/dev/tty.", "/dev/cu."), ("/dev/cu.", "/dev/tty.")):
        if port.startswith(source):
            aliases.add(destination + port[len(source) :])
            break
    ports = serial_port_infos() if infos is None else infos
    return next((info for info in ports if info.device in aliases), None)


def _claims(products: Sequence[str], folded_product: str) -> bool:
    return any(product.casefold() == folded_product for product in products)


def _check_port_identity(profile: Profile, port: str, product: str) -> None:
    """Reject an ambiguous automatic selection for board-checked profiles."""
    if not profile.board_config:
        return
    folded = product.casefold()
    others = [other for name, other in load_profiles().items() if name != profile.name]
    if not _claims(profile.application_usb_products, folded):
        running = [
            other.name
            for other in others
            if _claims(other.application_usb_products, folded)
        ]
        if running:
            raise FirmwareToolError(
                f"{port} runs the {', '.join(running)} firmware, not the {profile.name} one; "
                "pass --port only if that is the board you mean"
            )
    if _claims(profile.rom_usb_products, folded):
        sharing = [
            other.name
            for other in others
            if other.flash and _claims(other.rom_usb_products, folded)
        ]
        if sharing:
            names = ", ".join(sorted([profile.name, *sharing]))
            raise FirmwareToolError(
                f"{port} is a {product} download port, which the {names} boards present "
                "alike; pass --port once the board at it is known"
            )
        return
    if not _claims(profile.application_usb_products, folded):
        raise FirmwareToolError(
            f"{port} does not identify the {profile.name} board; pass --port once its board is known"
        )


def _validate_requested_port(port: str) -> None:
    if os.name == "nt" and re.fullmatch(r"COM\d+", port, re.IGNORECASE):
        return
    if not Path(port).exists():
        raise FirmwareToolError(f"serial port not found: {port}")


def _settle_probed_port(
    port: str,
    location: str,
    *,
    timeout_seconds: float = 2.0,
    minimum_observation_seconds: float = 1.0,
) -> str:
    if not location:
        return port

    started_at = time.monotonic()
    deadline = started_at + timeout_seconds
    current = port
    while time.monotonic() < deadline:
        matching = [
            info.device
            for info in serial_port_infos()
            if info.location == location
        ]
        if matching:
            current = matching[0]
        if (
            time.monotonic() - started_at >= minimum_observation_seconds
            and Path(current).exists()
        ):
            return current
        time.sleep(0.05)
    return current


def resolve_port(
    profile: Profile,
    requested: str | None,
    environ: Mapping[str, str] | None = None,
    *,
    probe_before: str = "default-reset",
) -> str:
    port, _ = _resolve_port(profile, requested, environ, probe_before=probe_before)
    return port


def _resolve_port(
    profile: Profile,
    requested: str | None,
    environ: Mapping[str, str] | None,
    *,
    probe_before: str,
) -> tuple[str, SerialPortInfo | None]:
    if not profile.chip_markers:
        raise FirmwareToolError(f"profile '{profile.name}' has no physical serial target")
    environ = os.environ if environ is None else environ
    selected = requested or (
        environ.get(profile.port_env, "") if profile.port_env else ""
    )
    if selected:
        _validate_requested_port(selected)
    ports = serial_port_infos()
    port = selected
    if not port:
        candidates = candidate_ports(ports)
        if not candidates:
            port_hint = f" or set {profile.port_env}" if profile.port_env else ""
            raise FirmwareToolError(
                f"no connected {profile.target} device matched profile '{profile.name}'; "
                f"pass --port{port_hint}"
            )
        if len(candidates) > 1:
            joined = "\n  ".join(candidates)
            raise FirmwareToolError(
                "multiple serial devices are connected; pass --port so the selected "
                f"device can be chip-verified:\n  {joined}"
            )
        port = candidates[0]
    info = _serial_port_info(port, ports)
    product = info.product if info else ""
    if not selected:
        _check_port_identity(profile, port, product)
    if _claims(profile.application_usb_products + profile.rom_usb_products, product.casefold()):
        return port, info
    matched, output = probe_port(profile, port, before=probe_before)
    if not matched:
        detail = output.strip() or "no response"
        raise FirmwareToolError(
            f"{port} is not the {profile.name} target:\n{detail}"
        )
    location = info.location if info else ""
    return _settle_probed_port(port, location), None


def _request_usb_auto_download(port: str) -> None:
    try:
        import serial  # type: ignore[import-not-found]

        with serial.Serial(port, 115200, timeout=0.2) as connection:
            connection.dtr = False
            connection.rts = True
            time.sleep(0.1)
            connection.dtr = True
            connection.rts = False
            time.sleep(0.2)
    except (ImportError, OSError) as error:
        raise FirmwareToolError(
            f"cannot request USB automatic download on {port}: {error}"
        ) from error


def _wait_for_rom_port(
    profile: Profile,
    application_port: str,
    location: str,
    *,
    application_mac: str | None = None,
    existing_rom_ports: frozenset[str] = frozenset(),
    timeout_seconds: float = 8.0,
) -> str:
    deadline = time.monotonic() + timeout_seconds
    seen: set[str] = set()
    while True:
        ports = serial_port_infos()
        candidates = {
            info.device for info in ports
            if info.device not in existing_rom_ports and (not location or info.location == location)
            and _claims(profile.rom_usb_products, info.product.casefold())
        }
        seen.update(candidates)
        application_present = any(
            info.device == application_port and _claims(profile.application_usb_products, info.product.casefold())
            for info in ports
        )
        if application_mac and not application_present:
            matching = [
                info.device for info in ports
                if info.device in candidates and _factory_mac(info.serial_number) == application_mac
            ]
            if len(matching) == 1:
                return matching[0]
        if len(seen) > 1:
            raise FirmwareToolError("multiple new ROM ports appeared; pass --port for the intended download port")
        # A physical location identifies the device as soon as it appears. Without
        # one, observe the whole handover so staggered arrivals are not resolved by order.
        remaining = deadline - time.monotonic()
        if candidates and not application_present and (location or remaining <= 0):
            return next(iter(candidates))
        if remaining <= 0:
            break
        time.sleep(min(0.05, remaining))
    raise FirmwareToolError(
        "USB automatic download was requested, but the matching ROM port "
        f"did not appear within {timeout_seconds:g}s"
    )


def _factory_mac(serial_number: str) -> str | None:
    """A factory MAC as 12 upper-case hex digits, or None when the string is not one."""
    compact = serial_number.strip().replace(":", "").replace("-", "")
    return compact.upper() if re.fullmatch(r"[0-9A-Fa-f]{12}", compact) else None


def _verify_rom_identity(
    profile: Profile,
    rom_port: str,
    location: str,
    application_mac: str | None,
    ports: Sequence[SerialPortInfo],
) -> None:
    """Refuse to write when the download port is not provably the selected board.

    Candis and ESP-Mosaico are the same chip and present the same ROM USB product, so a
    handover that fails leaves another board as the only new download port. The image
    checks cannot see that: they describe the image, not the chip it is written to.

    Only the enumeration is consulted. The ESP32-S31 loader publishes the factory MAC of
    its chip as the USB serial number, the value the application publishes too, so the two
    ports can be compared without a loader session. Opening the download port for that is
    not an option: a loader session that ends leaves the chip in a state where it returns
    to the application, and the write that follows finds no download port.
    """
    rom_info = _serial_port_info(rom_port, ports)
    if rom_info is None or not _claims(profile.rom_usb_products, rom_info.product.casefold()):
        raise FirmwareToolError(
            f"{rom_port} no longer reports a {profile.name} download device; "
            "pass --port once the intended board is in download mode"
        )
    rom_mac = _factory_mac(rom_info.serial_number)
    if application_mac and rom_mac:
        if rom_mac != application_mac:
            raise FirmwareToolError(
                f"{rom_port} is not the {profile.name} board that was selected: its download device "
                f"reports MAC {rom_mac}, the application reported {application_mac}. Another board took "
                "the download port; pass --port for the intended one"
            )
        return
    if location:
        if rom_info.location != location:
            raise FirmwareToolError(
                f"{rom_port} is no longer at the selected USB location {location}; "
                "pass --port once the intended board is in download mode"
            )
        # The selected application and this download port sit on the same physical port.
        print(f"==> {rom_port} follows the selected board at USB location {location} (no MAC to compare)",
              flush=True)
        return
    missing = "the application published no MAC" if not application_mac else "the download device published no MAC"
    raise FirmwareToolError(
        f"cannot verify that {rom_port} belongs to the {profile.name} board that was selected: {missing}. "
        "pass --port once the intended board is in download mode"
    )


def resolve_flash_port(
    profile: Profile,
    requested: str | None,
    environ: Mapping[str, str] | None = None,
) -> str:
    port, selected = _resolve_port(
        profile,
        requested,
        environ,
        probe_before=profile.flash_before,
    )
    if selected is None:
        return port

    ports = serial_port_infos()
    info = _serial_port_info(port, ports)
    if (
        info is None
        or info.product.casefold() != selected.product.casefold()
        or (selected.location and info.location != selected.location)
        or (selected.serial_number and info.serial_number.casefold() != selected.serial_number.casefold())
    ):
        raise FirmwareToolError(
            f"{port} changed after selecting the {profile.name} board; "
            "pass --port once the intended board is in download mode"
        )
    if not _claims(profile.application_usb_products, selected.product.casefold()):
        return port

    existing_rom_ports = frozenset(
        p.device for p in ports if _claims(profile.rom_usb_products, p.product.casefold())
    )
    application_mac = _factory_mac(selected.serial_number)
    print(f"==> Requesting USB automatic download on {port}", flush=True)
    _request_usb_auto_download(port)
    rom_port = _wait_for_rom_port(
        profile, selected.device, selected.location, application_mac=application_mac,
        existing_rom_ports=existing_rom_ports,
    )
    _verify_rom_identity(profile, rom_port, selected.location, application_mac, serial_port_infos())
    print(f"==> ROM port ready: {rom_port}", flush=True)
    return rom_port


def resolve_monitor_port(
    profile: Profile,
    requested: str | None,
    environ: Mapping[str, str] | None = None,
) -> str:
    environ = os.environ if environ is None else environ
    selected = requested or (
        environ.get(profile.port_env, "") if profile.port_env else ""
    )
    if selected:
        _validate_requested_port(selected)
        return selected
    candidates = candidate_ports()
    if len(candidates) == 1:
        return candidates[0]
    if not candidates:
        raise FirmwareToolError("no serial device is connected; pass --port")
    joined = "\n  ".join(candidates)
    raise FirmwareToolError(f"multiple serial devices are connected; pass --port:\n  {joined}")


def resolve_baud(
    profile: Profile,
    requested: int | None,
    environ: Mapping[str, str] | None = None,
) -> int:
    if requested is not None:
        if requested <= 0:
            raise FirmwareToolError("--baud must be a positive integer")
        return requested
    environ = os.environ if environ is None else environ
    raw = environ.get(profile.baud_env, "") if profile.baud_env else ""
    if raw:
        try:
            baud = int(raw)
        except ValueError as error:
            raise FirmwareToolError(
                f"{profile.baud_env} must be a positive integer: {raw}"
            ) from error
        if baud <= 0:
            raise FirmwareToolError(
                f"{profile.baud_env} must be a positive integer: {raw}"
            )
        return baud
    if profile.default_baud is None:
        raise FirmwareToolError(f"profile '{profile.name}' has no default baud rate")
    return profile.default_baud


def ensure_action_allowed(profile: Profile, action: str) -> None:
    if action in ("flash", "flash-built") and not profile.flash:
        raise FirmwareToolError(
            f"profile '{profile.name}' is compile-only and cannot be flashed"
        )
    if action == "monitor" and not profile.monitor:
        raise FirmwareToolError(
            f"profile '{profile.name}' does not expose a hardware monitor"
        )


def validate_profile_files(profile: Profile) -> None:
    missing = [path for path in profile.sdkconfig_defaults if not path.is_file()]
    if missing:
        joined = "\n  ".join(str(path) for path in missing)
        raise FirmwareToolError(
            f"profile '{profile.name}' has missing sdkconfig defaults:\n  {joined}"
        )


def run_idf(command: Sequence[str], *, environ: Mapping[str, str] | None = None) -> None:
    print("==>", " ".join(command), flush=True)
    completed = subprocess.run(command, env=dict(environ) if environ else None, check=False)
    if completed.returncode:
        raise FirmwareToolError(f"ESP-IDF command failed with exit code {completed.returncode}")


def _load_flash_manifest(profile: Profile) -> tuple[list[str], list[tuple[str, str]], str, bool]:
    manifest_path = profile.build_dir / "flasher_args.json"
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        write_args = manifest["write_flash_args"]
        flash_files = manifest["flash_files"]
        extra_args = manifest["extra_esptool_args"]
        after = extra_args["after"]
        use_stub = extra_args["stub"]
    except (OSError, json.JSONDecodeError, KeyError, TypeError) as error:
        raise FirmwareToolError(
            f"cannot read ESP-IDF flash manifest {manifest_path}: {error}"
        ) from error
    if not isinstance(write_args, list) or not all(
        isinstance(value, str) for value in write_args
    ):
        raise FirmwareToolError(f"invalid write_flash_args in {manifest_path}")
    if not isinstance(flash_files, dict) or not all(
        isinstance(offset, str) and isinstance(path, str)
        for offset, path in flash_files.items()
    ):
        raise FirmwareToolError(f"invalid flash_files in {manifest_path}")
    if not isinstance(after, str) or not isinstance(use_stub, bool):
        raise FirmwareToolError(f"invalid extra_esptool_args in {manifest_path}")
    return write_args, list(flash_files.items()), after, use_stub


def built_board_symbol(build_dir: Path) -> str | None:
    """The board the build directory was last built for, from its generated config."""
    header = build_dir / "config" / "sdkconfig.h"
    try:
        text = header.read_text(encoding="utf-8")
    except OSError:
        return None
    match = re.search(
        r"^#define (CONFIG_MICROPIXEL_BOARD_[A-Z0-9_]+) 1$", text, re.MULTILINE
    )
    return match.group(1) if match else None


def _verify_app_image(profile: Profile) -> None:
    """Check the app at the exact offset and path esptool will write."""
    manifest_path = profile.build_dir / "flasher_args.json"
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        app = manifest["app"]
        image_path = profile.build_dir / manifest["flash_files"][app["offset"]]
        if image_path != profile.build_dir / app["file"]:
            raise FirmwareToolError(f"app and flash_files disagree in {manifest_path}")
        image = image_path.read_bytes()
    except (OSError, KeyError, TypeError, ValueError) as error:
        raise FirmwareToolError(f"cannot read the application image from {manifest_path}: {error}") from error

    # ESP image header (24), first segment header (8), esp_app_desc_t (256).
    segment_end = 32 + int.from_bytes(image[28:32], "little")
    app_magic = int.from_bytes(image[32:36], "little")
    if not (288 <= segment_end <= len(image) and image[:1] == b"\xe9" and app_magic == 0xABCD5432):
        raise FirmwareToolError(f"{image_path} has no valid ESP-IDF app descriptor")
    # The ESP checksum ends on a 16-byte boundary after the final segment.
    # A signed image may have further padding and a signature after the digest.
    offset = 24
    checksum = 0xEF
    for _ in range(image[1]):
        data_start = offset + 8
        if data_start > len(image):
            raise FirmwareToolError(f"truncated application segment in {image_path}")
        offset = data_start + int.from_bytes(image[offset + 4:data_start], "little")
        if offset > len(image):
            raise FirmwareToolError(f"truncated application segment in {image_path}")
        if not image[23]:
            for byte in memoryview(image)[data_start:offset]:
                checksum ^= byte
    end = (offset + 16) & ~15
    if not image[1] or end > len(image) or image[23] not in (0, 1):
        raise FirmwareToolError(f"invalid application image layout in {image_path}")
    if image[23] and hashlib.sha256(memoryview(image)[:end]).digest() != image[end:end + 32]:
        raise FirmwareToolError(f"application image digest does not match in {image_path}")

    if not image[23] and checksum != image[end - 1]:
        raise FirmwareToolError(f"application image checksum does not match in {image_path}")

    signature = b"MPXBOARD\0"
    if image.startswith(signature, 288):
        identity = image[288 + len(signature):min(segment_end, 352)]
        correct_board = identity.startswith(profile.name.encode("ascii") + b"\0")
    else:
        # Older S31 releases have no custom descriptor. Match their actual read-only
        # USB product and firmware target strings, and the ELF digest written by elf2image.
        rodata = image[288:segment_end]
        matches = [
            board.name for board in load_profiles().values()
            if board.board_config and board.target == profile.target
            and b"\0" + board.name.encode("ascii") + b"\0" in rodata
            and any(product.encode("utf-8") + b"\0" in rodata for product in board.application_usb_products)
        ]
        correct_board = matches == [profile.name]
    if not correct_board:
        raise FirmwareToolError(f"{image_path} does not identify a verified {profile.name} image; rebuild {profile.name}")
    try:
        with (profile.build_dir / "micropixel.elf").open("rb") as elf:
            digest = hashlib.sha256()
            for chunk in iter(lambda: elf.read(1024 * 1024), b""):
                digest.update(chunk)
    except OSError as error:
        raise FirmwareToolError(f"cannot verify the app ELF: {error}") from error
    if digest.digest() != image[176:208]:
        raise FirmwareToolError(f"application and ELF do not match in {profile.build_dir}; rebuild {profile.name}")


def ensure_built_board(profile: Profile) -> None:
    """The image in the build directory is the profile's board, before a port is opened."""
    if profile.board_config is None:
        return
    built = built_board_symbol(profile.build_dir)
    if built is None:
        raise FirmwareToolError(
            f"cannot tell which board the build in {profile.build_dir} is for "
            f"({profile.build_dir / 'config' / 'sdkconfig.h'} has no board); "
            f"build {profile.name} first"
        )
    if built != profile.board_config:
        raise FirmwareToolError(
            f"the build in {profile.build_dir} is for {built.removeprefix('CONFIG_MICROPIXEL_BOARD_').lower()}, "
            f"not for the {profile.name} profile; an image of another board on the same chip "
            "would be flashed without a complaint"
        )

    _verify_app_image(profile)


def _build_output_lock(build_dir: Path) -> Path:
    # A prebuilt image can live outside a read-only checkout. Lock the canonical
    # output path across checkouts, outside the directory that fullclean removes.
    key = hashlib.sha256(os.fsencode(os.path.normcase(str(build_dir.resolve())))).hexdigest()
    configured = os.environ.get("LOCALAPPDATA" if os.name == "nt" else "XDG_CACHE_HOME")
    cache = Path(configured) if configured and os.path.isabs(configured) else (
        Path.home() / "AppData" / "Local" if os.name == "nt" else Path.home() / ".cache"
    )
    return cache / "micropixel" / "build-locks" / key


def _flashed_reference(path: str) -> str:
    return str(Path(path).with_name(f"{Path(path).stem}_flashed.bin"))


def run_esptool_flash(profile: Profile, port: str, baud: int) -> None:
    write_args, flash_files, after, use_stub = _load_flash_manifest(profile)
    command = [
        sys.executable,
        "-m",
        "esptool",
        "--chip",
        profile.target,
        "--port",
        port,
        "--baud",
        str(baud),
        "--before",
        profile.flash_before,
        "--after",
        after,
    ]
    if not use_stub:
        command.append("--no-stub")
    command.extend(("write-flash", *write_args))
    for offset, path in flash_files:
        command.extend((offset, path))

    full_flash = os.environ.get("IDF_FLASH_FULL") == "1"
    if not full_flash:
        references = [_flashed_reference(path) for _, path in flash_files]
        if use_stub and any((profile.build_dir / path).is_file() for path in references):
            command.append("--diff-with")
            command.extend(
                path if (profile.build_dir / path).is_file() else "skip"
                for path in references
            )
            if os.environ.get("IDF_TRUST_FLASH_CONTENT") == "1":
                command.append("--trust-flash-content")
        else:
            command.append("--skip-flashed")

    print("==>", " ".join(command), flush=True)
    completed = subprocess.run(command, cwd=profile.build_dir, check=False)
    if completed.returncode:
        raise FirmwareToolError(
            f"esptool flash failed with exit code {completed.returncode}"
        )
    for _, path in flash_files:
        source = profile.build_dir / path
        if source.is_file():
            shutil.copyfile(source, profile.build_dir / _flashed_reference(path))


def _positive_int(value: str) -> int:
    try:
        parsed = int(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError("must be a positive integer") from error
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be a positive integer")
    return parsed


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Profile-driven ESP-IDF Host build/flash helper",
        epilog=(
            "Examples: firmware.py metalio-claw4 build; "
            "firmware.py metalio-claw4 flash --port /dev/cu.usbmodemXXXX"
        ),
    )
    parser.add_argument("profile", help="profile name, or 'list'")
    parser.add_argument(
        "action",
        nargs="?",
        choices=("build", "flash", "flash-built", "monitor", "fullclean", "port"),
    )
    parser.add_argument("--port", help="serial port; otherwise use the profile env or auto-detect")
    parser.add_argument("--baud", type=_positive_int, help="flash baud rate")
    parser.add_argument(
        "--reset",
        action="store_true",
        help="reset the application when monitor starts (monitor only)",
    )
    parser.add_argument("--build-dir", help="override the profile build directory")
    parser.add_argument("--sdkconfig", help="override the generated sdkconfig path")
    parser.add_argument(
        "--sdkconfig-defaults",
        help="semicolon-separated sdkconfig defaults override",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    try:
        args = _parser().parse_args(argv)
        profiles = load_profiles()
        if args.profile == "list":
            if args.action is not None:
                raise FirmwareToolError("the list command does not accept an action")
            for profile in profiles.values():
                capabilities = ["build"]
                if profile.flash:
                    capabilities.append("flash")
                if profile.monitor:
                    capabilities.append("monitor")
                print(
                    f"{profile.name:16} {profile.target:10} "
                    f"{','.join(capabilities):20} {profile.description}"
                )
            return 0
        if args.action is None:
            raise FirmwareToolError("an action is required")
        if args.reset and args.action != "monitor":
            raise FirmwareToolError("--reset is only valid with the monitor action")
        if args.profile not in profiles:
            available = ", ".join(profiles)
            raise FirmwareToolError(
                f"unknown profile '{args.profile}'; available profiles: {available}"
            )
        profile = with_overrides(profiles[args.profile], args)
        ensure_action_allowed(profile, args.action)

        if args.action == "port":
            print(resolve_port(profile, args.port))
            return 0

        if args.action in ("build", "fullclean", "flash", "flash-built"):
            # Keep the board-verified images stable from validation through writing.
            output_lock = (
                shared_idf_lock(profile, args.action, lock_path=_build_output_lock(profile.build_dir),
                                label="Build directory")
                if profile.board_config is not None
                else nullcontext()
            )
            with output_lock:
                if args.action in ("build", "flash"):
                    profile = apply_remote_control_env(profile)
                validate_profile_files(profile)
                idf_py = locate_idf_py()
                if args.action != "flash-built":
                    action = "fullclean" if args.action == "fullclean" else "build"
                    if action == "build":
                        profile.build_dir.mkdir(parents=True, exist_ok=True)
                    with shared_idf_lock(profile, action):
                        run_idf(idf_command(profile, idf_py, (action,)))
                if args.action in ("flash", "flash-built"):
                    if args.action == "flash-built" and not (profile.build_dir / "micropixel.elf").is_file():
                        raise FirmwareToolError(
                            f"Host ELF missing: {profile.build_dir / 'micropixel.elf'}; build the profile first"
                        )
                    ensure_built_board(profile)
                    port = resolve_flash_port(profile, args.port)
                    baud = resolve_baud(profile, args.baud)
                    run_esptool_flash(profile, port, baud)
            return 0

        validate_profile_files(profile)
        idf_py = locate_idf_py()
        elf = profile.build_dir / "micropixel.elf"
        if not elf.is_file():
            raise FirmwareToolError(f"Host ELF missing: {elf}; build the profile first")
        port = resolve_monitor_port(profile, args.port)
        monitor_environment = os.environ.copy()
        if args.reset:
            monitor_environment.pop("ESP_IDF_MONITOR_NO_RESET", None)
        else:
            monitor_environment["ESP_IDF_MONITOR_NO_RESET"] = "1"
        run_idf(
            idf_command(profile, idf_py, ("-p", port, "monitor")),
            environ=monitor_environment,
        )
        return 0
    except FirmwareToolError as error:
        print(f"firmware.py: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
