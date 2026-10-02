"""Exercise the real release script with local files and no GitHub credentials."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PARTS = ["supermotion.zip.001", "supermotion.zip.002"]


class Archive(unittest.TestCase):
    def test_incomplete_archive_preserves_the_previous_pair(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            dist = folder / "dist"
            tools = folder / "tools"
            dist.mkdir()
            tools.mkdir()
            shutil.copyfile(ROOT / "tools/archive.sh", tools / "archive.sh")
            # A tiny executable produces one part and must fail before replacement.
            binary = dist / "supermotion"
            binary.write_bytes(b"#!/bin/sh\nexit 0\n")
            binary.chmod(0o700)
            for part in PARTS:
                (dist / part).write_text(part)
            result = subprocess.run(["/bin/bash", tools / "archive.sh"], cwd=folder,
                                    capture_output=True, text=True, timeout=20)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("exactly two", result.stderr)
            self.assertEqual([(dist / name).read_text() for name in PARTS], PARTS)
            self.assertFalse(list((folder / ".build").iterdir()))


class Release(unittest.TestCase):
    def publish(self, failure="", first=False):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            for name in ("git", "gh"):
                tool = folder / name
                shutil.copyfile(ROOT / "tests/release_fixture.py", tool)
                tool.chmod(0o700)
            (folder / "dist").mkdir()
            for part in PARTS:
                (folder / "dist" / part).write_bytes(part.encode())
            assets = {str(i): dict(id=i, name=name) for i, name in enumerate(PARTS, start=1)}
            state = folder / "release.json"
            state.write_text(json.dumps(dict(head="new", tag="old", published=not first,
                                             assets={} if first else assets)))
            env = dict(HOME=tmp, PATH=os.pathsep.join((tmp, str(Path(sys.executable).parent), "/usr/bin", "/bin")),
                       FAILURE=failure, GITHUB_SHA="new", GITHUB_REPOSITORY="fixture/project",
                       GITHUB_EVENT_NAME="push" if failure == "push" else "workflow_dispatch")

            result = subprocess.run(["/bin/bash", ROOT / "tools/release.sh"], cwd=folder, env=env,
                                    text=True, capture_output=True, timeout=45)

            if failure in ("", "stale"):
                self.assertEqual(result.returncode, 0, result.stderr)
            else:
                self.assertNotEqual(result.returncode, 0, result.stderr)
            release = json.loads(state.read_text())
            self.assertTrue(release["published"])
            by_name = {asset["name"]: key for key, asset in release["assets"].items()}
            self.assertEqual(len(release["assets"]), 2)
            self.assertCountEqual(by_name, PARTS)
            return release["tag"], [by_name[part] for part in PARTS]

    def test_refuses_unattended_or_public_uploads(self):
        for failure in ("push", "public"):
            with self.subTest(failure=failure):
                self.assertEqual(self.publish(failure), ("old", ["1", "2"]))

    def test_first_publication_and_replacement_point_to_both_new_parts(self):
        for first in (True, False):
            with self.subTest(first=first):
                self.assertEqual(self.publish(first=first), ("new", ["10", "11"]))

    def test_failed_or_superseded_upload_preserves_both_old_parts(self):
        for failure in ("upload", "corrupt", "stale", "rename", "tag"):
            with self.subTest(failure=failure):
                self.assertEqual(self.publish(failure), ("old", ["1", "2"]))

    def test_failed_notes_update_keeps_downloads_in_sync_with_the_tag(self):
        self.assertEqual(self.publish("metadata"), ("new", ["10", "11"]))


if __name__ == "__main__":
    unittest.main()
