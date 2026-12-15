"""Envia cancion actual de Windows (Spotify, YouTube Music, etc.) al ESP32.

pip install pyserial pillow numpy winsdk
python now_playing.py COM5
"""
import asyncio
from datetime import datetime, timezone
import json
import os
import shutil
import subprocess
import time
import struct
import sys

import numpy as np
import serial
from serial.tools import list_ports
from PIL import Image, ImageOps
from io import BytesIO
from winsdk.windows.media.control import (
    GlobalSystemMediaTransportControlsSessionManager as Manager,
)
from winsdk.windows.storage.streams import Buffer, InputStreamOptions

ART = 466
USAGE_EVERY = 60  # segundos entre consultas de `agy usage`
ESPRESSIF_VID = 0x303A
BRIDGE_VIDS = {0x10C4, 0x1A86, 0x0403}  # CP210x, CH340/CH343, FTDI
_agy_warned = False


def find_agy() -> str | None:
    exe = shutil.which("agy")
    if exe:
        return exe
    local = os.environ.get("LOCALAPPDATA")
    if local:
        cand = os.path.join(local, "agy", "bin", "agy.exe")
        if os.path.isfile(cand):
            return cand
    return None


def _fmt_reset(iso_str: str) -> str:
    if not iso_str:
        return ""
    try:
        dt = datetime.fromisoformat(iso_str.replace("Z", "+00:00"))
        secs = int((dt - datetime.now(timezone.utc)).total_seconds())
        if secs <= 0:
            return "Resetting soon"
        days, rem = divmod(secs, 86400)
        hrs, rem = divmod(rem, 3600)
        mins = rem // 60
        if days > 0:
            return f"Resets in {days}d {hrs}h"
        if hrs > 0:
            return f"Resets in {hrs}h {mins}m"
        return f"Resets in {mins}m"
    except Exception:
        return iso_str


def parse_usage_json(data: dict) -> list[tuple[str, int, str]]:
    rows = []
    groups = data.get("command", {}).get("data", {}).get("groups")
    if isinstance(groups, list):
        for g in groups:
            gname = str(g.get("name", "")).strip()
            gname = gname.replace(" Models", "").replace(" models", "").replace(" and ", "/")
            for b in g.get("buckets", []):
                win = str(b.get("window", "")).strip()
                win_lbl = "5h" if win == "5h" else ("Weekly" if win == "weekly" else win)
                frac = b.get("remaining_fraction")
                if isinstance(frac, (int, float)):
                    pct = max(0, min(100, round(frac * 100)))
                    reset = _fmt_reset(str(b.get("reset_time", "")))
                    rows.append((f"{gname} ({win_lbl})".strip(), pct, reset))
    return rows


