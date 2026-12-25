#!/usr/bin/env python3
"""Upload RacingDynamite.3dsx via 3dslink and optionally stream live TCP logs & screenshots.

Replaces `3dslink -s`, which ignores upload failures, lacks SO_REUSEADDR,
and ignores SIGINT when run as PID 1 inside a container.
"""

from __future__ import annotations

import argparse
import errno
import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

DEFAULT_IMAGE = "docker.io/devkitpro/devkitarm:20260610"
DEFAULT_PORT = 17491
DEFAULT_TIMEOUT = 45.0
CONNECT_HINT_DELAY = 8.0
MAX_FRAME_BYTES = 2 * 1024 * 1024

_stop_requested = False


def _handle_signal(signum: int, _frame: object) -> None:
    global _stop_requested
    _stop_requested = True


def _terminate_proc(proc: subprocess.Popen[bytes] | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        proc.terminate()
    except OSError:
        return
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return
        time.sleep(0.05)
    try:
        proc.kill()
        proc.wait(timeout=2.0)
    except (OSError, subprocess.TimeoutExpired):
        pass


def _png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type)
    crc = zlib.crc32(data, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def _encode_png_from_3ds_bgr24(raw: bytes, fb_w: int, fb_h: int) -> tuple[bytes, int, int]:
    """Rotate native 3DS portrait BGR24 framebuffer (fb_w x fb_h) 90 deg CW into RGB24 PNG."""
    out_w = fb_h
    out_h = fb_w
    row_stride = out_w * 3
    scanlines = bytearray(out_h * (1 + row_stride))
    mv = memoryview(raw)
    pos = 0
    for y in range(out_h):
        scanlines[pos] = 0  # PNG filter type 0 (None)
        pos += 1
        src_col = (out_h - 1) - y
        for x in range(out_w):
            off = (x * fb_w + src_col) * 3
            scanlines[pos] = mv[off + 2]      # R
            scanlines[pos + 1] = mv[off + 1]  # G
            scanlines[pos + 2] = mv[off]      # B
            pos += 3

    ihdr = struct.pack(">IIBBBBB", out_w, out_h, 8, 2, 0, 0, 0)
    idat = zlib.compress(bytes(scanlines), level=6)
    png = b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", idat) + _png_chunk(b"IEND", b"")
    return png, out_w, out_h


def _sanitize_tag(tag: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_-]+", "_", tag).strip("_")
    return cleaned[:64] if cleaned else "frame"


def _open_listener(port: int) -> socket.socket:
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("0.0.0.0", port))
        srv.listen(4)
        srv.setblocking(False)
    except OSError as exc:
        srv.close()
        if exc.errno == errno.EADDRINUSE:
            print(
                f"[host] Port {port} is already in use by another process.\n"
                f"[host] Check with: ss -ltnp 'sport = :{port}'",
                file=sys.stderr,
                flush=True,
            )
        else:
            print(f"[host] Failed to bind TCP 0.0.0.0:{port}: {exc}", file=sys.stderr, flush=True)
        raise
    return srv


def _run_upload(image: str, project_dir: str, ip: str, rel_file: str, timeout: float) -> int:
    cmd = [
        "podman",
        "run",
        "--rm",
        "--init",
        "--network",
        "host",
        "--volume",
        f"{project_dir}:/workspace",
        "--workdir",
        "/workspace",
        image,
        "/opt/devkitpro/tools/bin/3dslink",
        "-a",
        ip,
        rel_file,
    ]
    proc = subprocess.Popen(cmd)
    deadline = time.monotonic() + timeout
    try:
        while True:
            rc = proc.poll()
            if rc is not None:
                return rc
            if _stop_requested:
                print("\n[host] Upload interrupted.", file=sys.stderr, flush=True)
                _terminate_proc(proc)
                return 130
            if time.monotonic() >= deadline:
                print(
                    f"\n[host] Upload timed out after {timeout:.0f}s; aborting.",
                    file=sys.stderr,
                    flush=True,
                )
                _terminate_proc(proc)
                return 124
            time.sleep(0.1)
    finally:
        _terminate_proc(proc)


def _emit_line(line: str, log_fp: object | None) -> None:
    sys.stdout.write(line)
    sys.stdout.flush()
    if log_fp is not None:
        log_fp.write(line)  # type: ignore[attr-defined]
        log_fp.flush()  # type: ignore[attr-defined]


