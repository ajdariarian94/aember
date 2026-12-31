"""QEMU command lines built by `aember app launch`."""

import tempfile
import unittest
from pathlib import Path
from unittest import mock

from aember.core.context import Context
from aember.steps.launching import launch
from aember.steps.launching.launch import (
    QEMU_PROFILES,
    LaunchStep,
    extra_kernel_args,
    qmp_args,
)


class QemuProfileTest(unittest.TestCase):
    def test_every_profile_has_net_and_the_pci_watchdog(self):
        for arch, profile in QEMU_PROFILES.items():
            with self.subTest(arch=arch):
                cmd = profile.base_cmd("k", "i", "r.img", "aember.shell=1")
                self.assertEqual(cmd[0], profile.binary)
                self.assertIn("i6300esb", cmd)
                self.assertEqual(cmd[cmd.index("i6300esb") - 1], "-device")
                self.assertIn("virtio-net-pci,netdev=net0", cmd)
                append = cmd[cmd.index("-append") + 1]
                self.assertIn(profile.root, append)
                self.assertTrue(append.endswith("aember.shell=1"))
                self.assertIn("file=r.img," + profile.drive, cmd)

    def test_x64_and_aarch64_windows_have_an_absolute_pointer(self):
        for arch in (
            "x64-poky-linux",
            "x64-poky-linux-musl",
            "aarch64-poky-linux",
            "aarch64-poky-linux-musl",
        ):
            with self.subTest(arch=arch):
                cmd = QEMU_PROFILES[arch].base_cmd("k", "i", "r")
                self.assertIn("usb-tablet", cmd)
                self.assertEqual(cmd[cmd.index("usb-tablet") - 1], "-device")
                self.assertIn("qemu-xhci", cmd)

    def test_headless_has_no_display(self):
        from dataclasses import replace

        for arch, profile in QEMU_PROFILES.items():
            with self.subTest(arch=arch):
                cmd = replace(profile, display=()).base_cmd("k", "i", "r")
                self.assertEqual(cmd[-4:], ["-display", "none", "-vga", "none"])


class ForegroundTest(unittest.TestCase):
    def test_window_without_xterm_waits_for_qemu(self):
        with tempfile.TemporaryDirectory() as tmp:
            ctx = Context(architecture="x64-poky-linux", build_type="Release")
            ctx.root = Path(tmp)
            ctx.data["foreground"] = True
            with (
                mock.patch.object(launch.subprocess, "run") as run,
                mock.patch.object(launch.subprocess, "Popen") as popen,
            ):
                LaunchStep().run(ctx)
            popen.assert_not_called()
            cmd = run.call_args.args[0]
            self.assertEqual(cmd[0], "qemu-system-x86_64")
            self.assertEqual(cmd[cmd.index("-display") + 1], "gtk")
            self.assertIn("chardev:char0", cmd)


class ExtraKernelArgsTest(unittest.TestCase):
    def test_debug_shell_and_append(self):
        self.assertEqual(extra_kernel_args(False, ""), "")
        self.assertEqual(extra_kernel_args(True, ""), "aember.shell=1")
        self.assertEqual(
            extra_kernel_args(True, "  aember.watchdog=0   quiet "),
            "aember.shell=1 aember.watchdog=0 quiet",
        )
        self.assertEqual(
            extra_kernel_args(False, "aember.watchdog=30"), "aember.watchdog=30"
        )


class QmpArgsTest(unittest.TestCase):
    def test_no_path_no_socket(self):
        self.assertEqual(qmp_args(None), [])
        self.assertEqual(qmp_args(""), [])

    def test_unix_socket_that_does_not_wait(self):
        self.assertEqual(
            qmp_args("/tmp/q.sock"), ["-qmp", "unix:/tmp/q.sock,server=on,wait=off"]
        )


if __name__ == "__main__":
    unittest.main()
