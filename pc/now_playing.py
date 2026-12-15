"""Windows system-tray companion app for esp32-now-playing.

Sends current Windows media (album art, title, artist) and Antigravity AI
quota (`agy usage --json`) to the ESP32-S3 over USB serial, and handles touch
playback controls (Previous / Play-Pause / Next) sent back from the ESP32.
"""
import asyncio
import ctypes
from datetime import datetime, timezone
from io import BytesIO
import json
import logging
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

import numpy as np
from PIL import Image, ImageDraw, ImageOps
import pystray
import serial
from serial.tools import list_ports
from winsdk.windows.media.control import (
    GlobalSystemMediaTransportControlsSessionManager as Manager,
)
from winsdk.windows.storage.streams import Buffer, InputStreamOptions

ART = 234
USAGE_EVERY = 60  # seconds between `agy usage --json` polls
ESPRESSIF_VID = 0x303A
BRIDGE_VIDS = {0x10C4, 0x1A86, 0x0403}  # CP210x, CH340/CH343, FTDI

CMD_PREV = 0x11
CMD_PLAY = 0x12
CMD_NEXT = 0x13

VK_MEDIA_NEXT_TRACK = 0xB0
VK_MEDIA_PREV_TRACK = 0xB1
VK_MEDIA_PLAY_PAUSE = 0xB3
KEYEVENTF_KEYUP = 0x0002

LOG_PATH = os.path.join(tempfile.gettempdir(), "NowPlayingPC.log")
logging.basicConfig(
    filename=LOG_PATH,
    level=logging.INFO,
    format="%(asctime)s %(message)s",
    datefmt="%H:%M:%S",
    encoding="utf-8",
)
log = logging.getLogger("nowplaying")

_agy_warned = False
_stop_event = threading.Event()
_status_text = "Waiting for ESP32-S3..."
_tray_icon = None
_pending_cmds: list[int] = []


def make_tray_icon(connected: bool) -> Image.Image:
    img = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.ellipse((4, 4, 60, 60), fill=(24, 24, 28, 255), outline=(90, 90, 100, 255), width=2)
    d.ellipse((14, 14, 50, 50), outline=(60, 60, 70, 255), width=2)
    dot = (0, 220, 110, 255) if connected else (255, 170, 0, 255)
    d.ellipse((24, 24, 40, 40), fill=dot)
    return img


def set_status(text: str, connected: bool | None = None):
    global _status_text
    _status_text = text
    log.info("%s", text)
    if _tray_icon is not None:
        _tray_icon.title = f"NowPlaying - {text}"[:120]
        if connected is not None:
            _tray_icon.icon = make_tray_icon(connected)
        try:
            _tray_icon.update_menu()
        except Exception:
            pass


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
            log.info("AI usage: 'agy' CLI not found.")
            _agy_warned = True
        return None
    flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    r = subprocess.run(
        [exe, "usage", "--json"],
        capture_output=True,
        text=True,
        timeout=60,
        creationflags=flags,
    )
    if r.returncode != 0:
        log.warning("agy usage failed: %s", (r.stderr or r.stdout)[:200].strip())
        return None
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError:
        log.warning("agy usage non-JSON: %s", r.stdout[:200])
        return None
    rows = parse_usage_json(data)
    if not rows:
        log.warning("agy usage unrecognized schema: %s", r.stdout[:400])
        return None
    return "\n".join(f"{a}|{b}|{c}" for a, b, c in rows[:4])


def packet(kind: int, payload: bytes) -> bytes:
    return b"\xAA\x55" + bytes([kind]) + struct.pack("<I", len(payload)) + payload


def to_rgb565(data: bytes) -> bytes:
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


def send_media_key(vk: int):
    try:
        ctypes.windll.user32.keybd_event(vk, 0, 0, 0)
        ctypes.windll.user32.keybd_event(vk, 0, KEYEVENTF_KEYUP, 0)
    except Exception as e:
        log.warning("media key failed: %s", e)


