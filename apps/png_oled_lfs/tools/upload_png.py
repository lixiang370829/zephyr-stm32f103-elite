#!/usr/bin/env python3
"""
Upload a 128x64 PNG file over UART (USART1 115200 8N1) into W25Q128 LittleFS (/lfs).

Usage:
  python3 apps/png_oled_lfs/tools/upload_png.py /dev/ttyUSB0 my_image.png
  python3 apps/png_oled_lfs/tools/upload_png.py COM3 my_image.png --name logo.png
  python3 apps/png_oled_lfs/tools/upload_png.py /dev/ttyUSB0 big_photo.png --resize

Requirements:
  - pyserial (`pip install pyserial`, already installed in .venv or Windows Python)
  - Optional: pillow (`pip install pillow`) only if using `--resize` to auto-scale to 128x64
"""

import argparse
import base64
import io
import os
import struct
import sys
import time
import zlib

try:
    import serial
except ImportError:
    print("ERROR: pyserial is required. Install via `pip install pyserial`.", file=sys.stderr)
    sys.exit(1)

PNG_SIG = b"\x89PNG\r\n\x1a\n"
CHUNK_RAW_BYTES = 90  # 90 raw bytes -> 120 Base64 chars (fits comfortably in 256B Shell line)


def parse_png_dims(data: bytes) -> tuple[int, int, int, int]:
    if len(data) < 29 or data[:8] != PNG_SIG or data[12:16] != b"IHDR":
        raise ValueError("Not a valid PNG file")
    w, h, bd, ct = struct.unpack(">IIBB", data[16:26])
    return w, h, bd, ct


def load_png_bytes(path: str, auto_resize: bool) -> bytes:
    with open(path, "rb") as f:
        data = f.read()

    if auto_resize:
        try:
            from PIL import Image
        except ImportError:
            raise RuntimeError("--resize requires Pillow (`pip install pillow`)")
        img = Image.open(io.BytesIO(data)).convert("L").resize((128, 64), Image.Resampling.LANCZOS)
        buf = io.BytesIO()
        img.save(buf, format="PNG", optimize=True)
        return buf.getvalue()

    w, h, bd, ct = parse_png_dims(data)
    if (w, h) != (128, 64):
        raise ValueError(
            f"PNG size is {w}x{h}, but target firmware expects fixed 128x64. "
            f"Pass `--resize` (requires Pillow) or resize it to 128x64 first."
        )
    return data


def send_cmd_wait(ser: serial.Serial, cmd: str, expect_prefix: str, timeout: float = 5.0) -> str:
    ser.reset_input_buffer()
    ser.write((cmd + "\r\n").encode("ascii"))
    ser.flush()

    deadline = time.monotonic() + timeout
    lines: list[str] = []
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        line = raw.decode("utf-8", errors="replace").strip()
        # Strip ANSI escape codes if any
        if "\x1b[" in line:
            import re
            line = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", line).strip()
        if not line:
            continue
        lines.append(line)
        if expect_prefix in line:
            return line
        if "ERR " in line or "UP_OK SAVED" in line:
            raise RuntimeError(f"Board returned error: {line}")
    raise TimeoutError(f"Timed out waiting for '{expect_prefix}'. Received: {lines[-5:]}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Upload a 128x64 PNG to STM32 W25Q128 LittleFS over UART Shell")
    ap.add_argument("port", help="Serial port (e.g. /dev/ttyUSB0 or COM3)")
    ap.add_argument("png_file", help="Local PNG file path")
    ap.add_argument("--baud", type=int, default=115200, help="Baud rate (default: 115200)")
    ap.add_argument("--name", help="Target filename in /lfs (default: basename of png_file, must end with .png)")
    ap.add_argument("--resize", action="store_true", help="Auto-convert & resize image to 128x64 grayscale PNG (requires Pillow)")
    args = ap.parse_args()

    try:
        data = load_png_bytes(args.png_file, args.resize)
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    target_name = args.name or os.path.basename(args.png_file)
    if not target_name.lower().endswith(".png") or "/" in target_name or len(target_name) >= 32:
        print("ERROR: --name must be a valid filename (<32 chars, no '/', ending in .png)", file=sys.stderr)
        return 1

    w, h, bd, ct = parse_png_dims(data)
    crc = zlib.crc32(data) & 0xFFFFFFFF
    print(f"Uploading {args.png_file} -> /lfs/{target_name} ({w}x{h}, ct={ct}, bd={bd}, {len(data)} bytes, CRC32={crc:08X})")

    # Keep RTS=False/DTR=False so ALIENTEK CH340G auto-ISP circuit (Q2/Q3)
    # does not pull BOOT0=1 or RESET=0 while opening the serial port.
    ser = serial.Serial()
    ser.port = args.port
    ser.baudrate = args.baud
    ser.timeout = 0.5
    ser.rts = False
    ser.dtr = False
    with ser:
        ser.open()
        ser.rts = False
        ser.dtr = False
        # Wake shell prompt
        ser.write(b"\r\n")
        ser.flush()
        time.sleep(0.15)

        t0 = time.monotonic()
        send_cmd_wait(ser, f"png up_start {target_name}", "UP_OK START")

        sent = 0
        total = len(data)
        for off in range(0, total, CHUNK_RAW_BYTES):
            chunk = data[off:off + CHUNK_RAW_BYTES]
            b64 = base64.b64encode(chunk).decode("ascii")
            send_cmd_wait(ser, f"png up_chunk {b64}", "UP_OK CHUNK")
            sent += len(chunk)
            pct = (sent * 100) // total
            print(f"\r  Progress: {sent}/{total} bytes ({pct}%)", end="", flush=True)

        print()
        done_line = send_cmd_wait(ser, f"png up_end {crc:08X}", "UP_OK DONE", timeout=8.0)
        dt = time.monotonic() - t0
        print(f"SUCCESS ({dt:.2f}s): {done_line}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
