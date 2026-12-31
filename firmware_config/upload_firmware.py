#!/usr/bin/env python3
"""Upload a FluidNC YAML config file over HTTP, verify it byte-for-byte, and reboot the controller.

Usage:
    python firmware_config/upload_firmware.py
    python firmware_config/upload_firmware.py --file firmware_config/tmc2209_dekscope_xyzz.yaml --host fluidnc.local
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from pathlib import Path


DEFAULT_HOST = "fluidnc.local"
DEFAULT_CONFIG = Path(__file__).resolve().parent / "tmc2209_dekscope_xyzz.yaml"


def http_get(url: str, timeout: float = 8.0) -> bytes:
    req = urllib.request.Request(url, method="GET")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def fluidnc_command(base_url: str, cmd: str, timeout: float = 8.0) -> str:
    url = f"{base_url}/command?plain={urllib.parse.quote(cmd, safe='')}"
    return http_get(url, timeout=timeout).decode("utf-8", errors="replace")


def upload_file(base_url: str, local_path: Path, remote_name: str, timeout: float = 15.0) -> dict:
    data = local_path.read_bytes()
    boundary = f"----FluidNCUpload{uuid.uuid4().hex}"
    parts = [
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="path"\r\n\r\n'
        f"/\r\n".encode("utf-8"),
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="/{remote_name}S"\r\n\r\n'
        f"{len(data)}\r\n".encode("utf-8"),
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="myfile[]"; filename="/{remote_name}"\r\n'
        f"Content-Type: application/octet-stream\r\n\r\n".encode("utf-8")
        + data
        + b"\r\n",
        f"--{boundary}--\r\n".encode("utf-8"),
    ]
    body = b"".join(parts)

    req = urllib.request.Request(
        f"{base_url}/files",
        data=body,
        method="POST",
        headers={
            "Content-Type": f"multipart/form-data; boundary={boundary}",
            "Content-Length": str(len(body)),
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8", errors="replace")
    try:
        return json.loads(raw)
    except json.JSONDecodeError:
        return {"raw": raw}


def verify_upload(base_url: str, local_path: Path, remote_name: str) -> None:
    local_bytes = local_path.read_bytes()
    remote_bytes = http_get(f"{base_url}/{urllib.parse.quote(remote_name)}", timeout=10.0)
    local_sha = hashlib.sha256(local_bytes).hexdigest()
    remote_sha = hashlib.sha256(remote_bytes).hexdigest()
    if local_bytes != remote_bytes:
        raise RuntimeError(
            f"Verification mismatch! local={len(local_bytes)}B ({local_sha[:12]}), "
            f"remote={len(remote_bytes)}B ({remote_sha[:12]})"
        )
    print(f"Verified byte-for-byte: {len(remote_bytes)} bytes, sha256={remote_sha[:16]}...")


def reboot_and_wait(base_url: str, wait_timeout: float = 30.0) -> str:
    print("Sending $Bye to reset FluidNC...")
    try:
        resp = fluidnc_command(base_url, "$Bye", timeout=4.0).strip()
        if resp:
            print(f"  $Bye response: {resp}")
    except (urllib.error.URLError, TimeoutError, OSError):
        # Expected if the ESP32 drops the socket mid-reboot.
        print("  Connection closed during reboot (expected).")

    time.sleep(2.5)
    deadline = time.monotonic() + wait_timeout
    last_err: Exception | None = None
    while time.monotonic() < deadline:
        try:
            startup = fluidnc_command(base_url, "$SS", timeout=4.0)
            if startup.strip():
                return startup
        except Exception as exc:
            last_err = exc
        time.sleep(1.0)
    raise RuntimeError(f"FluidNC did not come back online within {wait_timeout:.0f}s (last error: {last_err})")


def main() -> int:
    parser = argparse.ArgumentParser(description="Upload FluidNC YAML config, verify, and reboot.")
    parser.add_argument(
        "-f",
        "--file",
        type=Path,
        default=DEFAULT_CONFIG,
        help=f"Local YAML config file to upload (default: {DEFAULT_CONFIG.name})",
    )
    parser.add_argument(
        "--host",
        default=DEFAULT_HOST,
        help=f"FluidNC hostname or IP (default: {DEFAULT_HOST})",
    )
    parser.add_argument(
        "--remote-name",
        default=None,
        help="Destination filename on FluidNC flash (default: local file's basename)",
    )
    parser.add_argument(
        "--no-reset",
        action="store_true",
        help="Upload and verify without rebooting the controller",
    )
    args = parser.parse_args()

    local_path = args.file.resolve()
    if not local_path.is_file():
        print(f"ERROR: Config file not found: {local_path}", file=sys.stderr)
        return 1

    remote_name = args.remote_name or local_path.name
    base_url = args.host if args.host.startswith(("http://", "https://")) else f"http://{args.host}"
    base_url = base_url.rstrip("/")

    print(f"Uploading {local_path} -> {base_url}/{remote_name} ({local_path.stat().st_size} bytes)...")
    res = upload_file(base_url, local_path, remote_name)
    status = res.get("status", "unknown")
    print(f"Upload response status: {status}")

    verify_upload(base_url, local_path, remote_name)

    if args.no_reset:
        print("Skipping reset (--no-reset).")
        return 0

    startup = reboot_and_wait(base_url)
    print("\nFluidNC is back online! Startup log ($SS):")
    for line in startup.strip().splitlines():
        print(f"  {line}")

    if any("ERR:" in line or "[MSG:ERR" in line for line in startup.splitlines()):
        print("\nWARNING: Startup log contains error messages — inspect above!", file=sys.stderr)
        return 2

    # Print active X/Y/Z acceleration & rate settings to confirm config took effect
    try:
        cfg_dump = fluidnc_command(base_url, "$CD", timeout=8.0)
        interesting = ("steps_per_mm", "max_rate_mm_per_min", "acceleration_mm_per_sec2", "run_amps", "hold_amps", "microsteps", "run_mode")
        print("\nActive config summary ($CD):")
        cur_axis = ""
        for raw_line in cfg_dump.splitlines():
            s = raw_line.strip()
            if s in ("x:", "y:", "z:"):
                cur_axis = s[0].upper()
            elif any(s.startswith(k + ":") for k in interesting):
                print(f"  [{cur_axis or 'SYS'}] {s}")
    except Exception as exc:
        print(f"\nNote: could not dump active config ($CD): {exc}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
