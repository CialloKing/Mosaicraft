"""Exercise sharing and replacement without touching installed dependencies."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "cmake" / "dependencies"))
from DeduplicateDependencies import deduplicate


class DependencySharing(unittest.TestCase):
    def test_install_and_upgrade(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            first, second = root / "desktop", root / "smart-crop" / "desktop"
            for tree in first, second:
                (tree / "vcpkg/info").mkdir(parents=True)
                (tree / "vcpkg/info/pkg.list").write_text("triplet/tool.exe\ntriplet/lib\n")
                (tree / "triplet").mkdir()
                (tree / "triplet/tool.exe").write_bytes(b"same")
                (tree / "triplet/lib").write_bytes(b"left" if tree == first else b"diff")
                (tree / "triplet/private").write_bytes(b"same")

            a, b = first / "triplet/tool.exe", second / "triplet/tool.exe"
            self.assertEqual(deduplicate(root, False), 0)
            self.assertFalse(a.samefile(b))
            self.assertEqual(deduplicate(root, True), 0)
            self.assertTrue(a.samefile(b))
            self.assertFalse(a.samefile(first / "triplet/private"))
            self.assertFalse((first / "triplet/lib").samefile(second / "triplet/lib"))

            b.unlink()
            b.write_bytes(b"next")
            self.assertEqual(deduplicate(root, True), 0)
            self.assertEqual((a.read_bytes(), b.read_bytes()), (b"same", b"next"))


if __name__ == "__main__":
    unittest.main()
