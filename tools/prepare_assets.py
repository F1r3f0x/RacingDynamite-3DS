#!/usr/bin/env python3
"""Prepare retail Ignition (1997) assets and soundtrack for Racing Dynamite 3DS."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

SECTOR_DATA = 2048
SECTOR_RAW = 2352
KNOWN_GOG_SHA1 = "f670bc866a4405f30ac5c93770ced36f859fbaed"

REQUIRED_DIRS = ("levels", "cars", "baltazar", "fonts")
REQUIRED_TRACKS = ("canada", "usa", "carib", "brazil", "austria", "iceland", "japan")
REQUIRED_FILES = ("menubkg.dat", "n_sysgfx.pic")
TRACK_NUM_RE = re.compile(r"^(?:track|ignition)?[_-]?(\d{1,2})$", re.IGNORECASE)


def find_child_ci(directory: Path, name_lower: str, want_dir: bool) -> Path | None:
    if not directory.is_dir():
        return None
    for entry in directory.iterdir():
        if entry.is_dir() != want_dir:
            continue
        if entry.name.lower() == name_lower:
            return entry
    return None


def should_skip_game_file(filename: str) -> bool:
    upper = filename.upper()
    if upper.endswith((".EXE", ".DLL", ".BAT")):
        return True
    if upper.endswith(".INF") and upper != "ENGINE.INF":
        return True
    return False


def clean_iso_name(raw: bytes) -> str | None:
    if not raw or (len(raw) == 1 and raw[0] in (0, 1)):
        return None
    text = raw.decode("latin1")
    semi = text.find(";")
    if semi != -1:
        text = text[:semi]
    if text.endswith("."):
        text = text[:-1]
    if not text or text in (".", "..") or "/" in text or "\\" in text:
        return None
    return text


def detect_iso_geometry(handle) -> tuple[int, int] | None:
    for sector_size, header_offset in (
        (SECTOR_DATA, 0),
        (SECTOR_RAW, 16),
        (SECTOR_RAW, 24),
    ):
        handle.seek(16 * sector_size + header_offset)
        if handle.read(6) == b"\x01CD001":
            return sector_size, header_offset
    return None


def read_iso_sector(handle, sector_size: int, header_offset: int, lba: int) -> bytes:
    handle.seek(lba * sector_size + header_offset)
    data = handle.read(SECTOR_DATA)
    if len(data) != SECTOR_DATA:
        raise IOError(f"Short read at ISO LBA {lba}")
    return data


def sha1_file(path: Path) -> str:
    h = hashlib.sha1()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def extract_iso_image(image_path: Path, data_out: Path) -> int:
    digest = sha1_file(image_path)
    if digest == KNOWN_GOG_SHA1:
        print(f"[OK] Verified clean GOG disc image ({image_path.name}, SHA-1 {digest[:12]}...)")
    else:
        print(
            f"[NOTE] Disc image SHA-1 is {digest} (differs from known GOG game.gog; continuing)."
        )

    extracted = 0
    with image_path.open("rb") as handle:
        geom = detect_iso_geometry(handle)
        if geom is None:
            raise RuntimeError(
                f"Primary Volume Descriptor (CD001) not found in {image_path}"
            )
        sector_size, header_offset = geom
        pvd = read_iso_sector(handle, sector_size, header_offset, 16)
        root_lba = struct.unpack_from("<I", pvd, 156 + 2)[0]
        root_len = struct.unpack_from("<I", pvd, 156 + 10)[0]
        if root_len == 0 or root_len > 16 * 1024 * 1024:
            raise RuntimeError("Invalid ISO root directory extent length")

        data_out.mkdir(parents=True, exist_ok=True)
        stack: list[tuple[int, int, Path]] = [(root_lba, root_len, data_out)]

        while stack:
            lba, length, dest_dir = stack.pop()
            sectors = (length + SECTOR_DATA - 1) // SECTOR_DATA
            buf = bytearray()
            for s in range(sectors):
                buf.extend(read_iso_sector(handle, sector_size, header_offset, lba + s))
            del buf[length:]

            offset = 0
            while offset < len(buf):
                rec_len = buf[offset]
                if rec_len == 0:
                    next_sec = ((offset // SECTOR_DATA) + 1) * SECTOR_DATA
                    if next_sec >= len(buf):
                        break
                    offset = next_sec
                    continue
                if rec_len < 34 or offset + rec_len > len(buf):
                    raise RuntimeError("Corrupt ISO directory record")

                ext_lba = struct.unpack_from("<I", buf, offset + 2)[0]
                data_len = struct.unpack_from("<I", buf, offset + 10)[0]
                flags = buf[offset + 25]
                name_len = buf[offset + 32]
                if 33 + name_len > rec_len:
                    raise RuntimeError("Truncated ISO directory record name")

                name = clean_iso_name(bytes(buf[offset + 33 : offset + 33 + name_len]))
                if name is not None:
                    is_dir = bool(flags & 0x02)
                    if is_dir:
                        if name.upper() != "DIRECTX":
                            child_dir = dest_dir / name
                            child_dir.mkdir(parents=True, exist_ok=True)
                            if 0 < data_len <= 16 * 1024 * 1024:
                                stack.append((ext_lba, data_len, child_dir))
                    elif not should_skip_game_file(name):
                        dest_file = dest_dir / name
                        dest_file.parent.mkdir(parents=True, exist_ok=True)
                        with dest_file.open("wb") as out:
                            remaining = data_len
                            s = 0
                            while remaining > 0:
                                sec = read_iso_sector(
                                    handle, sector_size, header_offset, ext_lba + s
                                )
                                take = min(remaining, SECTOR_DATA)
                                out.write(sec[:take])
                                remaining -= take
                                s += 1
                        extracted += 1
                offset += rec_len

    return extracted


def copy_data_dir(src_data: Path, data_out: Path) -> int:
    copied = 0

    def on_error(error: OSError) -> None:
        raise error

    for root, dirs, files in os.walk(src_data, onerror=on_error):
        dirs[:] = [d for d in dirs if d.upper() not in ("DIRECTX", "DOSBOX", "GOG-SUPPORT", "MUSIC")]
        rel = Path(root).relative_to(src_data)
        target_dir = data_out / rel
        target_dir.mkdir(parents=True, exist_ok=True)
        for fname in files:
            if should_skip_game_file(fname):
                continue
            lower = fname.lower()
            if lower in ("game.gog", "game.ins") or lower.startswith("goggame-"):
                continue
            shutil.copy2(Path(root) / fname, target_dir / fname)
            copied += 1
    return copied


def import_music(music_src: Path, music_out: Path) -> int:
    candidates: dict[int, Path] = {}
    priority = {".ogg": 0, ".wav": 1, ".flac": 2, ".mp3": 3}

    for entry in sorted(music_src.iterdir()):
        if not entry.is_file():
            continue
        ext = entry.suffix.lower()
        if ext not in priority:
            continue
        m = TRACK_NUM_RE.match(entry.stem)
        if not m:
            continue
        track_num = int(m.group(1))
        if track_num < 2 or track_num > 99:
            continue
        prev = candidates.get(track_num)
        if prev is None or priority[ext] < priority[prev.suffix.lower()]:
            candidates[track_num] = entry

    if not candidates:
        return 0

    music_out.mkdir(parents=True, exist_ok=True)
    imported = 0
    ffmpeg = shutil.which("ffmpeg")
    for track_num, src_file in sorted(candidates.items()):
        ext = src_file.suffix.lower()
        if ext in (".ogg", ".wav"):
            dst_file = music_out / f"track{track_num:02d}{ext}"
            shutil.copy2(src_file, dst_file)
            imported += 1
        elif ffmpeg:
            dst_file = music_out / f"track{track_num:02d}.ogg"
            subprocess.run(
                [
                    ffmpeg,
                    "-y",
                    "-loglevel",
                    "error",
                    "-i",
                    str(src_file),
                    "-c:a",
                    "libvorbis",
                    "-q:a",
                    "5",
                    str(dst_file),
                ],
                check=True,
            )
            imported += 1
        else:
            print(
                f"[WARN] Skipping {src_file.name}: 3DS uses .ogg/.wav and ffmpeg is not installed.",
                file=sys.stderr,
            )
    return imported


def resolve_azahar_sdmc() -> Path:
    cfg = Path.home() / ".config/azahar-emu/qt-config.ini"
    use_custom = False
    custom_sdmc: str | None = None
    if cfg.is_file():
        for line in cfg.read_text(encoding="utf-8", errors="replace").splitlines():
            s = line.strip()
            if s.startswith("use_custom_storage="):
                use_custom = s.split("=", 1)[1].strip().lower() == "true"
            elif s.startswith("sdmc_directory="):
                custom_sdmc = s.split("=", 1)[1].strip()
    if use_custom and custom_sdmc:
        return Path(custom_sdmc).expanduser()
    return Path.home() / ".local/share/azahar-emu/sdmc"


def validate_data(data_dir: Path) -> list[str]:
    missing: list[str] = []
    if not data_dir.is_dir():
        return ["data/"]
    levels_dir: Path | None = None
    for d in REQUIRED_DIRS:
        found = find_child_ci(data_dir, d, want_dir=True)
        if found is None:
            missing.append(f"data/{d.upper()}/")
        elif d == "levels":
            levels_dir = found
    if levels_dir is not None:
        for track in REQUIRED_TRACKS:
            if find_child_ci(levels_dir, track, want_dir=True) is None:
                missing.append(f"data/LEVELS/{track.upper()}/")
    for fname in REQUIRED_FILES:
        if find_child_ci(data_dir, fname, want_dir=False) is None:
            missing.append(f"data/{fname.upper()}")
    return missing


def dir_size_bytes(path: Path) -> int:
    total = 0
    if not path.exists():
        return 0
    for root, _, files in os.walk(path):
        for f in files:
            total += (Path(root) / f).stat().st_size
    return total


def find_sources(source: Path) -> tuple[Path, Path | None]:
    if source.is_file():
        return source, find_child_ci(source.parent, "music", want_dir=True)

    image = find_child_ci(source, "game.gog", want_dir=False)
    if image is None:
        sub = find_child_ci(source, "ignition", want_dir=True)
        if sub is not None:
            image = find_child_ci(sub, "game.gog", want_dir=False)
    music = find_child_ci(source, "music", want_dir=True)
    if image is not None:
        return image, find_child_ci(image.parent, "music", want_dir=True) or music

    data = source
    if find_child_ci(data, "levels", want_dir=True) is None:
        data = find_child_ci(source, "data", want_dir=True)
    if data is None or find_child_ci(data, "levels", want_dir=True) is None:
        raise ValueError(f"{source} does not contain game.gog or LEVELS/")
    return data, music


def check_destination(target: Path, sources: list[Path]) -> None:
    def contains(parent: Path, child: Path) -> bool:
        # A mounted FAT card can resolve different spellings to the same directory.
        return child.is_relative_to(parent) or (
            parent.exists()
            and any(p.exists() and p.samefile(parent) for p in (child, *child.parents))
        )

    resolved = target.resolve()
    for src in sources:
        source = src.resolve()
        if contains(source, resolved) or contains(resolved, source):
            raise ValueError(f"Input {source} and output {resolved} overlap")
    if target.is_symlink() or (target.exists() and not target.is_dir()):
        raise ValueError(f"Expected a directory at {target}, got a symlink or file")


def keep_extra_file(src: str, dst: str) -> None:
    if not os.path.exists(dst):
        shutil.copy2(src, dst)


def install_staged(staging: Path, out_dir: Path, force: bool) -> None:
    # Rollback directories must survive TemporaryDirectory cleanup if recovery fails.
    replacements = []
    for name in ("data", "music"):
        staged = staging / name
        if not staged.is_dir():
            continue
        target = out_dir / name
        backup = out_dir / f".{name}.previous"
        if backup.exists() or backup.is_symlink():
            raise ValueError(f"Recover {backup} from the previous interrupted install first")
        if target.exists() and (name == "music" or not force):
            shutil.copytree(target, staged, dirs_exist_ok=True, symlinks=True,
                            copy_function=keep_extra_file)
        replacements.append((staged, target, backup))

    moved = []
    try:
        for staged, target, backup in replacements:
            if target.exists():
                target.rename(backup)
            moved.append((staged, target, backup))
            staged.rename(target)
    except BaseException:
        for staged, target, backup in reversed(moved):
            if target.exists():
                target.rename(staged)
            if backup.exists():
                backup.rename(target)
        raise
    for _, _, backup in moved:
        if backup.exists():
            shutil.rmtree(backup)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Extract and validate retail Ignition assets for Racing Dynamite 3DS."
    )
    parser.add_argument(
        "source",
        help="Path to GOG Ignition directory, game.gog/ISO/BIN image, or extracted data/ directory.",
    )
    dest_group = parser.add_mutually_exclusive_group()
    dest_group.add_argument(
        "--out",
        type=Path,
        help="Output directory (e.g. /run/media/$USER/3DS/3ds/RacingDynamite). Defaults to build/3ds-assets.",
    )
    dest_group.add_argument(
        "--azahar",
        action="store_true",
        help="Write directly to Azahar's configured virtual SD card (<sdmc>/3ds/RacingDynamite).",
    )
    parser.add_argument(
        "--skip-music",
        action="store_true",
        help="Skip copying/converting soundtrack tracks.",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Replace data/ after validation, discarding extra files in the old data/.",
    )
    args = parser.parse_args(argv)

    source = Path(args.source).expanduser().resolve()
    if not source.exists():
        print(f"Error: source not found: {source}", file=sys.stderr)
        return 1

    if args.azahar:
        out_dir = resolve_azahar_sdmc() / "3ds/RacingDynamite"
    elif args.out is not None:
        out_dir = args.out.expanduser().resolve()
    else:
        out_dir = Path(__file__).resolve().parents[1] / "build/3ds-assets"

    data_out = out_dir / "data"
    music_out = out_dir / "music"
    profile_out = out_dir / "profile"

    print(f"Source: {source}")
    print(f"Target: {out_dir}")
    try:
        data_src, music_src = find_sources(source)
        sources = [data_src]
        if not args.skip_music and music_src is not None:
            sources.append(music_src)
            check_destination(music_out, sources)
        check_destination(data_out, sources)

        out_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=out_dir, prefix=".prepare-") as work:
            staging = Path(work)
            staged_data = staging / "data"
            if data_src.is_file():
                extracted = extract_iso_image(data_src, staged_data)
            else:
                extracted = copy_data_dir(data_src, staged_data)

            missing = validate_data(staged_data)
            if missing:
                print("Validation FAILED. Missing items:", file=sys.stderr)
                for item in missing:
                    print(f"  - {item}", file=sys.stderr)
                return 1

            music_count = 0
            if not args.skip_music and music_src is not None:
                music_count = import_music(music_src, staging / "music")
            profile_out.mkdir(parents=True, exist_ok=True)
            install_staged(staging, out_dir, args.force)
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1

    data_mb = dir_size_bytes(data_out) / (1024 * 1024)
    music_mb = dir_size_bytes(music_out) / (1024 * 1024)

    print(f"Data files:   {extracted} ({data_mb:.1f} MiB) -> {data_out}")
    print(f"Music tracks: {music_count} ({music_mb:.1f} MiB) -> {music_out}")
    print(f"Profile dir:  {profile_out}")

    print("Validation PASSED (all 7 tracks + core assets present).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
