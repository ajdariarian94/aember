"""`aember app pack` copies the kernel; aarch64's goes out gzip-compressed."""

import gzip
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from aember.core.context import Context
from aember.steps.packaging import pack
from aember.steps.packaging.pack import PackStep


class PackKernelTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.kernels = self.root / "kernels"
        self.kernels.mkdir()
        self.image = b"ARM64 Image " * 50_000
        for name in ("Image", "bzImage"):
            (self.kernels / name).write_bytes(self.image)
        self.out = self.root / "out"
        self.out.mkdir()

    def tearDown(self):
        self._tmp.cleanup()

    def _copy(self, arch):
        ctx = Context(architecture=arch, build_type="Release", root=self.root)
        with mock.patch.object(pack, "kernel_dir", return_value=self.kernels):
            return PackStep().copy_kernel(ctx, self.out)

    def test_aarch64_kernel_is_gzip_and_reproducible(self):
        for arch in ("aarch64-poky-linux", "aarch64-poky-linux-musl"):
            k = self._copy(arch)
            data = k.read_bytes()
            self.assertEqual(data[:2], b"\x1f\x8b")
            self.assertEqual(gzip.decompress(data), self.image)
            self.assertLess(len(data), len(self.image) // 10)
            # No file name, mtime 0: the same Image packs to the same bytes.
            self.assertEqual(data[4:8], b"\0\0\0\0")
            self.assertEqual(self._copy(arch).read_bytes(), data)

    def test_other_kernels_are_copied_as_they_are(self):
        self.assertEqual(self._copy("x64-poky-linux").read_bytes(), self.image)