async def handle_cmd(cmd: int, mgr):
    s = mgr.get_current_session()
    ok = False
    try:
        if s is not None:
            if cmd == CMD_PREV:
                ok = await s.try_skip_previous_async()
            elif cmd == CMD_PLAY:
                ok = await s.try_toggle_play_pause_async()
            elif cmd == CMD_NEXT:
                ok = await s.try_skip_next_async()
    except Exception as e:
        log.warning("winsdk media control error: %s", e)
    if not ok:
        vk = {CMD_PREV: VK_MEDIA_PREV_TRACK, CMD_PLAY: VK_MEDIA_PLAY_PAUSE, CMD_NEXT: VK_MEDIA_NEXT_TRACK}.get(cmd)
        if vk is not None:
            send_media_key(vk)
    log.info("Touch cmd 0x%02X handled (winsdk=%s)", cmd, ok)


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


def drain_touch_cmds(ser: serial.Serial):
    while ser.in_waiting > 0:
        b = ser.read(1)
        if not b:
            break
        v = b[0]
        if v in (CMD_PREV, CMD_PLAY, CMD_NEXT):
            _pending_cmds.append(v)


def send_packet(ser: serial.Serial, kind: int, payload: bytes) -> bool:
    drain_touch_cmds(ser)
    ser.write(packet(kind, payload))
    ser.flush()
    deadline = time.monotonic() + 0.6
    while time.monotonic() < deadline:
        b = ser.read(1)
        if not b:
            break
        v = b[0]
        if v == 0x06:
            return True
        if v in (CMD_PREV, CMD_PLAY, CMD_NEXT):
            _pending_cmds.append(v)
    return False


def send_art(ser: serial.Serial, rgb565: bytes):
    strip = 26
    row_bytes = ART * 2
    for y in range(0, ART, strip):
        if _stop_event.is_set():
            return
        h = min(strip, ART - y)
        chunk = rgb565[y * row_bytes : (y + h) * row_bytes]
        send_packet(ser, 6, struct.pack("<HH", y, h) + chunk)


def read_active_ai() -> tuple[int, str]:
    """Detect active Antigravity conversations (`agy conversations list`) and running AI apps."""
    flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    active_titles: list[str] = []
    exe = find_agy()
    if exe:
        try:
            r = subprocess.run(
                [exe, "conversations", "list", "--limit", "0"],
                capture_output=True,
                text=True,
                timeout=15,
                creationflags=flags,
            )
            if r.returncode == 0:
                for line in r.stdout.splitlines():
                    # Columns: ID  SIZE  MODIFIED  STATUS  TITLE
                    parts = line.split()
                    if len(parts) >= 6 and parts[4].lower() == "active":
                        # Extract title after "active"
                        idx = line.find("active")
                        title = line[idx + 6 :].strip() if idx >= 0 else ""
                        if not title or title == "(untitled)":
                            title = "Antigravity"
                        active_titles.append(title)
        except Exception as e:
            log.warning("agy conversations list error: %s", e)

    if active_titles:
        shown = ", ".join(active_titles[:2])
        if len(active_titles) > 2:
            shown += f" +{len(active_titles) - 2}"
        return len(active_titles), f"Active({len(active_titles)}): {shown}"

    # Fallback: check running Windows AI desktop/CLI apps
    known = {
        "antigravity.exe": "Antigravity",
        "claude.exe": "Claude",
        "cursor.exe": "Cursor",
        "ollama.exe": "Ollama",
        "lm studio.exe": "LM Studio",
        "codex.exe": "Codex",
    }
    found: list[str] = []
    try:
        r = subprocess.run(
            ["tasklist", "/FO", "CSV", "/NH"],
            capture_output=True,
            text=True,
            timeout=10,
            creationflags=flags,
        )
        if r.returncode == 0:
            seen = set()
            for line in r.stdout.splitlines():
                if not line.startswith('"'):
                    continue
                name = line.split('"', 2)[1].lower()
                if name in known and name not in seen:
                    seen.add(name)
                    found.append(known[name])
    except Exception:
        pass

    if found:
        return len(found), "Running: " + ", ".join(found[:3])
    return 0, "AI Idle"


