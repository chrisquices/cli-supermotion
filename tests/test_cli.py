"""Run against the signed binary using only a disposable home and local media."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json
import shutil
import subprocess
import tempfile
import unittest


CLI = Path(__file__).resolve().parents[1] / "dist/supermotion"
MODES = {"auto": "Auto", "natural-realistic": "Natural & Realistic", "face-recovery": "Face Recovery",
         "footage-restoration": "Footage Restoration", "animation": "Animation"}


class PortableBinary(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        cls.binary = cls.root / "Mi Mac ñ" / "renamed"
        cls.binary.parent.mkdir()
        shutil.copy2(CLI, cls.binary)
        cls.binary.chmod(0o500)
        cls.link = cls.root / "video"
        cls.link.symlink_to(cls.binary)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=self.root)
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.cache = self.home / "Library/Caches/supermotion"
        self.env = {"HOME": str(self.home), "PATH": "/nonexistent"}

    def invoke(self, *args, binary=None, fail=False):
        result = subprocess.run([binary or self.binary, *args], env=self.env, cwd=self.home,
                                capture_output=True, text=True, timeout=300)
        if fail:
            self.assertNotEqual(result.returncode, 0)
            return result.stderr
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_size_and_help(self):
        self.assertLessEqual(CLI.stat().st_size, 4_000_000_000)
        self.assertEqual(CLI.stat().st_mode & 0o777, 0o700)
        usage = self.invoke("--help")
        self.assertEqual(usage, self.invoke("-h"))
        self.assertEqual(usage, self.invoke())
        self.assertIn("supermotion INPUT OUTPUT [options]", usage)
        for label in MODES.values():
            self.assertIn("\n  " + label + " ", usage)
        self.assertNotIn("models", usage.lower())
        self.assertIn("--help", self.invoke("models", fail=True))
        for term in ("self-test", "--version", "1 to 240", "60000/1001", "Gaussian", "0-100"):
            self.assertIn(term, usage)
        for flag in ("model", "width", "height", "fps", "stabilize", "noise", "grain"):
            self.assertIn("--" + flag, usage)
        self.assertNotIn("--download", usage)
        self.assertEqual("supermotion 2.0", self.invoke("--version").strip())
        self.assertFalse(self.cache.exists())

    def test_mode_names(self):
        source = self.home / "input.mp4"
        source.touch()
        for value in (*MODES, *MODES.values()):
            with self.subTest(value=value):
                # Reaching output validation proves the mode was accepted without rendering.
                self.assertIn("already exists", self.invoke(source, source, "--model", value, fail=True))
        error = self.invoke(source, "out.mp4", "--model", "unknown", fail=True)
        self.assertIn("--help", error)
        self.assertNotIn("models", error)
        self.assertFalse(self.cache.exists())

    def test_reject_invalid_options_and_overwrites_before_unpacking(self):
        source = self.home / "input.mp4"
        source.write_bytes(b"do not replace")
        for flags in (["--download"], ["--scale", "2"], ["--model"],
                      ["--width", "0"], ["--height", "1.5"], ["--fps", "24/0"], ["--fps", "60,scale=1"],
                      ["--noise", "-1"], ["--grain", "101"], ["--grain", "uniform"],
                      ["--stabilize", "--stabilize"], ["--width"]):
            with self.subTest(flags=flags):
                self.invoke(source, "out.mp4", *flags, fail=True)
        self.invoke("ffmpeg", "-version", fail=True)
        self.invoke("ffprobe", "-version", fail=True)
        self.invoke("https://example.invalid/in.mp4", "out.mp4", fail=True)
        self.assertIn("already exists", self.invoke(source, source, fail=True))
        self.assertEqual(source.read_bytes(), b"do not replace")
        self.assertFalse(self.cache.exists())

    def test_concurrent_unpack_and_repair(self):
        (self.home / "frame.ppm").write_bytes(b"P6\n64 64\n255\n" + bytes(64 * 64 * 3))
        with ThreadPoolExecutor(max_workers=2) as pool:
            first = pool.submit(self.invoke, "frame.ppm", "first.mov", binary=self.link)
            second = pool.submit(self.invoke, "frame.ppm", "second.mov")
            self.assertTrue((self.home / "first.mov").samefile(first.result().strip()))
            self.assertTrue((self.home / "second.mov").samefile(second.result().strip()))
        self.assertEqual(list(self.binary.parent.iterdir()), [self.binary])
        bundle, = self.cache.iterdir()
        self.assertEqual(bundle.stat().st_mode & 0o777, 0o700)
        models = bundle / "models"
        self.assertEqual((models / "license.lic").stat().st_mode & 0o777, 0o600)
        self.assertEqual(len(list(models.glob("*.tz3"))), 75)
        self.assertEqual(len(list(models.glob("*.json"))), 10)
        self.assertFalse((models / "auth.json").exists())
        self.assertFalse(list(bundle.rglob(".unpack-*")))

        definition = next(models.glob("*.json"))
        original = definition.read_bytes()
        definition.write_bytes(b"?" * len(original))
        probe = bundle / "runtime/bin/ffprobe"
        probe.unlink()
        self.invoke("frame.ppm", "repaired.mov")
        self.assertTrue(probe.is_file())
        self.assertEqual(definition.read_bytes(), original)

        outside = self.home / "outside.json"
        definition.rename(outside)
        definition.symlink_to(outside)
        self.assertIn("cache", self.invoke("frame.ppm", "blocked.mov", fail=True))
        self.assertFalse((self.home / "blocked.mov").exists())
        self.assertTrue(definition.is_symlink())
        self.assertEqual(outside.read_bytes(), original)

    def test_real_render(self):
        report = self.invoke("self-test")
        for label in (*MODES.values(), "Frame interpolation (24 to 48 fps)",
                      "Frame interpolation (24 to 60 fps)", "Stabilization"):
            self.assertIn(label + " ... rendered", report)
        self.assertIn("License verified.", report)
        bundle, = self.cache.iterdir()
        tools = bundle / "runtime/bin"
        self.invoke("-v", "error", "-f", "lavfi", "-i", "testsrc2=size=480x384:rate=24:duration=1",
                    "-f", "lavfi", "-i", "sine=duration=1", "-c:v", "prores_ks", "-c:a", "pcm_s16le",
                    "sample.mov", binary=tools / "ffmpeg")
        self.invoke("sample.mov", "result.mp4", "--width", "600", "--fps", "60",
                    "--model", "auto", "--noise", "4", "--grain", "10")
        probe = self.invoke("-v", "error", "-count_frames", "-show_streams", "-of", "json",
                            "result.mp4", binary=tools / "ffprobe")
        video, audio = json.loads(probe)["streams"]
        self.assertEqual((video["width"], video["height"]), (600, 480))
        self.assertEqual((video["avg_frame_rate"], video["nb_read_frames"]), ("60/1", "60"))
        self.assertEqual(audio["codec_name"], "aac")
        self.assertFalse(list(self.home.glob(".supermotion-*")))


if __name__ == "__main__":
    unittest.main()
