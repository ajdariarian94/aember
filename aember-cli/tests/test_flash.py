"""`aember rpi|usb flash` without --device: the disks it lists, and the
usbipd-win steps only on WSL."""

import tempfile
import unittest
from pathlib import Path

from aember.steps.rpi import flash


def make_disk(
    sys_block: Path,
    name: str,
    size_sectors: int,
    removable: bool,
    model: str,
    usb: bool = False,
) -> None:
    # /sys/block/<name> is a link into the device tree; USB disks sit below
    # a .../usbN/... directory
    bus = "usb1/1-2/host0" if usb else "ata1/host0"
    real = sys_block.parent / "devices" / bus / name
    (real / "device").mkdir(parents=True)
    (real / "size").write_text(f"{size_sectors}\n")
    (real / "removable").write_text("1\n" if removable else "0\n")
    (real / "device" / "model").write_text(model + "\n")
    (sys_block / name).symlink_to(real)


class CandidatesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.sys_block = Path(self.tmp.name) / "block"
        self.sys_block.mkdir()

    def tearDown(self):
        self.tmp.cleanup()

    def test_lists_removable_and_usb_disks_only(self):
        make_disk(self.sys_block, "sda", 2 * 1024**2, False, "Virtual Disk")
        make_disk(self.sys_block, "sdb", 2 * 1024**3, False, "Samsung SSD")
        make_disk(self.sys_block, "sdc", 60 * 1024**2, True, "SD Card Reader", usb=True)
        make_disk(self.sys_block, "sdd", 30 * 1024**2, False, "Fixed USB", usb=True)
        make_disk(self.sys_block, "sde", 0, True, "Empty Reader", usb=True)
        make_disk(self.sys_block, "loop0", 100, True, "loop")
        found = flash.candidates(self.sys_block)
        self.assertEqual([d.path for d in found], ["/dev/sdc", "/dev/sdd"])
        self.assertTrue(found[0].usb and found[0].removable)
        self.assertFalse(found[1].removable)

    def test_message_lists_disks_with_a_device_example(self):
        make_disk(self.sys_block, "sdc", 60 * 1024**2, True, "SD Card Reader", usb=True)
        make_disk(self.sys_block, "sdd", 30 * 1024**2, False, "Fixed USB", usb=True)
        text = flash.no_device_message(
            flash.candidates(self.sys_block), "aember rpi flash", "an SD card", True
        )
        self.assertIn("aember rpi flash -d /dev/sdc", text)
        self.assertIn("SD Card Reader", text)
        self.assertIn("--force", text)  # the non-removable one
        self.assertNotIn("usbipd", text)  # disks found: no attach steps

    def test_no_disk_mentions_usbipd_only_on_wsl(self):
        on_wsl = flash.no_device_message([], "aember rpi flash", "an SD card", True)
        native = flash.no_device_message([], "aember rpi flash", "an SD card", False)
        self.assertIn("usbipd attach --wsl", on_wsl)
        self.assertNotIn("usbipd", native)
        self.assertIn("plug in", native)


class OnWslTest(unittest.TestCase):
    def test_reads_the_kernel_release(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "osrelease"
            p.write_text("6.18.33.2-microsoft-standard-WSL2\n")
            self.assertTrue(flash.on_wsl(p))
            p.write_text("6.8.0-50-generic\n")
            self.assertFalse(flash.on_wsl(p))
            self.assertFalse(flash.on_wsl(Path(tmp) / "missing"))


if __name__ == "__main__":
    unittest.main()
