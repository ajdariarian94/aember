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


if __name__ == "__main__":
    unittest.main()
