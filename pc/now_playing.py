"""Windows system-tray companion app for esp32-now-playing (USB + Wi-Fi).

Sends current Windows media (album art, title, artist), Antigravity AI quota
(`agy usage --json`), and active AI status (`agy conversations list` / running
AI apps) to the ESP32-S3 over USB serial or Wi-Fi TCP, and handles touch
playback controls (Previous / Play-Pause / Next) sent back from the ESP32.
"""
import asyncio
import ctypes
from datetime import datetime, timezone
from io import BytesIO
import json
import logging
import os
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox

import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageOps, ImageSequence
import pystray
import serial
from serial.tools import list_ports
from winsdk.windows.media.control import (
    GlobalSystemMediaTransportControlsSessionManager as Manager,
)
from winsdk.windows.storage.streams import Buffer, InputStreamOptions

try:
    import cv2
except Exception:
    cv2 = None

ART = 200
MAX_VID_FRAMES = 48
TEXT_W = 380
TEXT_H = 74
TEXT_SPLIT = 42
USAGE_EVERY = 20  # seconds between `agy usage --json` polls
ESPRESSIF_VID = 0x303A
BRIDGE_VIDS = {0x10C4, 0x1A86, 0x0403}  # CP210x, CH340/CH343, FTDI

TCP_PORT = 5678
UDP_PORT = 5679

CMD_PREV = 0x11
CMD_PLAY = 0x12
CMD_NEXT = 0x13

VK_MEDIA_NEXT_TRACK = 0xB0
VK_MEDIA_PREV_TRACK = 0xB1
VK_MEDIA_PLAY_PAUSE = 0xB3
KEYEVENTF_KEYUP = 0x0002

LOG_PATH = os.path.join(tempfile.gettempdir(), "NowPlayingPC.log")
CONFIG_DIR = os.path.join(os.environ.get("LOCALAPPDATA", tempfile.gettempdir()), "NowPlayingPC")
CONFIG_PATH = os.path.join(CONFIG_DIR, "config.json")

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
_status_text = "Waiting for ESP32-S3 (USB or Wi-Fi)..."
_tray_icon = None
_pending_cmds: list[int] = []
_pending_wifi_creds: tuple[str, str] | None = None
_pending_mode_sync = False
_pending_video_path: str | None = None
_state_lock = threading.Lock()
_display_mode = "cd"  # "cd" or "video"
_video_path: str | None = None


def load_config() -> dict:
    try:
        with open(CONFIG_PATH, "r", encoding="utf-8") as f:
            return json.load(f)
    except Exception:
        return {}


def save_config(cfg: dict):
    try:
        os.makedirs(CONFIG_DIR, exist_ok=True)
        with open(CONFIG_PATH, "w", encoding="utf-8") as f:
            json.dump(cfg, f)
    except Exception as e:
        log.warning("save_config failed: %s", e)


class TransportError(Exception):
    pass


class SerialTransport:
    def __init__(self, ser: serial.Serial, label: str):
        self.ser = ser
        self.label = label

    def write(self, data: bytes):
        try:
            self.ser.write(data)
            self.ser.flush()
        except serial.SerialException as e:
            raise TransportError(str(e)) from e

    def read_nonblocking(self) -> bytes:
        try:
            n = self.ser.in_waiting
            return self.ser.read(n) if n > 0 else b""
        except serial.SerialException as e:
            raise TransportError(str(e)) from e

    def read_one(self, timeout: float) -> bytes:
        try:
            self.ser.timeout = timeout
            return self.ser.read(1)
        except serial.SerialException as e:
            raise TransportError(str(e)) from e

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass


class TcpTransport:
    def __init__(self, sock: socket.socket, label: str):
        self.sock = sock
        self.label = label
        self._buf = bytearray()

    def write(self, data: bytes):
        try:
            self.sock.sendall(data)
        except OSError as e:
            raise TransportError(str(e)) from e

    def read_nonblocking(self) -> bytes:
        out = bytes(self._buf)
        self._buf.clear()
        try:
            r, _, _ = select.select([self.sock], [], [], 0)
            if r:
                chunk = self.sock.recv(256)
                if not chunk:
                    raise TransportError("TCP peer closed")
                out += chunk
        except OSError as e:
            raise TransportError(str(e)) from e
        return out

    def read_one(self, timeout: float) -> bytes:
        if self._buf:
            b = bytes(self._buf[:1])
            del self._buf[:1]
            return b
        try:
            r, _, _ = select.select([self.sock], [], [], timeout)
            if not r:
                return b""
            chunk = self.sock.recv(256)
            if not chunk:
                raise TransportError("TCP peer closed")
            self._buf.extend(chunk)
            b = bytes(self._buf[:1])
            del self._buf[:1]
            return b
        except OSError as e:
            raise TransportError(str(e)) from e

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass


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


