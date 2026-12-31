#!/usr/bin/env python3
"""Run an automated end-to-end 3DS smoke/regression test in Azahar."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import subprocess
import sys
import time

SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = SCRIPT_DIR.parent
sys.path.insert(0, str(SCRIPT_DIR))

from prepare_assets import resolve_azahar_sdmc  # noqa: E402


def inspect_ppm(ppm_path: Path) -> dict[str, float | int]:
    data = ppm_path.read_bytes()
    header_end = 0
    tokens: list[bytes] = []
    i = 0
    n = len(data)
    while len(tokens) < 4 and i < n:
        while i < n and data[i] in b" \t\r\n":
            i += 1
        if i < n and data[i : i + 1] == b"#":
            while i < n and data[i : i + 1] != b"\n":
                i += 1
            continue
        start = i
        while i < n and data[i] not in b" \t\r\n":
            i += 1
        if i > start:
            tokens.append(data[start:i])
        header_end = i + 1
    if len(tokens) < 4 or tokens[0] != b"P6":
        raise ValueError(f"Invalid PPM header in {ppm_path}")
    width = int(tokens[1])
    height = int(tokens[2])
    pixels = data[header_end : header_end + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError(f"Truncated PPM pixel payload in {ppm_path}")

    total_lum = 0
    colors: set[int] = set()
    step = max(1, (width * height) // 4000)
    samples = 0
    for idx in range(0, len(pixels), step * 3):
        r, g, b = pixels[idx], pixels[idx + 1], pixels[idx + 2]
        total_lum += r + g + b
        colors.add((r << 16) | (g << 8) | b)
        samples += 1
    mean_rgb = (total_lum / (samples * 3.0)) if samples else 0.0
    return {
        "width": width,
        "height": height,
        "mean_rgb": round(mean_rgb, 2),
        "unique_colors": len(colors),
    }


def convert_ppm_to_png(ppm_path: Path, png_path: Path) -> bool:
    if shutil.which("magick"):
        res = subprocess.run(
            ["magick", str(ppm_path), str(png_path)],
            capture_output=True,
            check=False,
        )
        if res.returncode == 0 and png_path.is_file():
            return True
    if shutil.which("convert"):
        res = subprocess.run(
            ["convert", str(ppm_path), str(png_path)],
            capture_output=True,
            check=False,
        )
        if res.returncode == 0 and png_path.is_file():
            return True
    if shutil.which("ffmpeg"):
        res = subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-i", str(ppm_path), str(png_path)],
            capture_output=True,
            check=False,
        )
        if res.returncode == 0 and png_path.is_file():
            return True
    return False


def stop_process(proc: subprocess.Popen) -> None:
    if proc.poll() is not None:
        return
    try:
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def allocate_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def run_single_track(
    rom: Path,
    azahar: Path,
    sdmc: Path,
    app_dir: Path,
    out_dir: Path,
    track: int,
    race_ticks: int,
    max_ticks: int,
    timeout: int,
    realtime: bool = False,
    debug_tab: bool = False,
    results: bool = False,
    net_role: str | None = None,
    net_port: int = 0,
    peer_bin: Path | None = None,
) -> tuple[bool, dict, dict[str, dict[str, float | int]], list[str]]:
    cfg_path = app_dir / "autotest.cfg"
    sd_out = app_dir / "autotest"
    report_sd = sd_out / "report.json"

    net_endpoint = ""
    resolved_peer: Path | None = None
    if net_role is not None:
        resolved_peer = peer_bin or (PROJECT_ROOT / "build/host-tests/tests/ctr_net_peer")
        if not resolved_peer.is_file():
            return False, {}, {}, [
                f"Peer binary not found: {resolved_peer} (run ./dev test-host first)."
            ]
        port = net_port if net_port > 0 else allocate_loopback_port()
        net_endpoint = f"127.0.0.1:{port}"

    try:
        cfg = cfg_path.open("x", encoding="utf-8")
    except FileExistsError:
        return False, {}, {}, [f"Existing {cfg_path} left untouched. Move it before testing."]
    except OSError as exc:
        return False, {}, {}, [f"Cannot create {cfg_path}: {exc}"]

    peer_log_sd = sd_out / "peer.log"
    peer_returncode: int | None = None
    try:
        with cfg:
            if sd_out.exists():
                shutil.rmtree(sd_out)
            sd_out.mkdir()
            net_lines = ""
            if net_role is not None:
                net_lines = f"net_role={net_role}\nnet_endpoint={net_endpoint}\n"
            cfg.write(
                f"track={track}\n"
                f"race_ticks={race_ticks}\n"
                f"max_ticks={max_ticks}\n"
                f"realtime={int(realtime)}\n"
                f"debug_tab={int(debug_tab)}\n"
                f"results={int(results)}\n"
                f"{net_lines}"
                "capture=1\n"
                "out_dir=sdmc:/3ds/RacingDynamite/autotest\n"
            )

        mode_label = f"track {track}, net={net_role} {net_endpoint}" if net_role else f"track {track}"
        print(f"Launching Azahar smoke test ({mode_label}): {rom}")
        print(f"SDMC autotest dir: {sd_out}")

        peer_proc: subprocess.Popen | None = None
        peer_log_fp = None
        proc: subprocess.Popen | None = None
        try:
            if net_role is not None and resolved_peer is not None:
                peer_flag = "--join" if net_role == "host" else "--host"
                peer_cmd = [
                    str(resolved_peer),
                    peer_flag,
                    net_endpoint,
                    "--data",
                    str(app_dir / "data"),
                    "--track",
                    str(track),
                    "--timeout",
                    str(timeout),
                    "--race-ticks",
                    "0",
                ]
                peer_log_fp = peer_log_sd.open("wb")
                if net_role == "join":
                    # Linux peer hosts first so Azahar can connect immediately.
                    peer_proc = subprocess.Popen(
                        peer_cmd,
                        stdout=peer_log_fp,
                        stderr=subprocess.STDOUT,
                    )
                    wait_deadline = time.monotonic() + 10.0
                    while time.monotonic() < wait_deadline:
                        if peer_proc.poll() is not None:
                            break
                        if peer_log_sd.is_file() and "Host listening" in peer_log_sd.read_text(
                            encoding="utf-8", errors="replace"
                        ):
                            break
                        time.sleep(0.05)

            proc = subprocess.Popen(
                [str(azahar), "-w", str(rom)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )

            if net_role == "host" and resolved_peer is not None and peer_proc is None:
                # Azahar hosts; Linux peer retries join until Azahar opens the listening socket.
                peer_proc = subprocess.Popen(
                    peer_cmd,
                    stdout=peer_log_fp,
                    stderr=subprocess.STDOUT,
                )

            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                if report_sd.is_file():
                    # Give the app a brief moment to finish closing cleanly.
                    time.sleep(0.5)
                    break
                if proc.poll() is not None:
                    break
                time.sleep(0.25)
        finally:
            if proc is not None:
                stop_process(proc)
            if peer_proc is not None:
                stop_process(peer_proc)
                peer_returncode = peer_proc.returncode
            if peer_log_fp is not None:
                peer_log_fp.close()
    except (OSError, subprocess.SubprocessError) as exc:
        return False, {}, {}, [f"Azahar smoke test failed: {exc}"]
    finally:
        cfg_path.unlink(missing_ok=True)

    if not report_sd.is_file():
        extra = ""
        if peer_log_sd.is_file():
            out_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(peer_log_sd, out_dir / "peer.log")
            extra = f"\nPeer log:\n{peer_log_sd.read_text(encoding='utf-8', errors='replace').strip()}"
        return False, {}, {}, [
            f"autotest report was not produced within {timeout}s ({report_sd}).{extra}"
        ]

    report = json.loads(report_sd.read_text(encoding="utf-8"))

    out_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(report_sd, out_dir / "report.json")
    debug_log_sd = sd_out / "debug.log"
    if debug_log_sd.is_file():
        shutil.copy2(debug_log_sd, out_dir / "debug.log")
    if peer_log_sd.is_file():
        shutil.copy2(peer_log_sd, out_dir / "peer.log")

    if net_role is not None:
        bottom_tabs = {"04_race_bottom": 148 if debug_tab else 90}
        expected_shots = ["01_lang", "02_intro", "03_menu", "03e_lobby", "03e_lobby_bottom", *bottom_tabs, "04_race"]
    else:
        bottom_tabs = {"03_info": 206, "03_cheats": 32, "04_race_bottom": 148 if debug_tab else 90}
        expected_shots = ["01_lang", "02_intro", "03_menu", *bottom_tabs, "04_race"]
    if report.get("stereo_active"):
        expected_shots.append("04_race_right")
    if results:
        expected_shots.extend(("06_results_reveal", "07_results", "08_results_live"))
    else:
        expected_shots.append("05_pause")
    optional_shots = ["03b_car_select", "03c_multiplayer", "03d_options"]
    shot_stats: dict[str, dict[str, float | int]] = {}
    failures: list[str] = []
    if debug_tab or results:
        log = debug_log_sd.read_text(encoding="utf-8", errors="replace") if debug_log_sd.is_file() else ""
    if debug_tab:
        if "[UI] tab -> Debug" not in log:
            failures.append("Debug tab selection missing from debug.log")
        # At least two full seconds must elapse after the first scheduled update.
        if report.get("race_ticks", 0) >= 300:
            waits = [line for line in log.splitlines() if "[WAIT] Race tab=Debug " in line]
            for key in ("n", "patch", "copy"):
                if not any(re.search(rf"\b{key}=[1-9]\d*\b", line) for line in waits):
                    failures.append(f"Missing nonzero {key} in Debug GPU wait samples")
    if results:
        # Only the first entry can prove that first use avoided setup work.
        entry = next((line for line in log.splitlines() if "[ENTRY] Results " in line), "")
        if not {"upload=1", "alloc=0", "fit=0"}.issubset(entry.split()):
            failures.append("Expected first [ENTRY] Results sample with upload=1 alloc=0 fit=0")
        boards = [line for line in log.splitlines() if "[BOARD]" in line]
        for key in ("rebuild", "reveal", "reuse"):
            if not any(re.search(rf"\b{key}=[1-9]\d*\b", line) for line in boards):
                failures.append(f"Missing nonzero {key} in Results board samples")

    for stem in expected_shots:
        ppm = sd_out / f"{stem}.ppm"
        if not ppm.is_file():
            failures.append(f"missing screenshot {stem}.ppm")
            continue
        stats = inspect_ppm(ppm)
        shot_stats[stem] = stats
        if stem == "03e_lobby_bottom" and (stats["width"], stats["height"]) != (320, 240):
            failures.append(f"{stem} has dimensions {stats['width']}x{stats['height']} (expected 320x240)")
        if stem in bottom_tabs:
            if (stats["width"], stats["height"]) != (320, 240):
                failures.append(f"{stem} has dimensions {stats['width']}x{stats['height']} (expected 320x240)")
            else:
                # Only the active tab has an orange stripe at the left edge.
                pixels = ppm.read_bytes()[-320 * 240 * 3:]
                offset = (bottom_tabs[stem] * 320 + 1) * 3
                red, green, blue = pixels[offset:offset + 3]
                if not (red > 200 and 60 < green < 130 and blue < 40):
                    failures.append(f"{stem} does not show the expected active tab")
                if stem == "03_cheats":
                    # Sample inside each checkbox, clear of the checkmark itself.
                    for row in range(7):
                        green = pixels[((38 + 30 * row) * 320 + 69) * 3 + 1]
                        if (green > 150) != (row < 3):
                            failures.append(f"Wrong checkbox state in row {row + 1}")
        png = out_dir / f"{stem}.png"
        convert_ppm_to_png(ppm, png)
        if stats["mean_rgb"] <= 2.0 or stats["unique_colors"] <= 8:
            failures.append(
                f"screenshot {stem} appears blank (mean_rgb={stats['mean_rgb']}, colors={stats['unique_colors']})"
            )

    for stem in optional_shots:
        ppm = sd_out / f"{stem}.ppm"
        if ppm.is_file():
            stats = inspect_ppm(ppm)
            shot_stats[stem] = stats
            png = out_dir / f"{stem}.png"
            convert_ppm_to_png(ppm, png)

    if "04_race_right" in shot_stats and "04_race" in shot_stats:
        if (sd_out / "04_race_right.ppm").read_bytes() == (sd_out / "04_race.ppm").read_bytes():
            failures.append("stereo race captures have identical left and right eyes")
    if "07_results" in shot_stats and "08_results_live" in shot_stats:
        # The 3DS checks that the indexed overlay stayed identical across these two shots.
        if (sd_out / "07_results.ppm").read_bytes() == (sd_out / "08_results_live.ppm").read_bytes():
            failures.append("Results background did not change")

    if not report.get("boot_ok"):
        failures.append("boot_ok is false")
    if report.get("realtime", False) != realtime:
        failures.append(f"realtime={report.get('realtime')} != expected {realtime}")
    if report.get("debug_tab", False) != debug_tab:
        failures.append(f"debug_tab={report.get('debug_tab')} != expected {debug_tab}")
    if report.get("results", False) != results:
        failures.append(f"results={report.get('results')} != expected {results}")
    if not report.get("passed"):
        failures.append(f"autotest reported passed=false (stage={report.get('stage')}, error={report.get('error')})")
    if report.get("load_error"):
        failures.append(f"load_error={report.get('load_error')!r}")
    if report.get("error"):
        failures.append(f"error={report.get('error')!r}")
    if int(report.get("intro_frames", 0)) <= 0:
        failures.append(f"intro_frames={report.get('intro_frames')} (expected > 0)")
    if not report.get("menu_reached"):
        failures.append("menu_reached is false")
    if not report.get("race_reached"):
        failures.append("race_reached is false")
    if int(report.get("track_index", -1)) != track:
        failures.append(f"track_index={report.get('track_index')} != expected {track}")
    if int(report.get("race_ticks", 0)) < race_ticks:
        failures.append(f"race_ticks={report.get('race_ticks')} < {race_ticks}")
    if float(report.get("peak_speed", 0.0)) <= 5.0:
        failures.append(f"peak_speed={report.get('peak_speed')} (expected > 5.0)")
    if results and report.get("pause_reached") is not False:
        failures.append("Expected Results without Pause")
    elif not results and not report.get("pause_reached"):
        failures.append("pause_reached is false")
    if int(report.get("presents", 0)) < 20:
        failures.append(f"presents={report.get('presents')} (expected >= 20)")
    has_dspfirm = (sdmc / "3ds/dspfirm.cdc").is_file()
    if has_dspfirm:
        if not report.get("audio_available"):
            failures.append("audio_available is false despite sdmc/3ds/dspfirm.cdc being present")
        elif int(report.get("audio_mixed_frames", 0)) <= 0:
            failures.append(f"audio_mixed_frames={report.get('audio_mixed_frames')} (expected > 0)")
    else:
        if report.get("audio_available"):
            failures.append("audio_available is true without sdmc/3ds/dspfirm.cdc")

    if int(report.get("music_tracks", 0)) > 0:
        if int(report.get("music_mixed_frames", 0)) <= 0:
            failures.append(
                f"music_mixed_frames={report.get('music_mixed_frames')} with {report.get('music_tracks')} tracks (expected > 0)"
            )
        if not report.get("music_nonzero"):
            failures.append("music_nonzero is false (Tremor OGG decode produced only silence)")
    if not report.get("profile_saved"):
        failures.append("profile_saved is false (IGN_WIN.BTZ round-trip failed)")
    if net_role is not None:
        expected_mp_mode = 3 if net_role == "host" else 4
        if not report.get("net_enabled"):
            failures.append("net_enabled is false in multiplayer autotest")
        if int(report.get("net_peers_seen", 0)) < 1:
            failures.append(f"net_peers_seen={report.get('net_peers_seen')} (expected >= 1)")
        if int(report.get("multiplayer_mode", 0)) != expected_mp_mode:
            failures.append(
                f"multiplayer_mode={report.get('multiplayer_mode')} != expected {expected_mp_mode}"
            )
        if not results and not report.get("network_pause_ticked"):
            failures.append("network_pause_ticked is false (network race clock froze while paused)")
        if peer_returncode not in (None, 0):
            peer_tail = ""
            if peer_log_sd.is_file():
                lines = peer_log_sd.read_text(encoding="utf-8", errors="replace").splitlines()
                peer_tail = " | ".join(lines[-5:])
            failures.append(f"ctr_net_peer exited with code {peer_returncode}: {peer_tail}")

    print("\n=== Racing Dynamite 3DS Regression Report ===")
    print(f"Model:          {'New 3DS' if report.get('is_new_3ds') else 'Old 3DS'}")
    print(f"Track:          {report.get('track_index')}")
    print(f"Mode:           {report.get('mode_width')}x{report.get('mode_height')}")
    print(f"Total ticks:    {report.get('total_ticks')} (presents={report.get('presents')})")
    print(f"Intro frames:   {report.get('intro_frames')}")
    print(f"Race ticks:     {report.get('race_ticks')} (peak_speed={report.get('peak_speed')})")
    print(f"Race pacing:    steps={report.get('race_steps')} realtime={report.get('realtime')} "
          f"bottom gap={report.get('max_bottom_gap_ms')}ms min SFX blocks={report.get('min_sfx_blocks')}")
    print(
        f"Tick ms:        avg={report.get('avg_tick_ms')} max={report.get('max_tick_ms')} "
        f"(race avg={report.get('race_avg_tick_ms')} max={report.get('race_max_tick_ms')})"
    )
    print(
        f"Race breakdown: Sim={report.get('race_avg_sim_ms')} ms, "
        f"Rnd={report.get('race_avg_rnd_ms')} ms "
        f"(Lisa={report.get('race_avg_lisa_ms')} + HUD={report.get('race_avg_hud_ms')}, "
        f"cmds={report.get('race_avg_draw_cmds')}), "
        f"GPU={report.get('race_avg_gpu_ms')} ms "
        f"(Conv={report.get('race_avg_gpu_conv_ms')} + Sync={report.get('race_avg_gpu_sync_ms')}), "
        f"Aud={report.get('race_avg_aud_ms')} ms (max={report.get('race_max_aud_ms')} ms)"
    )
    if report.get("pica_enabled"):
        print(
            f"PICA200 3D:     enabled=True build={report.get('race_avg_pica_ms')} ms, "
            f"tris={report.get('race_avg_pica_tris')}, batches={report.get('race_avg_pica_batches')}"
        )
    print(f"Min LinRAM:     {report.get('min_linear_free_kib')} KiB free")
    print(
        f"Audio:          available={report.get('audio_available')} "
        f"rate={report.get('audio_sample_rate')} Hz "
        f"mixed_frames={report.get('audio_mixed_frames')}"
    )
    if not has_dspfirm:
        print("                (Note: sdmc/3ds/dspfirm.cdc not present; verified silent ndsp fallback + offline Tremor OGG decode)")
    print(
        f"Music:          tracks={report.get('music_tracks')} "
        f"mixed_frames={report.get('music_mixed_frames')} "
        f"nonzero={report.get('music_nonzero')}"
    )
    print(
        f"Profile:        saved={report.get('profile_saved')} "
        f"(saves={report.get('profile_save_count')})"
    )
    if net_role is not None:
        print(
            f"Network:        role={net_role} endpoint={net_endpoint} "
            f"mp_mode={report.get('multiplayer_mode')} "
            f"peers_seen={report.get('net_peers_seen')} "
            f"pause_ticked={report.get('network_pause_ticked')}"
        )
    print(f"Artifacts:      {out_dir}")
    for stem, st in shot_stats.items():
        print(
            f"  {stem}.png: {st['width']}x{st['height']} "
            f"mean_rgb={st['mean_rgb']} colors={st['unique_colors']}"
        )

    return len(failures) == 0, report, shot_stats, failures


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--rom",
        type=Path,
        default=PROJECT_ROOT / "build/3ds/RacingDynamite.3dsx",
        help="Path to RacingDynamite.3dsx",
    )
    parser.add_argument(
        "--track",
        type=int,
        default=0,
        choices=range(7),
        help="Track index to test (0..6, default: 0)",
    )
    parser.add_argument(
        "--all-tracks",
        action="store_true",
        help="Sequentially run all 7 tracks (0..6) into <out>/track_0..track_6",
    )
    parser.add_argument(
        "--realtime",
        action="store_true",
        help="Exercise normal race frame pacing and interpolation during scripted play",
    )
    parser.add_argument(
        "--debug-tab",
        action="store_true",
        help="Tap Debug at race start and verify its bottom-screen capture",
    )
    parser.add_argument(
        "--results",
        action="store_true",
        help="Skip Pause and check Results entry, two scripted finishes, row animation and live background",
    )
    parser.add_argument(
        "--net-role",
        choices=("host", "join"),
        default=None,
        help="Run a live TCP multiplayer cross-play test against Linux ctr_net_peer (3DS as host or join)",
    )
    parser.add_argument(
        "--net-port",
        type=int,
        default=0,
        help="Localhost TCP port for --net-role (default: auto-selected free port)",
    )
    parser.add_argument(
        "--race-ticks",
        type=int,
        default=60,
        help="Number of race ticks to drive before Pause or the scripted finish (default: 60)",
    )
    parser.add_argument(
        "--max-ticks",
        type=int,
        default=6000,
        help="Hard tick ceiling inside 3DS autotest (default: 6000)",
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=120,
        help="Wall-clock timeout in seconds waiting for Azahar report (default: 120)",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=PROJECT_ROOT / "build/test-3ds",
        help="Local output directory for report.json and PNG screenshots",
    )
    args = parser.parse_args(argv)

    rom = args.rom.resolve()
    if not rom.is_file():
        print(f"Error: 3DSX not found: {rom} (run ./dev build first)", file=sys.stderr)
        return 1

    azahar = Path(os.environ.get("AZAHAR_BIN", Path.home() / "Applications/azahar.AppImage"))
    if not azahar.is_file():
        print(f"Error: Azahar binary not found: {azahar}", file=sys.stderr)
        return 1

    sdmc = resolve_azahar_sdmc()
    app_dir = sdmc / "3ds/RacingDynamite"
    data_dir = app_dir / "data"
    if not (data_dir / "MENUBKG.DAT").is_file() and not any(
        p.name.lower() == "menubkg.dat" for p in data_dir.iterdir()
    ) if data_dir.is_dir() else True:
        print(
            f"Error: Ignition data not found in {data_dir}. Run ./dev prepare-assets <GOG_DIR> --azahar",
            file=sys.stderr,
        )
        return 1

    if not args.all_tracks:
        ok, _report, _shots, failures = run_single_track(
            rom, azahar, sdmc, app_dir, args.out, args.track,
            args.race_ticks, args.max_ticks, args.timeout, args.realtime, args.debug_tab, args.results,
            net_role=args.net_role, net_port=args.net_port,
        )
        if not ok:
            print("\nRESULT: FAIL", file=sys.stderr)
            for f in failures:
                print(f"  - {f}", file=sys.stderr)
            return 1
        print("\nRESULT: PASS")
        return 0

    any_fail = False
    summary_rows: list[tuple[int, bool, dict, list[str]]] = []
    for t in range(7):
        ok, report, _shots, failures = run_single_track(
            rom, azahar, sdmc, app_dir, args.out / f"track_{t}", t,
            args.race_ticks, args.max_ticks, args.timeout, args.realtime, args.debug_tab, args.results,
            net_role=args.net_role, net_port=args.net_port,
        )
        summary_rows.append((t, ok, report, failures))
        if not ok:
            any_fail = True

    print("\n=== All-Tracks Summary ===")
    print(f"{'Trk':>3}  {'Result':<6}  {'Build ms':>8}  {'Tris':>7}  {'Batches':>7}  {'Sim ms':>6}  {'Aud ms':>6}  {'MinLin':>8}")
    for t, ok, rep, failures in summary_rows:
        res = "PASS" if ok else "FAIL"
        print(
            f"{t:>3}  {res:<6}  "
            f"{rep.get('race_avg_pica_ms', 0.0):>8.3f}  "
            f"{rep.get('race_avg_pica_tris', 0.0):>7.1f}  "
            f"{rep.get('race_avg_pica_batches', 0.0):>7.1f}  "
            f"{rep.get('race_avg_sim_ms', 0.0):>6.2f}  "
            f"{rep.get('race_avg_aud_ms', 0.0):>6.3f}  "
            f"{rep.get('min_linear_free_kib', 0):>6}K"
        )
        for f in failures:
            print(f"       FAIL: {f}", file=sys.stderr)

    return 1 if any_fail else 0


def terminate(signum: int, _frame: object) -> None:
    # Make CI cancellation unwind the same finally blocks as Ctrl+C.
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, terminate)
    raise SystemExit(main(sys.argv[1:]))