async def run_session(ser: serial.Serial, mgr, port: str):
    last = None
    was_playing = None
    next_usage = 0.0
    next_active = 0.0
    next_media = 0.0
    cached_usage = ""
    cached_active = "@ACTIVE|0|AI Idle"
    last_sent_panel = None

    while not _stop_event.is_set():
        drain_touch_cmds(ser)
        while _pending_cmds:
            cmd = _pending_cmds.pop(0)
            await handle_cmd(cmd, mgr)

        now = time.time()
        panel_dirty = False
        if now >= next_usage:
            next_usage = now + USAGE_EVERY
            usage = await asyncio.to_thread(read_usage)
            if usage:
                cached_usage = usage
                panel_dirty = True

        if now >= next_active:
            next_active = now + 10.0
            cnt, info = await asyncio.to_thread(read_active_ai)
            cached_active = f"@ACTIVE|{cnt}|{info}"
            panel_dirty = True

        if panel_dirty:
            payload_txt = f"{cached_active}\n{cached_usage}" if cached_usage else cached_active
            if payload_txt != last_sent_panel:
                last_sent_panel = payload_txt
                send_packet(ser, 4, payload_txt.encode("utf-8"))

        if now >= next_media:
            next_media = now + 0.5
            s = mgr.get_current_session()
            is_playing = bool(s and s.get_playback_info().playback_status == 4)
            if is_playing != was_playing:
                was_playing = is_playing
                send_packet(ser, 5, bytes([1 if is_playing else 0]))
                last = None
                if not is_playing:
                    set_status(f"Connected ({port}) - AI Usage", connected=True)
            if s and is_playing:
                p = await s.try_get_media_properties_async()
                key = (p.title, p.artist)
                if key != last:
                    last = key
                    set_status(f"{p.title} - {p.artist}", connected=True)
                    send_packet(ser, 1, f"{p.title}\n{p.artist}".encode("utf-8"))
                    try:
                        art = to_rgb565(await read_thumb(p.thumbnail))
                        send_art(ser, art)
                    except Exception:
                        send_packet(ser, 3, b"")
        await asyncio.sleep(0.05)


def probe_port(port: str):
    ser = open_serial(port)
    for _ in range(3):
        if send_packet(ser, 7, b""):
            return ser
    ser.close()
    return None


async def worker_main(fixed_port: str | None):
    mgr = await Manager.request_async()
    waiting_logged = False
    while not _stop_event.is_set():
        ser = None
        port = None
        if fixed_port:
            port = fixed_port
            try:
                ser = open_serial(port)
                send_packet(ser, 7, b"")
            except serial.SerialException as e:
                log.warning("Cannot open %s: %s", port, e)
                ser = None
        else:
            for info in candidate_ports():
                if _stop_event.is_set():
                    return
                try:
                    s = probe_port(info.device)
                    if s is not None:
                        ser = s
                        port = info.device
                        break
                except serial.SerialException:
                    continue
        if ser is None:
            if not waiting_logged:
                set_status("Waiting for ESP32-S3...", connected=False)
                waiting_logged = True
            await asyncio.sleep(2)
            continue
        waiting_logged = False
        set_status(f"Connected ({port})", connected=True)
        try:
            await run_session(ser, mgr, port)
        except serial.SerialException as e:
            set_status(f"Disconnected ({port}), reconnecting...", connected=False)
            log.warning("Serial disconnected: %s", e)
        except Exception as e:
            log.exception("Worker error: %s", e)
        finally:
            try:
                ser.close()
            except Exception:
                pass
        await asyncio.sleep(2)


def run_tray(fixed_port: str | None):
    global _tray_icon

    t = threading.Thread(target=lambda: asyncio.run(worker_main(fixed_port)), daemon=True)
    t.start()

    def on_open_log(icon, item):
        try:
            os.startfile(LOG_PATH)
        except Exception:
            pass

    def on_quit(icon, item):
        _stop_event.set()
        icon.stop()

    menu = pystray.Menu(
        pystray.MenuItem(lambda item: _status_text, None, enabled=False),
        pystray.Menu.SEPARATOR,
        pystray.MenuItem("Open Log", on_open_log),
        pystray.MenuItem("Quit", on_quit),
    )
    _tray_icon = pystray.Icon("NowPlayingPC", make_tray_icon(False), "NowPlaying - Starting...", menu)
    _tray_icon.run()


if __name__ == "__main__":
    fixed = sys.argv[1] if len(sys.argv) >= 2 else None
    run_tray(fixed)
