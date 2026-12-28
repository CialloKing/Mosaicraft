"""Portable checkpoint and public-evidence contracts; standard library only."""
import argparse
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO))
from scripts.common.study_paths import configure, save, load, private_library, readonly_database, resource
from scripts.common.public_paths import public_report


class StudyPaths(unittest.TestCase):
    def test_script_imports_outside_checkout(self):
        with tempfile.TemporaryDirectory() as folder:
            for script in ("benchmarks/python/benchmark_preview.py", "studies/verify_compute.py",
                           "smart_crop/bench_smart_crop_cuda.py"):
                with self.subTest(script=script):
                    result = subprocess.run(
                        [sys.executable, "-I", "-B", REPO / "scripts" / script, "--help"],
                        cwd=folder, capture_output=True, timeout=30,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(b"--help", result.stdout)

    def test_move_and_rebind_preserve_content_identity(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            first = root / "A"
            first.mkdir()
            args = argparse.Namespace(database=root / "library/db", match=root / "tools/match")
            configure(args)
            save(first / "manifest.json", dict(snapshot=str(first / "snapshot.db"),
                 source_database=str(args.database), executable=dict(path=str(args.match)),
                 identity=dict(snapshot="a" * 64)))
            stored = json.loads((first / "manifest.json").read_text(encoding="utf8"))
            self.assertEqual(stored["payload"]["snapshot"], "snapshot.db")
            moved = root / "B"
            first.rename(moved)
            old = moved / "old.json"
            old.write_text('{"schema":2,"checkpoint_paths":2}', encoding="utf8")
            with self.assertRaises(ValueError):
                load(old)
            args.match = root / "other-tools/match"
            configure(args)
            result = load(moved / "manifest.json")
            self.assertEqual(result["snapshot"], str((moved / "snapshot.db").resolve()))
            self.assertEqual(result["executable"]["path"], str(args.match))
            self.assertEqual(result["identity"]["snapshot"], "a" * 64)

    def test_public_data_keeps_measurements_and_hashes(self):
        source = dict(seed=42, error=0.25, sha256="a" * 64, input="D:/developer/photos/target.png",
                      compiler="MSVC|19|C:/Program Files/Tools/cl.exe||cmake 4.2")
        result = public_report(source)
        self.assertEqual((result["seed"], result["error"], result["sha256"]), (42, 0.25, "a" * 64))
        self.assertNotIn("D:/", str(result))
        self.assertNotIn("C:/", str(result))
        self.assertTrue(result["paths_redacted"])

    def test_private_snapshot_closes_handles_and_preserves_relative_payloads(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / "source"
            source.mkdir()
            (source / "image.png").write_bytes(b"fixture")
            connection = sqlite3.connect(source / "mosaicraft.db")
            connection.executescript("CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT);"
                "PRAGMA user_version=1;INSERT INTO meta VALUES('path_format','db-relative-v1'),('feature_version','1');"
                "CREATE TABLE images(id INTEGER PRIMARY KEY,file_path TEXT UNIQUE,file_hash TEXT,feature_version INTEGER);"
                "INSERT INTO images VALUES(1,'image.png','fixture',1);CREATE TABLE image_features(image_id,grid_lab,tiny,lbp);INSERT INTO image_features VALUES(1,zeroblob(768),zeroblob(256),zeroblob(1024));CREATE TABLE usage_stats(image_id,total_runs,total_tiles,last_used);CREATE TABLE target_runs(target_hash,first_path,run_count,last_used);CREATE TABLE image_color_order(image_id,file_hash,version,sort_key,source_l,source_a,source_b);")
            connection.close()
            target, count = private_library(source / "mosaicraft.db", root / "study", images=True)
            self.assertEqual(count, 1)
            for invalid in ("/outside.png", "C:relative.png", "../outside.png", "."):
                with self.assertRaises(ValueError):
                    resource(target, invalid, "db-relative-v1")
            with readonly_database(target) as connection:
                paths = connection.execute("SELECT file_path FROM images").fetchone()
                self.assertTrue(all(resource(target, path, "db-relative-v1").exists() for path in paths))
            target.parent.rename(root / "moved")


if __name__ == "__main__":
    unittest.main()
