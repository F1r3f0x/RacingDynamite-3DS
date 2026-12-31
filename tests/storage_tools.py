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

    def launch(self, realtime=False, debug_tab=False, results=False):
        result = runner.run_single_track(
            Path("dummy.3dsx"), Path("dummy"), self.root, self.app, self.root / "out",
            0, 1, 20, 0, realtime, debug_tab, results,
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
            self.assertIn("missing screenshot 05_pause.ppm", failures)
            self.assertIn("pause_reached is false", failures)
            self.assertIn("realtime=False != expected True", failures)

    def test_debug_tab_requires_waits_and_changed_rows(self):
        with patch.object(subprocess, "Popen") as launch:
            def fake_start(*args, **kwargs):
                self.assertIn("debug_tab=1", self.cfg.read_text())
                output = self.app / "autotest"
                (output / "report.json").write_text('{"race_ticks": 400, "debug_tab": true}')
                (output / "debug.log").write_text(
                    "[UI] tab -> Debug\n[WAIT] Race tab=Debug n=120 full=2 patch=0 copy=1\n"
                )
                return launch.return_value

            launch.side_effect = fake_start
            failures = self.launch(debug_tab=True)
            self.assertIn("missing screenshot 04_race_bottom.ppm", failures)
            self.assertIn("Missing nonzero patch in Debug GPU wait samples", failures)
            self.assertNotIn("Missing nonzero copy in Debug GPU wait samples", failures)

    def test_results_requires_cache_hits_and_live_background(self):
        with patch.object(subprocess, "Popen") as launch, patch.object(runner, "convert_ppm_to_png"):
            def fake_start(*args, **kwargs):
                self.assertIn("results=1", self.cfg.read_text())
                output = self.app / "autotest"
                (output / "report.json").write_text('{"results": true, "pause_reached": false}')
                (output / "debug.log").write_text(
                    "[+0028.101][ENTRY] Results fit=0 frame_ms=42.00 upload=1 alloc=0\n"
                    "[BOARD] rebuild=2 reveal=50 reuse=0\n"
                )
                for stem in ("07_results", "08_results_live"):
                    (output / f"{stem}.ppm").write_bytes(b"P6\n4 4\n255\n" + bytes(range(48)))
                return launch.return_value

            launch.side_effect = fake_start
            failures = self.launch(results=True)
            self.assertNotIn("missing screenshot 05_pause.ppm", failures)
            self.assertNotIn("Expected Results without Pause", failures)
            self.assertNotIn("Expected first [ENTRY] Results sample with upload=1 alloc=0 fit=0", failures)
            self.assertIn("missing screenshot 06_results_reveal.ppm", failures)
            self.assertIn("Missing nonzero reuse in Results board samples", failures)
            self.assertNotIn("Missing nonzero reveal in Results board samples", failures)
            self.assertIn("Results background did not change", failures)

    def test_results_requires_first_entry_without_setup(self):
        with patch.object(subprocess, "Popen") as launch:
            def fake_start(*args, **kwargs):
                output = self.app / "autotest"
                (output / "report.json").write_text('{"results": true, "pause_reached": true}')
                (output / "debug.log").write_text(log)
                return launch.return_value

            launch.side_effect = fake_start
            for log in (
                "[ENTRY] Pause alloc=0 fit=0\n",
                "[ENTRY] Results upload=1 alloc=1 fit=0\n[ENTRY] Results upload=1 alloc=0 fit=0\n",
                "[ENTRY] Results upload=1 alloc=0 fit=1\n",
                "[ENTRY] Results upload=0 alloc=0 fit=0\n",
                "[ENTRY] Results upload=1 alloc=0\n[ENTRY] Results fit=0\n",
            ):
                with self.subTest(log=log):
                    failures = self.launch(results=True)
                    self.assertIn("Expected Results without Pause", failures)
                    self.assertIn("Expected first [ENTRY] Results sample with upload=1 alloc=0 fit=0", failures)

    def test_net_role_config_and_validation(self):
        fake_peer = self.root / "fake_peer"
        fake_peer.write_text("#!/bin/sh\n")
        with patch.object(subprocess, "Popen") as launch:
            def fake_start(cmd, *args, **kwargs):
                if str(fake_peer) in cmd:
                    (self.app / "autotest" / "peer.log").write_text("[peer] Host listening\n")
                    proc = launch.return_value
                    proc.poll.return_value = None
                    proc.returncode = 0
                    return proc
                cfg_text = self.cfg.read_text()
                self.assertIn("net_role=join", cfg_text)
                self.assertIn("net_endpoint=127.0.0.1:41990", cfg_text)
                (self.app / "autotest" / "report.json").write_text(
                    '{"net_enabled": true, "net_peers_seen": 0, "multiplayer_mode": 2, "network_pause_ticked": false}'
                )
                return launch.return_value

            launch.side_effect = fake_start
            ok, _rep, _shots, failures = runner.run_single_track(
                Path("dummy.3dsx"), Path("dummy"), self.root, self.app, self.root / "out",
                0, 1, 20, 0, net_role="join", net_port=41990, peer_bin=fake_peer,
            )
            self.assertFalse(ok)
            self.assertIn("missing screenshot 03e_lobby.ppm", failures)
            self.assertIn("missing screenshot 03e_lobby_bottom.ppm", failures)
            self.assertNotIn("missing screenshot 03_info.ppm", failures)
            self.assertIn("net_peers_seen=0 (expected >= 1)", failures)
            self.assertIn("multiplayer_mode=2 != expected 4", failures)
            self.assertIn("network_pause_ticked is false (network race clock froze while paused)", failures)
        self.assertFalse(self.cfg.exists())

    def test_termination_unwinds_runner(self):
        def interrupt(*args, **kwargs):
            self.assertTrue(self.cfg.exists())
            runner.terminate(signal.SIGTERM, None)

        with patch.object(subprocess, "Popen", interrupt), self.assertRaises(SystemExit):
            self.launch()
        self.assertFalse(self.cfg.exists())


if __name__ == "__main__":
    unittest.main()
