#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Encode the SDK partition.h format for a single firmware slot."""
import struct
import sys
import tomllib
import zlib
from pathlib import Path


SECTOR_SIZE = 4096


def create(config, firmware_size, flash_bytes):
    table_config = config["pt_table"]
    parts = config["pt_entry"]
    if len(parts) > 16:
        raise ValueError("SDK partition entry limit exceeded")

    ranges = []
    for bank in ("address0", "address1"):
        start = table_config[bank]
        ranges.append((start, start + SECTOR_SIZE, "partition table"))

    entries = []
    for part in parts:
        name = part["name"]
        if len(name.encode("ascii")) > 8:
            raise ValueError(f"Partition name too long: {name}")
        address = part["address0"]
        size = part["size0"]
        backup_address = part.get("address1", 0)
        backup_size = part.get("size1", 0)
        if size <= 0 or backup_size < 0:
            raise ValueError(f"Invalid partition size: {name}")
        ranges.append((address, address + size, name))
        if backup_size:
            ranges.append((backup_address, backup_address + backup_size, name))

        length = firmware_size if name == "FW" else part.get("len", 0)
        if not 0 <= length <= size:
            raise ValueError(f"Image exceeds partition: {name}")
        entries.append(struct.pack(
            "<BBB9sIIIIII", part["type"], part.get("device", 0), 0, name.encode("ascii"),
            address, backup_address, size, backup_size, length, 0,
        ))

    ranges.sort()
    for start, end, name in ranges:
        if start < 0 or end > flash_bytes or start % SECTOR_SIZE or end % SECTOR_SIZE:
            raise ValueError(f"Invalid Flash range: {name}")
    for first, second in zip(ranges, ranges[1:]):
        if first[1] > second[0]:
            raise ValueError(f"Overlapping Flash ranges: {first} and {second}")

    header = struct.pack("<IHHI", 0x54504642, table_config.get("version", 2), len(entries), 0)
    body = b"".join(entries)
    table = header + struct.pack("<I", zlib.crc32(header)) + body + struct.pack("<I", zlib.crc32(body))
    if len(table) > SECTOR_SIZE:
        raise ValueError("Partition table exceeds one sector")
    return table.ljust(SECTOR_SIZE, b"\xff") * 2


if __name__ == "__main__":
    config_path, mib, firmware, output = sys.argv[1:]
    with Path(config_path).open("rb") as stream:
        config = tomllib.load(stream)
    Path(output).write_bytes(create(config, Path(firmware).stat().st_size, int(mib) * 1024 * 1024))
    print(f"Validated {mib} MiB layout; wrote both SDK partition-table banks.")
