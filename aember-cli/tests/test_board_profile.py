import json
import tempfile
import unittest
from pathlib import Path

from aember.steps.packaging.pack import stage_board


class BoardProfileTest(unittest.TestCase):
    def test_board_files_replace_the_architectures(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            arch = root / "resources" / "arm" / "rootfs" / "etc" / "aember"
            board = root / "resources" / "boards" / "b" / "rootfs" / "etc" / "aember"
            arch.mkdir(parents=True)
            board.mkdir(parents=True)
            (arch / "modules.json").write_text("arch")
            (arch / "services.json").write_text("services")
            (board / "modules.json").write_text("board")
            out = stage_board(root, "arm", "b", root / "out")
            self.assertEqual((out / "etc/aember/modules.json").read_text(), "board")
            self.assertEqual((out / "etc/aember/services.json").read_text(), "services")
            # The architecture's own files are untouched.
            self.assertEqual((arch / "modules.json").read_text(), "arch")

    def test_unknown_board_lists_the_known_ones(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "resources" / "boards" / "known" / "rootfs").mkdir(parents=True)
            with self.assertRaises(FileNotFoundError) as e:
                stage_board(root, "arm", "nope", root / "out")
            self.assertIn("known", str(e.exception))

    def test_the_repositorys_boards_are_complete(self):
        # Every JSON file parses, every service has a config (aember's own
        # or the board's), and a board's network interfaces exist only once.
        repo = Path(__file__).resolve().parents[2]
        own = {
            json.loads(c.read_text())["name"]
            for c in (repo / "services").glob("*/config.json")
        }
        boards = sorted((repo / "resources" / "boards").glob("*/rootfs"))
        self.assertTrue(boards)
        for rootfs in boards:
            for f in rootfs.rglob("*.json"):
                json.loads(f.read_text())
            services = rootfs / "etc/aember/services.json"
            if services.exists():
                for entry in json.loads(services.read_text())["services"]:
                    name = entry["name"]
                    config = rootfs / "usr/lib/aember/services" / name / "config.json"
                    self.assertTrue(
                        name in own or config.exists(),
                        f"{rootfs.parent.name}: service {name} has no config",
                    )
                    if config.exists():
                        self.assertEqual(json.loads(config.read_text())["name"], name)
            network = rootfs / "etc/aember/network.json"
            if network.exists():
                names = [
                    i["name"] for i in json.loads(network.read_text())["interfaces"]
                ]
                self.assertEqual(len(names), len(set(names)))


if __name__ == "__main__":
    unittest.main()
