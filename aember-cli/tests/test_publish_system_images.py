"""`aember publish` takes only system images signed by a key their board
trusts (steps/releasing/publish.py)."""

import tempfile
import unittest
from pathlib import Path

from aember.steps.releasing.publish import PublishRelease
from aember.utils import aember_package as pkg
from aember.utils import ed25519, system_image

SEED = bytes(range(32))
ARCH = "x64-poky-linux"


class PublishSystemImagesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.rel = self.root / "build" / "release"
        (self.rel / ARCH / "Release").mkdir(parents=True)
        keys = self.root / "resources" / ARCH / "rootfs" / "etc" / "aember" / "keys"
        keys.mkdir(parents=True)
        (keys / "release.pub").write_text(pkg.public_key_text(ed25519.public_key(SEED)))
        self.rootfs = self.root / "slot.img"
        self.rootfs.write_bytes(b"EXT4")

    def tearDown(self):
        self.tmp.cleanup()

    def image(self, seed):
        out = self.rel / ARCH / "Release" / system_image.file_name(ARCH, "1.0")
        system_image.write(out, "1.0", ARCH, self.rootfs, seed)
        return out

    def test_signed_by_the_board_key(self):
        image = self.image(SEED)
        self.assertEqual(
            PublishRelease._system_images(self.root, self.rel, "1.0"), [image]
        )

    def test_unsigned_or_unknown_key_is_refused(self):
        for seed in (None, bytes(32)):
            self.image(seed)
            with self.assertRaisesRegex(RuntimeError, "AEMBER_PACKAGE_KEY"):
                PublishRelease._system_images(self.root, self.rel, "1.0")

    def test_none_is_fine(self):
        self.assertEqual(PublishRelease._system_images(self.root, self.rel, "1.0"), [])


if __name__ == "__main__":
    unittest.main()
