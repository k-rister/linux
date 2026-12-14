#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

"""Collect AC701 endpoint facts from a PCI sysfs tree."""

import argparse
import json
import os
import sys
from pathlib import Path


IORESOURCE_MEM = 0x00000200
IORESOURCE_PREFETCH = 0x00002000
EXCLUDED_CLASS_MAJORS = {1, 2, 3, 6, 12}


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8").strip()


def read_hex(path: Path) -> int:
    return int(read_text(path), 16)


def read_optional_int(path: Path, default: int = 0) -> int:
    try:
        return int(read_text(path), 0)
    except FileNotFoundError:
        return default


def read_optional_text(path: Path, default: str = "none") -> str:
    try:
        return read_text(path)
    except FileNotFoundError:
        return default


def read_link_name(path: Path, default: str = "none") -> str:
    try:
        return os.readlink(path).rsplit("/", 1)[-1]
    except OSError:
        return default


def parse_resource_file(path: Path):
    entries = []
    with path.open("r", encoding="utf-8") as stream:
        for index, line in enumerate(stream):
            fields = line.split()
            if len(fields) != 3:
                continue
            start = int(fields[0], 16)
            end = int(fields[1], 16)
            flags = int(fields[2], 16)
            size = end - start + 1 if end >= start else 0
            entries.append(
                {
                    "index": index,
                    "start": start,
                    "end": end,
                    "size": size,
                    "flags": flags,
                    "memory": bool(flags & IORESOURCE_MEM),
                    "prefetchable": bool(flags & IORESOURCE_PREFETCH),
                }
            )
    return entries


def select_bar0(entries, min_bar_bytes: int):
    for entry in entries:
        if not entry["memory"] or entry["size"] < min_bar_bytes:
            continue
        if entry["start"] % 4096 or entry["size"] % 4096:
            continue
        return entry
    return None


def collect_inventory(args):
    sysfs_root = Path(args.sysfs_root)
    devfs_root = Path(args.devfs_root)
    device = sysfs_root / "bus" / "pci" / "devices" / args.pci
    if not device.is_dir():
        raise FileNotFoundError(f"PCI device is unavailable: {args.pci}")

    vendor_id = f"{read_hex(device / 'vendor'):04x}"
    device_id = f"{read_hex(device / 'device'):04x}"
    subsystem_vendor_id = f"{read_hex(device / 'subsystem_vendor'):04x}"
    subsystem_device_id = f"{read_hex(device / 'subsystem_device'):04x}"
    class_code = f"{read_hex(device / 'class'):06x}"
    class_major = int(class_code[:2], 16)

    resource_entries = parse_resource_file(device / "resource")
    bar0 = select_bar0(resource_entries, args.min_bar_bytes)
    iommu_group = read_link_name(device / "iommu_group")
    group_devices = sysfs_root / "kernel" / "iommu_groups" / iommu_group / "devices"
    group_device_count = len(list(group_devices.iterdir())) if group_devices.is_dir() else 0
    driver = read_link_name(device / "driver")
    reset_method = read_optional_text(device / "reset_method")
    sriov_totalvfs = read_optional_int(device / "sriov_totalvfs")
    vfio_group_cdev = devfs_root / "vfio" / iommu_group

    current_link_speed = read_optional_text(device / "current_link_speed", "unknown")
    current_link_width = read_optional_text(device / "current_link_width", "unknown")
    max_link_speed = read_optional_text(device / "max_link_speed", "unknown")
    max_link_width = read_optional_text(device / "max_link_width", "unknown")

    validation = {
        "class_allowed": class_major not in EXCLUDED_CLASS_MAJORS,
        "single_iommu_group": group_device_count == 1,
        "driver_is_vfio_pci": driver == "vfio-pci",
        "vfio_group_cdev_available": vfio_group_cdev.is_char_device(),
        "no_sriov": sriov_totalvfs == 0,
        "has_page_aligned_memory_bar": bar0 is not None,
        "has_bounded_reset_method": reset_method not in {"", "none", "na", "NA"},
    }

    return {
        "pci_address": args.pci,
        "vendor_id": vendor_id,
        "device_id": device_id,
        "subsystem_vendor_id": subsystem_vendor_id,
        "subsystem_device_id": subsystem_device_id,
        "class_code": class_code,
        "bar0": {
            "index": bar0["index"] if bar0 else None,
            "start": bar0["start"] if bar0 else None,
            "size_bytes": bar0["size"] if bar0 else 0,
            "flags": bar0["flags"] if bar0 else 0,
            "prefetchable": bar0["prefetchable"] if bar0 else False,
        },
        "iommu_group": iommu_group,
        "iommu_group_device_count": group_device_count,
        "driver": driver,
        "reset_method": reset_method,
        "sriov_totalvfs": sriov_totalvfs,
        "current_link_speed": current_link_speed,
        "current_link_width": current_link_width,
        "max_link_speed": max_link_speed,
        "max_link_width": max_link_width,
        "vfio_group_cdev": str(vfio_group_cdev),
        "validation": validation,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pci", help="PCI address, for example 0000:2e:00.0")
    parser.add_argument("--sysfs-root", default="/sys")
    parser.add_argument("--devfs-root", default="/dev")
    parser.add_argument("--min-bar-bytes", type=int, default=4096)
    parser.add_argument("--strict", action="store_true")
    args = parser.parse_args()

    try:
        inventory = collect_inventory(args)
    except (OSError, ValueError) as error:
        print(f"ac701_inventory: {error}", file=sys.stderr)
        return 1

    print(json.dumps(inventory, indent=2, sort_keys=True))
    if args.strict and not all(inventory["validation"].values()):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