_prev_fracs: dict[str, float] = {}
_consuming_group: str | None = None
_consuming_until: float = 0.0


def parse_usage_json(data: dict) -> tuple[list[tuple[str, int, str, str]], dict[str, float]]:
    rows = []
    fracs: dict[str, float] = {}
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
                    rows.append((f"{gname} ({win_lbl})".strip(), pct, reset, gname))
                    key = f"{gname}:{win}"
                    fracs[key] = float(frac)
    return rows, fracs


def read_usage() -> tuple[str | None, str | None]:
    global _agy_warned, _consuming_group, _consuming_until
    exe = find_agy()
    if not exe:
        if not _agy_warned:
            log.info("AI usage: 'agy' CLI not found.")
            _agy_warned = True
        return None, None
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
        return None, None
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError:
        log.warning("agy usage non-JSON: %s", r.stdout[:200])
        return None, None
    rows, fracs = parse_usage_json(data)
    if not rows:
        log.warning("agy usage unrecognized schema: %s", r.stdout[:400])
        return None, None

    now = time.time()
    dropped_group = None
    max_drop = 1e-7
    for key, val in fracs.items():
        prev = _prev_fracs.get(key)
        if prev is not None and (prev - val) > max_drop:
            max_drop = prev - val
            dropped_group = key.split(":", 1)[0]
    _prev_fracs.update(fracs)

    if dropped_group:
        _consuming_group = dropped_group
        _consuming_until = now + 120.0
        log.info("Detected quota consumption on group: %s", dropped_group)
    elif now >= _consuming_until:
        _consuming_group = None

    active_grp = _consuming_group
    lines = []
    for label, pct, reset, gname in rows[:4]:
        prefix = "*" if (active_grp and gname == active_grp) else ""
        lines.append(f"{prefix}{label}|{pct}|{reset}")
    return "\n".join(lines), active_grp


def read_active_ai(consuming_group: str | None = None) -> tuple[int, str]:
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
                    parts = line.split()
                    if len(parts) >= 6 and parts[4].lower() == "active":
                        idx = line.find("active")
                        title = line[idx + 6 :].strip() if idx >= 0 else ""
                        if not title or title == "(untitled)":
                            title = "Antigravity"
                        active_titles.append(title)
        except Exception as e:
            log.warning("agy conversations list error: %s", e)

    if consuming_group:
        if active_titles:
            return max(1, len(active_titles)), f"Using {consuming_group}: {active_titles[0]}"
        return 1, f"Using {consuming_group}"

    if active_titles:
        shown = ", ".join(active_titles[:2])
        if len(active_titles) > 2:
            shown += f" +{len(active_titles) - 2}"
        return len(active_titles), f"Active({len(active_titles)}): {shown}"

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


def packet(kind: int, payload: bytes) -> bytes:
    return b"\xAA\x55" + bytes([kind]) + struct.pack("<I", len(payload)) + payload