class _StreamDemuxer:
    """Separates plain UTF-8 log lines from inline @RD_FRAME binary screenshot payloads."""

    def __init__(self, screenshots_dir: Path, log_fp: object) -> None:
        self.screenshots_dir = screenshots_dir
        self.log_fp = log_fp
        self.seq = 0
        self.text_buf = bytearray()
        self.in_frame = False
        self.frame_tag = ""
        self.frame_w = 0
        self.frame_h = 0
        self.frame_expected = 0
        self.frame_buf = bytearray()

    def reset_connection(self) -> None:
        if self.text_buf:
            _emit_line(self.text_buf.decode("utf-8", errors="replace") + "\n", self.log_fp)
            self.text_buf.clear()
        self.in_frame = False
        self.frame_buf.clear()
        self.frame_expected = 0

    def feed(self, chunk: bytes) -> None:
        idx = 0
        n = len(chunk)
        while idx < n:
            if self.in_frame:
                need = self.frame_expected - len(self.frame_buf)
                take = min(need, n - idx)
                self.frame_buf.extend(chunk[idx : idx + take])
                idx += take
                if len(self.frame_buf) >= self.frame_expected:
                    self._finish_frame()
            else:
                nl = chunk.find(b"\n", idx)
                if nl == -1:
                    self.text_buf.extend(chunk[idx:])
                    break
                self.text_buf.extend(chunk[idx : nl + 1])
                idx = nl + 1
                raw_line = bytes(self.text_buf)
                self.text_buf.clear()
                if not self._try_start_frame(raw_line):
                    _emit_line(raw_line.decode("utf-8", errors="replace"), self.log_fp)

    def _try_start_frame(self, raw_line: bytes) -> bool:
        if not raw_line.startswith(b"@RD_FRAME "):
            return False
        parts = raw_line.decode("ascii", errors="replace").strip().split()
        if len(parts) != 5:
            return False
        try:
            tag = _sanitize_tag(parts[1])
            fb_w = int(parts[2])
            fb_h = int(parts[3])
            byte_len = int(parts[4])
        except ValueError:
            return False
        if fb_w <= 0 or fb_h <= 0 or byte_len != fb_w * fb_h * 3 or byte_len > MAX_FRAME_BYTES:
            return False
        self.in_frame = True
        self.frame_tag = tag
        self.frame_w = fb_w
        self.frame_h = fb_h
        self.frame_expected = byte_len
        self.frame_buf = bytearray()
        return True

    def _finish_frame(self) -> None:
        raw = bytes(self.frame_buf)
        self.frame_buf.clear()
        self.in_frame = False
        self.seq += 1
        self.screenshots_dir.mkdir(parents=True, exist_ok=True)
        png_bytes, out_w, out_h = _encode_png_from_3ds_bgr24(raw, self.frame_w, self.frame_h)
        out_path = self.screenshots_dir / f"{self.seq:03d}_{self.frame_tag}.png"
        out_path.write_bytes(png_bytes)
        _emit_line(
            f"[host] Saved screenshot: {out_path} ({out_w}x{out_h})\n",
            self.log_fp,
        )