def read_usage():
    global _agy_warned
    exe = find_agy()
    if not exe:
        if not _agy_warned:
            print("AI usage: 'agy' CLI not found. Install Antigravity CLI and run 'agy' to sign in.")
            _agy_warned = True
        return None
    r = subprocess.run([exe, "usage", "--json"], capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        print("agy usage failed:", (r.stderr or r.stdout)[:200].strip())
        return None
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError:
        print("agy usage: salida no JSON:", r.stdout[:200])
        return None
    rows = parse_usage_json(data)
    if not rows:
        print("agy usage: esquema no reconocido, JSON crudo:", r.stdout[:500])
        return None
    return "\n".join(f"{a}|{b}|{c}" for a, b, c in rows[:5])


def packet(kind: int, payload: bytes) -> bytes:
    return b"\xAA\x55" + bytes([kind]) + struct.pack("<I", len(payload)) + payload


def to_rgb565(data: bytes) -> bytes:
    # Center-crop 16:9 thumbnails into a clean 466x466 square for the round screen
    img = ImageOps.fit(Image.open(BytesIO(data)).convert("RGB"), (ART, ART), Image.LANCZOS)
    a = np.asarray(img, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype("<u2").tobytes()


async def read_thumb(ref):
    if ref is None:
        return None
    stream = await ref.open_read_async()
    buf = Buffer(stream.size)
    await stream.read_async(buf, buf.capacity, InputStreamOptions.READ_AHEAD)
    return bytes(memoryview(buf))


def candidate_ports():
    ports = list(list_ports.comports())
    esp = [p for p in ports if p.vid == ESPRESSIF_VID]
    bridges = [
        p for p in ports
        if p not in esp and (
            p.vid in BRIDGE_VIDS
            or any(k in (p.description or "").upper() for k in ("ESP32", "JTAG", "CH340", "CP210"))
        )
    ]
    return esp + bridges


def open_serial(port: str) -> serial.Serial:
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.5
    ser.write_timeout = 10
    ser.dtr = True
    ser.rts = False
    ser.open()
    return ser


def send_packet(ser: serial.Serial, kind: int, payload: bytes) -> bool:
    ser.reset_input_buffer()
    ser.write(packet(kind, payload))
    ser.flush()
    ack = ser.read(1)
    return ack == b"\x06"


def send_art(ser: serial.Serial, rgb565: bytes):
    strip = 16
    row_bytes = ART * 2
    for y in range(0, ART, strip):
        h = min(strip, ART - y)
        chunk = rgb565[y * row_bytes : (y + h) * row_bytes]
        send_packet(ser, 6, struct.pack("<HH", y, h) + chunk)


async def run_session(ser: serial.Serial, mgr):
    last = None
    was_playing = None
    next_usage = 0.0
    while True:
        if time.time() >= next_usage:
            next_usage = time.time() + USAGE_EVERY
            usage = await asyncio.to_thread(read_usage)
            if usage:
                send_packet(ser, 4, usage.encode("utf-8"))
        s = mgr.get_current_session()
        # PlaybackStatus 4 = PLAYING
        is_playing = bool(s and s.get_playback_info().playback_status == 4)
        if is_playing != was_playing:
            was_playing = is_playing
            send_packet(ser, 5, bytes([1 if is_playing else 0]))
            last = None  # al volver a sonar, reenviar portada y texto
        if s and is_playing:
            p = await s.try_get_media_properties_async()
            key = (p.title, p.artist)
            if key != last:
                last = key
                print("Now playing:", p.title, "-", p.artist)
                send_packet(ser, 1, f"{p.title}\n{p.artist}".encode("utf-8"))
                try:
                    art = to_rgb565(await read_thumb(p.thumbnail))
                    send_art(ser, art)
                except Exception:
                    send_packet(ser, 3, b"")
        await asyncio.sleep(1)


def probe_port(port: str):
    ser = open_serial(port)
    for _ in range(3):
        if send_packet(ser, 7, b""):
            return ser
    ser.close()
    return None


async def main(fixed_port: str | None):
    mgr = await Manager.request_async()
    waiting_printed = False
    while True:
        ser = None
        port = None
        desc = "manual"
        if fixed_port:
            port = fixed_port
            try:
                ser = open_serial(port)
                ok = send_packet(ser, 7, b"")
                print(f"Connected to {port} (handshake {'OK' if ok else 'no ACK'})")
            except serial.SerialException as e:
                print(f"Cannot open {port}: {e}")
                ser = None
        else:
            cands = candidate_ports()
            for info in cands:
                vid = f"{info.vid:04X}" if info.vid else "----"
                pid = f"{info.pid:04X}" if info.pid else "----"
                d = f"{info.description} VID={vid} PID={pid}"
                try:
                    s = probe_port(info.device)
                    if s is not None:
                        ser = s
                        port = info.device
                        desc = d
                        print(f"Connected to {port} ({desc}) - handshake OK")
                        break
                except serial.SerialException:
                    continue
        if ser is None:
            if not waiting_printed:
                print("Waiting for NowPlaying ESP32-S3... (plug in USB)")
                waiting_printed = True
            await asyncio.sleep(2)
            continue
        waiting_printed = False
        try:
            await run_session(ser, mgr)
        except serial.SerialException as e:
            print(f"Serial disconnected ({port}): {e}. Reconnecting...")
        except Exception as e:
            print("Error:", e)
        finally:
            try:
                ser.close()
            except Exception:
                pass
        await asyncio.sleep(2)


if __name__ == "__main__":
    fixed = sys.argv[1] if len(sys.argv) >= 2 else None
    try:
        asyncio.run(main(fixed))
    except KeyboardInterrupt:
        pass

