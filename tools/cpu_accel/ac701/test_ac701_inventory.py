#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

import json
import os
import tempfile
import unittest

from ac701_inventory import collect_inventory


class AC701InventoryTests(unittest.TestCase):
    def make_fixture(self):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        sysfs = os.path.join(root.name, "sys")
        devfs = os.path.join(root.name, "dev")
        device = os.path.join(sysfs, "bus", "pci", "devices", "0000:2e:00.0")
        group_devices = os.path.join(sysfs, "kernel", "iommu_groups", "42", "devices")
        os.makedirs(device)
        os.makedirs(group_devices)
        os.makedirs(os.path.join(devfs, "vfio"))
        with open(os.path.join(device, "vendor"), "w") as stream:
            stream.write("0x10ee\n")
        with open(os.path.join(device, "device"), "w") as stream:
            stream.write("0x0007\n")
        with open(os.path.join(device, "subsystem_vendor"), "w") as stream:
            stream.write("0x1022\n")
        with open(os.path.join(device, "subsystem_device"), "w") as stream:
            stream.write("0x0005\n")
        with open(os.path.join(device, "class"), "w") as stream:
            stream.write("0xff0000\n")
        with open(os.path.join(device, "resource"), "w") as stream:
            stream.write(
                "0x0000000010000000 0x0000000010000fff 0x0000000000040200\n"
                "0x0000000000000000 0x0000000000000000 0x0000000000000000\n"
                "0x0000000000000000 0x0000000000000000 0x0000000000000000\n"
                "0x0000000000000000 0x0000000000000000 0x0000000000000000\n"
                "0x0000000000000000 0x0000000000000000 0x0000000000000000\n"
                "0x0000000000000000 0x0000000000000000 0x0000000000000000\n"
            )
        with open(os.path.join(device, "reset_method"), "w") as stream:
            stream.write("flr\n")
        with open(os.path.join(device, "current_link_speed"), "w") as stream:
            stream.write("5.0 GT/s\n")
        with open(os.path.join(device, "current_link_width"), "w") as stream:
            stream.write("x4\n")
        with open(os.path.join(device, "max_link_speed"), "w") as stream:
            stream.write("5.0 GT/s\n")
        with open(os.path.join(device, "max_link_width"), "w") as stream:
            stream.write("x4\n")
        os.symlink(
            os.path.join(sysfs, "kernel", "iommu_groups", "42"),
            os.path.join(device, "iommu_group"),
        )
        os.symlink(
            device,
            os.path.join(group_devices, "0000:2e:00.0"),
        )
        os.symlink(
            os.path.join(sysfs, "bus", "pci", "drivers", "vfio-pci"),
            os.path.join(device, "driver"),
        )
        vfio_cdev = os.path.join(devfs, "vfio", "42")
        os.symlink("/dev/null", vfio_cdev)
        return sysfs, devfs

    def test_collect_inventory(self):
        sysfs, devfs = self.make_fixture()
        args = type("Args", (), {})()
        args.pci = "0000:2e:00.0"
        args.sysfs_root = sysfs
        args.devfs_root = devfs
        args.min_bar_bytes = 4096
        inventory = collect_inventory(args)
        self.assertEqual(inventory["vendor_id"], "10ee")
        self.assertEqual(inventory["device_id"], "0007")
        self.assertEqual(inventory["subsystem_vendor_id"], "1022")
        self.assertEqual(inventory["subsystem_device_id"], "0005")
        self.assertEqual(inventory["class_code"], "ff0000")
        self.assertEqual(inventory["bar0"]["size_bytes"], 4096)
        self.assertFalse(inventory["bar0"]["prefetchable"])
        self.assertEqual(inventory["iommu_group"], "42")
        self.assertEqual(inventory["iommu_group_device_count"], 1)
        self.assertEqual(inventory["driver"], "vfio-pci")
        self.assertEqual(inventory["reset_method"], "flr")
        self.assertEqual(inventory["sriov_totalvfs"], 0)
        self.assertTrue(all(inventory["validation"].values()))

    def test_invalid_bar_fails_validation(self):
        sysfs, devfs = self.make_fixture()
        resource = os.path.join(sysfs, "bus", "pci", "devices", "0000:2e:00.0", "resource")
        with open(resource, "w") as stream:
            stream.write(
                "0x0000000010000000 0x0000000010000000 0x0000000000040200\n"
            )
        args = type("Args", (), {})()
        args.pci = "0000:2e:00.0"
        args.sysfs_root = sysfs
        args.devfs_root = devfs
        args.min_bar_bytes = 4096
        inventory = collect_inventory(args)
        self.assertFalse(inventory["validation"]["has_page_aligned_memory_bar"])


if __name__ == "__main__":
    unittest.main()