def to_rgb565(data: bytes) -> bytes:
    img = ImageOps.fit(Image.open(BytesIO(data)).convert("RGB"), (ART, ART), Image.LANCZOS)
    a = np.asarray(img, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype("<u2").tobytes()


def _load_font(size: int, bold: bool = True):
    windir = os.environ.get("WINDIR", r"C:\Windows")
    fonts_dir = os.path.join(windir, "Fonts")
    names = (
        ["msjhbd.ttc", "YuGothB.ttc", "msyhbd.ttc", "meiryob.ttc", "seguisb.ttf", "msjh.ttc"]
        if bold
        else ["msjh.ttc", "YuGothM.ttc", "msyh.ttc", "meiryo.ttc", "segoeui.ttf"]
    )
    for name in names:
        p = os.path.join(fonts_dir, name)
        if os.path.isfile(p):
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                continue
    return ImageFont.load_default()


def _fit_ttf(draw: ImageDraw.ImageDraw, text: str, font, max_w: int) -> str:
    if not text:
        return ""
    if draw.textlength(text, font=font) <= max_w:
        return text
    lo, hi = 0, len(text)
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if draw.textlength(text[:mid] + "…", font=font) <= max_w:
            lo = mid
        else:
            hi = mid - 1
    return text[:lo] + "…" if lo > 0 else ""


def render_text_banner(title: str, artist: str) -> bytes:
    img = Image.new("L", (TEXT_W, TEXT_H), 0)
    draw = ImageDraw.Draw(img)
    f_title = _load_font(27, bold=True)
    f_artist = _load_font(18, bold=False)

    t = _fit_ttf(draw, title.strip(), f_title, TEXT_W - 12)
    a = _fit_ttf(draw, artist.strip(), f_artist, TEXT_W - 24)

    if t:
        tw = draw.textlength(t, font=f_title)
        draw.text(((TEXT_W - tw) / 2, 5), t, fill=255, font=f_title)
    if a:
        aw = draw.textlength(a, font=f_artist)
        draw.text(((TEXT_W - aw) / 2, TEXT_SPLIT + 4), a, fill=255, font=f_artist)

    arr = (np.asarray(img, dtype=np.uint8) >> 4)  # 0..15
    packed = (arr[:, 0::2] << 4) | arr[:, 1::2]
    return packed.tobytes()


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


def get_spotify_session(mgr):
    try:
        for s in mgr.get_sessions():
            app_id = (s.source_app_user_model_id or "").lower()
            if "spotify" in app_id:
                return s
    except Exception as e:
        log.warning("get_sessions error: %s", e)
    return None


def img_to_rgb565(img: Image.Image) -> bytes:
    sq = ImageOps.fit(img.convert("RGB"), (ART, ART), Image.LANCZOS)
    a = np.asarray(sq, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype("<u2").tobytes()


def load_video_frames(path: str) -> tuple[list[bytes], int]:
    ext = os.path.splitext(path)[1].lower()
    frames: list[bytes] = []
    fps = 12
    if ext in (".gif", ".webp"):
        im = Image.open(path)
        durations = []
        raw_frames = []
        for frame in ImageSequence.Iterator(im):
            raw_frames.append(frame.copy())
            durations.append(frame.info.get("duration", 80) or 80)
        if not raw_frames:
            return [], 12
        avg_ms = sum(durations) / len(durations)
        src_fps = max(1.0, min(30.0, 1000.0 / avg_ms))
        step = max(1.0, len(raw_frames) / MAX_VID_FRAMES)
        fps = max(1, min(24, round(src_fps / step)))
        idx = 0.0
        while int(idx) < len(raw_frames) and len(frames) < MAX_VID_FRAMES:
            frames.append(img_to_rgb565(raw_frames[int(idx)]))
            idx += step
        return frames, fps

    if cv2 is not None:
        cap = cv2.VideoCapture(path)
        if not cap.isOpened():
            return [], 12
        src_fps = cap.get(cv2.CAP_PROP_FPS) or 24.0
        target_fps = min(12.0, src_fps)
        step = max(1, round(src_fps / target_fps))
        fps = max(1, min(20, round(src_fps / step)))
        n = 0
        while len(frames) < MAX_VID_FRAMES:
            ok, bgr = cap.read()
            if not ok:
                break
            if n % step == 0:
                rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)
                frames.append(img_to_rgb565(Image.fromarray(rgb)))
            n += 1
        cap.release()
        return frames, fps

    return [], 12


def send_video(link, path: str) -> bool:
    if not path or not os.path.isfile(path):
        return False
    set_status("Loading video/GIF...", connected=True)
    frames, fps = load_video_frames(path)
    if not frames:
        log.warning("No frames decoded from %s", path)
        return False
    log.info("Uploading %d frames @ %d fps from %s", len(frames), fps, path)
    if not send_packet(link, 10, struct.pack("<HH", len(frames), fps)):
        return False
    strip = 25
    row_bytes = ART * 2
    for fi, rgb565 in enumerate(frames):
        if _stop_event.is_set():
            return False
        for y in range(0, ART, strip):
            h = min(strip, ART - y)
            chunk = rgb565[y * row_bytes : (y + h) * row_bytes]
            send_packet(link, 11, struct.pack("<HHH", fi, y, h) + chunk)
    log.info("Video upload complete (%d frames)", len(frames))
    return True


async def handle_cmd(cmd: int, mgr):
    s = get_spotify_session(mgr)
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
        log.warning("winsdk Spotify control error: %s", e)
    if not ok:
        vk = {CMD_PREV: VK_MEDIA_PREV_TRACK, CMD_PLAY: VK_MEDIA_PLAY_PAUSE, CMD_NEXT: VK_MEDIA_NEXT_TRACK}.get(cmd)
        if vk is not None:
            send_media_key(vk)
    log.info("Touch cmd 0x%02X handled (spotify=%s)", cmd, ok)


def drain_touch_cmds(link):
    data = link.read_nonblocking()
    for v in data:
        if v in (CMD_PREV, CMD_PLAY, CMD_NEXT):
            _pending_cmds.append(v)


def send_packet(link, kind: int, payload: bytes) -> bool:
    drain_touch_cmds(link)
    link.write(packet(kind, payload))
    deadline = time.monotonic() + 0.8
    while time.monotonic() < deadline:
        rem = max(0.05, deadline - time.monotonic())
        b = link.read_one(rem)
        if not b:
            break
        v = b[0]
        if v == 0x06:
            return True
        if v in (CMD_PREV, CMD_PLAY, CMD_NEXT):
            _pending_cmds.append(v)
    return False


def send_art(link, rgb565: bytes):
    strip = 25
    row_bytes = ART * 2
    for y in range(0, ART, strip):
        if _stop_event.is_set():
            return
        h = min(strip, ART - y)
        chunk = rgb565[y * row_bytes : (y + h) * row_bytes]
        send_packet(link, 6, struct.pack("<HH", y, h) + chunk)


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


def open_serial_link(port: str) -> SerialTransport:
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.5
    ser.write_timeout = 10
    ser.dtr = True
    ser.rts = False
    ser.open()
    return SerialTransport(ser, port)


def open_tcp_link(ip: str, port: int = TCP_PORT) -> TcpTransport:
    sock = socket.create_connection((ip, port), timeout=2.0)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return TcpTransport(sock, f"WiFi {ip}")


def discover_wifi_ip(timeout: float = 1.5) -> str | None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        try:
            sock.bind(("", UDP_PORT))
        except OSError:
            sock.bind(("", 0))
        try:
            sock.sendto(b"WHO_IS_NOWPLAYING", ("255.255.255.255", UDP_PORT))
        except OSError:
            pass
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and not _stop_event.is_set():
            rem = max(0.05, deadline - time.monotonic())
            r, _, _ = select.select([sock], [], [], rem)
            if not r:
                break
            data, addr = sock.recvfrom(128)
            if b"NOWPLAYING_ESP32" in data:
                return addr[0]
    except Exception:
        pass
    finally:
        sock.close()
    return None


def probe_usb():
    for info in candidate_ports():
        if _stop_event.is_set():
            return None
        try:
            link = open_serial_link(info.device)
            for _ in range(3):
                if send_packet(link, 7, b""):
                    return link
            link.close()
        except Exception:
            continue
    return None


def probe_wifi(saved_ip: str | None = None):
    candidates = []
    found = discover_wifi_ip(1.5)
    if found:
        candidates.append(found)
    if saved_ip and saved_ip not in candidates:
        candidates.append(saved_ip)
    for ip in candidates:
        try:
            link = open_tcp_link(ip, TCP_PORT)
            if send_packet(link, 7, b""):
                cfg = load_config()
                if cfg.get("last_ip") != ip:
                    cfg["last_ip"] = ip
                    save_config(cfg)
                return link
            link.close()
        except Exception:
            continue
    return None


async def run_session(link, mgr):
    global _pending_wifi_creds, _pending_mode_sync, _pending_video_path
    last = None
    was_playing = None
    next_usage = 0.0
    next_active = 0.0
    next_media = 0.0
    next_ping = time.time() + 10.0
    cached_usage = ""
    cached_consuming = None
    cached_active = "@ACTIVE|0|AI Idle"
    last_sent_panel = None

    # On new connection, upload saved video if in video mode and sync display mode
    with _state_lock:
        init_mode = _display_mode
        init_vid = _video_path
    if init_mode == "video" and init_vid and os.path.isfile(init_vid):
        await asyncio.to_thread(send_video, link, init_vid)
    send_packet(link, 12, bytes([1 if init_mode == "video" else 0]))

    while not _stop_event.is_set():
        drain_touch_cmds(link)
        while _pending_cmds:
            cmd = _pending_cmds.pop(0)
            await handle_cmd(cmd, mgr)

        creds = None
        new_vid = None
        sync_mode = False
        with _state_lock:
            if _pending_wifi_creds is not None:
                creds = _pending_wifi_creds
                _pending_wifi_creds = None
            if _pending_video_path is not None:
                new_vid = _pending_video_path
                _pending_video_path = None
            if _pending_mode_sync:
                sync_mode = True
                _pending_mode_sync = False
            cur_mode = _display_mode

        if creds is not None:
            ssid, pw = creds
            ok = send_packet(link, 8, f"{ssid}\n{pw}".encode("utf-8"))
            log.info("Sent Wi-Fi credentials for SSID '%s' (ack=%s)", ssid, ok)

        if new_vid is not None:
            if await asyncio.to_thread(send_video, link, new_vid):
                send_packet(link, 12, bytes([1]))
                set_status(f"Connected ({link.label}) - Video", connected=True)
            sync_mode = False

        if sync_mode:
            send_packet(link, 12, bytes([1 if cur_mode == "video" else 0]))
            if cur_mode == "cd":
                last = None  # re-send current Spotify album art

        now = time.time()
        if now >= next_ping:
            next_ping = now + 10.0
            if not send_packet(link, 7, b""):
                raise TransportError("keepalive ping timeout")

        panel_dirty = False
        if now >= next_usage:
            next_usage = now + USAGE_EVERY
            usage, consuming_grp = await asyncio.to_thread(read_usage)
            if usage:
                cached_usage = usage
                cached_consuming = consuming_grp
                panel_dirty = True
                next_active = 0.0

        if now >= next_active:
            next_active = now + 10.0
            cnt, info = await asyncio.to_thread(read_active_ai, cached_consuming)
            cached_active = f"@ACTIVE|{cnt}|{info}"
            panel_dirty = True

        if panel_dirty:
            payload_txt = f"{cached_active}\n{cached_usage}" if cached_usage else cached_active
            if payload_txt != last_sent_panel:
                last_sent_panel = payload_txt
                send_packet(link, 4, payload_txt.encode("utf-8"))

        if now >= next_media:
            next_media = now + 0.5
            s = get_spotify_session(mgr)
            is_playing = bool(s and s.get_playback_info().playback_status == 4)
            if is_playing != was_playing:
                was_playing = is_playing
                send_packet(link, 5, bytes([1 if is_playing else 0]))
                last = None
                if not is_playing:
                    set_status(f"Connected ({link.label}) - AI Usage", connected=True)
            if s and is_playing:
                p = await s.try_get_media_properties_async()
                key = (p.title, p.artist)
                if key != last:
                    last = key
                    set_status(f"Spotify: {p.title} - {p.artist}", connected=True)
                    send_packet(link, 1, f"{p.title}\n{p.artist}".encode("utf-8"))
                    try:
                        banner = render_text_banner(p.title or "", p.artist or "")
                        send_packet(link, 9, banner)
                    except Exception as e:
                        log.warning("render_text_banner failed: %s", e)
                    if cur_mode == "cd":
                        try:
                            art = to_rgb565(await read_thumb(p.thumbnail))
                            send_art(link, art)
                        except Exception:
                            send_packet(link, 3, b"")
        await asyncio.sleep(0.05)


async def worker_main(fixed_target: str | None):
    mgr = await Manager.request_async()
    waiting_logged = False
    while not _stop_event.is_set():
        link = None
        if fixed_target:
            try:
                if fixed_target.upper().startswith("COM") or fixed_target.startswith("/dev/"):
                    link = open_serial_link(fixed_target)
                else:
                    link = open_tcp_link(fixed_target, TCP_PORT)
                send_packet(link, 7, b"")
            except Exception as e:
                log.warning("Cannot connect to %s: %s", fixed_target, e)
                if link:
                    link.close()
                link = None
        else:
            link = await asyncio.to_thread(probe_usb)
            if link is None:
                saved_ip = load_config().get("last_ip")
                link = await asyncio.to_thread(probe_wifi, saved_ip)

        if link is None:
            if not waiting_logged:
                set_status("Waiting for ESP32-S3 (USB or Wi-Fi)...", connected=False)
                waiting_logged = True
            await asyncio.sleep(2)
            continue

        waiting_logged = False
        set_status(f"Connected ({link.label})", connected=True)
        try:
            await run_session(link, mgr)
        except TransportError as e:
            set_status(f"Disconnected ({link.label}), reconnecting...", connected=False)
            log.warning("Disconnected: %s", e)
        except Exception as e:
            log.exception("Worker error: %s", e)
        finally:
            link.close()
        await asyncio.sleep(2)


def open_wifi_dialog():
    def _ui():
        root = tk.Tk()
        root.title("ESP32 Wi-Fi Setup")
        root.resizable(False, False)
        root.attributes("-topmost", True)

        cfg = load_config()
        tk.Label(root, text="Wi-Fi SSID (2.4 GHz):").grid(row=0, column=0, padx=10, pady=(12, 4), sticky="w")
        ssid_var = tk.StringVar(value=cfg.get("ssid", ""))
        e_ssid = tk.Entry(root, textvariable=ssid_var, width=28)
        e_ssid.grid(row=0, column=1, padx=10, pady=(12, 4))

        tk.Label(root, text="Password:").grid(row=1, column=0, padx=10, pady=4, sticky="w")
        pass_var = tk.StringVar()
        e_pass = tk.Entry(root, textvariable=pass_var, width=28, show="*")
        e_pass.grid(row=1, column=1, padx=10, pady=4)

        def on_save():
            ssid = ssid_var.get().strip()
            pw = pass_var.get()
            if not ssid:
                messagebox.showwarning("Missing SSID", "Please enter a Wi-Fi name.", parent=root)
                return
            cfg["ssid"] = ssid
            save_config(cfg)
            global _pending_wifi_creds
            with _state_lock:
                _pending_wifi_creds = (ssid, pw)
            messagebox.showinfo(
                "Wi-Fi Sent",
                f"Credentials for '{ssid}' queued.\nOnce ESP32 connects, you can unplug USB!",
                parent=root,
            )
            root.destroy()

        tk.Button(root, text="Save & Send to ESP32", command=on_save, width=22).grid(
            row=2, column=0, columnspan=2, pady=(8, 12)
        )
        e_ssid.focus_set()
        root.mainloop()

    threading.Thread(target=_ui, daemon=True).start()


def open_video_picker():
    def _ui():
        root = tk.Tk()
        root.withdraw()
        root.attributes("-topmost", True)
        path = filedialog.askopenfilename(
            parent=root,
            title="Select Looping Video or GIF",
            filetypes=[
                ("Video / GIF", "*.gif *.webp *.mp4 *.mov *.webm *.avi"),
                ("All files", "*.*"),
            ],
        )
        root.destroy()
        if not path:
            return
        global _display_mode, _video_path, _pending_video_path
        cfg = load_config()
        cfg["display_mode"] = "video"
        cfg["video_path"] = path
        save_config(cfg)
        with _state_lock:
            _display_mode = "video"
            _video_path = path
            _pending_video_path = path
        if _tray_icon is not None:
            try:
                _tray_icon.update_menu()
            except Exception:
                pass

    threading.Thread(target=_ui, daemon=True).start()


def run_tray(fixed_target: str | None):
    global _tray_icon, _display_mode, _video_path

    cfg = load_config()
    _display_mode = cfg.get("display_mode", "cd")
    _video_path = cfg.get("video_path")

    t = threading.Thread(target=lambda: asyncio.run(worker_main(fixed_target)), daemon=True)
    t.start()

    def on_mode_cd(icon, item):
        global _display_mode, _pending_mode_sync
        c = load_config()
        c["display_mode"] = "cd"
        save_config(c)
        with _state_lock:
            _display_mode = "cd"
            _pending_mode_sync = True
        icon.update_menu()

    def on_mode_video(icon, item):
        global _display_mode, _pending_mode_sync, _pending_video_path
        if not _video_path or not os.path.isfile(_video_path):
            open_video_picker()
            return
        c = load_config()
        c["display_mode"] = "video"
        save_config(c)
        with _state_lock:
            _display_mode = "video"
            _pending_video_path = _video_path
            _pending_mode_sync = True
        icon.update_menu()

    def on_select_video(icon, item):
        open_video_picker()

    def on_set_wifi(icon, item):
        open_wifi_dialog()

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
        pystray.MenuItem("Mode: Spinning CD Cover", on_mode_cd, checked=lambda item: _display_mode == "cd", radio=True),
        pystray.MenuItem("Mode: Looping Video / GIF", on_mode_video, checked=lambda item: _display_mode == "video", radio=True),
        pystray.MenuItem("Select Video / GIF...", on_select_video),
        pystray.Menu.SEPARATOR,
        pystray.MenuItem("Set ESP32 Wi-Fi...", on_set_wifi),
        pystray.MenuItem("Open Log", on_open_log),
        pystray.MenuItem("Quit", on_quit),
    )
    _tray_icon = pystray.Icon("NowPlayingPC", make_tray_icon(False), "NowPlaying - Starting...", menu)
    _tray_icon.run()


if __name__ == "__main__":
    fixed = sys.argv[1] if len(sys.argv) >= 2 else None
    run_tray(fixed)