def _serve_logs(srv: socket.socket, port: int, log_path: Path, screenshots_dir: Path) -> int:
    log_path.parent.mkdir(parents=True, exist_ok=True)
    client: socket.socket | None = None
    ever_connected = False
    hint_shown = False
    start_time = time.monotonic()
    watch_stdin = sys.stdin.isatty()

    with log_path.open("w", encoding="utf-8", errors="replace") as log_fp:
        demux = _StreamDemuxer(screenshots_dir, log_fp)
        print(
            f"[host] Listening on TCP 0.0.0.0:{port} "
            f"(logs -> {log_path}, screenshots -> {screenshots_dir}; "
            "SELECT+X on 3DS or 's'+Enter here for screenshot; Ctrl+C to stop)...",
            flush=True,
        )
        try:
            while not _stop_requested:
                read_fds: list[object] = [srv]
                if client is not None:
                    read_fds.append(client)
                if watch_stdin:
                    read_fds.append(sys.stdin)

                try:
                    ready, _, _ = select.select(read_fds, [], [], 0.25)
                except (InterruptedError, OSError):
                    if _stop_requested:
                        break
                    continue

                if not ever_connected and not hint_shown and (time.monotonic() - start_time) >= CONNECT_HINT_DELAY:
                    hint_shown = True
                    print(
                        f"[host] Still waiting for 3DS connection on TCP {port} "
                        "(check firewall if it doesn't connect; SD card backup is at "
                        "sdmc:/3ds/RacingDynamite/debug.log).",
                        flush=True,
                    )

                if watch_stdin and sys.stdin in ready:
                    cmd_line = sys.stdin.readline()
                    if not cmd_line:
                        watch_stdin = False
                    else:
                        cmd = cmd_line.strip().lower()
                        if cmd in ("s", "shot", "screenshot"):
                            if client is None:
                                print("[host] No 3DS connected yet.", flush=True)
                            else:
                                try:
                                    client.sendall(b"S")
                                    print("[host] Requested screenshot from 3DS...", flush=True)
                                except OSError as exc:
                                    print(f"[host] Failed to request screenshot: {exc}", flush=True)

                if srv in ready:
                    try:
                        new_sock, addr = srv.accept()
                    except OSError:
                        new_sock = None
                        addr = ("", 0)
                    if new_sock is not None:
                        if client is not None:
                            demux.reset_connection()
                            try:
                                client.close()
                            except OSError:
                                pass
                        client = new_sock
                        ever_connected = True
                        try:
                            client.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
                            client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        except OSError:
                            pass
                        client.setblocking(False)
                        _emit_line(f"[host] 3DS connected from {addr[0]}:{addr[1]}\n", log_fp)

                if client is not None and client in ready:
                    disconnect_reason: str | None = None
                    try:
                        data = client.recv(8192)
                        if not data:
                            disconnect_reason = "peer closed"
                        else:
                            demux.feed(data)
                    except BlockingIOError:
                        pass
                    except OSError as exc:
                        if exc.errno not in (errno.EAGAIN, errno.EWOULDBLOCK):
                            disconnect_reason = exc.strerror or str(exc)

                    if disconnect_reason is not None:
                        demux.reset_connection()
                        _emit_line(
                            f"[host] 3DS disconnected ({disconnect_reason}). "
                            "Waiting for next connection (Ctrl+C to stop)...\n",
                            log_fp,
                        )
                        try:
                            client.close()
                        except OSError:
                            pass
                        client = None
        finally:
            if client is not None:
                try:
                    client.close()
                except OSError:
                    pass
    print(f"\n[host] Stopped. Log saved to {log_path}.", flush=True)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Upload 3DSX via 3dslink and/or stream live TCP logs & screenshots.")
    parser.add_argument("--image", default=DEFAULT_IMAGE, help="Container image with devkitPro 3dslink")
    parser.add_argument("--project-dir", default=os.getcwd(), help="Workspace root directory")
    parser.add_argument("--ip", help="3DS IPv4 address or hostname")
    parser.add_argument("--file", default="build/3ds/RacingDynamite.3dsx", help="Relative path to .3dsx")
    parser.add_argument("--log", action="store_true", help="Listen for live logs/screenshots on TCP port after upload")
    parser.add_argument("--listen-only", action="store_true", help="Skip upload and only listen for logs/screenshots")
    parser.add_argument("--log-file", help="Destination log file path")
    parser.add_argument("--screenshots-dir", help="Destination directory for streamed PNG screenshots")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="TCP port for 3DS log stream")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT, help="Upload timeout in seconds")
    args = parser.parse_args()

    if not args.listen_only and not args.ip:
        parser.error("--ip is required unless --listen-only is set")

    signal.signal(signal.SIGINT, _handle_signal)
    signal.signal(signal.SIGTERM, _handle_signal)

    project_dir = os.path.abspath(args.project_dir)
    log_path = Path(args.log_file) if args.log_file else Path(project_dir) / "build" / "3ds-device.log"
    screenshots_dir = (
        Path(args.screenshots_dir)
        if args.screenshots_dir
        else Path(project_dir) / "build" / "3ds-screenshots"
    )
    want_logs = args.log or args.listen_only

    srv: socket.socket | None = None
    try:
        if want_logs:
            try:
                srv = _open_listener(args.port)
            except OSError:
                return 1

        if not args.listen_only:
            rc = _run_upload(args.image, project_dir, args.ip, args.file, args.timeout)
            if rc != 0:
                if want_logs and rc not in (124, 130):
                    print(
                        f"[host] Upload failed (exit {rc}); aborting without waiting for logs.",
                        file=sys.stderr,
                        flush=True,
                    )
                return rc

        if want_logs and srv is not None:
            return _serve_logs(srv, args.port, log_path, screenshots_dir)
        return 0
    finally:
        if srv is not None:
            try:
                srv.close()
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
