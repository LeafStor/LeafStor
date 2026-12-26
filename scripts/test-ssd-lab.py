#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Unprivileged refusal and preparation checks; never opens a block device."""
import importlib.util
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location("ssd_lab", Path(__file__).with_name("ssd-lab.py"))
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)


class Safeguards(unittest.TestCase):
    def test_identity_geometry_and_capacity_refusals(self):
        good = dict(serial="synthetic", wwid="synthetic-wwid", bytes=4 << 30,
                    diskseq=7, ro=0, logical=4096, physical=4096)
        lab.expected_device(good, "synthetic", "synthetic-wwid", 4 << 30)
        for field, bad in [("serial", "other"), ("wwid", "other"), ("bytes", 3 << 30),
                           ("diskseq", 0), ("ro", 1), ("logical", 8192), ("physical", 8192)]:
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                lab.expected_device(good | {field: bad}, "synthetic", "synthetic-wwid", 4 << 30)

    def test_missing_destroy_stops_before_any_device_lookup(self):
        with patch.object(lab, "Device", side_effect=AssertionError("must not inspect/open")):
            with self.assertRaisesRegex(RuntimeError, "--destroy"):
                lab.hardware(SimpleNamespace(destroy=False))

    def test_preparation_is_bounded_and_reserve_is_distinct(self):
        size = 16 << 20
        with tempfile.TemporaryFile() as f:
            f.truncate(size + 4096)
            os.pwrite(f.fileno(), b"\x5a" * 4096, size)
            lab.reset_raw(f, size)
            self.assertEqual(os.pread(f.fileno(), lab.RESERVE, 0), b"\xa5" * lab.RESERVE)
            self.assertEqual(os.pread(f.fileno(), size - lab.RESERVE, lab.RESERVE), bytes(size - lab.RESERVE))
            self.assertEqual(os.pread(f.fileno(), 4096, size), b"\x5a" * 4096)

    def test_failed_unmount_does_not_traverse_mount(self):
        with patch.object(lab.os.path, "ismount", return_value=True):
            with lab.mount_workspace() as temp:
                (temp / "keep").write_text("synthetic")
        self.assertTrue((temp / "keep").exists())
        (temp / "keep").unlink()
        temp.rmdir()

    def test_resume_rejects_any_changed_device_field(self):
        previous = dict(serial="synthetic", wwid="synthetic-wwid", bytes=4 << 30,
                        diskseq=7, dev="259:0", name="nvme1n1")
        lab.resume_identity(previous, dict(previous))
        for field in previous:
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                lab.resume_identity(previous, previous | {field: "changed"})

    def test_resume_requires_exact_single_partition_layout(self):
        part = dict(name="nvme1n1p1", parent="nvme1n1", start_bytes=1 << 20,
                    bytes=lab.SIZE, dev=os.makedev(259, 6))
        self.assertEqual(lab.expected_partition("nvme1n1", [part]), part["dev"])
        for layout in [[], [part, part]]:
            with self.assertRaises(RuntimeError):
                lab.expected_partition("nvme1n1", layout)
        for field, value in [("name", "nvme1n1p2"), ("parent", "nvme2n1"),
                             ("start_bytes", 2048), ("bytes", lab.SIZE * 2)]:
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                lab.expected_partition("nvme1n1", [part | {field: value}])

    def test_wait_rechecks_identity_and_ownership_after_user_exits(self):
        device = object.__new__(lab.Device)
        device.path = Path("/dev/nvme1n1")
        device.unchanged = Mock()
        with patch.object(lab, "unused", side_effect=[lab.DeviceInUse("synthetic probe"), None]) as check:
            with patch.object(lab.time, "sleep") as sleep:
                device.wait_unused(own_fds=(9,))
        self.assertEqual(device.unchanged.call_count, 2)
        self.assertEqual(check.call_count, 2)
        check.assert_called_with("nvme1n1", allow_partitions=True, own_fds=(9,))
        sleep.assert_called_once_with(0.2)

    def test_persistent_user_and_nontransient_errors_stop(self):
        device = object.__new__(lab.Device)
        device.path = Path("/dev/nvme1n1")
        device.unchanged = Mock()
        with patch.object(lab, "unused", side_effect=lab.DeviceInUse("synthetic persistent user")):
            with patch.object(lab.time, "monotonic", side_effect=[0, 21]):
                with self.assertRaisesRegex(lab.DeviceInUse, "still in use"):
                    device.wait_unused()
        with patch.object(lab, "unused", side_effect=RuntimeError("mounted")):
            with patch.object(lab.time, "sleep") as sleep:
                with self.assertRaisesRegex(RuntimeError, "mounted"):
                    device.wait_unused()
                sleep.assert_not_called()
        device.unchanged.side_effect = RuntimeError("device instance changed")
        with patch.object(lab, "unused") as check:
            with self.assertRaisesRegex(RuntimeError, "instance changed"):
                device.wait_unused()
            check.assert_not_called()


if __name__ == "__main__":
    unittest.main()
