#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Unprivileged refusal and preparation checks; never opens a block device."""
from contextlib import nullcontext
import errno
import importlib.util
import os
from pathlib import Path
import stat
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

    def assert_fresh_partition_refused(self, during_scan):
        device = object.__new__(lab.Device)
        info = SimpleNamespace(st_mode=stat.S_IFBLK, st_rdev=os.makedev(259, 0))
        device.path = SimpleNamespace(name="nvme1n1", lstat=lambda: info)
        device.part = Path("/synthetic/nvme1n1p1")
        device.initial = dict(diskseq=7, bytes=4 << 30, logical=4096)
        device.unchanged = Mock()
        device.partition_layout = Mock(return_value=[dict(name="nvme1n1p1")])
        scans = []

        def scan(name, allow_partitions, own_fds):
            # Simulate a partition appearing during the claim or after the scan.
            scans.append((allow_partitions, own_fds))
            if during_scan and own_fds and not allow_partitions:
                raise RuntimeError("initial device has partitions")

        with (patch.object(lab, "unused", side_effect=scan),
              patch.object(lab, "read", return_value="259:0"),
              patch.object(lab.tempfile, "TemporaryDirectory", return_value=nullcontext("/synthetic")),
              patch.object(lab.os, "mknod"), patch.object(lab.os, "close") as close,
              patch.object(lab.os, "open", side_effect=[42, OSError(errno.EBUSY, "busy")]),
              patch.object(lab.os, "fstat", return_value=info),
              patch.object(lab, "ioctl_u64", side_effect=[7, 4 << 30]),
              patch.object(lab.os, "fdopen", return_value=nullcontext(Mock())),
              patch.object(lab.subprocess, "run", side_effect=AssertionError("reached sfdisk")) as run):
            with self.assertRaisesRegex(RuntimeError, "partitions"):
                device.partition()
            run.assert_not_called()
            close.assert_called_once_with(42)
        self.assertEqual(scans[0], (False, ()))
        self.assertEqual(scans[-1], (False, (42,)))
        if not during_scan:
            device.partition_layout.assert_called_once_with()

    def test_new_partition_under_claim_stops_before_sfdisk(self):
        self.assert_fresh_partition_refused(during_scan=True)

    def test_new_partition_after_scan_stops_before_sfdisk(self):
        self.assert_fresh_partition_refused(during_scan=False)

    def test_claim_rechecks_adopted_partition_before_handoff(self):
        device = object.__new__(lab.Device)
        device.path = Path("/synthetic/nvme1n1")
        device.part = Path("/synthetic/nvme1n1p1")
        device.initial = dict(diskseq=7)
        device.partdev = os.makedev(259, 6)
        device.unchanged = Mock()
        device.wait_unused = Mock()
        part = dict(name=device.part.name, parent=device.path.name, start_bytes=1 << 20,
                    bytes=lab.SIZE, dev=device.partdev)
        info = SimpleNamespace(st_mode=stat.S_IFBLK, st_rdev=device.partdev)
        device.partition_layout = Mock(side_effect=[[part], [part | {"dev": os.makedev(259, 7)}]])
        with (patch.object(lab.os, "open", side_effect=OSError(errno.EBUSY, "busy")),
              patch.object(lab.os, "fstat", return_value=info),
              patch.object(lab, "ioctl_u64", side_effect=[7, lab.SIZE] * 2),
              patch.object(lab.os, "fdopen", return_value=nullcontext("claimed")) as handoff):
            self.assertEqual(list(device._claimed(42, device.part, device.partdev, lab.SIZE)), ["claimed"])
            device.wait_unused.assert_called_once_with(own_fds=(42,), allow_partitions=True)
            with self.assertRaisesRegex(RuntimeError, "partition layout or identity changed"):
                list(device._claimed(42, device.part, device.partdev, lab.SIZE))
            handoff.assert_called_once()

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
