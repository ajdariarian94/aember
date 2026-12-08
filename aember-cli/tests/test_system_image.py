"""A/B system updates, the tools' side: .aember-os images
(aember/utils/system_image.py) and the packer's A/B helpers
(steps/packaging/system.py). The device side is tested in C++
(libraries/utils/slots, services/updated)."""

import json
import struct
import tempfile
import unittest
from pathlib import Path

from aember.steps.packaging import system
from aember.utils import aember_package as pkg
from aember.utils import system_image

SEED = bytes(range(32))


class SystemImageTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.rootfs = self.dir / "slot.img"
        self.rootfs.write_bytes(b"EXT4" + bytes(100_000) + b"END")
        self.keys = {"release": pkg.ed25519.public_key(SEED)}

    def tearDown(self):
        self.tmp.cleanup()

    def test_round_trip(self):
        out = self.dir / system_image.file_name("x64-poky-linux", "1.2.3")
        self.assertEqual(out.name, "aember-os-x64-poky-linux-v1.2.3.aember-os")
        footer = system_image.write(out, "1.2.3", "x64-poky-linux", self.rootfs, SEED)
        self.assertTrue(footer.signed)
        self.assertEqual(system_image.verify(out, self.keys), "release")
        self.assertEqual(
            system_image.read_manifest(out),
            {"format": 1, "version": "1.2.3", "arch": "x64-poky-linux"},
        )
        back = self.dir / "back.img"
        system_image.extract_rootfs(out, back)
        self.assertEqual(back.read_bytes(), self.rootfs.read_bytes())

    def test_reproducible(self):
        a, b = self.dir / "a.aember-os", self.dir / "b.aember-os"
        system_image.write(a, "1", "x64-poky-linux", self.rootfs, SEED)
        system_image.write(b, "1", "x64-poky-linux", self.rootfs, SEED)
        self.assertEqual(a.read_bytes(), b.read_bytes())

    def test_never_a_container_package(self):
        """The same key signs both kinds; the context keeps them apart."""
        image = self.dir / "os.aember-os"
        system_image.write(image, "1", "x64-poky-linux", self.rootfs, SEED)
        with self.assertRaises(pkg.PackageError):
            pkg.verify(image, self.keys)
        config = {"name": "app", "command": ["/app"]}
        package = self.dir / "app.aember"
        pkg.write_package(package, config, "", self.rootfs, SEED)
        with self.assertRaises(pkg.PackageError):
            system_image.verify(package, self.keys)
        with self.assertRaises(pkg.PackageError):
            system_image.read_manifest(package)  # its tar holds config.json

    def test_unsigned_and_tampered(self):
        image = self.dir / "os.aember-os"
        system_image.write(image, "1", "x64-poky-linux", self.rootfs)
        with self.assertRaises(pkg.PackageError):
            system_image.verify(image, self.keys)
        self.assertIsNone(system_image.verify(image, self.keys, allow_unsigned=True))
        signed = self.dir / "signed.aember-os"
        system_image.write(signed, "1", "x64-poky-linux", self.rootfs, SEED)
        data = bytearray(signed.read_bytes())
        data[10] ^= 1
        signed.write_bytes(bytes(data))
        with self.assertRaises(pkg.PackageError):
            system_image.verify(signed, self.keys)


class AbPackTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def overlay(self, services, update=None):
        root = self.dir / "overlay"
        (root / "etc/aember").mkdir(parents=True, exist_ok=True)
        (root / "etc/aember/services.json").write_text(
            json.dumps({"services": [{"name": n} for n in services]})
        )
        if update is not None:
            (root / "etc/aember/update.json").write_text(json.dumps(update))
        return root

    def test_update_config_is_the_opt_in(self):
        self.assertIsNone(system.update_config(self.overlay(["aember-netd"])))
        root = self.overlay(["aember-updated"], {"slot_size_mb": 128})
        self.assertEqual(system.update_config(root), {"slot_size_mb": 128})
        bad = self.overlay(["aember-updated"], {"slot_size_mb": 8})
        with self.assertRaises(RuntimeError):
            system.update_config(bad)

    def test_updated_must_run(self):
        with self.assertRaisesRegex(RuntimeError, "aember-updated"):
            system.check_updated_listed(self.overlay(["aember-netd"], {}))
        system.check_updated_listed(self.overlay(["aember-updated"], {}))

    def test_var_lib_moves_to_the_data_partition(self):
        a, b = self.dir / "a", self.dir / "b"
        (a / "var/lib/aember/app").mkdir(parents=True)
        (a / "var/lib/aember/app/image.squashfs").write_text("old")
        (a / "usr/bin").mkdir(parents=True)
        (b / "var/lib/aember/app").mkdir(parents=True)
        (b / "var/lib/aember/app/image.squashfs").write_text("new")
        (b / "var/lib/dropbear").mkdir(parents=True)
        data = self.dir / "data"
        system.split_var_lib([a, b], data)
        self.assertEqual((data / "aember/app/image.squashfs").read_text(), "new")
        self.assertTrue((data / "dropbear").is_dir())
        for tree in (a, b):
            self.assertEqual(list((tree / "var/lib").iterdir()), [])
        self.assertTrue((a / "usr/bin").is_dir())

    def test_initial_state_is_what_the_device_reads(self):
        state = system.initial_state("1.0")
        self.assertEqual(state["primary"], "a")
        self.assertIsNone(state["trial"])
        self.assertEqual(state["slots"]["a"], {"state": "good", "version": "1.0"})
        self.assertEqual(state["slots"]["b"]["state"], "empty")

    def test_release_json(self):
        system.write_release(self.dir, "0.15.0", "x64-poky-linux")
        self.assertEqual(
            json.loads((self.dir / "etc/aember/release.json").read_text()),
            {"version": "0.15.0", "arch": "x64-poky-linux"},
        )

    def test_is_ab_disk(self):
        def disk(name: str, gpt: bool = True) -> Path:
            path = self.dir / f"{name}.img"
            data = bytearray(4096)
            if gpt:
                data[512:520] = b"EFI PART"
                encoded = name.encode("utf-16-le")
                data[1024 + 56 : 1024 + 56 + len(encoded)] = encoded
            else:
                data[510:512] = b"\x55\xaa"
                struct.pack_into("<I", data, 446 + 8, 2048)
            path.write_bytes(bytes(data))
            return path

        self.assertTrue(system.is_ab_disk(disk("aember-a")))
        self.assertFalse(system.is_ab_disk(disk("EFI system")))  # a USB image
        self.assertFalse(system.is_ab_disk(disk("mbr", gpt=False)))
        self.assertFalse(system.is_ab_disk(self.dir / "missing.img"))


if __name__ == "__main__":
    unittest.main()
