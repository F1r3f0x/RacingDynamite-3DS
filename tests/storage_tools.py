"""Host-only storage integration tests with synthetic assets and a mocked emulator."""
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import prepare_assets as assets
import test_3ds as runner


class StorageTools(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.app = self.root / "app"
        self.data = self.app / "data"
        self.cfg = self.app / "autotest.cfg"
        self.source = self.root / "extracted"
        for name in assets.REQUIRED_DIRS:
            (self.source / name).mkdir(parents=True)
        for name in assets.REQUIRED_TRACKS:
            (self.source / "levels" / name).mkdir()
        for name in assets.REQUIRED_FILES:
            (self.source / name).write_bytes(b"new")
        self.data.mkdir(parents=True)
        self.extra = self.data / "user-file"
        self.extra.write_bytes(b"old")

    def prepare(self, source, force=True):
        args = [str(source), "--out", str(self.app)]
        if force:
            args.append("--force")
        return assets.main(args)

    def test_overlapping_sources(self):
        (self.data / "levels").mkdir()
        alias = self.root / "alias"
        alias.symlink_to(self.data)
        for source in (self.app, self.data, alias):
            self.assertEqual(self.prepare(source), 1)
            self.assertEqual(self.extra.read_bytes(), b"old")
        self.assertEqual(assets.main([str(self.source), "--out", str(self.source / "dest")]), 1)
        self.assertFalse((self.source / "dest").exists())

    def test_failed_validation_preserves_install(self):
        (self.source / "levels" / "usa").rmdir()
        self.assertEqual(self.prepare(self.source), 1)
        self.assertEqual(self.extra.read_bytes(), b"old")
        iso = self.root / "bad.iso"
        iso.write_bytes(b"bad image")
        self.assertEqual(self.prepare(iso), 1)
        self.assertEqual(self.extra.read_bytes(), b"old")

    def test_merge_and_replace(self):
        self.assertEqual(self.prepare(self.source, force=False), 0)
        self.assertEqual(self.extra.read_bytes(), b"old")
        self.assertEqual(self.prepare(self.source), 0)
        self.assertFalse(self.extra.exists())
        self.assertEqual((self.data / "menubkg.dat").read_bytes(), b"new")

    def test_promotion_failure_rolls_back_both_trees(self):
        music = self.app / "music"
        music.mkdir()
        (music / "custom").write_bytes(b"old")
        (self.source / "music").mkdir()
        (self.source / "music" / "track02.ogg").write_bytes(b"fixture")
        rename = Path.rename

        def fail_music_install(path, target):
            if target == music and path.name == "music":
                raise OSError("simulated installation fault")
            return rename(path, target)

        with patch.object(Path, "rename", fail_music_install):
            self.assertEqual(self.prepare(self.source), 1)
        self.assertEqual((music / "custom").read_bytes(), b"old")
        self.assertEqual(self.extra.read_bytes(), b"old")
        self.assertFalse((self.data / "menubkg.dat").exists())

    def launch(self, realtime=False):
        result = runner.run_single_track(
            Path("dummy.3dsx"), Path("dummy"), self.root, self.app, self.root / "out",
            0, 1, 20, 0, realtime,
        )
        self.assertFalse(result[0])
        return result[-1]

    def test_preserve_existing_configuration_and_report(self):
        self.cfg.write_bytes(b"mine")
        previous = self.app / "autotest" / "report.json"
        previous.parent.mkdir()
        previous.write_bytes(b"old")
        with patch.object(subprocess, "Popen") as launch:
            self.launch()
            launch.assert_not_called()
        self.assertEqual(self.cfg.read_bytes(), b"mine")
        self.assertEqual(previous.read_bytes(), b"old")

    def test_config_cleanup_on_launch_or_shutdown_error(self):
        def fail_start(*args, **kwargs):
            self.assertIn("realtime=1", self.cfg.read_text())
            raise OSError("simulated launch failure")

        with patch.object(subprocess, "Popen", fail_start):
            self.assertIn("launch failure", self.launch(realtime=True)[0])
        self.assertFalse(self.cfg.exists())
        with patch.object(subprocess, "Popen"), patch.object(
            runner, "stop_process", side_effect=OSError("simulated shutdown failure")
        ):
            self.assertIn("shutdown failure", self.launch()[0])
        self.assertFalse(self.cfg.exists())

    def test_stereo_capture_and_realtime_required(self):
        with patch.object(subprocess, "Popen") as launch:
            def fake_start(*args, **kwargs):
                report = self.app / "autotest" / "report.json"
                report.write_text('{"stereo_active": true, "realtime": false}')
                return launch.return_value

            launch.side_effect = fake_start
            failures = self.launch(realtime=True)
            self.assertIn("missing screenshot 04_race_right.ppm", failures)
            self.assertIn("realtime=False != expected True", failures)

    def test_termination_unwinds_runner(self):
        def interrupt(*args, **kwargs):
            self.assertTrue(self.cfg.exists())
            runner.terminate(signal.SIGTERM, None)

        with patch.object(subprocess, "Popen", interrupt), self.assertRaises(SystemExit):
            self.launch()
        self.assertFalse(self.cfg.exists())


if __name__ == "__main__":
    unittest.main()
