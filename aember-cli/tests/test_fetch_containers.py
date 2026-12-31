"""Containers named by GitHub repository and version in containers.json."""

import json
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

from aember.steps.packaging import fetch_containers as fc
from aember.steps.packaging.overlay import stage_overlay
from aember.utils import aember_package as pkg
from aember.utils import ed25519
from aember.utils.containers import missing_images, package_path

ARCH = "x64-poky-linux"
SEED = bytes(range(32))
ENTRY = {"name": "app", "repo": "me/app-repo", "version": "1.2.3"}
URL = f"https://github.com/me/app-repo/releases/download/v1.2.3/app-{ARCH}.aember"


class FetchContainersTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.overlay = self.root / "overlay"
        self.cache = self.root / "cache"
        keys = self.overlay / "etc/aember/keys"
        keys.mkdir(parents=True)
        (keys / "board.pub").write_text(pkg.public_key_text(ed25519.public_key(SEED)))
        self.image = self.root / "image.squashfs"
        self.image.write_bytes(b"hsqs-image")
        self.urls = []

    def list(self, *entries):
        # allow_unsigned on purpose: it must not count for downloads.
        (self.overlay / "etc/aember/containers.json").write_text(
            json.dumps({"allow_unsigned": True, "containers": list(entries)})
        )

    def package(self, seed, name="app"):
        out = self.root / f"{name}.aember"
        pkg.write_package(
            out, {"name": name, "command": ["/app"]}, "# conf\n", self.image, seed
        )
        return out

    def fetch(self, served):
        def urlopen(url, timeout):
            self.urls.append(url)
            if served is None:
                raise urllib.error.URLError("no such release")
            return served.open("rb")

        with mock.patch.object(fc.urllib.request, "urlopen", urlopen):
            return fc.fetch_containers(self.overlay, ARCH, self.cache)

    def test_a_signed_release_is_packed_and_downloaded_once(self):
        self.list(ENTRY)
        served = self.package(SEED)
        self.assertEqual(self.fetch(served), ["app"])
        self.assertEqual(self.fetch(served), ["app"])
        self.assertEqual(self.urls, [URL])
        staged = stage_overlay(self.overlay, self.root / "staged")
        installed = json.loads((staged / "var/lib/aember/app/package.json").read_text())
        self.assertEqual(installed["signed_by"], "board")

    def test_unsigned_or_foreign_packages_are_refused_and_not_kept(self):
        self.list(ENTRY)
        for seed, why in ((None, "not signed"), (bytes(32), "unknown key")):
            with self.subTest(seed=seed):
                served = self.package(seed)
                with self.assertRaisesRegex(pkg.PackageError, why):
                    self.fetch(served)
                self.assertFalse(package_path(self.overlay, "app").exists())
                self.assertEqual(list(self.cache.rglob("*.aember")), [])

    def test_a_damaged_download_is_refused(self):
        self.list(ENTRY)
        served = self.package(SEED)
        data = bytearray(served.read_bytes())
        data[10] ^= 1
        served.write_bytes(data)
        with self.assertRaisesRegex(pkg.PackageError, "damaged"):
            self.fetch(served)

    def test_another_containers_package_is_refused(self):
        self.list(ENTRY)
        self.fetch(self.package(SEED, name="other"))
        with self.assertRaisesRegex(pkg.PackageError, "is not 'app'"):
            stage_overlay(self.overlay, self.root / "staged")

    def test_a_failed_download_names_the_url(self):
        self.list(ENTRY)
        with self.assertRaisesRegex(RuntimeError, "releases/download/v1.2.3"):
            self.fetch(None)

    def test_local_packages_are_left_alone(self):
        self.list({"name": "local"})
        self.assertEqual(self.fetch(None), [])
        self.assertEqual(missing_images(self.overlay)[0].name, "local.aember")

    def test_check_resources_does_not_look_for_fetched_ones(self):
        self.list(ENTRY)
        self.assertEqual(missing_images(self.overlay), [])

    def test_only_exact_versions_and_plain_names(self):
        for change in (
            {"version": "latest"},
            {"version": None},
            {"version": "1.2.3/../../x"},
            {"repo": "app"},
            {"repo": "../x/y"},
            {"name": "../app"},
        ):
            with self.subTest(change=change):
                self.list({**ENTRY, **change})
                with self.assertRaises(ValueError):
                    fc.fetched_entries(self.overlay)
        self.list({"name": "app", "version": "1.2.3"})
        with self.assertRaises(ValueError):
            fc.fetched_entries(self.overlay)


if __name__ == "__main__":
    unittest.main()
