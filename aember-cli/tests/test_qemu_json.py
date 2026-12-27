"""`aember app pack` writes qemu.json: how other tools boot the package."""

import json
import tempfile
import unittest
from pathlib import Path

from aember.steps.packaging.pack import write_qemu_json


class QemuJsonTest(unittest.TestCase):
    def test_commands_use_placeholders_not_this_machines_paths(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp) / "pkg"
            pkg.mkdir()
            (pkg / "aember-rootfs.img").write_bytes(b"\0" * 4096)  # no A/B GPT
            for arch, binary in (
                ("x64-poky-linux", "qemu-system-x86_64"),
                ("aarch64-poky-linux", "qemu-system-aarch64"),
            ):
                data = json.loads(write_qemu_json(arch, pkg).read_text())
                self.assertEqual(data["format"], 1)
                for mode in ("window", "headless"):
                    cmd = data[mode]
                    self.assertEqual(cmd[0], binary)
                    self.assertFalse([a for a in cmd if tmp in a], cmd)
                    joined = " ".join(cmd)
                    for ph in ("{kernel}", "{initrd}", "{rootfs}"):
                        self.assertIn(ph, joined)
                self.assertIn("-display none", " ".join(data["headless"]))
                self.assertIn("{name}", data["container_running"])

    def test_unknown_architecture_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertIsNone(write_qemu_json("sparc-linux", Path(tmp)))
