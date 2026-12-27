"""Raspberry Pi boot configuration written by `aember rpi image`."""

import re
import unittest

from aember.config import rpi


class RpiConfigTest(unittest.TestCase):
    def test_cmdline_is_one_line_with_root_by_label(self):
        self.assertTrue(rpi.CMDLINE_TXT.endswith("\n"))
        self.assertEqual(rpi.CMDLINE_TXT.count("\n"), 1)
        self.assertIn(f"root=LABEL={rpi.ROOT_LABEL}", rpi.CMDLINE_TXT)
        self.assertIn("rootwait", rpi.CMDLINE_TXT)
        # The last console= is /dev/console: the HDMI screen (tty1); the
        # GPIO serial port gets the kernel log too.
        consoles = re.findall(r"console=(\S+)", rpi.CMDLINE_TXT)
        self.assertEqual(consoles[-1], "tty1")
        self.assertTrue(consoles[0].startswith("ttyS1"))

    def test_qemu_raspi_boots_without_the_watchdog(self):
        # QEMU's raspi machines reset the moment the BCM2835 watchdog starts.
        self.assertIn("aember.watchdog=0", rpi.QEMU_PI3_APPEND)
        self.assertNotIn("aember.watchdog", rpi.CMDLINE_TXT)

    def test_config_txt_picks_the_device_tree_per_board(self):
        text = rpi.config_txt()
        self.assertIn("arm_64bit=1", text)
        self.assertIn("enable_uart=1", text)
        self.assertIn("[pi4]\ndevice_tree=bcm2711-rpi-4-b.dtb\n", text)
        self.assertIn("[pi02]\ndevice_tree=bcm2837-rpi-zero-2-w.dtb\n", text)
        self.assertNotIn("dtoverlay", text)

    def test_config_txt_overlays_apply_to_every_board(self):
        text = rpi.config_txt(["aember-max98357a", "aember-ds3231"])
        tail = text.split("[all]\n", 1)[1]
        self.assertEqual(tail, "dtoverlay=aember-max98357a\ndtoverlay=aember-ds3231\n")

    def test_copy_overlays_refuses_unknown_names(self):
        import tempfile
        from pathlib import Path

        from aember.steps.rpi.image import copy_overlays

        with tempfile.TemporaryDirectory() as tmp:
            src, dest = Path(tmp, "src"), Path(tmp, "boot", "overlays")
            src.mkdir()
            (src / "aember-ds3231.dtbo").write_bytes(b"x")
            copy_overlays(src, dest, ["aember-ds3231"])
            self.assertTrue((dest / "aember-ds3231.dtbo").exists())
            with self.assertRaises(FileNotFoundError) as e:
                copy_overlays(src, dest, ["nope"])
            self.assertIn("aember-ds3231", str(e.exception))

    def test_firmware_is_pinned_by_sha256(self):
        self.assertIn("start4.elf", rpi.FIRMWARE_FILES)
        self.assertIn("fixup4.dat", rpi.FIRMWARE_FILES)
        for zero2w in ("bootcode.bin", "start.elf", "fixup.dat"):
            self.assertIn(zero2w, rpi.FIRMWARE_FILES)
        for name, sha in rpi.FIRMWARE_FILES.items():
            self.assertRegex(sha, r"^[0-9a-f]{64}$", name)

    def test_partition_layout(self):
        self.assertEqual(rpi.BOOT_START % 2048, 0)  # 1 MiB aligned
        self.assertGreaterEqual(rpi.BOOT_SECTORS * 512, 128 * 1024 * 1024)


if __name__ == "__main__":
    unittest.main()
