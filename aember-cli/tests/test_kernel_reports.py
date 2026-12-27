"""Kernel bug reports in system-test consoles; AEMBER_KERNEL."""

from __future__ import annotations

import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from aember.config import resources
from aember.steps.testing.system.step import kernel_reports, scenario_reports

CONSOLE = """\
[    0.000000] Linux version 6.16.0
[    1.234567] aember: Aember Init run loop started
[    2.000000] BUG: KASAN: slab-use-after-free in foo+0x10/0x20
[    2.100000] WARNING: possible circular locking dependency detected
[    2.200000] list_add corruption. prev->next should be next
[    2.300000] kmemleak: 3 new suspected memory leaks (see /sys/kernel/debug/kmemleak)
[    3.000000] Container 'aember-stats': running
"""


class KernelReportsTest(unittest.TestCase):
    def test_reports_are_found_and_the_rest_is_not(self):
        found = kernel_reports(CONSOLE)
        self.assertEqual(len(found), 4)
        self.assertTrue(found[0].endswith("slab-use-after-free in foo+0x10/0x20"))
        self.assertEqual(kernel_reports("all good\nBUGS fixed: none\n"), [])

    def test_every_console_of_a_scenario(self):
        with tempfile.TemporaryDirectory() as t:
            d = Path(t)
            (d / "reboot.log").write_text("fine\n")
            (d / "reboot-2.log").write_text("BUG: sleeping function called\n")
            (d / "reboot-timeline.log").write_text("BUG: not this scenario's\n")
            (d / "boot.log").write_text("BUG: another scenario\n")
            self.assertEqual(
                scenario_reports(d, "reboot"),
                ["reboot-2.log: BUG: sleeping function called"],
            )
            self.assertEqual(scenario_reports(d, "missing"), [])


class DebugKernelArgsTest(unittest.TestCase):
    def test_loglevel_only_with_a_debug_kernel(self):
        from aember.steps.testing.system.scenarios import debug_kernel_args

        with mock.patch.dict(os.environ, {resources.KERNEL_ENV: "kernel-debug"}):
            self.assertEqual(debug_kernel_args(), "loglevel=5")
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop(resources.KERNEL_ENV, None)
            self.assertEqual(debug_kernel_args(), "")


class KernelVariantTest(unittest.TestCase):
    def test_default_and_variant(self):
        root = Path("/r")
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop(resources.KERNEL_ENV, None)
            self.assertEqual(
                resources.kernel_dir(root, "x64-poky-linux"),
                root / "build/aember-resources/x64-poky-linux/kernel",
            )
        with mock.patch.dict(os.environ, {resources.KERNEL_ENV: "kernel-debug"}):
            self.assertEqual(
                resources.kernel_dir(root, "x64-poky-linux"),
                root / "build/aember-resources/x64-poky-linux/kernel-debug",
            )
        for bad in ("../etc", "busybox", "kernel-../x"):
            with mock.patch.dict(os.environ, {resources.KERNEL_ENV: bad}):
                with self.assertRaises(ValueError):
                    resources.kernel_dir(root, "x64-poky-linux")


if __name__ == "__main__":
    unittest.main()
