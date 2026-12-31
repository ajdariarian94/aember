"""`aember app pack --services` and `--no-containers`: what the image lists."""

import json
import tempfile
import unittest
from pathlib import Path

from aember.steps.packaging.overlay import stage_overlay
from aember.steps.packaging.pack import stage_board
from aember.steps.packaging.selection import apply_selection, parse_services

ARCH = "x64-poky-linux"
OWN = ("aember-netd", "aember-containerd", "aember-updated")


class SelectionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for name in OWN:
            self.write(self.root / "services" / name / "config.json", {"name": name})
        self.source = self.root / "resources" / ARCH / "rootfs"
        etc = self.source / "etc/aember"
        self.write(
            etc / "services.json",
            {
                "services": [
                    {"name": "aember-netd"},
                    {"name": "aember-containerd", "dependencies": ["aember-netd"]},
                    {"name": "aember-updated"},
                ]
            },
        )
        self.write(
            etc / "containers.json",
            {
                "bridges": [{"name": "lxcbr0"}],
                "containers": [{"name": "aember-stats"}],
            },
        )
        self.write(etc / "update.json", {"slot_size_mb": 256})

    def write(self, path, data):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(data))

    def select(self, services=None, containers=True):
        self.out = stage_board(self.root, ARCH, None, self.root / "out")
        apply_selection(self.out, self.root, services, containers)

    def read(self, name, tree=None):
        return json.loads(((tree or self.out) / "etc/aember" / name).read_text())

    def test_no_containers_needs_no_package_and_keeps_the_bridges(self):
        # aember-stats' package doesn't exist: staging would fail with it.
        self.select(containers=False)
        self.assertEqual(self.read("containers.json")["containers"], [])
        self.assertEqual(self.read("containers.json")["bridges"], [{"name": "lxcbr0"}])
        self.assertEqual(len(self.read("services.json")["services"]), 3)
        staged = stage_overlay(self.out, self.root / "staged")
        self.assertTrue((staged / "var/lib/aember/packages").is_dir())

    def test_resources_stay_as_they_are(self):
        before = {p: p.read_bytes() for p in self.source.rglob("*.json")}
        self.select(["aember-netd"], containers=False)
        self.assertEqual(
            before, {p: p.read_bytes() for p in self.source.rglob("*.json")}
        )

    def test_selected_services_keep_their_dependencies(self):
        self.select(["aember-netd", "aember-containerd", "aember-updated"])
        self.assertEqual(
            self.read("services.json"), self.read("services.json", self.source)
        )
        self.assertTrue((self.out / "etc/aember/update.json").exists())

    def test_a_service_of_the_overlays_own_can_be_selected(self):
        self.write(
            self.source / "usr/lib/aember/services/sshd/config.json", {"name": "sshd"}
        )
        self.select(["sshd"], containers=False)
        self.assertEqual(self.read("services.json"), {"services": [{"name": "sshd"}]})

    def test_without_updated_there_are_no_ab_slots(self):
        with self.assertLogs("aember.pack.selection", "WARNING"):
            self.select(["aember-netd", "aember-containerd"])
        self.assertFalse((self.out / "etc/aember/update.json").exists())

    def test_selections_that_cannot_work_are_refused(self):
        for services, containers, message in (
            (["aember-nope"], False, "unknown aember-nope"),
            (["aember-containerd"], False, "needs aember-netd"),
            (["aember-netd"], True, "--no-containers"),
        ):
            with self.subTest(services=services):
                with self.assertRaisesRegex(ValueError, message):
                    self.select(services, containers)

    def test_parse_services(self):
        self.assertIsNone(parse_services(None))
        self.assertEqual(parse_services("a, b"), ["a", "b"])
        for bad in ("", "a,,b", "a,a"):
            with self.subTest(value=bad), self.assertRaises(ValueError):
                parse_services(bad)


if __name__ == "__main__":
    unittest.main()
