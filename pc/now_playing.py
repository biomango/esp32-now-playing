"""Windows system-tray companion app for esp32-now-playing (USB + Wi-Fi).

Sends current Windows Spotify media (album art / looping video, title, artist),
Antigravity AI quota (`agy usage --json`), active AI status, and current-region
weather to the ESP32-S3 over USB serial or Wi-Fi TCP, with Auto/Manual screen
switching, customizable screen carousel, and touch playback controls.
"""
import asyncio
import atexit
import base64
from concurrent.futures import ThreadPoolExecutor
import ctypes
from datetime import datetime, timezone
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
import json
import logging
import math
import os
import re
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
import urllib.parse
import urllib.request

import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageOps, ImageSequence
try:
    from PIL import ImageGrab
except Exception:
    ImageGrab = None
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
LCD_SIZE = 466
MAX_VID_FRAMES = 48
TEXT_W = 380
TEXT_H = 74
TEXT_SPLIT = 42
YT_W = 368
YT_H = 208
YT_FPS = 30
YT_JPEG_QUALITY = 60
YT_CAPTION_PORT = 5680
YT_CAPTION_TTL = 4.0
YT_TEXT_W = 380
YT_TEXT_H = 54
YT_TEXT_SPLIT = 30
USAGE_EVERY = 20  # seconds between `agy usage --json` polls
WEATHER_EVERY = 600  # seconds between weather refreshes
STOCK_EVERY = 60  # seconds between stock/crypto refreshes
MAX_STOCK_SYMBOLS = 20
STOCKS_PER_PAGE = 4
DEFAULT_STOCK_SYMBOLS = ["2330", "NVDA", "BTC", "ETH"]
ESPRESSIF_VID = 0x303A
BRIDGE_VIDS = {0x10C4, 0x1A86, 0x0403}  # CP210x, CH340/CH343, FTDI

TCP_PORT = 5678
UDP_PORT = 5679

PAGE_USAGE = 0
PAGE_MUSIC = 1
PAGE_WEATHER = 2
PAGE_STOCK = 3
PAGE_YOUTUBE = 5
PAGE_KEY_TO_ID = {
    "usage": PAGE_USAGE,
    "music": PAGE_MUSIC,
    "weather": PAGE_WEATHER,
    "stock": PAGE_STOCK,
    "youtube": PAGE_YOUTUBE,
}
ALL_PAGE_KEYS = ["music", "youtube", "usage", "weather", "stock"]

CMD_PREV = 0x11
CMD_PLAY = 0x12
CMD_NEXT = 0x13
CMD_VOLDN = 0x14
CMD_VOLUP = 0x15
CMD_SWIPE_USAGE = 0x16
CMD_SWIPE_MUSIC = 0x17
CMD_SWIPE_WEATHER = 0x18
CMD_SWIPE_STOCK = 0x19
CMD_STOCK_PREV = 0x1A
CMD_STOCK_NEXT = 0x1B
CMD_SWIPE_STOCK_LAST = 0x1C
CMD_SCREEN_OFF = 0x1D
CMD_SCREEN_ON = 0x1E
CMD_SWIPE_YOUTUBE = 0x1F
SWIPE_CMD_TO_PAGE = {
    CMD_SWIPE_USAGE: "usage",
    CMD_SWIPE_MUSIC: "music",
    CMD_SWIPE_WEATHER: "weather",
    CMD_SWIPE_STOCK: "stock",
    CMD_SWIPE_STOCK_LAST: "stock",
    CMD_SWIPE_YOUTUBE: "youtube",
}
ALL_TOUCH_CMDS = (
    CMD_PREV,
    CMD_PLAY,
    CMD_NEXT,
    CMD_VOLDN,
    CMD_VOLUP,
    CMD_SWIPE_USAGE,
    CMD_SWIPE_MUSIC,
    CMD_SWIPE_WEATHER,
    CMD_SWIPE_STOCK,
    CMD_STOCK_PREV,
    CMD_STOCK_NEXT,
    CMD_SWIPE_STOCK_LAST,
    CMD_SCREEN_OFF,
    CMD_SCREEN_ON,
    CMD_SWIPE_YOUTUBE,
)

ECO_MODES = ("off", "auto", "on")
ECO_MODE_TO_ID = {"off": 0, "auto": 1, "on": 2}

GITHUB_REPO = "biomango/esp32-now-playing"
OTA_ASSET_NAME = "NowPlaying-app-0x10000.bin"
OTA_CHUNK_SIZE = 4096
OTA_MIN_SIZE = 65536
OTA_MAX_SIZE = 3145728  # 3 MB OTA slot (app3M_fat9M_16MB)

VK_VOLUME_DOWN = 0xAE
VK_VOLUME_UP = 0xAF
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
_pending_weather_refresh = False
_pending_stock_refresh = False
_pending_page_recalc = False
_pending_brightness: int | None = None
_pending_eco_sync = False
_pending_standalone_sync = False
_pending_ota: tuple[bytes, str, object] | None = None
_settings_win_open = False
_ota_win_open = False
_esp_connected = False
_esp_conn_label = ""
_state_lock = threading.Lock()
_display_mode = "cd"  # "cd" or "video"
_video_path: str | None = None
_switch_mode = "auto"  # "auto" or "manual"
_manual_page = "music"  # "music", "usage", "weather", or "stock"
_carousel_enabled = True
_carousel_interval = 15  # seconds (3..3600)
_carousel_pages = list(ALL_PAGE_KEYS)
_weather_city = ""  # "" = auto-detect current region
_stock_symbols: list[str] = list(DEFAULT_STOCK_SYMBOLS)
_brightness = 70  # percent (5..100)
_eco_mode = "auto"  # "off", "auto", or "on"
_eco_brightness = 35  # percent (5..100)
_eco_dim_sec = 60  # seconds (0..3600, 0 = disabled)
_eco_off_sec = 180  # seconds (0..3600, 0 = disabled)

_cached_weather_rgb565: bytes | None = None
_cached_weather_info: dict | None = None
_cached_weather_city: str | None = None
_cached_weather_ts: float = 0.0

_cached_stock_pages: list[bytes] = []
_cached_stock_quotes: list[dict] = []
_cached_stock_key: tuple[str, ...] = ()
_cached_stock_ts: float = 0.0
_last_good_quotes: dict[str, dict] = {}
_resolved_yf_sym: dict[str, str] = {}


def load_config() -> dict:
    try:
        with open(CONFIG_PATH, "r", encoding="utf-8") as f:
            return json.load(f)
    except Exception:
        return {}


def save_config(cfg: dict):
    try:
        os.makedirs(CONFIG_DIR, exist_ok=True)
        tmp = CONFIG_PATH + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(cfg, f)
            f.flush()
        os.replace(tmp, CONFIG_PATH)
    except Exception as e:
        log.warning("save_config failed: %s", e)


class _DATA_BLOB(ctypes.Structure):
    _fields_ = [
        ("cbData", ctypes.c_uint32),
        ("pbData", ctypes.POINTER(ctypes.c_char)),
    ]


def _dpapi_protect(text: str) -> str | None:
    if sys.platform != "win32":
        return None
    try:
        c32 = ctypes.windll.crypt32
        k32 = ctypes.windll.kernel32
        c32.CryptProtectData.argtypes = [
            ctypes.POINTER(_DATA_BLOB),
            ctypes.c_wchar_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(_DATA_BLOB),
        ]
        c32.CryptProtectData.restype = ctypes.c_int
        k32.LocalFree.argtypes = [ctypes.c_void_p]
        k32.LocalFree.restype = ctypes.c_void_p

        raw = text.encode("utf-8")
        buf = ctypes.create_string_buffer(raw, len(raw)) if raw else ctypes.create_string_buffer(1)
        in_blob = _DATA_BLOB(len(raw), ctypes.cast(buf, ctypes.POINTER(ctypes.c_char)))
        out_blob = _DATA_BLOB()
        if not c32.CryptProtectData(ctypes.byref(in_blob), None, None, None, None, 0x01, ctypes.byref(out_blob)):
            return None
        try:
            enc = ctypes.string_at(out_blob.pbData, out_blob.cbData)
            return base64.b64encode(enc).decode("ascii")
        finally:
            k32.LocalFree(ctypes.cast(out_blob.pbData, ctypes.c_void_p))
    except Exception:
        return None


def _dpapi_unprotect(b64: str) -> str | None:
    if sys.platform != "win32" or not b64:
        return None
    try:
        c32 = ctypes.windll.crypt32
        k32 = ctypes.windll.kernel32
        c32.CryptUnprotectData.argtypes = [
            ctypes.POINTER(_DATA_BLOB),
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(_DATA_BLOB),
        ]
        c32.CryptUnprotectData.restype = ctypes.c_int
        k32.LocalFree.argtypes = [ctypes.c_void_p]
        k32.LocalFree.restype = ctypes.c_void_p

        raw = base64.b64decode(b64.encode("ascii"))
        if not raw:
            return None
        buf = ctypes.create_string_buffer(raw, len(raw))
        in_blob = _DATA_BLOB(len(raw), ctypes.cast(buf, ctypes.POINTER(ctypes.c_char)))
        out_blob = _DATA_BLOB()
        if not c32.CryptUnprotectData(ctypes.byref(in_blob), None, None, None, None, 0x01, ctypes.byref(out_blob)):
            return None
        try:
            dec = ctypes.string_at(out_blob.pbData, out_blob.cbData)
            return dec.decode("utf-8")
        finally:
            k32.LocalFree(ctypes.cast(out_blob.pbData, ctypes.c_void_p))
    except Exception:
        return None


def normalize_carousel_interval(val, default: int = 15) -> int:
    try:
        sec = int(val)
    except Exception:
        sec = default
    return max(3, min(3600, sec))


def normalize_carousel_pages(pages) -> list[str]:
    if not isinstance(pages, list):
        return list(ALL_PAGE_KEYS)
    cleaned = [p for p in ALL_PAGE_KEYS if p in pages]
    return cleaned if cleaned else list(ALL_PAGE_KEYS)


def parse_stock_symbols(raw, max_count: int | None = MAX_STOCK_SYMBOLS) -> list[str]:
    if isinstance(raw, (list, tuple)):
        parts = [str(x) for x in raw]
    elif isinstance(raw, str):
        parts = re.split(r"[\s,;，；、]+", raw)
    else:
        return []
    out: list[str] = []
    seen: set[str] = set()
    for p in parts:
        s = p.strip().upper()
        if not s or s in seen:
            continue
        seen.add(s)
        out.append(s)
        if max_count is not None and len(out) >= max_count:
            break
    return out


def normalize_stock_symbols(val) -> list[str]:
    syms = parse_stock_symbols(val, MAX_STOCK_SYMBOLS)
    return syms if syms else list(DEFAULT_STOCK_SYMBOLS)


def normalize_brightness(val, default: int = 70) -> int:
    try:
        pct = int(val)
    except Exception:
        pct = default
    return max(5, min(100, pct))


def brightness_to_u8(pct: int) -> int:
    p = normalize_brightness(pct)
    return max(12, min(255, round(p * 255 / 100)))


def normalize_eco_mode(val, default: str = "auto") -> str:
    s = str(val or "").strip().lower()
    return s if s in ECO_MODE_TO_ID else default


def normalize_eco_sec(val, default: int) -> int:
    try:
        sec = int(val)
    except Exception:
        sec = default
    return max(0, min(3600, sec))


def pack_eco_config(mode: str, bright_pct: int, dim_sec: int, off_sec: int) -> bytes:
    m = ECO_MODE_TO_ID[normalize_eco_mode(mode)]
    b = brightness_to_u8(bright_pct)
    ds = normalize_eco_sec(dim_sec, 60)
    os_ = normalize_eco_sec(off_sec, 180)
    if ds > 0 and os_ > 0 and ds >= os_:
        ds = os_ - 1
    return struct.pack("<BBHH", m, b, ds, os_)


def _st_clean(val: object) -> str:
    return str(val or "").replace("|", " ").replace("\r", " ").replace("\n", " ").strip()


def pack_standalone_config(
    loc: tuple[float, float, str] | None,
    carousel_on: bool,
    carousel_sec: int,
    stock_symbols: list[str],
) -> bytes:
    try:
        offset_obj = datetime.now().astimezone().utcoffset()
        utc_off = int(offset_obj.total_seconds()) if offset_obj is not None else 28800
    except Exception:
        utc_off = 28800
    utc_off = max(-43200, min(50400, utc_off))

    if loc is not None:
        lat, lon, city = loc
        lat_s = f"{float(lat):.4f}"
        lon_s = f"{float(lon):.4f}"
        city_s = _st_clean(city)
    else:
        lat_s = ""
        lon_s = ""
        city_s = ""

    car_en = 1 if carousel_on else 0
    car_sec = normalize_carousel_interval(carousel_sec)

    lines = [
        "V1",
        f"LOC|{lat_s}|{lon_s}|{utc_off}|{city_s}",
        f"CAR|{car_en}|{car_sec}",
    ]
    for raw_sym in normalize_stock_symbols(stock_symbols)[:MAX_STOCK_SYMBOLS]:
        disp, mkt, cands = resolve_stock_spec(raw_sym)
        yf_sym = _resolved_yf_sym.get(raw_sym) or (cands[0] if cands else raw_sym)
        name = STOCK_NAMES_ZH.get(raw_sym) or STOCK_NAMES_ZH.get(disp) or disp
        lines.append(
            f"STK|{_st_clean(disp)}|{_st_clean(mkt)}|{_st_clean(yf_sym)}|{_st_clean(name)}"
        )
    return "\n".join(lines).encode("utf-8")


def persist_settings():
    with _state_lock:
        snap = {
            "display_mode": _display_mode,
            "video_path": _video_path,
            "switch_mode": _switch_mode,
            "manual_page": _manual_page,
            "carousel_enabled": _carousel_enabled,
            "carousel_interval": _carousel_interval,
            "carousel_pages": list(_carousel_pages),
            "weather_city": _weather_city,
            "stock_symbols": list(_stock_symbols),
            "brightness": _brightness,
            "eco_mode": _eco_mode,
            "eco_brightness": _eco_brightness,
            "eco_dim_sec": _eco_dim_sec,
            "eco_off_sec": _eco_off_sec,
            "yt_page_migrated": True,
        }
    cfg = load_config()
    cfg.update(snap)
    save_config(cfg)


def compute_available_pages(carousel_pages: list[str], is_playing: bool, yt_active: bool = False) -> list[str]:
    avail = [
        p
        for p in ALL_PAGE_KEYS
        if p in carousel_pages and (p != "music" or is_playing) and (p != "youtube" or yt_active)
    ]
    return avail if avail else ["usage"]


class PageScheduler:
    def __init__(self):
        self.cur_page: str | None = None
        self.prev_playing: bool = False
        self.prev_yt_active: bool = False
        self.prev_pip_open: bool = False
        self.next_switch: float = 0.0
        self.swipe_hold: bool = False
        self.swipe_hold_until: float = 0.0

    def reset(self):
        self.cur_page = None
        self.prev_playing = False
        self.prev_yt_active = False
        self.prev_pip_open = False
        self.next_switch = 0.0
        self.swipe_hold = False
        self.swipe_hold_until = 0.0

    def apply_swipe(self, page: str, now: float, carousel_interval: int) -> str:
        interval = normalize_carousel_interval(carousel_interval)
        self.cur_page = page if page in PAGE_KEY_TO_ID else "usage"
        self.next_switch = now + interval
        self.swipe_hold = True
        self.swipe_hold_until = now + interval
        return self.cur_page

    def step(
        self,
        now: float,
        switch_mode: str,
        manual_page: str,
        carousel_enabled: bool,
        carousel_interval: int,
        carousel_pages: list[str],
        is_playing: bool,
        force_recalc: bool = False,
        yt_active: bool = False,
        pip_open: bool = False,
    ) -> str:
        interval = normalize_carousel_interval(carousel_interval)
        if switch_mode == "manual":
            self.swipe_hold = False
            self.swipe_hold_until = 0.0
            target = manual_page if manual_page in PAGE_KEY_TO_ID else "usage"
            self.cur_page = target
            self.prev_playing = is_playing
            self.prev_yt_active = yt_active
            self.prev_pip_open = pip_open
            return target

        if not carousel_enabled:
            if (
                force_recalc
                or is_playing != self.prev_playing
                or yt_active != self.prev_yt_active
                or pip_open != self.prev_pip_open
            ):
                self.swipe_hold = False
            if self.swipe_hold and self.cur_page in PAGE_KEY_TO_ID:
                self.prev_playing = is_playing
                self.prev_yt_active = yt_active
                self.prev_pip_open = pip_open
                return self.cur_page
            if pip_open or (yt_active and not is_playing):
                target = "youtube"
            elif is_playing:
                target = "music"
            else:
                target = "usage"
            self.cur_page = target
            self.prev_playing = is_playing
            self.prev_yt_active = yt_active
            self.prev_pip_open = pip_open
            return target

        self.swipe_hold = False
        avail = compute_available_pages(carousel_pages, is_playing, yt_active)
        if pip_open and not self.prev_pip_open and "youtube" in avail:
            self.cur_page = "youtube"
            self.next_switch = now + interval
            self.swipe_hold_until = 0.0
        elif is_playing and not self.prev_playing and "music" in avail:
            self.cur_page = "music"
            self.next_switch = now + interval
            self.swipe_hold_until = 0.0
        elif (
            self.swipe_hold_until > 0.0
            and now < self.swipe_hold_until
            and not force_recalc
            and self.cur_page in PAGE_KEY_TO_ID
        ):
            pass
        elif self.cur_page not in avail:
            self.cur_page = avail[0]
            self.next_switch = now + interval
            self.swipe_hold_until = 0.0
        elif len(avail) > 1 and now >= self.next_switch:
            idx = (avail.index(self.cur_page) + 1) % len(avail)
            self.cur_page = avail[idx]
            self.next_switch = now + interval
            self.swipe_hold_until = 0.0
        elif force_recalc or self.next_switch > now + interval:
            self.next_switch = now + interval
            self.swipe_hold_until = 0.0

        self.prev_playing = is_playing
        self.prev_yt_active = yt_active
        self.prev_pip_open = pip_open
        return self.cur_page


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


def _hidden_subprocess_kwargs(is_agy: bool = False) -> dict:
    kw: dict = {"stdin": subprocess.DEVNULL}
    if sys.platform == "win32":
        kw["creationflags"] = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        si = subprocess.STARTUPINFO()
        si.dwFlags |= getattr(subprocess, "STARTF_USESHOWWINDOW", 1)
        si.wShowWindow = getattr(subprocess, "SW_HIDE", 0)
        kw["startupinfo"] = si
    if is_agy:
        env = os.environ.copy()
        env["AGY_CLI_DISABLE_AUTO_UPDATE"] = "true"
        kw["env"] = env
        kw["cwd"] = tempfile.gettempdir()
    return kw


def find_agy() -> str | None:
    exe = shutil.which("agy.exe")
    if exe:
        return exe
    local = os.environ.get("LOCALAPPDATA")
    if local:
        for rel in (("agy", "bin", "agy.exe"), ("Antigravity", "agy.exe")):
            cand = os.path.join(local, *rel)
            if os.path.isfile(cand):
                return cand
    return shutil.which("agy")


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
    r = subprocess.run(
        [exe, "usage", "--json"],
        capture_output=True,
        text=True,
        timeout=60,
        **_hidden_subprocess_kwargs(is_agy=True),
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


class _PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", ctypes.c_uint32),
        ("cntUsage", ctypes.c_uint32),
        ("th32ProcessID", ctypes.c_uint32),
        ("th32DefaultHeapID", ctypes.c_size_t),
        ("th32ModuleID", ctypes.c_uint32),
        ("cntThreads", ctypes.c_uint32),
        ("th32ParentProcessID", ctypes.c_uint32),
        ("pcPriClassBase", ctypes.c_int32),
        ("dwFlags", ctypes.c_uint32),
        ("szExeFile", ctypes.c_wchar * 260),
    ]


def _list_process_names_win32() -> set[str]:
    names: set[str] = set()
    if sys.platform != "win32":
        return names
    try:
        k32 = ctypes.windll.kernel32
        k32.CreateToolhelp32Snapshot.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
        k32.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
        k32.Process32FirstW.argtypes = [ctypes.c_void_p, ctypes.POINTER(_PROCESSENTRY32W)]
        k32.Process32FirstW.restype = ctypes.c_int
        k32.Process32NextW.argtypes = [ctypes.c_void_p, ctypes.POINTER(_PROCESSENTRY32W)]
        k32.Process32NextW.restype = ctypes.c_int
        k32.CloseHandle.argtypes = [ctypes.c_void_p]
        k32.CloseHandle.restype = ctypes.c_int

        invalid = ctypes.c_void_p(-1).value
        snap = k32.CreateToolhelp32Snapshot(0x00000002, 0)
        if not snap or snap == invalid:
            return names
        try:
            pe = _PROCESSENTRY32W()
            pe.dwSize = ctypes.sizeof(_PROCESSENTRY32W)
            ok = k32.Process32FirstW(snap, ctypes.byref(pe))
            while ok:
                if pe.szExeFile:
                    names.add(pe.szExeFile.lower())
                ok = k32.Process32NextW(snap, ctypes.byref(pe))
        finally:
            k32.CloseHandle(snap)
    except Exception:
        pass
    return names


def read_active_ai(consuming_group: str | None = None) -> tuple[int, str]:
    active_titles: list[str] = []
    exe = find_agy()
    if exe:
        try:
            r = subprocess.run(
                [exe, "conversations", "list", "--limit", "0"],
                capture_output=True,
                text=True,
                timeout=15,
                **_hidden_subprocess_kwargs(is_agy=True),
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
    procs = _list_process_names_win32()
    for exe_name, disp in known.items():
        if exe_name in procs:
            found.append(disp)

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
        ["msjhbd.ttc", "YuGothB.ttc", "msyhbd.ttc", "meiryob.ttc", "segoeuib.ttf", "seguisb.ttf", "arialbd.ttf", "msjh.ttc"]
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
    try:
        return ImageFont.load_default(size=size)
    except TypeError:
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


def _draw_centered_l(img_part: Image.Image, text: str, font, max_w: int):
    d = ImageDraw.Draw(img_part)
    s = _fit_ttf(d, text.strip(), font, max_w)
    if not s:
        return
    bx0, by0, bx1, by1 = d.textbbox((0, 0), s, font=font)
    tw = bx1 - bx0
    th = by1 - by0
    x = (img_part.width - tw) / 2 - bx0
    y = (img_part.height - th) / 2 - by0
    d.text((x, y), s, fill=255, font=font)


def render_text_banner(title: str, artist: str) -> bytes:
    img_t = Image.new("L", (TEXT_W, TEXT_SPLIT), 0)
    img_a = Image.new("L", (TEXT_W, TEXT_H - TEXT_SPLIT), 0)
    f_title = _load_font(28, bold=True)
    f_artist = _load_font(21, bold=True)

    _draw_centered_l(img_t, title, f_title, TEXT_W - 12)
    _draw_centered_l(img_a, artist, f_artist, TEXT_W - 20)

    arr = np.vstack([np.asarray(img_t, dtype=np.uint8), np.asarray(img_a, dtype=np.uint8)])
    q = ((arr.astype(np.uint16) * 15 + 127) // 255).astype(np.uint8)
    packed = (q[:, 0::2] << 4) | q[:, 1::2]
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


BROWSER_EXES = {
    "chrome.exe", "msedge.exe", "brave.exe", "firefox.exe", "opera.exe",
    "vivaldi.exe", "arc.exe", "zen.exe", "waterfox.exe", "floorp.exe",
    "librewolf.exe", "chromium.exe", "yandex.exe",
}
PIP_TITLE_KEYWORDS = (
    "picture in picture",
    "picture-in-picture",
    "子母畫面",
    "圖片中圖片",
    "畫中畫",
    "画中画",
    "ピクチャー イン ピクチャー",
    "ピクチャーインピクチャー",
    "픽처 인 픽처",
    "video popout",
)
PIP_REJECT_KEYWORDS = (
    "devtools",
    "developer tools",
    "extensions",
    "settings",
    "new tab",
    "新分頁",
    "設定",
    "擴充功能",
)
YT_PWA_IDS = ("youtube", "agimnkijcaahngcdmfeangaknmldooml", "308046b0af4a39cb")
YT_BROWSER_IDS = (
    "chrome", "msedge", "edge", "firefox", "brave", "opera", "vivaldi", "arc", "zen", "chromium",
)

_yt_caption_lock = threading.Lock()
_yt_caption_text = ""
_yt_caption_ts = 0.0
_yt_caption_server = None
_yt_caption_cache: tuple[str, tuple[int, int, np.ndarray, np.ndarray, np.ndarray] | None] = ("", None)


def set_yt_caption(text: str):
    global _yt_caption_text, _yt_caption_ts
    cleaned = re.sub(r"[ \t\r\f\v]+", " ", str(text or ""))
    cleaned = re.sub(r" *\n *", "\n", cleaned)
    cleaned = re.sub(r"\n{2,}", "\n", cleaned).strip()
    if len(cleaned) > 200:
        cleaned = cleaned[:199] + "…"
    with _yt_caption_lock:
        _yt_caption_text = cleaned
        _yt_caption_ts = time.monotonic()


def get_active_yt_caption(now: float | None = None) -> str:
    t = time.monotonic() if now is None else now
    with _yt_caption_lock:
        if _yt_caption_text and (t - _yt_caption_ts) <= YT_CAPTION_TTL:
            return _yt_caption_text
    return ""


def start_yt_caption_server(port: int = YT_CAPTION_PORT, register_global: bool = True):
    global _yt_caption_server
    if register_global and _yt_caption_server is not None:
        return _yt_caption_server

    class _CaptionHandler(BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            return

        def _send_cors(self):
            self.send_header("Access-Control-Allow-Origin", "*")
            self.send_header("Access-Control-Allow-Methods", "POST, GET, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Content-Type")
            self.send_header("Access-Control-Allow-Private-Network", "true")

        def do_OPTIONS(self):
            self.send_response(204)
            self._send_cors()
            self.end_headers()

        def do_GET(self):
            if self.path.split("?", 1)[0] == "/health":
                self.send_response(200)
                self._send_cors()
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.end_headers()
                self.wfile.write(b"ok")
            else:
                self.send_response(404)
                self._send_cors()
                self.end_headers()

        def do_POST(self):
            if self.path.split("?", 1)[0] != "/caption":
                self.send_response(404)
                self._send_cors()
                self.end_headers()
                return
            try:
                clen = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                clen = 0
            if clen < 0 or clen > 4096:
                self.send_response(413)
                self._send_cors()
                self.end_headers()
                return
            body = self.rfile.read(clen) if clen > 0 else b""
            try:
                data = json.loads(body.decode("utf-8")) if body else {}
                text = data.get("text", "") if isinstance(data, dict) else ""
            except Exception:
                self.send_response(400)
                self._send_cors()
                self.end_headers()
                return
            set_yt_caption(text)
            self.send_response(204)
            self._send_cors()
            self.end_headers()

    class _ReuseHTTPServer(ThreadingHTTPServer):
        allow_reuse_address = True
        daemon_threads = True

    try:
        srv = _ReuseHTTPServer(("127.0.0.1", port), _CaptionHandler)
    except OSError as e:
        log.warning("YouTube caption server failed to bind 127.0.0.1:%d: %s", port, e)
        return None
    if register_global:
        _yt_caption_server = srv
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    log.info("YouTube caption server listening on http://127.0.0.1:%d", srv.server_address[1])
    return srv


def _wrap_caption_lines(draw: ImageDraw.ImageDraw, text: str, font, max_w: int, max_lines: int = 2) -> list[str]:
    lines: list[str] = []
    truncated = False

    def _tw(s: str) -> float:
        return draw.textlength(s, font=font) if s else 0.0

    for raw_para in text.split("\n"):
        para = raw_para.strip()
        if not para:
            continue
        cur = ""
        tokens = re.findall(r"\s+|\S", para)
        # Group ASCII word runs so English words wrap cleanly when possible
        grouped: list[str] = []
        buf = ""
        for ch in para:
            if ord(ch) < 128 and not ch.isspace():
                buf += ch
            else:
                if buf:
                    grouped.append(buf)
                    buf = ""
                grouped.append(ch)
        if buf:
            grouped.append(buf)
        del tokens

        for tok in grouped:
            if tok.isspace() and not cur:
                continue
            cand = cur + tok
            if _tw(cand) <= max_w:
                cur = cand
                continue
            if cur.strip():
                lines.append(cur.rstrip())
                if len(lines) >= max_lines:
                    truncated = True
                    cur = ""
                    break
                cur = "" if tok.isspace() else tok
                if cur and _tw(cur) > max_w:
                    # Break oversized single Latin token char-by-char
                    part = ""
                    for c in cur:
                        if part and _tw(part + c) > max_w:
                            lines.append(part)
                            if len(lines) >= max_lines:
                                truncated = True
                                part = ""
                                break
                            part = c
                        else:
                            part += c
                    cur = part
            else:
                # First token on line already exceeds max_w: split char-by-char
                part = ""
                for c in tok:
                    if part and _tw(part + c) > max_w:
                        lines.append(part)
                        if len(lines) >= max_lines:
                            truncated = True
                            part = ""
                            break
                        part = c
                    else:
                        part += c
                cur = part
            if truncated:
                break
        if truncated:
            break
        if cur.strip():
            lines.append(cur.rstrip())
            if len(lines) >= max_lines:
                # Check if more non-empty paragraphs follow
                truncated = any(p.strip() for p in text.split("\n")[text.split("\n").index(raw_para) + 1 :])
                break

    if not lines:
        return []
    lines = lines[:max_lines]
    if truncated:
        last = lines[-1].rstrip("…")
        while last and _tw(last + "…") > max_w:
            last = last[:-1]
        lines[-1] = (last + "…") if last else "…"
    return lines


def _get_yt_caption_overlay(text: str):
    global _yt_caption_cache
    if not text:
        return None
    cached_txt, cached_ov = _yt_caption_cache
    if cached_txt == text:
        return cached_ov

    font = _load_font(17, bold=True)
    probe = Image.new("RGBA", (1, 1), (0, 0, 0, 0))
    pd = ImageDraw.Draw(probe)
    pad_x = 10
    pad_y = 4
    line_gap = 2
    max_text_w = YT_W - 20 - pad_x * 2
    lines = _wrap_caption_lines(pd, text, font, max_text_w, max_lines=2)
    if not lines:
        _yt_caption_cache = (text, None)
        return None

    bboxes = [pd.textbbox((0, 0), ln, font=font, stroke_width=1) for ln in lines]
    widths = [b[2] - b[0] for b in bboxes]
    heights = [b[3] - b[1] for b in bboxes]
    pill_w = min(YT_W - 8, max(widths) + pad_x * 2)
    pill_h = sum(heights) + line_gap * (len(lines) - 1) + pad_y * 2
    strip_h = min(YT_H, pill_h)
    y_top = max(0, YT_H - strip_h - 4)

    ov_img = Image.new("RGBA", (YT_W, strip_h), (0, 0, 0, 0))
    od = ImageDraw.Draw(ov_img)
    x0 = (YT_W - pill_w) // 2
    od.rounded_rectangle((x0, 0, x0 + pill_w, strip_h - 1), radius=7, fill=(0, 0, 0, 178))

    cur_y = (strip_h - (sum(heights) + line_gap * (len(lines) - 1))) // 2
    for ln, b, lw, lh in zip(lines, bboxes, widths, heights):
        tx = (YT_W - lw) // 2 - b[0]
        ty = cur_y - b[1]
        od.text(
            (tx, ty),
            ln,
            font=font,
            fill=(255, 255, 255, 255),
            stroke_width=1,
            stroke_fill=(0, 0, 0, 235),
        )
        cur_y += lh + line_gap

    rgba = np.asarray(ov_img, dtype=np.uint16)
    alpha = rgba[:, :, 3:4]
    a256 = (alpha * 256 + 127) // 255
    inv_a = (256 - a256).astype(np.uint16)
    fg_rgb_premul = (rgba[:, :, :3] * a256).astype(np.uint16)
    fg_bgr_premul = fg_rgb_premul[:, :, ::-1].copy()
    ov = (y_top, strip_h, fg_rgb_premul, fg_bgr_premul, inv_a)
    _yt_caption_cache = (text, ov)
    return ov


def composite_yt_caption(frame: np.ndarray, caption: str, is_bgr: bool = False) -> np.ndarray:
    if not caption:
        return frame
    ov = _get_yt_caption_overlay(caption)
    if ov is None:
        return frame
    y_top, strip_h, fg_rgb_premul, fg_bgr_premul, inv_a = ov
    fg_premul = fg_bgr_premul if is_bgr else fg_rgb_premul
    bg = frame[y_top : y_top + strip_h]
    frame[y_top : y_top + strip_h] = ((bg.astype(np.uint16) * inv_a + fg_premul) >> 8).astype(np.uint8)
    return frame


def get_youtube_session(mgr):
    best = None
    best_score = -1
    try:
        for s in mgr.get_sessions():
            app_id = (s.source_app_user_model_id or "").lower()
            if not app_id or "spotify" in app_id:
                continue
            is_pwa = any(k in app_id for k in YT_PWA_IDS)
            is_browser = any(k in app_id for k in YT_BROWSER_IDS)
            if not (is_pwa or is_browser):
                continue
            try:
                playing = int(s.get_playback_info().playback_status == 4)
            except Exception:
                playing = 0
            score = playing * 2 + (1 if is_pwa else 0)
            if score > best_score:
                best_score = score
                best = s
    except Exception as e:
        log.warning("get_youtube_session error: %s", e)
    return best


def render_yt_text_banner(title: str, channel: str) -> bytes:
    img_t = Image.new("L", (YT_TEXT_W, YT_TEXT_SPLIT), 0)
    img_c = Image.new("L", (YT_TEXT_W, YT_TEXT_H - YT_TEXT_SPLIT), 0)
    f_title = _load_font(22, bold=True)
    f_chan = _load_font(17, bold=True)
    _draw_centered_l(img_t, title, f_title, YT_TEXT_W - 14)
    _draw_centered_l(img_c, channel, f_chan, YT_TEXT_W - 20)
    arr = np.vstack([np.asarray(img_t, dtype=np.uint8), np.asarray(img_c, dtype=np.uint8)])
    q = ((arr.astype(np.uint16) * 15 + 127) // 255).astype(np.uint8)
    packed = (q[:, 0::2] << 4) | q[:, 1::2]
    return packed.tobytes()


def encode_yt_bgr(bgr: np.ndarray, quality: int = YT_JPEG_QUALITY, caption: str = "") -> bytes:
    if bgr is None or bgr.ndim != 3 or bgr.shape[2] < 3:
        return b""
    sh, sw = bgr.shape[:2]
    if sw <= 0 or sh <= 0:
        return b""
    bgr3 = bgr[:, :, :3]
    q = max(30, min(95, int(quality)))
    scale = min(YT_W / sw, YT_H / sh)
    nw = max(1, min(YT_W, int(round(sw * scale))))
    nh = max(1, min(YT_H, int(round(sh * scale))))
    x0 = (YT_W - nw) // 2
    y0 = (YT_H - nh) // 2

    if cv2 is not None:
        if sw == nw and sh == nh:
            resized = bgr3
        else:
            resized = cv2.resize(bgr3, (nw, nh), interpolation=cv2.INTER_LINEAR)
        if nw == YT_W and nh == YT_H:
            canvas = resized.copy()
        else:
            canvas = np.zeros((YT_H, YT_W, 3), dtype=np.uint8)
            canvas[y0 : y0 + nh, x0 : x0 + nw] = resized
        if caption:
            composite_yt_caption(canvas, caption, is_bgr=True)
        ok, enc = cv2.imencode(
            ".jpg",
            canvas,
            [int(cv2.IMWRITE_JPEG_QUALITY), q, int(cv2.IMWRITE_JPEG_PROGRESSIVE), 0],
        )
        return enc.tobytes() if ok else b""

    rgb = np.ascontiguousarray(bgr3[:, :, ::-1])
    resized_im = Image.fromarray(rgb, "RGB").resize((nw, nh), Image.BILINEAR)
    canvas_im = Image.new("RGB", (YT_W, YT_H), (0, 0, 0))
    canvas_im.paste(resized_im, (x0, y0))
    if caption:
        arr_rgb = np.array(canvas_im, dtype=np.uint8, copy=True)
        composite_yt_caption(arr_rgb, caption, is_bgr=False)
        canvas_im = Image.fromarray(arr_rgb, "RGB")
    buf = BytesIO()
    canvas_im.save(buf, format="JPEG", quality=q, progressive=False, optimize=False, subsampling=2)
    return buf.getvalue()


def encode_yt_jpeg(img: Image.Image, quality: int = YT_JPEG_QUALITY, caption: str = "") -> bytes:
    rgb = img.convert("RGB")
    sw, sh = rgb.size
    if sw <= 0 or sh <= 0:
        return b""
    if cv2 is not None:
        bgr = cv2.cvtColor(np.asarray(rgb, dtype=np.uint8), cv2.COLOR_RGB2BGR)
        return encode_yt_bgr(bgr, quality=quality, caption=caption)
    scale = min(YT_W / sw, YT_H / sh)
    nw = max(1, min(YT_W, int(round(sw * scale))))
    nh = max(1, min(YT_H, int(round(sh * scale))))
    resized = rgb.resize((nw, nh), Image.BILINEAR)
    canvas = Image.new("RGB", (YT_W, YT_H), (0, 0, 0))
    canvas.paste(resized, ((YT_W - nw) // 2, (YT_H - nh) // 2))
    if caption:
        arr = np.array(canvas, dtype=np.uint8, copy=True)
        composite_yt_caption(arr, caption, is_bgr=False)
        canvas = Image.fromarray(arr, "RGB")
    buf = BytesIO()
    canvas.save(
        buf,
        format="JPEG",
        quality=max(30, min(95, int(quality))),
        progressive=False,
        optimize=False,
        subsampling=2,
    )
    return buf.getvalue()


def classify_pip_candidate(
    exe_name: str,
    class_name: str,
    title: str,
    is_topmost: bool,
    has_owner: bool,
    w: int,
    h: int,
    screen_w: int,
    screen_h: int,
) -> int:
    if w < 120 or h < 80:
        return 0
    if screen_w > 0 and w > int(screen_w * 0.72):
        return 0
    if screen_h > 0 and h > int(screen_h * 0.72):
        return 0
    exe = (exe_name or "").strip().lower()
    cls = (class_name or "").strip()
    tlow = (title or "").strip().lower()
    has_pip_title = any(k in tlow for k in PIP_TITLE_KEYWORDS)
    if exe in BROWSER_EXES and has_pip_title:
        return 3
    if is_topmost and has_pip_title:
        return 2
    if (
        exe in BROWSER_EXES
        and cls in ("Chrome_WidgetWin_1", "MozillaDialogClass", "MozillaWindowClass")
        and is_topmost
        and not any(k in tlow for k in PIP_REJECT_KEYWORDS)
    ):
        ar = w / float(h)
        max_w = max(160, int(screen_w * 0.65)) if screen_w > 0 else 1280
        max_h = max(120, int(screen_h * 0.65)) if screen_h > 0 else 720
        if 0.45 <= ar <= 3.2 and w <= max_w and h <= max_h:
            return 1
    return 0


class _WIN_RECT(ctypes.Structure):
    _fields_ = [
        ("left", ctypes.c_long),
        ("top", ctypes.c_long),
        ("right", ctypes.c_long),
        ("bottom", ctypes.c_long),
    ]


class _WIN_POINT(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_long),
        ("y", ctypes.c_long),
    ]


class _BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", ctypes.c_uint32),
        ("biWidth", ctypes.c_int32),
        ("biHeight", ctypes.c_int32),
        ("biPlanes", ctypes.c_uint16),
        ("biBitCount", ctypes.c_uint16),
        ("biCompression", ctypes.c_uint32),
        ("biSizeImage", ctypes.c_uint32),
        ("biXPelsPerMeter", ctypes.c_int32),
        ("biYPelsPerMeter", ctypes.c_int32),
        ("biClrUsed", ctypes.c_uint32),
        ("biClrImportant", ctypes.c_uint32),
    ]


class _BITMAPINFO(ctypes.Structure):
    _fields_ = [
        ("bmiHeader", _BITMAPINFOHEADER),
        ("bmiColors", ctypes.c_uint32 * 3),
    ]


_win32_apis_ready = False
_ENUM_WND_PROC = None


def _init_win32_apis():
    global _win32_apis_ready, _ENUM_WND_PROC
    if sys.platform != "win32" or _win32_apis_ready:
        return
    k32 = ctypes.windll.kernel32
    u32 = ctypes.windll.user32
    g32 = ctypes.windll.gdi32
    _ENUM_WND_PROC = ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)

    k32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    k32.OpenProcess.restype = ctypes.c_void_p
    k32.QueryFullProcessImageNameW.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_wchar_p,
        ctypes.POINTER(ctypes.c_uint32),
    ]
    k32.QueryFullProcessImageNameW.restype = ctypes.c_int
    k32.CloseHandle.argtypes = [ctypes.c_void_p]
    k32.CloseHandle.restype = ctypes.c_int

    u32.GetSystemMetrics.argtypes = [ctypes.c_int]
    u32.GetSystemMetrics.restype = ctypes.c_int
    u32.IsWindowVisible.argtypes = [ctypes.c_void_p]
    u32.IsWindowVisible.restype = ctypes.c_int
    u32.IsIconic.argtypes = [ctypes.c_void_p]
    u32.IsIconic.restype = ctypes.c_int
    u32.GetWindowRect.argtypes = [ctypes.c_void_p, ctypes.POINTER(_WIN_RECT)]
    u32.GetWindowRect.restype = ctypes.c_int
    u32.GetClientRect.argtypes = [ctypes.c_void_p, ctypes.POINTER(_WIN_RECT)]
    u32.GetClientRect.restype = ctypes.c_int
    u32.ClientToScreen.argtypes = [ctypes.c_void_p, ctypes.POINTER(_WIN_POINT)]
    u32.ClientToScreen.restype = ctypes.c_int
    u32.GetClassNameW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_int]
    u32.GetClassNameW.restype = ctypes.c_int
    u32.GetWindowTextW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_int]
    u32.GetWindowTextW.restype = ctypes.c_int
    u32.GetWindowLongW.argtypes = [ctypes.c_void_p, ctypes.c_int]
    u32.GetWindowLongW.restype = ctypes.c_long
    u32.GetWindow.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    u32.GetWindow.restype = ctypes.c_void_p
    u32.GetWindowThreadProcessId.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
    u32.GetWindowThreadProcessId.restype = ctypes.c_uint32
    u32.GetDC.argtypes = [ctypes.c_void_p]
    u32.GetDC.restype = ctypes.c_void_p
    u32.ReleaseDC.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    u32.ReleaseDC.restype = ctypes.c_int
    u32.PrintWindow.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32]
    u32.PrintWindow.restype = ctypes.c_int
    u32.EnumWindows.argtypes = [_ENUM_WND_PROC, ctypes.c_void_p]
    u32.EnumWindows.restype = ctypes.c_int

    g32.CreateCompatibleDC.argtypes = [ctypes.c_void_p]
    g32.CreateCompatibleDC.restype = ctypes.c_void_p
    g32.CreateCompatibleBitmap.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    g32.CreateCompatibleBitmap.restype = ctypes.c_void_p
    g32.SelectObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    g32.SelectObject.restype = ctypes.c_void_p
    g32.DeleteObject.argtypes = [ctypes.c_void_p]
    g32.DeleteObject.restype = ctypes.c_int
    g32.DeleteDC.argtypes = [ctypes.c_void_p]
    g32.DeleteDC.restype = ctypes.c_int
    g32.BitBlt.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_uint32,
    ]
    g32.BitBlt.restype = ctypes.c_int
    g32.GetDIBits.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_void_p,
        ctypes.POINTER(_BITMAPINFO),
        ctypes.c_uint32,
    ]
    g32.GetDIBits.restype = ctypes.c_int

    _win32_apis_ready = True


def _win32_exe_name(pid: int) -> str:
    if sys.platform != "win32" or pid <= 0:
        return ""
    _init_win32_apis()
    k32 = ctypes.windll.kernel32
    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid)
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(512)
        size = ctypes.c_uint32(len(buf))
        if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
            return os.path.basename(buf.value)
        return ""
    finally:
        k32.CloseHandle(h)


def find_pip_window() -> tuple[int, tuple[int, int, int, int]] | None:
    if sys.platform != "win32":
        return None
    _init_win32_apis()
    user32 = ctypes.windll.user32
    GWL_EXSTYLE = -20
    WS_EX_TOPMOST = 0x00000008
    GW_OWNER = 4

    screen_w = int(user32.GetSystemMetrics(0))
    screen_h = int(user32.GetSystemMetrics(1))
    candidates: list[tuple[int, int, int, int, tuple[int, int, int, int]]] = []

    def _cb(hwnd, _lparam):
        try:
            if not hwnd or not user32.IsWindowVisible(hwnd) or user32.IsIconic(hwnd):
                return 1
            rect = _WIN_RECT()
            if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
                return 1
            w = int(rect.right - rect.left)
            h = int(rect.bottom - rect.top)
            if w < 120 or h < 80:
                return 1

            cls_buf = ctypes.create_unicode_buffer(128)
            user32.GetClassNameW(hwnd, cls_buf, len(cls_buf))
            title_buf = ctypes.create_unicode_buffer(256)
            user32.GetWindowTextW(hwnd, title_buf, len(title_buf))
            exstyle = int(user32.GetWindowLongW(hwnd, GWL_EXSTYLE))
            is_topmost = (exstyle & WS_EX_TOPMOST) != 0
            has_owner = bool(user32.GetWindow(hwnd, GW_OWNER))

            pid = ctypes.c_uint32(0)
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            exe = _win32_exe_name(int(pid.value))

            tier = classify_pip_candidate(
                exe, cls_buf.value, title_buf.value, is_topmost, has_owner, w, h, screen_w, screen_h
            )
            if tier > 0:
                candidates.append(
                    (tier, 0 if has_owner else 1, w * h, int(hwnd), (int(rect.left), int(rect.top), int(rect.right), int(rect.bottom)))
                )
        except Exception as e:
            log.warning("PiP window callback error: %s", e)
        return 1

    try:
        user32.EnumWindows(_ENUM_WND_PROC(_cb), None)
    except Exception as e:
        log.warning("EnumWindows PiP scan failed: %s", e)
        return None
    if not candidates:
        return None
    candidates.sort(key=lambda x: (x[0], x[1], x[2]), reverse=True)
    _, _, _, hwnd, bbox = candidates[0]
    return hwnd, bbox


class _PipCapturer:
    def __init__(self):
        self._lock = threading.Lock()
        self.hwnd = 0
        self.w = 0
        self.h = 0
        self.hdc_mem = None
        self.hbmp = None
        self.old_obj = None
        self.raw_buf = None
        self.bmi = None
        self.pw_black_streak = 0

    def _release_gdi_unlocked(self):
        if sys.platform != "win32":
            self.hdc_mem = None
            self.hbmp = None
            self.old_obj = None
            self.raw_buf = None
            self.bmi = None
            self.w = 0
            self.h = 0
            return
        gdi32 = ctypes.windll.gdi32
        if self.hdc_mem and self.old_obj:
            try:
                gdi32.SelectObject(self.hdc_mem, self.old_obj)
            except Exception:
                pass
        if self.hbmp:
            try:
                gdi32.DeleteObject(self.hbmp)
            except Exception:
                pass
        if self.hdc_mem:
            try:
                gdi32.DeleteDC(self.hdc_mem)
            except Exception:
                pass
        self.hdc_mem = None
        self.hbmp = None
        self.old_obj = None
        self.raw_buf = None
        self.bmi = None
        self.w = 0
        self.h = 0

    def reset(self):
        with self._lock:
            self._release_gdi_unlocked()
            self.hwnd = 0
            self.pw_black_streak = 0

    def _ensure_surface_unlocked(self, hwnd: int, w: int, h: int, hdc_ref) -> bool:
        if self.hdc_mem and self.hbmp and self.raw_buf is not None and self.bmi is not None and self.w == w and self.h == h:
            return True
        self._release_gdi_unlocked()
        gdi32 = ctypes.windll.gdi32
        hdc_mem = gdi32.CreateCompatibleDC(hdc_ref)
        if not hdc_mem:
            return False
        hbmp = gdi32.CreateCompatibleBitmap(hdc_ref, w, h)
        if not hbmp:
            gdi32.DeleteDC(hdc_mem)
            return False
        old_obj = gdi32.SelectObject(hdc_mem, hbmp)
        bmi = _BITMAPINFO()
        bmi.bmiHeader.biSize = ctypes.sizeof(_BITMAPINFOHEADER)
        bmi.bmiHeader.biWidth = w
        bmi.bmiHeader.biHeight = -h
        bmi.bmiHeader.biPlanes = 1
        bmi.bmiHeader.biBitCount = 32
        bmi.bmiHeader.biCompression = 0
        self.hdc_mem = hdc_mem
        self.hbmp = hbmp
        self.old_obj = old_obj
        self.raw_buf = ctypes.create_string_buffer(w * h * 4)
        self.bmi = bmi
        self.w = w
        self.h = h
        return True

    def capture_bgr(self, hwnd: int, fallback_bbox: tuple[int, int, int, int]) -> np.ndarray | None:
        if sys.platform == "win32":
            _init_win32_apis()
            user32 = ctypes.windll.user32
            gdi32 = ctypes.windll.gdi32
            SRCCOPY = 0x00CC0020
            with self._lock:
                if hwnd != self.hwnd:
                    self._release_gdi_unlocked()
                    self.hwnd = hwnd
                    self.pw_black_streak = 0
                rect = _WIN_RECT()
                if user32.GetClientRect(hwnd, ctypes.byref(rect)):
                    w = int(rect.right - rect.left)
                    h = int(rect.bottom - rect.top)
                    if w >= 64 and h >= 40:
                        hdc_win = user32.GetDC(hwnd)
                        if hdc_win:
                            try:
                                if self._ensure_surface_unlocked(hwnd, w, h, hdc_win):
                                    if self.pw_black_streak < 2:
                                        ok = user32.PrintWindow(hwnd, self.hdc_mem, 3)
                                        if not ok:
                                            ok = user32.PrintWindow(hwnd, self.hdc_mem, 2)
                                        if ok:
                                            rows = gdi32.GetDIBits(
                                                self.hdc_mem, self.hbmp, 0, h, self.raw_buf, ctypes.byref(self.bmi), 0
                                            )
                                            if rows == h:
                                                arr = np.frombuffer(self.raw_buf, dtype=np.uint8).reshape((h, w, 4))
                                                bgr = arr[:, :, :3]
                                                if int(bgr.max()) > 4:
                                                    self.pw_black_streak = 0
                                                    return bgr.copy()
                                        self.pw_black_streak += 1

                                    pt = _WIN_POINT(0, 0)
                                    if user32.ClientToScreen(hwnd, ctypes.byref(pt)):
                                        hdc_scr = user32.GetDC(None)
                                        if hdc_scr:
                                            try:
                                                if gdi32.BitBlt(self.hdc_mem, 0, 0, w, h, hdc_scr, pt.x, pt.y, SRCCOPY):
                                                    rows = gdi32.GetDIBits(
                                                        self.hdc_mem, self.hbmp, 0, h, self.raw_buf, ctypes.byref(self.bmi), 0
                                                    )
                                                    if rows == h:
                                                        arr = np.frombuffer(self.raw_buf, dtype=np.uint8).reshape((h, w, 4))
                                                        return arr[:, :, :3].copy()
                                            finally:
                                                user32.ReleaseDC(None, hdc_scr)
                            except Exception as e:
                                log.debug("Win32 PiP capture failed: %s", e)
                                self._release_gdi_unlocked()
                            finally:
                                try:
                                    user32.ReleaseDC(hwnd, hdc_win)
                                except Exception:
                                    pass

        if ImageGrab is not None:
            try:
                im = ImageGrab.grab(bbox=fallback_bbox, all_screens=True).convert("RGB")
                return np.asarray(im, dtype=np.uint8)[:, :, ::-1].copy()
            except Exception as e:
                log.debug("ImageGrab PiP fallback failed: %s", e)
        return None


_pip_capturer = _PipCapturer()
atexit.register(_pip_capturer.reset)


def capture_pip_image(hwnd: int, fallback_bbox: tuple[int, int, int, int]) -> Image.Image | None:
    bgr = _pip_capturer.capture_bgr(hwnd, fallback_bbox)
    if bgr is None:
        return None
    return Image.fromarray(np.ascontiguousarray(bgr[:, :, ::-1]), "RGB")


def _capture_and_encode_pip(hwnd: int, fallback_bbox: tuple[int, int, int, int]) -> bytes:
    bgr = _pip_capturer.capture_bgr(hwnd, fallback_bbox)
    if bgr is None:
        return b""
    return encode_yt_bgr(bgr, YT_JPEG_QUALITY, caption=get_active_yt_caption())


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


TW_CITY_ZH = {
    "taipei": "台北市",
    "taipei city": "台北市",
    "new taipei": "新北市",
    "new taipei city": "新北市",
    "xinbei": "新北市",
    "taoyuan": "桃園市",
    "taoyuan city": "桃園市",
    "taichung": "台中市",
    "taichung city": "台中市",
    "tainan": "台南市",
    "tainan city": "台南市",
    "kaohsiung": "高雄市",
    "kaohsiung city": "高雄市",
    "keelung": "基隆市",
    "hsinchu": "新竹市",
    "hsinchu city": "新竹市",
    "hsinchu county": "新竹縣",
    "zhubei": "竹北市",
    "miaoli": "苗栗縣",
    "changhua": "彰化縣",
    "nantou": "南投縣",
    "yunlin": "雲林縣",
    "chiayi": "嘉義市",
    "chiayi city": "嘉義市",
    "chiayi county": "嘉義縣",
    "pingtung": "屏東縣",
    "yilan": "宜蘭縣",
    "hualien": "花蓮縣",
    "taitung": "台東縣",
    "penghu": "澎湖縣",
    "kinmen": "金門縣",
    "lienchiang": "連江縣",
    "matsu": "馬祖",
    "banqiao": "板橋區",
    "zhonghe": "中和區",
    "yonghe": "永和區",
    "xindian": "新店區",
    "sanchong": "三重區",
    "xinzhuang": "新莊區",
    "tucheng": "土城區",
    "luzhou": "蘆洲區",
    "xizhi": "汐止區",
    "tamsui": "淡水區",
    "danshui": "淡水區",
    "linkou": "林口區",
    "shulin": "樹林區",
    "zhongli": "中壢區",
    "chungli": "中壢區",
    "pingzhen": "平鎮區",
    "yangmei": "楊梅區",
    "fengyuan": "豐原區",
    "beitun": "北屯區",
    "xitun": "西屯區",
    "nantun": "南屯區",
    "yongkang": "永康區",
    "zuoying": "左營區",
    "sanmin": "三民區",
    "fengshan": "鳳山區",
    "gangshan": "岡山區",
    "neihu": "內湖區",
    "shilin": "士林區",
    "beitou": "北投區",
    "daan": "大安區",
    "da'an": "大安區",
    "xinyi": "信義區",
    "songshan": "松山區",
    "zhongshan": "中山區",
    "zhongzheng": "中正區",
    "wanhua": "萬華區",
    "nangang": "南港區",
    "wenshan": "文山區",
    "datong": "大同區",
}

WMO_WEATHER = {
    0: ("晴朗", "sun"),
    1: ("大致晴朗", "partly"),
    2: ("多雲時晴", "partly"),
    3: ("陰天", "cloud"),
    45: ("有霧", "fog"),
    48: ("濃霧", "fog"),
    51: ("毛毛雨", "drizzle"),
    53: ("小雨", "drizzle"),
    55: ("細雨", "drizzle"),
    56: ("凍毛雨", "drizzle"),
    57: ("凍雨", "rain"),
    61: ("小雨", "rain"),
    63: ("中雨", "rain"),
    65: ("大雨", "heavy_rain"),
    66: ("凍小雨", "rain"),
    67: ("凍大雨", "heavy_rain"),
    71: ("小雪", "snow"),
    73: ("中雪", "snow"),
    75: ("大雪", "snow"),
    77: ("霰雪", "snow"),
    80: ("短暫陣雨", "rain"),
    81: ("陣雨", "rain"),
    82: ("強陣雨", "heavy_rain"),
    85: ("陣雪", "snow"),
    86: ("強陣雪", "snow"),
    95: ("雷雨", "storm"),
    96: ("雷雨伴冰雹", "storm"),
    99: ("強雷暴冰雹", "storm"),
}

_loc_cache: dict = {"key": None, "ts": 0.0, "val": None}


def _http_get_json(url: str, timeout: float = 6.0) -> dict | None:
    req = urllib.request.Request(url, headers={"User-Agent": "NowPlayingPC/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8", errors="replace"))
    except Exception as e:
        log.debug("HTTP fetch failed (%s): %s", url.split("?")[0], e)
        return None


def _has_cjk(s: str) -> bool:
    return any("\u4e00" <= ch <= "\u9fff" for ch in s)


def _localize_city_name(raw_city: str, raw_region: str = "") -> str:
    for cand in (raw_city, raw_region):
        s = (cand or "").strip()
        if not s:
            continue
        if _has_cjk(s):
            return s
        low = s.lower()
        if low in TW_CITY_ZH:
            return TW_CITY_ZH[low]
        for suffix in (" city", " county", " district", " township"):
            if low.endswith(suffix):
                stem = low[: -len(suffix)].strip()
                if stem in TW_CITY_ZH:
                    return TW_CITY_ZH[stem]
    return (raw_city or raw_region or "").strip()


def resolve_location(city_override: str) -> tuple[float, float, str] | None:
    key = city_override.strip()
    now = time.time()
    if _loc_cache["val"] is not None and _loc_cache["key"] == key and (now - _loc_cache["ts"]) < 3600:
        return _loc_cache["val"]

    res: tuple[float, float, str] | None = None
    if key:
        q = urllib.parse.quote(key)
        for lang_param in ("&language=zh", ""):
            data = _http_get_json(
                f"https://geocoding-api.open-meteo.com/v1/search?name={q}&count=1{lang_param}&format=json"
            )
            items = (data or {}).get("results") or []
            if items:
                r = items[0]
                name = str(r.get("name") or key)
                if not _has_cjk(name):
                    name = _localize_city_name(name) or name
                res = (float(r["latitude"]), float(r["longitude"]), name)
                break
    else:
        lat = lon = None
        raw_city = raw_region = ""

        d = _http_get_json("https://ipwho.is/")
        if d and d.get("success") is not False and d.get("latitude") is not None:
            lat = float(d["latitude"])
            lon = float(d["longitude"])
            raw_city = str(d.get("city") or "")
            raw_region = str(d.get("region") or "")

        if lat is None:
            d = _http_get_json("http://ip-api.com/json/?fields=status,city,regionName,lat,lon")
            if d and d.get("status") == "success" and d.get("lat") is not None:
                lat = float(d["lat"])
                lon = float(d["lon"])
                raw_city = str(d.get("city") or "")
                raw_region = str(d.get("regionName") or "")

        if lat is None:
            d = _http_get_json("https://ipapi.co/json/")
            if d and d.get("latitude") is not None:
                lat = float(d["latitude"])
                lon = float(d["longitude"])
                raw_city = str(d.get("city") or "")
                raw_region = str(d.get("region") or "")

        if lat is None:
            d = _http_get_json("https://ipinfo.io/json")
            if d and "," in str(d.get("loc", "")):
                p0, p1 = str(d["loc"]).split(",", 1)
                try:
                    lat, lon = float(p0), float(p1)
                    raw_city = str(d.get("city") or "")
                    raw_region = str(d.get("region") or "")
                except ValueError:
                    lat = lon = None

        if lat is not None and lon is not None:
            name = _localize_city_name(raw_city, raw_region)
            if not _has_cjk(name):
                rev = _http_get_json(
                    f"https://api.bigdatacloud.net/data/reverse-geocode-client?latitude={lat:.4f}&longitude={lon:.4f}&localityLanguage=zh-Hant",
                    timeout=4.0,
                )
                if rev:
                    zh_name = str(
                        rev.get("city") or rev.get("locality") or rev.get("principalSubdivision") or ""
                    ).strip()
                    if zh_name:
                        name = zh_name
            res = (lat, lon, name or raw_city or raw_region or "目前地區")

    if res is not None:
        _loc_cache["key"] = key
        _loc_cache["ts"] = now
        _loc_cache["val"] = res
    return res


def fetch_weather(city_override: str = "") -> dict | None:
    loc = resolve_location(city_override)
    if not loc:
        return None
    lat, lon, city = loc
    url = (
        f"https://api.open-meteo.com/v1/forecast"
        f"?latitude={lat:.4f}&longitude={lon:.4f}"
        f"&current=temperature_2m,relative_humidity_2m,apparent_temperature,"
        f"weather_code,wind_speed_10m,is_day"
        f"&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max"
        f"&timezone=auto&forecast_days=1"
    )
    data = _http_get_json(url)
    if not data or "current" not in data:
        return None
    cur = data.get("current") or {}
    daily = data.get("daily") or {}
    temp = round(float(cur.get("temperature_2m", 0)))
    feels = round(float(cur.get("apparent_temperature", temp)))
    hum = int(round(float(cur.get("relative_humidity_2m", 0))))
    wind = round(float(cur.get("wind_speed_10m", 0)))
    code = int(cur.get("weather_code", 0))
    is_day = bool(cur.get("is_day", 1))
    hi_list = daily.get("temperature_2m_max") or [temp]
    lo_list = daily.get("temperature_2m_min") or [temp]
    pop_list = daily.get("precipitation_probability_max") or [0]
    hi = round(float(hi_list[0]))
    lo = round(float(lo_list[0]))
    pop = int(round(float(pop_list[0] or 0)))
    desc, icon = WMO_WEATHER.get(code, ("陰晴不定", "cloud"))
    if not is_day and code in (0, 1):
        desc = "晴朗夜晚" if code == 0 else "晴時多雲"
    now_dt = datetime.now()
    weekdays = ("週一", "週二", "週三", "週四", "週五", "週六", "週日")
    date_str = f"{now_dt.month}/{now_dt.day} {weekdays[now_dt.weekday()]} {now_dt.strftime('%H:%M')}"
    return {
        "city": city,
        "temp": temp,
        "feels": feels,
        "hum": hum,
        "wind": wind,
        "code": code,
        "is_day": is_day,
        "desc": desc,
        "icon": icon,
        "hi": hi,
        "lo": lo,
        "pop": pop,
        "date_str": date_str,
    }


def _draw_cloud(d: ImageDraw.ImageDraw, cx: int, cy: int, scale: float, color: tuple):
    r1 = int(28 * scale)
    r2 = int(38 * scale)
    r3 = int(26 * scale)
    d.ellipse(
        (cx - int(54 * scale), cy - int(22 * scale), cx - int(54 * scale) + 2 * r1, cy - int(22 * scale) + 2 * r1),
        fill=color,
    )
    d.ellipse(
        (cx - int(26 * scale), cy - int(44 * scale), cx - int(26 * scale) + 2 * r2, cy - int(44 * scale) + 2 * r2),
        fill=color,
    )
    d.ellipse(
        (cx + int(12 * scale), cy - int(18 * scale), cx + int(12 * scale) + 2 * r3, cy - int(18 * scale) + 2 * r3),
        fill=color,
    )
    d.rounded_rectangle(
        (cx - int(58 * scale), cy - int(4 * scale), cx + int(58 * scale), cy + int(34 * scale)),
        radius=int(18 * scale),
        fill=color,
    )


def _draw_sun(d: ImageDraw.ImageDraw, cx: int, cy: int, r: int):
    d.ellipse((cx - int(r * 1.45), cy - int(r * 1.45), cx + int(r * 1.45), cy + int(r * 1.45)), fill=(255, 210, 70, 55))
    for k in range(8):
        ang = k * math.pi / 4.0
        x0 = cx + math.cos(ang) * (r * 1.25)
        y0 = cy + math.sin(ang) * (r * 1.25)
        x1 = cx + math.cos(ang) * (r * 1.68)
        y1 = cy + math.sin(ang) * (r * 1.68)
        d.line((x0, y0, x1, y1), fill=(255, 218, 90, 240), width=max(4, r // 5))
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(255, 208, 64, 255))


def _draw_moon(canvas: Image.Image, cx: int, cy: int, r: int):
    w, h = canvas.size
    mask = Image.new("L", (w, h), 0)
    md = ImageDraw.Draw(mask)
    md.ellipse((cx - r, cy - r, cx + r, cy + r), fill=255)
    md.ellipse((cx - int(r * 0.35), cy - int(r * 1.15), cx + int(r * 1.35), cy + int(r * 0.55)), fill=0)
    layer = Image.new("RGBA", (w, h), (255, 228, 140, 255))
    layer.putalpha(mask)
    canvas.alpha_composite(layer)


def _draw_weather_icon(icon_kind: str, is_day: bool, size: int = 120) -> Image.Image:
    s = size * 2  # 2x supersampling for crisp anti-aliasing
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    cx, cy = s // 2, s // 2

    if icon_kind == "sun":
        if is_day:
            _draw_sun(d, cx, cy, int(s * 0.20))
        else:
            _draw_moon(img, cx, cy, int(s * 0.24))
            d = ImageDraw.Draw(img)
            for sx, sy, sr in ((cx + 52, cy - 42, 6), (cx + 66, cy - 8, 4), (cx - 56, cy - 48, 4)):
                d.ellipse((sx - sr, sy - sr, sx + sr, sy + sr), fill=(255, 245, 200, 235))
    elif icon_kind == "partly":
        if is_day:
            _draw_sun(d, cx - 34, cy - 26, int(s * 0.14))
        else:
            _draw_moon(img, cx - 30, cy - 24, int(s * 0.16))
            d = ImageDraw.Draw(img)
        _draw_cloud(d, cx + 10, cy + 16, 1.32, (242, 248, 255, 250))
    elif icon_kind == "cloud":
        _draw_cloud(d, cx - 18, cy - 10, 1.12, (205, 222, 244, 220))
        _draw_cloud(d, cx + 12, cy + 14, 1.32, (244, 249, 255, 250))
    elif icon_kind == "fog":
        _draw_cloud(d, cx, cy - 16, 1.24, (226, 236, 248, 240))
        for fy in (cy + 34, cy + 54, cy + 74):
            d.rounded_rectangle((cx - 72, fy, cx + 72, fy + 10), radius=5, fill=(210, 225, 242, 215))
    elif icon_kind in ("drizzle", "rain", "heavy_rain"):
        cloud_col = (195, 212, 232, 245) if icon_kind == "heavy_rain" else (234, 242, 255, 250)
        _draw_cloud(d, cx, cy - 18, 1.28, cloud_col)
        drops = (-44, -14, 16, 46) if icon_kind == "rain" else ((-36, 0, 36) if icon_kind == "drizzle" else (-52, -26, 0, 26, 52))
        drop_len = 20 if icon_kind == "drizzle" else 34
        drop_col = (130, 210, 255, 245) if icon_kind != "heavy_rain" else (96, 196, 255, 255)
        for dx in drops:
            d.line((cx + dx, cy + 32, cx + dx - 12, cy + 32 + drop_len), fill=drop_col, width=7)
    elif icon_kind == "storm":
        _draw_cloud(d, cx, cy - 22, 1.30, (190, 206, 228, 245))
        bolt = [
            (cx + 8, cy + 20),
            (cx - 18, cy + 54),
            (cx + 2, cy + 54),
            (cx - 12, cy + 92),
            (cx + 30, cy + 44),
            (cx + 8, cy + 44),
        ]
        d.polygon(bolt, fill=(255, 214, 56, 255))
        for dx in (-44, 42):
            d.line((cx + dx, cy + 32, cx + dx - 10, cy + 62), fill=(120, 205, 255, 235), width=6)
    elif icon_kind == "snow":
        _draw_cloud(d, cx, cy - 18, 1.28, (236, 244, 255, 250))
        for sx, sy in ((cx - 42, cy + 42), (cx, cy + 54), (cx + 42, cy + 42), (cx - 20, cy + 74), (cx + 22, cy + 74)):
            d.ellipse((sx - 7, sy - 7, sx + 7, sy + 7), fill=(255, 255, 255, 245))
    else:
        _draw_cloud(d, cx, cy, 1.28, (238, 245, 255, 250))

    return img.resize((size, size), Image.LANCZOS)


def render_weather_image(w: dict) -> bytes:
    icon_kind = w.get("icon", "cloud")
    is_day = bool(w.get("is_day", True))

    if not is_day:
        c_top, c_mid, c_bot = (8, 14, 34), (16, 30, 66), (8, 12, 24)
    elif icon_kind in ("sun", "partly"):
        c_top, c_mid, c_bot = (12, 48, 108), (24, 82, 146), (10, 32, 68)
    elif icon_kind in ("drizzle", "rain", "heavy_rain", "storm"):
        c_top, c_mid, c_bot = (12, 26, 50), (24, 46, 78), (10, 18, 34)
    elif icon_kind == "snow":
        c_top, c_mid, c_bot = (24, 52, 90), (42, 78, 120), (16, 32, 58)
    else:
        c_top, c_mid, c_bot = (22, 38, 60), (38, 58, 86), (16, 24, 40)

    t = np.linspace(0.0, 1.0, LCD_SIZE)
    grad = np.zeros((LCD_SIZE, LCD_SIZE, 3), dtype=np.float32)
    for ch in range(3):
        col = np.interp(t, [0.0, 0.55, 1.0], [c_top[ch], c_mid[ch], c_bot[ch]])
        grad[:, :, ch] = col[:, None]

    # Subtle bottom darkening so white ESP32 touch controls stand out clearly
    vig_t = np.clip((np.arange(LCD_SIZE) - 350) / 95.0, 0.0, 1.0)[:, None, None]
    dark = np.array([[[8.0, 12.0, 20.0]]], dtype=np.float32)
    arr = grad * (1.0 - 0.85 * vig_t) + dark * (0.85 * vig_t)

    canvas = Image.fromarray(np.clip(arr, 0, 255).astype(np.uint8), "RGB").convert("RGBA")
    draw = ImageDraw.Draw(canvas)

    if not is_day and icon_kind in ("sun", "partly"):
        for sx, sy, sr in ((128, 86, 1), (342, 74, 2), (376, 132, 1), (96, 152, 1), (318, 186, 1)):
            draw.ellipse((sx - sr, sy - sr, sx + sr, sy + sr), fill=(255, 255, 255, 165))

    f_date = _load_font(16, bold=True)
    f_city = _load_font(30, bold=True)
    f_temp = _load_font(76, bold=True)
    f_unit = _load_font(24, bold=True)
    f_desc = _load_font(25, bold=True)
    f_sub = _load_font(19, bold=True)
    f_lbl = _load_font(15, bold=True)
    f_val = _load_font(20, bold=True)

    icon_img = _draw_weather_icon(icon_kind, is_day, size=116)
    canvas.alpha_composite(icon_img, (66, 108))

    # Dark frosted-glass detail card (y=286..356, well inside circular screen)
    overlay = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 0))
    od = ImageDraw.Draw(overlay)
    od.rounded_rectangle((66, 286, 400, 356), radius=20, fill=(6, 14, 28, 165), outline=(255, 255, 255, 115), width=1)
    od.line((177, 298, 177, 344), fill=(255, 255, 255, 85), width=1)
    od.line((289, 298, 289, 344), fill=(255, 255, 255, 85), width=1)
    canvas = Image.alpha_composite(canvas, overlay)

    shadow_layer = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 0))
    text_layer = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 0))
    shadow_draw = ImageDraw.Draw(shadow_layer)
    text_draw = ImageDraw.Draw(text_layer)

    def draw_txt(xy, text, font, fill=(255, 255, 255, 255), shadow_off=(1, 2), shadow_alpha=180):
        shadow_draw.text(
            (xy[0] + shadow_off[0], xy[1] + shadow_off[1]),
            text,
            fill=(0, 0, 0, shadow_alpha),
            font=font,
        )
        text_draw.text(xy, text, fill=fill, font=font)

    date_str = _fit_ttf(text_draw, str(w.get("date_str", "")), f_date, 280)
    dw = text_draw.textlength(date_str, font=f_date)
    draw_txt(((LCD_SIZE - dw) / 2, 36), date_str, f_date, fill=(238, 246, 255, 255))

    city = _fit_ttf(text_draw, str(w.get("city", "")), f_city, 284)
    cw = text_draw.textlength(city, font=f_city)
    draw_txt(((LCD_SIZE - cw) / 2, 58), city, f_city, fill=(255, 255, 255, 255))

    temp_str = f"{w['temp']}°"
    tw = text_draw.textlength(temp_str, font=f_temp)
    tx = 202
    draw_txt((tx, 100), temp_str, f_temp, fill=(255, 255, 255, 255), shadow_off=(2, 3))
    if tx + tw + 18 < 414:
        draw_txt((tx + tw + 2, 116), "C", f_unit, fill=(238, 246, 255, 255))

    desc = _fit_ttf(text_draw, str(w.get("desc", "")), f_desc, 200)
    draw_txt((206, 192), desc, f_desc, fill=(255, 255, 255, 255))

    hilo = _fit_ttf(text_draw, f"最高 {w['hi']}°  最低 {w['lo']}°  體感 {w['feels']}°", f_sub, 384)
    hw = text_draw.textlength(hilo, font=f_sub)
    draw_txt(((LCD_SIZE - hw) / 2, 242), hilo, f_sub, fill=(242, 248, 255, 255))

    metrics = [
        (121, "濕度", f"{w['hum']}%"),
        (233, "降雨機率", f"{w['pop']}%"),
        (345, "風速", f"{w['wind']} km/h"),
    ]
    for mx, lbl, val in metrics:
        lbl_fit = _fit_ttf(text_draw, lbl, f_lbl, 104)
        val_fit = _fit_ttf(text_draw, val, f_val, 104)
        lw = text_draw.textlength(lbl_fit, font=f_lbl)
        vw = text_draw.textlength(val_fit, font=f_val)
        draw_txt((mx - lw / 2, 294), lbl_fit, f_lbl, fill=(226, 238, 255, 255), shadow_off=(1, 1), shadow_alpha=150)
        draw_txt((mx - vw / 2, 320), val_fit, f_val, fill=(255, 255, 255, 255), shadow_off=(1, 2), shadow_alpha=170)

    canvas = Image.alpha_composite(canvas, shadow_layer)
    canvas = Image.alpha_composite(canvas, text_layer)

    rgb = canvas.convert("RGB")
    a = np.asarray(rgb, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype("<u2").tobytes()


def send_weather(link, rgb565: bytes) -> bool:
    strip = 16
    row_bytes = LCD_SIZE * 2
    for y in range(0, LCD_SIZE, strip):
        if _stop_event.is_set():
            return False
        h = min(strip, LCD_SIZE - y)
        chunk = rgb565[y * row_bytes : (y + h) * row_bytes]
        if not send_packet(link, 14, struct.pack("<HH", y, h) + chunk):
            return False
    return True


KNOWN_CRYPTO = {
    "BTC", "ETH", "SOL", "BNB", "XRP", "DOGE", "ADA", "AVAX", "DOT", "LINK",
    "LTC", "MATIC", "POL", "UNI", "ATOM", "TON", "TRX", "SHIB", "SUI", "PEPE",
    "ARB", "OP", "NEAR", "APT", "FIL", "BCH", "XLM", "HBAR", "USDT", "USDC",
}

STOCK_NAMES_ZH = {
    "2330": "台積電", "2317": "鴻海", "2454": "聯發科", "2308": "台達電",
    "2382": "廣達", "2881": "富邦金", "2882": "國泰金", "2891": "中信金",
    "2412": "中華電", "2303": "聯電", "3711": "日月光", "2603": "長榮",
    "3231": "緯創", "2357": "華碩", "3008": "大立光", "2379": "瑞昱",
    "0050": "台灣50", "0056": "高股息", "00878": "國泰永續", "00919": "群益高息",
    "006208": "富邦台50", "00713": "台灣高息", "00929": "復華高息", "00679B": "美債20年",
    "^TWII": "加權指數",
    "NVDA": "輝達", "AAPL": "蘋果", "TSLA": "特斯拉", "MSFT": "微軟",
    "GOOG": "Alphabet", "GOOGL": "Alphabet", "AMZN": "亞馬遜", "META": "Meta",
    "AMD": "超微", "TSM": "台積電ADR", "INTC": "英特爾", "AVGO": "博通",
    "QQQ": "那指100", "SPY": "標普500", "VOO": "Vanguard", "NFLX": "網飛",
    "BTC": "比特幣", "ETH": "以太幣", "SOL": "索拉納", "BNB": "幣安幣",
    "XRP": "瑞波幣", "DOGE": "狗狗幣", "ADA": "艾達幣", "SUI": "Sui",
    "TON": "Toncoin", "AVAX": "雪崩幣", "LINK": "Chainlink", "LTC": "萊特幣",
    "SHIB": "柴犬幣", "PEPE": "Pepe",
}


def resolve_stock_spec(sym: str) -> tuple[str, str, list[str]]:
    s = sym.strip().upper()
    if s.endswith(".TW") or s.endswith(".TWO"):
        return s.split(".", 1)[0], "tw", [s]
    if s.endswith("-USD") or s.endswith("-USDT") or s.endswith("-TWD"):
        return s.split("-", 1)[0], "crypto", [s]
    if re.fullmatch(r"\d{4,6}[A-Z]?", s):
        return s, "tw", [f"{s}.TW", f"{s}.TWO"]
    if s.startswith("^"):
        disp = "加權指數" if s == "^TWII" else s
        return disp, ("tw" if s == "^TWII" else "us"), [s]
    if s in KNOWN_CRYPTO:
        return s, "crypto", [f"{s}-USD"]
    return s, "us", [s]


def _fetch_yf_chart(yf_sym: str) -> dict | None:
    qsym = urllib.parse.quote(yf_sym, safe="")
    for host in ("query1.finance.yahoo.com", "query2.finance.yahoo.com"):
        url = f"https://{host}/v8/finance/chart/{qsym}?range=1d&interval=15m&includePrePost=false"
        try:
            req = urllib.request.Request(
                url,
                headers={
                    "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64) NowPlayingPC/1.0",
                    "Accept": "application/json",
                },
            )
            with urllib.request.urlopen(req, timeout=7) as resp:
                data = json.loads(resp.read().decode("utf-8"))
            res = (data.get("chart") or {}).get("result")
            if isinstance(res, list) and res:
                return res[0]
        except Exception:
            continue
    return None


def _fetch_single_quote(raw_sym: str) -> dict:
    disp, mkt, cands = resolve_stock_spec(raw_sym)
    cached_yf = _resolved_yf_sym.get(raw_sym)
    if cached_yf and cached_yf in cands:
        cands = [cached_yf] + [c for c in cands if c != cached_yf]

    for yf_sym in cands:
        res = _fetch_yf_chart(yf_sym)
        if not res:
            continue
        meta = res.get("meta") or {}
        quote_list = ((res.get("indicators") or {}).get("quote") or [{}])[0]
        closes = [float(x) for x in (quote_list.get("close") or []) if isinstance(x, (int, float))]

        price = meta.get("regularMarketPrice")
        if not isinstance(price, (int, float)) and closes:
            price = closes[-1]
        if not isinstance(price, (int, float)):
            continue

        prev = meta.get("previousClose")
        if not isinstance(prev, (int, float)) or prev <= 0:
            prev = meta.get("chartPreviousClose")
        if not isinstance(prev, (int, float)) or prev <= 0:
            prev = closes[0] if closes else price

        pts = closes if len(closes) >= 2 else [float(prev), float(price)]
        pct = ((float(price) - float(prev)) / float(prev) * 100.0) if prev else 0.0
        currency = str(meta.get("currency") or ("TWD" if mkt == "tw" else "USD")).upper()
        api_name = str(meta.get("shortName") or meta.get("longName") or "").strip()
        zh_name = STOCK_NAMES_ZH.get(raw_sym) or STOCK_NAMES_ZH.get(disp)
        name = zh_name or api_name or disp

        _resolved_yf_sym[raw_sym] = yf_sym
        q = {
            "raw": raw_sym,
            "sym": disp,
            "market": mkt,
            "name": name,
            "price": float(price),
            "prev": float(prev),
            "pct": float(pct),
            "currency": currency,
            "pts": pts,
        }
        _last_good_quotes[raw_sym] = q
        return q

    if raw_sym in _last_good_quotes:
        return _last_good_quotes[raw_sym]
    return {
        "raw": raw_sym,
        "sym": disp,
        "market": mkt,
        "name": STOCK_NAMES_ZH.get(disp, disp),
        "price": None,
        "prev": None,
        "pct": None,
        "currency": "TWD" if mkt == "tw" else "USD",
        "pts": [],
    }


def fetch_stocks(symbols: list[str]) -> list[dict]:
    syms = normalize_stock_symbols(symbols)[:MAX_STOCK_SYMBOLS]
    with ThreadPoolExecutor(max_workers=min(5, len(syms))) as pool:
        quotes = list(pool.map(_fetch_single_quote, syms))
    return quotes


def _fmt_stock_price(val: float | None, market: str) -> str:
    if val is None:
        return "--"
    if val >= 10000:
        return f"{val:,.0f}"
    if val >= 1000:
        if market == "tw" or abs(val - round(val)) < 0.05:
            return f"{val:,.0f}"
        return f"{val:,.1f}"
    if val >= 100:
        return f"{val:,.1f}"
    if val >= 1:
        return f"{val:.2f}"
    if val >= 0.01:
        return f"{val:.4f}"
    return f"{val:.6f}"


def render_stock_page(items: list[dict], page_idx: int, total_pages: int) -> bytes:
    canvas = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 255))
    badge_layer = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 0))
    chart_layer = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 0))
    text_layer = Image.new("RGBA", (LCD_SIZE, LCD_SIZE), (0, 0, 0, 0))

    bd = ImageDraw.Draw(badge_layer)
    chd = ImageDraw.Draw(chart_layer)
    td = ImageDraw.Draw(text_layer)

    f_hdr = _load_font(21, bold=True)
    f_sym = _load_font(28, bold=True)
    f_mkt = _load_font(12, bold=True)
    f_name = _load_font(19, bold=True)
    f_price = _load_font(30, bold=True)
    f_prev = _load_font(19, bold=True)
    f_pct = _load_font(18, bold=True)

    def draw_y_top(x, target_top, text, font, fill, align="left") -> float:
        if not text:
            return 0.0
        bx0, by0, bx1, by1 = td.textbbox((0, 0), text, font=font)
        dx = (x - bx1) if align == "right" else (x - bx0)
        td.text((dx, target_top - by0), text, fill=fill, font=font)
        return float(bx1 - bx0)

    def draw_y_mid(x, y_top, y_bot, text, font, fill, align="left"):
        if not text:
            return
        bx0, by0, bx1, by1 = td.textbbox((0, 0), text, font=font)
        dx = (x - bx1) if align == "right" else (x - bx0)
        ty = y_top + (y_bot - y_top - (by1 - by0)) / 2 - by0
        td.text((dx, ty), text, fill=fill, font=font)

    def draw_centered_in_box(box, text, font, fill):
        if not text:
            return
        bx0, by0, bx1, by1 = td.textbbox((0, 0), text, font=font)
        tx = box[0] + (box[2] - box[0] - (bx1 - bx0)) / 2 - bx0
        ty = box[1] + (box[3] - box[1] - (by1 - by0)) / 2 - by0
        td.text((tx, ty), text, fill=fill, font=font)

    if total_pages > 1:
        hdr = f"{page_idx + 1}/{total_pages}"
        hw = td.textlength(hdr, font=f_hdr)
        td.text(((LCD_SIZE - hw) / 2, 36), hdr, fill=(200, 214, 235, 255), font=f_hdr)

    mkt_meta = {
        "tw": ("台", (29, 78, 216, 255)),
        "us": ("美", (15, 118, 110, 255)),
        "crypto": ("幣", (180, 83, 9, 255)),
    }

    for idx, q in enumerate(items[:STOCKS_PER_PAGE]):
        x0, x1 = 70, 396
        y0 = 76 + idx * 70

        if idx > 0:
            bd.line((74, y0 - 4, 392, y0 - 4), fill=(48, 54, 66, 255), width=1)

        # Top row: huge symbol + conditional market tag (left), mini sparkline (center), huge price (right)
        sym_txt = _fit_ttf(td, str(q.get("sym", "")), f_sym, 112)
        sym_w = draw_y_top(x0, y0 + 1, sym_txt, f_sym, (255, 255, 255, 255), align="left")
        tag_lbl, tag_col = mkt_meta.get(q.get("market", "us"), ("美", (15, 118, 110, 255)))
        tag_x = x0 + sym_w + 5
        if tag_x + 18 <= 201:
            bd.rounded_rectangle((tag_x, y0 + 6, tag_x + 18, y0 + 24), radius=4, fill=tag_col)
            draw_centered_in_box((tag_x, y0 + 6, tag_x + 18, y0 + 24), tag_lbl, f_mkt, (255, 255, 255, 255))

        pct = q.get("pct")
        if pct is None:
            line_col = (148, 163, 184, 255)
            pill_col = (75, 85, 99, 255)
            pct_str = "--"
        elif pct >= 0:
            line_col = (255, 82, 82, 255)
            pill_col = (209, 38, 56, 255)
            pct_str = f"+{pct:.2f}%"
        else:
            line_col = (38, 232, 126, 255)
            pill_col = (17, 139, 73, 255)
            pct_str = f"{pct:.2f}%"

        pts = q.get("pts") or []
        prev_val = q.get("prev")
        if len(pts) >= 2:
            sx, sy, sw, sh = 206, y0 + 4, 44, 24
            all_vals = list(pts)
            if isinstance(prev_val, (int, float)):
                all_vals.append(float(prev_val))
            mn, mx = min(all_vals), max(all_vals)
            sp = max(1e-6, mx - mn)

            if isinstance(prev_val, (int, float)):
                ry = sy + sh - ((float(prev_val) - mn) / sp) * (sh - 6) - 3
                for dx in range(0, sw, 6):
                    chd.line((sx + dx, ry, min(sx + sw, sx + dx + 3), ry), fill=(255, 255, 255, 97), width=1)

            coords = [
                (
                    sx + (i / (len(pts) - 1)) * sw,
                    sy + sh - ((float(v) - mn) / sp) * (sh - 6) - 3,
                )
                for i, v in enumerate(pts)
            ]
            chd.line(coords, fill=line_col, width=3, joint="curve")

        price_val = q.get("price")
        prefix = "$" if q.get("currency") == "USD" and price_val is not None else ""
        price_txt = _fit_ttf(td, f"{prefix}{_fmt_stock_price(price_val, q.get('market', 'us'))}", f_price, 140)
        draw_y_top(x1, y0, price_txt, f_price, (255, 255, 255, 255), align="right")

        # Bottom row: Chinese/short name (left), yesterday close + red/green % pill (right)
        by_top, by_bot = y0 + 36, y0 + 63
        name_txt = _fit_ttf(td, str(q.get("name", "")), f_name, 104)
        draw_y_mid(x0, by_top, by_bot, name_txt, f_name, (210, 228, 255, 255), align="left")

        pill_w = 90
        px0, px1 = x1 - pill_w, x1
        bd.rounded_rectangle((px0, by_top, px1, by_bot), radius=8, fill=pill_col)
        pct_fit = _fit_ttf(td, pct_str, f_pct, pill_w - 8)
        draw_centered_in_box((px0, by_top, px1, by_bot), pct_fit, f_pct, (255, 255, 255, 255))

        prev_str = _fmt_stock_price(prev_val, q.get("market", "us"))
        prev_txt = _fit_ttf(td, f"昨 {prev_str}", f_prev, 126)
        draw_y_mid(px0 - 7, by_top, by_bot, prev_txt, f_prev, (226, 238, 255, 255), align="right")

    canvas = Image.alpha_composite(canvas, badge_layer)
    canvas = Image.alpha_composite(canvas, chart_layer)
    canvas = Image.alpha_composite(canvas, text_layer)

    rgb = canvas.convert("RGB")
    a = np.asarray(rgb, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype("<u2").tobytes()


def render_stock_pages(quotes: list[dict]) -> list[bytes]:
    q_list = list(quotes)[:MAX_STOCK_SYMBOLS]
    if not q_list:
        return [render_stock_page([], 0, 1)]
    chunks = [q_list[i : i + STOCKS_PER_PAGE] for i in range(0, len(q_list), STOCKS_PER_PAGE)]
    total = len(chunks)
    return [render_stock_page(chunk, i, total) for i, chunk in enumerate(chunks)]


def send_stock(link, rgb565: bytes, sub_idx: int = 0, total_pages: int = 1) -> bool:
    strip = 24
    row_bytes = LCD_SIZE * 2
    for y in range(0, LCD_SIZE, strip):
        if _stop_event.is_set():
            return False
        h = min(strip, LCD_SIZE - y)
        chunk = rgb565[y * row_bytes : (y + h) * row_bytes]
        if not send_packet(link, 16, struct.pack("<HH", y, h) + chunk):
            return False
    si = max(0, min(255, int(sub_idx)))
    tp = max(1, min(255, int(total_pages)))
    return send_packet(link, 18, bytes([si, tp]))


async def handle_cmd(cmd: int, mgr, active_page: str = "music"):
    if cmd == CMD_VOLDN:
        send_media_key(VK_VOLUME_DOWN)
        log.info("Touch cmd 0x14 (Vol-)")
        return
    if cmd == CMD_VOLUP:
        send_media_key(VK_VOLUME_UP)
        log.info("Touch cmd 0x15 (Vol+)")
        return

    if active_page == "youtube":
        sessions = [get_youtube_session(mgr), get_spotify_session(mgr)]
    else:
        sessions = [get_spotify_session(mgr), get_youtube_session(mgr)]
    s = next((x for x in sessions if x is not None), None)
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
        log.warning("winsdk media control error (%s): %s", active_page, e)
    if not ok:
        vk = {CMD_PREV: VK_MEDIA_PREV_TRACK, CMD_PLAY: VK_MEDIA_PLAY_PAUSE, CMD_NEXT: VK_MEDIA_NEXT_TRACK}.get(cmd)
        if vk is not None:
            send_media_key(vk)
    log.info("Touch cmd 0x%02X handled (page=%s, ok=%s)", cmd, active_page, ok)


def drain_touch_cmds(link):
    data = link.read_nonblocking()
    for v in data:
        if v in ALL_TOUCH_CMDS:
            _pending_cmds.append(v)


def send_packet(link, kind: int, payload: bytes) -> bool:
    drain_touch_cmds(link)
    link.write(packet(kind, payload))
    deadline = time.monotonic() + 1.2
    while time.monotonic() < deadline:
        rem = max(0.05, deadline - time.monotonic())
        b = link.read_one(rem)
        if not b:
            break
        v = b[0]
        if v == 0x06:
            return True
        if v in ALL_TOUCH_CMDS:
            _pending_cmds.append(v)
    return False


def validate_ota_firmware(data: bytes) -> tuple[bool, str]:
    if not data or len(data) < OTA_MIN_SIZE:
        return False, "檔案過小，不是有效的 ESP32 韌體映像。"
    if len(data) > OTA_MAX_SIZE:
        return (
            False,
            f"這個檔案超過 3 MB（可能是 16 MB 的完整映像檔 NowPlaying-firmware.bin）。\n"
            f"一鍵更新請選擇 {OTA_ASSET_NAME}（約 1.4 MB）。",
        )
    if data[0] != 0xE9:
        return False, f"檔案開頭魔術字元錯誤（應為 0xE9），請確認是否為 {OTA_ASSET_NAME}。"
    return True, ""


def send_ota_packet(link, kind: int, payload: bytes, timeout: float = 8.0) -> str:
    drain_touch_cmds(link)
    link.write(packet(kind, payload))
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rem = max(0.05, min(0.5, deadline - time.monotonic()))
        b = link.read_one(rem)
        if not b:
            continue
        v = b[0]
        if v == 0x06:
            return "ack"
        if v == 0x15:
            return "nack"
        if v in ALL_TOUCH_CMDS:
            _pending_cmds.append(v)
    return "timeout"


def send_ota_firmware(link, fw_bytes: bytes, progress_cb=None) -> tuple[bool, str, str]:
    ok, err = validate_ota_firmware(fw_bytes)
    if not ok:
        return False, "invalid", err

    total = len(fw_bytes)
    md5_hex = hashlib.md5(fw_bytes).hexdigest().encode("ascii")
    if progress_cb is not None:
        try:
            progress_cb(0, total, "flashing", "正在初始化 ESP32 更新分割區...")
        except Exception:
            pass

    res = send_ota_packet(link, 20, struct.pack("<I", total) + md5_hex, timeout=12.0)
    if res == "nack":
        return (
            False,
            "no_ota_partition",
            "ESP32 尚未切換為支援無線更新的分割表（或韌體空間不足）。\n"
            "請先用 USB 燒錄一次新版 NowPlaying-firmware.bin（位址 0x0），之後即可永久免拆線一鍵更新！",
        )
    if res != "ack":
        return False, "timeout", "ESP32 未回應更新初始化（請確認 ESP32 已更新至支援 OTA 的版本）。"

    offset = 0
    last_status_pct = -10
    while offset < total:
        if _stop_event.is_set():
            return False, "cancelled", "使用者已中止更新。"
        chunk = fw_bytes[offset : offset + OTA_CHUNK_SIZE]
        res = send_ota_packet(link, 21, struct.pack("<I", offset) + chunk, timeout=6.0)
        if res == "nack":
            return False, "write_error", f"ESP32 寫入失敗（位址 {offset}），原有系統未受損。"
        if res != "ack":
            return False, "timeout", f"傳送中斷逾時（位址 {offset}），ESP32 將保留原有系統。"
        offset += len(chunk)
        pct = (offset * 100) // total
        if pct - last_status_pct >= 10 or offset == total:
            last_status_pct = pct
            set_status(f"Updating ESP32 ({pct}%)...", connected=True)
        if progress_cb is not None:
            try:
                progress_cb(offset, total, "flashing", f"正在寫入 ESP32 韌體... ({pct}%)")
            except Exception:
                pass

    if progress_cb is not None:
        try:
            progress_cb(total, total, "flashing", "正在驗證 MD5 並切換開機分區...")
        except Exception:
            pass
    res = send_ota_packet(link, 22, b"", timeout=12.0)
    if res != "ack":
        return False, "verify_error", "韌體 MD5 驗證或切換開機分區失敗，ESP32 將維持舊版啟動。"
    return True, "ok", "ESP32 韌體更新完成！正在重新啟動，所有 Wi-Fi 與設定皆已保留。"


def fetch_latest_github_ota() -> tuple[str, str, int] | None:
    url = f"https://api.github.com/repos/{GITHUB_REPO}/releases/latest"
    data = _http_get_json(url, timeout=8.0)
    if not data:
        return None
    tag = str(data.get("tag_name") or "").strip()
    for asset in data.get("assets") or []:
        if asset.get("name") == OTA_ASSET_NAME and asset.get("browser_download_url"):
            return tag or "latest", str(asset["browser_download_url"]), int(asset.get("size") or 0)
    return None


def download_ota_bytes(url: str, progress_cb=None) -> bytes:
    req = urllib.request.Request(
        url,
        headers={"User-Agent": "NowPlayingPC/1.0", "Accept": "application/octet-stream"},
    )
    buf = bytearray()
    with urllib.request.urlopen(req, timeout=20.0) as resp:
        total = int(resp.headers.get("Content-Length") or 0)
        while True:
            chunk = resp.read(16384)
            if not chunk:
                break
            buf.extend(chunk)
            if progress_cb is not None:
                try:
                    progress_cb(len(buf), total)
                except Exception:
                    pass
    return bytes(buf)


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
    global _pending_wifi_creds, _pending_mode_sync, _pending_video_path, _pending_ota
    global _pending_weather_refresh, _pending_stock_refresh, _pending_page_recalc, _manual_page, _pending_brightness, _pending_eco_sync, _pending_standalone_sync
    global _cached_weather_rgb565, _cached_weather_info, _cached_weather_city, _cached_weather_ts
    global _cached_stock_pages, _cached_stock_quotes, _cached_stock_key, _cached_stock_ts

    last = None
    was_playing = None
    is_playing = False
    cur_song_label = ""
    next_usage = 0.0
    next_active = 0.0
    next_media = 0.0
    next_ping = time.time() + 10.0
    cached_usage = ""
    cached_consuming = None
    cached_active = "@ACTIVE|0|AI Idle"
    last_sent_panel = None
    last_sent_page = None
    last_sent_standalone: bytes | None = None
    stock_sub_idx = 0
    last_sent_stock_sub = -1
    next_stock_sub_at = 0.0
    esp_screen_off = False
    deferred_weather = False
    deferred_stock = False
    deferred_page_recalc = False
    pip_info = None
    yt_is_playing = False
    yt_title = ""
    yt_channel = ""
    yt_last_meta = None
    yt_sent_static_key = None
    yt_was_playing = None
    next_yt_frame = 0.0
    yt_prefetched_jpg = b""
    yt_last_sent_jpg = b""
    yt_last_tx_at = 0.0
    yt_active = False
    scheduler = PageScheduler()

    def sync_standalone_cfg(city_key: str, car_on: bool, car_sec: int, stocks: list[str], force_log: bool = False):
        nonlocal last_sent_standalone
        loc_val = _loc_cache["val"] if _loc_cache.get("key") == city_key.strip() else None
        payload = pack_standalone_config(loc_val, car_on, car_sec, stocks)
        if payload == last_sent_standalone:
            return
        if len(payload) > 2048:
            log.warning("Standalone config too large (%d bytes), skipping sync", len(payload))
            return
        if send_packet(link, 23, payload):
            last_sent_standalone = payload
            if force_log or loc_val is not None:
                log.info("Synced standalone Wi-Fi config (%d bytes, %d stocks)", len(payload), len(stocks))

    with _state_lock:
        init_mode = _display_mode
        init_vid = _video_path
        init_city = _weather_city
        init_stocks = list(_stock_symbols)
        init_car_on = _carousel_enabled
        init_car_sec = _carousel_interval
        init_brightness = _brightness
        init_eco = (_eco_mode, _eco_brightness, _eco_dim_sec, _eco_off_sec)
        _pending_page_recalc = False
        _pending_brightness = None
        _pending_eco_sync = False
        _pending_standalone_sync = False

    if init_mode == "video" and init_vid and os.path.isfile(init_vid):
        await asyncio.to_thread(send_video, link, init_vid)
    send_packet(link, 12, bytes([1 if init_mode == "video" else 0]))
    send_packet(link, 15, bytes([brightness_to_u8(init_brightness)]))
    send_packet(link, 19, pack_eco_config(*init_eco))
    sync_standalone_cfg(init_city, init_car_on, init_car_sec, init_stocks, force_log=True)

    if isinstance(link, SerialTransport):
        cfg = load_config()
        saved_ssid = str(cfg.get("ssid", "")).strip()
        enc_pw = cfg.get("wifi_pass_dpapi")
        if saved_ssid and isinstance(enc_pw, str):
            saved_pw = _dpapi_unprotect(enc_pw)
            if saved_pw is not None:
                send_packet(link, 17, f"{saved_ssid}\n{saved_pw}".encode("utf-8"))
                log.info("Synced saved Wi-Fi credentials (auto-restore if ESP32 NVS wiped)")

    if (
        _cached_weather_rgb565 is not None
        and _cached_weather_city == init_city
        and (time.time() - _cached_weather_ts) < WEATHER_EVERY
    ):
        await asyncio.to_thread(send_weather, link, _cached_weather_rgb565)
        next_weather = _cached_weather_ts + WEATHER_EVERY
    else:
        next_weather = 0.0

    init_stocks_key = tuple(init_stocks)
    if (
        _cached_stock_pages
        and _cached_stock_key == init_stocks_key
        and (time.time() - _cached_stock_ts) < STOCK_EVERY
    ):
        await asyncio.to_thread(send_stock, link, _cached_stock_pages[0], 0, len(_cached_stock_pages))
        last_sent_stock_sub = 0
        next_stock = _cached_stock_ts + STOCK_EVERY
    else:
        next_stock = 0.0

    def _refresh_status(page: str):
        suffix = " [熄屏省電]" if esp_screen_off else ""
        if page == "music":
            if is_playing and cur_song_label:
                set_status(f"Spotify: {cur_song_label}{suffix}", connected=True)
            else:
                set_status(f"Connected ({link.label}) - Music{suffix}", connected=True)
        elif page == "youtube":
            t_part = f": {yt_title}" if yt_title else ""
            if pip_info is not None:
                set_status(f"Connected ({link.label}) - YouTube [子母畫面串流]{t_part}{suffix}", connected=True)
            else:
                set_status(f"Connected ({link.label}) - YouTube{t_part}{suffix}", connected=True)
        elif page == "weather":
            w = _cached_weather_info
            if w:
                set_status(
                    f"Connected ({link.label}) - {w['city']} {w['temp']}°C {w['desc']}{suffix}",
                    connected=True,
                )
            else:
                set_status(f"Connected ({link.label}) - Weather{suffix}", connected=True)
        elif page == "stock":
            qs = _cached_stock_quotes
            if qs:
                q0 = qs[0]
                p0 = _fmt_stock_price(q0.get("price"), q0.get("market", "us"))
                pct0 = q0.get("pct")
                pct_s = f" {pct0:+.2f}%" if pct0 is not None else ""
                pg_s = f" [{stock_sub_idx + 1}/{len(_cached_stock_pages)}]" if len(_cached_stock_pages) > 1 else ""
                set_status(
                    f"Connected ({link.label}) - {q0['sym']} {p0}{pct_s} ({len(qs)}檔{pg_s}){suffix}",
                    connected=True,
                )
            else:
                set_status(f"Connected ({link.label}) - Stocks{suffix}", connected=True)
        else:
            set_status(f"Connected ({link.label}) - AI Usage{suffix}", connected=True)

    while not _stop_event.is_set():
        drain_touch_cmds(link)
        while _pending_cmds:
            cmd = _pending_cmds.pop(0)
            if cmd == CMD_SCREEN_OFF:
                esp_screen_off = True
                yt_prefetched_jpg = b""
                log.info("ESP32 screen OFF (power saving)")
                _refresh_status(last_sent_page or "usage")
            elif cmd == CMD_SCREEN_ON:
                esp_screen_off = False
                log.info("ESP32 screen ON")
                with _state_lock:
                    cur_sec_wake = _carousel_interval
                mono_wake = time.monotonic()
                scheduler.next_switch = mono_wake + normalize_carousel_interval(cur_sec_wake)
                next_stock_sub_at = mono_wake + normalize_carousel_interval(cur_sec_wake)
                if deferred_weather:
                    next_weather = 0.0
                    deferred_weather = False
                if deferred_stock:
                    next_stock = 0.0
                    deferred_stock = False
                if deferred_page_recalc:
                    with _state_lock:
                        _pending_page_recalc = True
                    deferred_page_recalc = False
                _refresh_status(last_sent_page or "usage")
            elif cmd in SWIPE_CMD_TO_PAGE:
                esp_screen_off = False
                swiped = SWIPE_CMD_TO_PAGE[cmd]
                with _state_lock:
                    cur_sm = _switch_mode
                    cur_sec = _carousel_interval
                    if cur_sm == "manual":
                        _manual_page = swiped
                if cur_sm == "manual":
                    persist_settings()
                    if _tray_icon is not None:
                        try:
                            _tray_icon.update_menu()
                        except Exception:
                            pass
                mono_swipe = time.monotonic()
                scheduler.apply_swipe(swiped, mono_swipe, cur_sec)
                last_sent_page = swiped
                if swiped == "youtube":
                    next_yt_frame = 0.0
                if swiped == "stock":
                    total_p = len(_cached_stock_pages)
                    want_idx = (total_p - 1) if (cmd == CMD_SWIPE_STOCK_LAST and total_p > 0) else 0
                    stock_sub_idx = want_idx
                    next_stock_sub_at = mono_swipe + normalize_carousel_interval(cur_sec)
                    if _cached_stock_pages:
                        if last_sent_stock_sub != want_idx:
                            await asyncio.to_thread(
                                send_stock, link, _cached_stock_pages[want_idx], want_idx, total_p
                            )
                            last_sent_stock_sub = want_idx
                        else:
                            send_packet(link, 18, bytes([want_idx, total_p]))
                _refresh_status(swiped)
                log.info("Touch swipe -> page '%s'", swiped)
            elif cmd in (CMD_STOCK_PREV, CMD_STOCK_NEXT):
                esp_screen_off = False
                if _cached_stock_pages:
                    total_p = len(_cached_stock_pages)
                    if cmd == CMD_STOCK_NEXT and stock_sub_idx + 1 < total_p:
                        stock_sub_idx += 1
                    elif cmd == CMD_STOCK_PREV and stock_sub_idx > 0:
                        stock_sub_idx -= 1
                    await asyncio.to_thread(
                        send_stock, link, _cached_stock_pages[stock_sub_idx], stock_sub_idx, total_p
                    )
                    last_sent_stock_sub = stock_sub_idx
                with _state_lock:
                    cur_sec = _carousel_interval
                mono_swipe = time.monotonic()
                scheduler.apply_swipe("stock", mono_swipe, cur_sec)
                next_stock_sub_at = mono_swipe + normalize_carousel_interval(cur_sec)
                last_sent_page = "stock"
                _refresh_status("stock")
                log.info("Touch stock subpage -> %d/%d", stock_sub_idx + 1, max(1, len(_cached_stock_pages)))
            else:
                esp_screen_off = False
                await handle_cmd(cmd, mgr, last_sent_page or "music")

        creds = None
        new_vid = None
        sync_mode = False
        sync_eco = False
        sync_standalone = False
        do_weather_refresh = False
        do_stock_refresh = False
        do_page_recalc = False
        new_bright = None
        ota_req = None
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
            if _pending_eco_sync:
                sync_eco = True
                _pending_eco_sync = False
            if _pending_standalone_sync:
                sync_standalone = True
                _pending_standalone_sync = False
            if _pending_weather_refresh:
                do_weather_refresh = True
                _pending_weather_refresh = False
            if _pending_stock_refresh:
                do_stock_refresh = True
                _pending_stock_refresh = False
            if _pending_page_recalc:
                do_page_recalc = True
                _pending_page_recalc = False
            if _pending_brightness is not None:
                new_bright = _pending_brightness
                _pending_brightness = None
            if _pending_ota is not None:
                ota_req = _pending_ota
                _pending_ota = None
            cur_mode = _display_mode
            cur_switch_mode = _switch_mode
            cur_manual_page = _manual_page
            cur_carousel_on = _carousel_enabled
            cur_carousel_sec = _carousel_interval
            cur_carousel_pages = list(_carousel_pages)
            cur_city = _weather_city
            cur_stocks = list(_stock_symbols)
            cur_eco = (_eco_mode, _eco_brightness, _eco_dim_sec, _eco_off_sec)

        if _cached_weather_city != cur_city:
            do_weather_refresh = True
        if _cached_stock_key != tuple(cur_stocks):
            do_stock_refresh = True

        if new_bright is not None:
            send_packet(link, 15, bytes([brightness_to_u8(new_bright)]))

        if sync_eco:
            send_packet(link, 19, pack_eco_config(*cur_eco))

        if sync_standalone:
            sync_standalone_cfg(cur_city, cur_carousel_on, cur_carousel_sec, cur_stocks, force_log=True)

        if creds is not None:
            ssid, pw = creds
            ok = send_packet(link, 8, f"{ssid}\n{pw}".encode("utf-8"))
            log.info("Sent Wi-Fi credentials for SSID '%s' (ack=%s)", ssid, ok)

        if new_vid is not None:
            if await asyncio.to_thread(send_video, link, new_vid):
                send_packet(link, 12, bytes([1]))
            sync_mode = False

        if sync_mode:
            send_packet(link, 12, bytes([1 if cur_mode == "video" else 0]))
            if cur_mode == "cd":
                last = None  # re-send current Spotify album art

        if ota_req is not None:
            fw_bytes, fw_label, progress_cb = ota_req
            log.info("Starting ESP32 OTA update (%s, %d bytes)", fw_label, len(fw_bytes))
            set_status(f"Updating ESP32 ({link.label})...", connected=True)
            ok, code, msg = await asyncio.to_thread(send_ota_firmware, link, fw_bytes, progress_cb)
            if progress_cb is not None:
                try:
                    progress_cb(len(fw_bytes) if ok else 0, len(fw_bytes), "done" if ok else "error", msg)
                except Exception:
                    pass
            if ok:
                log.info("OTA completed (%s), waiting for ESP32 reboot", fw_label)
                set_status("ESP32 updated! Reconnecting...", connected=False)
                await asyncio.sleep(0.25)
                raise TransportError("OTA reboot")
            log.warning("OTA failed (%s): %s", code, msg)
            next_ping = time.time() + 10.0
            _refresh_status(last_sent_page or "usage")

        now = time.time()
        if now >= next_ping:
            next_ping = now + 10.0
            if not send_packet(link, 7, b""):
                raise TransportError("keepalive ping timeout")

        if esp_screen_off:
            if do_weather_refresh:
                deferred_weather = True
            if do_stock_refresh:
                deferred_stock = True
            if do_page_recalc:
                deferred_page_recalc = True
            await asyncio.sleep(0.15)
            continue

        if do_weather_refresh or now >= next_weather:
            w = await asyncio.to_thread(fetch_weather, cur_city)
            if w:
                rgb = await asyncio.to_thread(render_weather_image, w)
                _cached_weather_info = w
                _cached_weather_rgb565 = rgb
                _cached_weather_city = cur_city
                _cached_weather_ts = time.time()
                next_weather = _cached_weather_ts + WEATHER_EVERY
                await asyncio.to_thread(send_weather, link, rgb)
                sync_standalone_cfg(cur_city, cur_carousel_on, cur_carousel_sec, cur_stocks)
                log.info("Weather updated: %s %s°C %s", w["city"], w["temp"], w["desc"])
                if last_sent_page == "weather":
                    _refresh_status("weather")
            else:
                next_weather = time.time() + 60.0

        if do_stock_refresh or now >= next_stock:
            quotes = await asyncio.to_thread(fetch_stocks, cur_stocks)
            pages = await asyncio.to_thread(render_stock_pages, quotes)
            _cached_stock_quotes = quotes
            _cached_stock_pages = pages
            _cached_stock_key = tuple(cur_stocks)
            _cached_stock_ts = time.time()
            next_stock = _cached_stock_ts + STOCK_EVERY
            if stock_sub_idx >= len(pages):
                stock_sub_idx = 0
            await asyncio.to_thread(send_stock, link, pages[stock_sub_idx], stock_sub_idx, len(pages))
            last_sent_stock_sub = stock_sub_idx
            sync_standalone_cfg(cur_city, cur_carousel_on, cur_carousel_sec, cur_stocks)
            log.info("Stocks updated: %d symbols (%d pages)", len(quotes), len(pages))
            if last_sent_page == "stock":
                _refresh_status("stock")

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
            next_active = now + 20.0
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
                    cur_song_label = ""
            if s and is_playing:
                p = await s.try_get_media_properties_async()
                key = (p.title, p.artist)
                if key != last:
                    last = key
                    cur_song_label = f"{p.title} - {p.artist}".strip(" -")
                    if last_sent_page == "music":
                        set_status(f"Spotify: {cur_song_label}", connected=True)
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

            prev_pip_open = (pip_info is not None)
            pip_info = await asyncio.to_thread(find_pip_window)
            cur_pip_open = (pip_info is not None)
            if cur_pip_open != prev_pip_open:
                if cur_pip_open:
                    log.info("YouTube PiP detected (hwnd=0x%X, bbox=%s)", pip_info[0], pip_info[1])
                else:
                    log.info("YouTube PiP closed")
                    yt_prefetched_jpg = b""
                    yt_last_sent_jpg = b""
                    _pip_capturer.reset()
            ys = get_youtube_session(mgr)
            try:
                yt_is_playing = bool(ys and ys.get_playback_info().playback_status == 4)
            except Exception:
                yt_is_playing = False
            if yt_is_playing != yt_was_playing:
                yt_was_playing = yt_is_playing
                send_packet(link, 25, bytes([1 if yt_is_playing else 0]))
            yt_thumb_ref = None
            if ys is not None:
                try:
                    py = await ys.try_get_media_properties_async()
                    yt_title = (py.title or "").strip()
                    yt_channel = (py.artist or "").strip()
                    yt_thumb_ref = py.thumbnail
                except Exception as e:
                    log.debug("YouTube media properties error: %s", e)
            else:
                yt_title = ""
                yt_channel = ""
            yt_meta = (yt_title, yt_channel)
            if yt_meta != yt_last_meta:
                yt_last_meta = yt_meta
                try:
                    yt_banner = render_yt_text_banner(yt_title, yt_channel)
                    send_packet(link, 26, yt_banner)
                except Exception as e:
                    log.warning("render_yt_text_banner failed: %s", e)
                if last_sent_page == "youtube":
                    _refresh_status("youtube")
            elif cur_pip_open != prev_pip_open and last_sent_page == "youtube":
                _refresh_status("youtube")
            yt_active = bool(cur_pip_open or yt_is_playing)
            if (
                pip_info is None
                and ys is not None
                and yt_thumb_ref is not None
                and last_sent_page == "youtube"
                and not esp_screen_off
                and yt_sent_static_key != yt_meta
            ):
                try:
                    raw_thumb = await read_thumb(yt_thumb_ref)
                    if raw_thumb:
                        jpg = await asyncio.to_thread(encode_yt_jpeg, Image.open(BytesIO(raw_thumb)))
                        if jpg and len(jpg) <= 65536:
                            await asyncio.to_thread(send_packet, link, 24, b"\x00" + jpg)
                            yt_sent_static_key = yt_meta
                except Exception as e:
                    log.debug("YouTube static thumbnail failed: %s", e)

        mono_now = time.monotonic()
        sub_step = normalize_carousel_interval(cur_carousel_sec)
        if last_sent_page == "stock" and not do_page_recalc and len(_cached_stock_pages) > 1:
            multi_carousel = (
                cur_switch_mode == "auto"
                and cur_carousel_on
                and len(compute_available_pages(cur_carousel_pages, is_playing, yt_active)) > 1
            )
            if mono_now >= next_stock_sub_at:
                if multi_carousel:
                    if stock_sub_idx + 1 < len(_cached_stock_pages):
                        stock_sub_idx += 1
                        await asyncio.to_thread(
                            send_stock, link, _cached_stock_pages[stock_sub_idx], stock_sub_idx, len(_cached_stock_pages)
                        )
                        last_sent_stock_sub = stock_sub_idx
                        next_stock_sub_at = mono_now + sub_step
                        scheduler.next_switch = next_stock_sub_at
                    else:
                        scheduler.next_switch = min(scheduler.next_switch, mono_now)
                else:
                    stock_sub_idx = (stock_sub_idx + 1) % len(_cached_stock_pages)
                    await asyncio.to_thread(
                        send_stock, link, _cached_stock_pages[stock_sub_idx], stock_sub_idx, len(_cached_stock_pages)
                    )
                    last_sent_stock_sub = stock_sub_idx
                    next_stock_sub_at = mono_now + sub_step
            elif multi_carousel and stock_sub_idx + 1 < len(_cached_stock_pages):
                scheduler.next_switch = max(scheduler.next_switch, next_stock_sub_at)

        target_page = scheduler.step(
            mono_now,
            cur_switch_mode,
            cur_manual_page,
            cur_carousel_on,
            cur_carousel_sec,
            cur_carousel_pages,
            is_playing,
            force_recalc=do_page_recalc,
            yt_active=yt_active,
            pip_open=(pip_info is not None),
        )
        if target_page != last_sent_page:
            if target_page == "youtube":
                next_yt_frame = 0.0
            else:
                yt_prefetched_jpg = b""
            if target_page == "stock":
                stock_sub_idx = 0
                next_stock_sub_at = mono_now + sub_step
                if _cached_stock_pages:
                    if last_sent_stock_sub != 0:
                        await asyncio.to_thread(
                            send_stock, link, _cached_stock_pages[0], 0, len(_cached_stock_pages)
                        )
                        last_sent_stock_sub = 0
                    else:
                        send_packet(link, 18, bytes([0, len(_cached_stock_pages)]))
            send_packet(link, 13, bytes([PAGE_KEY_TO_ID[target_page]]))
            last_sent_page = target_page
            _refresh_status(target_page)

        if last_sent_page == "youtube" and not esp_screen_off and pip_info is not None:
            if time.monotonic() >= next_yt_frame:
                frame_start = time.monotonic()
                if not yt_prefetched_jpg:
                    yt_prefetched_jpg = await asyncio.to_thread(_capture_and_encode_pip, pip_info[0], pip_info[1])
                cur_jpg = yt_prefetched_jpg
                yt_prefetched_jpg = b""
                if cur_jpg and len(cur_jpg) <= 65536:
                    if cur_jpg == yt_last_sent_jpg and (frame_start - yt_last_tx_at) < 0.5:
                        yt_prefetched_jpg = await asyncio.to_thread(_capture_and_encode_pip, pip_info[0], pip_info[1])
                    else:
                        send_ok, next_jpg = await asyncio.gather(
                            asyncio.to_thread(send_packet, link, 24, b"\x01" + cur_jpg),
                            asyncio.to_thread(_capture_and_encode_pip, pip_info[0], pip_info[1]),
                        )
                        if send_ok:
                            yt_last_sent_jpg = cur_jpg
                            yt_last_tx_at = time.monotonic()
                            yt_sent_static_key = None
                        yt_prefetched_jpg = next_jpg or b""
                next_yt_frame = frame_start + (1.0 / YT_FPS)
            rem = next_yt_frame - time.monotonic()
            await asyncio.sleep(0 if rem <= 0.002 else min(0.01, rem))
        else:
            await asyncio.sleep(0.05)


async def worker_main(fixed_target: str | None):
    global _esp_connected, _esp_conn_label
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
        with _state_lock:
            _esp_connected = True
            _esp_conn_label = link.label
        set_status(f"Connected ({link.label})", connected=True)
        try:
            await run_session(link, mgr)
        except TransportError as e:
            if "OTA reboot" in str(e):
                set_status("ESP32 updated! Reconnecting...", connected=False)
            else:
                set_status(f"Disconnected ({link.label}), reconnecting...", connected=False)
            log.warning("Disconnected: %s", e)
        except Exception as e:
            log.exception("Worker error: %s", e)
        finally:
            with _state_lock:
                _esp_connected = False
                _esp_conn_label = ""
            link.close()
        await asyncio.sleep(2)


def open_settings_dialog():
    with _state_lock:
        global _settings_win_open
        if _settings_win_open:
            return
        _settings_win_open = True
        init_mode = _switch_mode
        init_manual = _manual_page
        init_car_on = _carousel_enabled
        init_car_sec = _carousel_interval
        init_car_pages = list(_carousel_pages)
        init_city = _weather_city
        init_stocks = list(_stock_symbols)
        init_bright = _brightness
        init_eco_mode = _eco_mode
        init_eco_bright = _eco_brightness
        init_eco_dim = _eco_dim_sec
        init_eco_off = _eco_off_sec

    def _ui():
        global _settings_win_open
        try:
            root = tk.Tk()
            root.title("NowPlaying 顯示與輪播設定")
            root.resizable(False, False)
            root.attributes("-topmost", True)

            pad = {"padx": 12, "pady": 5}

            # 1. Switch mode (Auto / Manual)
            f_mode = tk.LabelFrame(root, text="切換模式", padx=10, pady=7)
            f_mode.pack(fill="x", **pad)
            mode_var = tk.StringVar(value=init_mode)
            manual_var = tk.StringVar(value=init_manual)

            r_auto = tk.Radiobutton(f_mode, text="自動切換（Auto）", variable=mode_var, value="auto")
            r_auto.grid(row=0, column=0, columnspan=2, sticky="w")
            r_man = tk.Radiobutton(f_mode, text="手動固定畫面（Manual）：", variable=mode_var, value="manual")
            r_man.grid(row=1, column=0, columnspan=2, sticky="w", pady=(4, 2))

            man_btns = [
                tk.Radiobutton(f_mode, text="Spotify 音樂", variable=manual_var, value="music"),
                tk.Radiobutton(f_mode, text="YouTube 影片", variable=manual_var, value="youtube"),
                tk.Radiobutton(f_mode, text="AI 額度", variable=manual_var, value="usage"),
                tk.Radiobutton(f_mode, text="天氣狀況", variable=manual_var, value="weather"),
                tk.Radiobutton(f_mode, text="股票 / 虛擬幣", variable=manual_var, value="stock"),
            ]
            for idx, b in enumerate(man_btns):
                b.grid(row=2 + idx // 2, column=idx % 2, sticky="w", padx=(18 if (idx % 2) == 0 else 10, 8))

            # 2. Carousel settings
            f_car = tk.LabelFrame(root, text="自動輪播設定", padx=10, pady=7)
            f_car.pack(fill="x", **pad)
            car_on_var = tk.BooleanVar(value=init_car_on)
            chk_car = tk.Checkbutton(
                f_car, text="開啟輪播（依間隔輪流顯示已勾選的畫面）", variable=car_on_var
            )
            chk_car.grid(row=0, column=0, columnspan=2, sticky="w")

            tk.Label(f_car, text="輪播畫面：").grid(row=1, column=0, columnspan=2, sticky="w", pady=(4, 2))
            var_pg_music = tk.BooleanVar(value="music" in init_car_pages)
            var_pg_youtube = tk.BooleanVar(value="youtube" in init_car_pages)
            var_pg_usage = tk.BooleanVar(value="usage" in init_car_pages)
            var_pg_weather = tk.BooleanVar(value="weather" in init_car_pages)
            var_pg_stock = tk.BooleanVar(value="stock" in init_car_pages)
            car_chks = [
                tk.Checkbutton(f_car, text="Spotify 音樂（播放時）", variable=var_pg_music),
                tk.Checkbutton(f_car, text="YouTube 影片（播放 / 子母畫面）", variable=var_pg_youtube),
                tk.Checkbutton(f_car, text="AI 額度", variable=var_pg_usage),
                tk.Checkbutton(f_car, text="天氣狀況", variable=var_pg_weather),
                tk.Checkbutton(f_car, text="股票 / 虛擬幣", variable=var_pg_stock),
            ]
            for idx, c in enumerate(car_chks):
                c.grid(row=2 + idx // 2, column=idx % 2, sticky="w", padx=(10 if (idx % 2) == 0 else 8, 8))

            f_int = tk.Frame(f_car)
            f_int.grid(row=5, column=0, columnspan=2, sticky="w", pady=(6, 2))
            tk.Label(f_int, text="切換間隔（秒）：").pack(side="left")
            sec_var = tk.StringVar(value=str(init_car_sec))
            sp_sec = tk.Spinbox(f_int, from_=3, to=3600, textvariable=sec_var, width=6)
            sp_sec.pack(side="left", padx=(4, 8))
            preset_btns = []
            for p_sec in (5, 10, 15, 30, 60):
                pb = tk.Button(
                    f_int,
                    text=f"{p_sec}s",
                    width=4,
                    command=lambda v=p_sec: sec_var.set(str(v)),
                )
                pb.pack(side="left", padx=2)
                preset_btns.append(pb)

            # 3. Stock / Crypto watchlist
            f_stk = tk.LabelFrame(root, text="自選股 / 虛擬幣（最多 20 檔，每頁 4 檔自動分頁）", padx=10, pady=7)
            f_stk.pack(fill="x", **pad)
            f_stk_hdr = tk.Frame(f_stk)
            f_stk_hdr.pack(fill="x")
            stock_info_var = tk.StringVar()
            lbl_stk_info = tk.Label(f_stk_hdr, textvariable=stock_info_var, fg="#2563EB")
            lbl_stk_info.pack(side="left")
            btn_stk_apply = tk.Button(
                f_stk_hdr,
                text="套用並重抓行情",
                command=lambda: on_save(refresh_stk=True),
            )
            btn_stk_apply.pack(side="right")

            stock_txt = tk.Text(f_stk, height=2, width=42, wrap="word")
            stock_txt.pack(fill="x", pady=(4, 2))
            stock_txt.insert("1.0", ", ".join(init_stocks))
            tk.Label(
                f_stk,
                text="台股代號如 2330、0050（或 ^TWII），美股如 NVDA，虛擬幣如 BTC、ETH（逗號或換行分隔）",
                fg="#666666",
            ).pack(anchor="w")

            def update_stock_count(*_):
                raw_syms = parse_stock_symbols(stock_txt.get("1.0", "end"), max_count=None)
                n = len(raw_syms)
                if n == 0:
                    stock_info_var.set(f"目前為空（將使用預設 {len(DEFAULT_STOCK_SYMBOLS)} 檔）")
                    lbl_stk_info.configure(fg="#666666")
                elif n > MAX_STOCK_SYMBOLS:
                    stock_info_var.set(f"已超過上限：{n} / {MAX_STOCK_SYMBOLS} 檔！請刪減至 {MAX_STOCK_SYMBOLS} 檔以內")
                    lbl_stk_info.configure(fg="#C92434")
                else:
                    pages_n = (n + STOCKS_PER_PAGE - 1) // STOCKS_PER_PAGE
                    stock_info_var.set(f"已設定 {n} / {MAX_STOCK_SYMBOLS} 檔（共 {pages_n} 頁）")
                    lbl_stk_info.configure(fg="#2563EB")

            stock_txt.bind("<KeyRelease>", update_stock_count)
            update_stock_count()

            # 4. Weather location
            f_wx = tk.LabelFrame(root, text="目前地區天氣狀況", padx=10, pady=7)
            f_wx.pack(fill="x", **pad)
            tk.Label(f_wx, text="城市名稱（留空＝自動偵測目前地區）：").pack(anchor="w")
            f_city = tk.Frame(f_wx)
            f_city.pack(fill="x", pady=(4, 2))
            city_var = tk.StringVar(value=init_city)
            e_city = tk.Entry(f_city, textvariable=city_var, width=26)
            e_city.pack(side="left", fill="x", expand=True)

            # 5. Screen brightness
            f_br = tk.LabelFrame(root, text="螢幕亮度", padx=10, pady=7)
            f_br.pack(fill="x", **pad)
            bright_var = tk.IntVar(value=init_bright)
            bright_pct_var = tk.StringVar(value=f"{init_bright}%")

            def apply_bright_preview(val):
                global _pending_brightness
                p = normalize_brightness(int(float(val)))
                bright_pct_var.set(f"{p}%")
                with _state_lock:
                    _pending_brightness = p

            def set_bright_preset(p: int):
                bright_var.set(p)
                apply_bright_preview(p)

            f_br_row = tk.Frame(f_br)
            f_br_row.pack(fill="x")
            tk.Scale(
                f_br_row,
                from_=5,
                to=100,
                orient="horizontal",
                showvalue=False,
                length=190,
                variable=bright_var,
                command=apply_bright_preview,
            ).pack(side="left")
            tk.Label(f_br_row, textvariable=bright_pct_var, width=5).pack(side="left", padx=(6, 4))
            for bp in (20, 50, 75, 100):
                tk.Button(
                    f_br_row,
                    text=f"{bp}%",
                    width=4,
                    command=lambda v=bp: set_bright_preset(v),
                ).pack(side="left", padx=2)

            # 6. Power saving mode
            f_eco = tk.LabelFrame(root, text="省電模式（低電量 ≤20% 自動強制啟用）", padx=10, pady=6)
            f_eco.pack(fill="x", **pad)
            eco_mode_var = tk.StringVar(value=init_eco_mode)
            eco_bright_var = tk.IntVar(value=init_eco_bright)
            eco_bright_pct_var = tk.StringVar(value=f"{init_eco_bright}%")
            eco_dim_var = tk.StringVar(value=str(init_eco_dim))
            eco_off_var = tk.StringVar(value=str(init_eco_off))

            f_eco_m = tk.Frame(f_eco)
            f_eco_m.pack(fill="x")
            for val_m, lbl_m in (("auto", "自動（用電池時）"), ("on", "強制開啟"), ("off", "關閉")):
                tk.Radiobutton(f_eco_m, text=lbl_m, variable=eco_mode_var, value=val_m).pack(
                    side="left", padx=(0, 10)
                )

            f_eco_b = tk.Frame(f_eco)
            f_eco_b.pack(fill="x", pady=(4, 0))
            tk.Label(f_eco_b, text="省電亮度上限：").pack(side="left")
            tk.Scale(
                f_eco_b,
                from_=5,
                to=100,
                orient="horizontal",
                showvalue=False,
                length=150,
                variable=eco_bright_var,
                command=lambda val: eco_bright_pct_var.set(f"{normalize_brightness(int(float(val)))}%"),
            ).pack(side="left")
            tk.Label(f_eco_b, textvariable=eco_bright_pct_var, width=5).pack(side="left", padx=(6, 0))

            f_eco_t = tk.Frame(f_eco)
            f_eco_t.pack(fill="x", pady=(4, 0))
            tk.Label(f_eco_t, text="閒置變暗(秒)：").pack(side="left")
            tk.Spinbox(f_eco_t, from_=0, to=3600, textvariable=eco_dim_var, width=5).pack(side="left", padx=(2, 12))
            tk.Label(f_eco_t, text="自動熄屏(秒)：").pack(side="left")
            tk.Spinbox(f_eco_t, from_=0, to=3600, textvariable=eco_off_var, width=5).pack(side="left", padx=(2, 0))

            tk.Label(
                f_eco,
                text="（0＝停用；省電時音樂靜止不轉、斷線 30 秒自動熄屏、短按電源鍵可手動開關）",
                fg="#666666",
            ).pack(anchor="w", pady=(3, 0))

            def sync_states(*_):
                is_manual = (mode_var.get() == "manual")
                for b in man_btns:
                    b.configure(state="normal" if is_manual else "disabled")
                chk_car.configure(state="disabled" if is_manual else "normal")
                car_active = (not is_manual) and car_on_var.get()
                st = "normal" if car_active else "disabled"
                for c in car_chks:
                    c.configure(state=st)
                sp_sec.configure(state=st)
                for pb in preset_btns:
                    pb.configure(state=st)

            mode_var.trace_add("write", sync_states)
            car_on_var.trace_add("write", sync_states)
            sync_states()

            def on_cancel():
                global _pending_brightness
                with _state_lock:
                    _pending_brightness = init_bright
                root.destroy()

            def on_save(refresh_wx: bool = False, refresh_stk: bool = False):
                global _switch_mode, _manual_page, _carousel_enabled
                global _carousel_interval, _carousel_pages, _weather_city, _stock_symbols
                global _brightness, _pending_page_recalc, _pending_weather_refresh, _pending_stock_refresh, _pending_brightness
                global _eco_mode, _eco_brightness, _eco_dim_sec, _eco_off_sec, _pending_eco_sync, _pending_standalone_sync

                try:
                    sec = int(sec_var.get().strip())
                except ValueError:
                    messagebox.showwarning("格式錯誤", "輪播秒數請輸入整數（3 ～ 3600 秒）。", parent=root)
                    return
                if sec < 3 or sec > 3600:
                    messagebox.showwarning("數值範圍", "輪播秒數需介於 3 到 3600 秒之間。", parent=root)
                    return

                try:
                    eco_dim = int(eco_dim_var.get().strip())
                    eco_off = int(eco_off_var.get().strip())
                except ValueError:
                    messagebox.showwarning("格式錯誤", "變暗與自動熄屏秒數請輸入整數（0 ～ 3600 秒）。", parent=root)
                    return
                if eco_dim < 0 or eco_dim > 3600 or eco_off < 0 or eco_off > 3600:
                    messagebox.showwarning("數值範圍", "變暗與自動熄屏秒數需介於 0 到 3600 秒之間。", parent=root)
                    return
                if eco_dim > 0 and eco_off > 0 and eco_dim >= eco_off:
                    messagebox.showwarning("數值設定", "變暗秒數需小於自動熄屏秒數（或設為 0 停用）。", parent=root)
                    return

                pages = []
                if var_pg_music.get():
                    pages.append("music")
                if var_pg_youtube.get():
                    pages.append("youtube")
                if var_pg_usage.get():
                    pages.append("usage")
                if var_pg_weather.get():
                    pages.append("weather")
                if var_pg_stock.get():
                    pages.append("stock")
                if mode_var.get() == "auto" and car_on_var.get() and not pages:
                    messagebox.showwarning("未選擇畫面", "開啟輪播時請至少勾選一個畫面。", parent=root)
                    return

                raw_syms = parse_stock_symbols(stock_txt.get("1.0", "end"), max_count=None)
                if len(raw_syms) > MAX_STOCK_SYMBOLS:
                    messagebox.showwarning(
                        "超過上限",
                        f"自選清單最多支援 {MAX_STOCK_SYMBOLS} 檔（目前已輸入 {len(raw_syms)} 檔），請刪減後再儲存。",
                        parent=root,
                    )
                    return
                new_stocks = raw_syms if raw_syms else list(DEFAULT_STOCK_SYMBOLS)

                new_city = city_var.get().strip()
                new_bright = normalize_brightness(bright_var.get())
                new_eco_mode = normalize_eco_mode(eco_mode_var.get())
                new_eco_bright = normalize_brightness(eco_bright_var.get(), 35)
                with _state_lock:
                    city_changed = (new_city != _weather_city)
                    stocks_changed = (new_stocks != _stock_symbols)
                    _switch_mode = mode_var.get()
                    _manual_page = manual_var.get()
                    _carousel_enabled = bool(car_on_var.get())
                    _carousel_interval = sec
                    if pages:
                        _carousel_pages = pages
                    _weather_city = new_city
                    _stock_symbols = new_stocks
                    _brightness = new_bright
                    _pending_brightness = new_bright
                    _eco_mode = new_eco_mode
                    _eco_brightness = new_eco_bright
                    _eco_dim_sec = eco_dim
                    _eco_off_sec = eco_off
                    _pending_eco_sync = True
                    _pending_standalone_sync = True
                    _pending_page_recalc = True
                    if refresh_wx or city_changed:
                        _pending_weather_refresh = True
                    if refresh_stk or stocks_changed:
                        _pending_stock_refresh = True
                persist_settings()
                if _tray_icon is not None:
                    try:
                        _tray_icon.update_menu()
                    except Exception:
                        pass
                root.destroy()

            tk.Button(
                f_city,
                text="套用並重抓天氣",
                command=lambda: on_save(refresh_wx=True),
            ).pack(side="left", padx=(6, 0))
            tk.Label(f_wx, text="例如：Taipei、台中市、Kaohsiung、Tokyo（免金鑰 Open-Meteo）", fg="#666666").pack(anchor="w")

            f_btn = tk.Frame(root)
            f_btn.pack(fill="x", padx=12, pady=(4, 12))
            tk.Button(f_btn, text="取消", width=10, command=on_cancel).pack(side="right", padx=(6, 0))
            tk.Button(f_btn, text="儲存並套用", width=14, command=lambda: on_save(False, False)).pack(side="right")

            root.protocol("WM_DELETE_WINDOW", on_cancel)
            root.mainloop()
        finally:
            with _state_lock:
                _settings_win_open = False

    threading.Thread(target=_ui, daemon=True).start()


def open_wifi_dialog():
    def _ui():
        root = tk.Tk()
        root.title("ESP32 Wi-Fi Setup")
        root.resizable(False, False)
        root.attributes("-topmost", True)

        cfg = load_config()
        saved_pw = ""
        if isinstance(cfg.get("wifi_pass_dpapi"), str):
            dec = _dpapi_unprotect(cfg["wifi_pass_dpapi"])
            if dec is not None:
                saved_pw = dec
        tk.Label(root, text="Wi-Fi SSID (2.4 GHz):").grid(row=0, column=0, padx=10, pady=(12, 4), sticky="w")
        ssid_var = tk.StringVar(value=cfg.get("ssid", ""))
        e_ssid = tk.Entry(root, textvariable=ssid_var, width=28)
        e_ssid.grid(row=0, column=1, padx=10, pady=(12, 4))

        tk.Label(root, text="Password:").grid(row=1, column=0, padx=10, pady=4, sticky="w")
        pass_var = tk.StringVar(value=saved_pw)
        e_pass = tk.Entry(root, textvariable=pass_var, width=28, show="*")
        e_pass.grid(row=1, column=1, padx=10, pady=4)

        def on_save():
            ssid = ssid_var.get().strip()
            pw = pass_var.get()
            if not ssid:
                messagebox.showwarning("Missing SSID", "Please enter a Wi-Fi name.", parent=root)
                return
            cfg["ssid"] = ssid
            enc_pw = _dpapi_protect(pw)
            if enc_pw is not None:
                cfg["wifi_pass_dpapi"] = enc_pw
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
        with _state_lock:
            _display_mode = "video"
            _video_path = path
            _pending_video_path = path
        persist_settings()
        if _tray_icon is not None:
            try:
                _tray_icon.update_menu()
            except Exception:
                pass

    threading.Thread(target=_ui, daemon=True).start()


def open_ota_dialog(source: str = "github"):
    global _ota_win_open, _pending_ota
    with _state_lock:
        if _ota_win_open:
            return
        connected = _esp_connected
        conn_label = _esp_conn_label
        _ota_win_open = True

    if not connected:
        with _state_lock:
            _ota_win_open = False

        def _warn_offline():
            try:
                r = tk.Tk()
                r.withdraw()
                r.attributes("-topmost", True)
                messagebox.showwarning(
                    "尚未連線",
                    "目前尚未連線到 ESP32，請先透過 Wi-Fi 或 USB 連線後再執行更新。",
                    parent=r,
                )
                r.destroy()
            except Exception:
                pass

        threading.Thread(target=_warn_offline, daemon=True).start()
        return

    def _ui():
        global _ota_win_open, _pending_ota
        try:
            root = tk.Tk()
            root.title("ESP32 一鍵韌體更新（保留所有設定）")
            root.resizable(False, False)
            root.attributes("-topmost", True)

            prog_lock = threading.Lock()
            prog = {
                "phase": "init",
                "pct": 0.0,
                "status": "準備中...",
                "detail": "",
                "color": "#2563EB",
                "ask": None,  # (tag, url, size) when waiting for user confirmation
                "closed": False,
            }

            def update_prog(done: int, total: int, phase: str, msg: str):
                pct = (done * 100.0 / total) if total > 0 else 0.0
                col = "#16A34A" if phase == "done" else ("#DC2626" if phase == "error" else "#2563EB")
                with prog_lock:
                    prog["phase"] = phase
                    prog["pct"] = max(0.0, min(100.0, pct))
                    prog["status"] = msg
                    prog["color"] = col
                    if total > 0 and phase in ("download", "progress"):
                        prog["detail"] = f"{done / 1024:.0f} / {total / 1024:.0f} KB ({prog['pct']:.0f}%)"
                    elif phase in ("done", "error"):
                        prog["detail"] = ""

            if source == "file":
                root.withdraw()
                path = filedialog.askopenfilename(
                    parent=root,
                    title=f"選擇 ESP32 韌體檔（{OTA_ASSET_NAME}）",
                    filetypes=[("ESP32 Firmware BIN", "*.bin"), ("All files", "*.*")],
                )
                if not path:
                    root.destroy()
                    return
                try:
                    with open(path, "rb") as f:
                        fw_bytes = f.read()
                except Exception as e:
                    messagebox.showerror("讀取失敗", f"無法讀取韌體檔案：\n{e}", parent=root)
                    root.destroy()
                    return
                ok, err = validate_ota_firmware(fw_bytes)
                if not ok:
                    messagebox.showerror("韌體檔案無效", err, parent=root)
                    root.destroy()
                    return
                fw_label = os.path.basename(path)
                update_prog(0, len(fw_bytes), "flashing", f"準備透過 {conn_label} 寫入 {fw_label}...")
                with _state_lock:
                    _pending_ota = (fw_bytes, fw_label, update_prog)
                root.deiconify()
            else:
                update_prog(0, 0, "checking", "正在向 GitHub 查詢最新版本...")

                def _gh_fetch_worker():
                    rel = fetch_latest_github_ota()
                    with prog_lock:
                        if prog["closed"]:
                            return
                        if not rel:
                            prog["phase"] = "error"
                            prog["color"] = "#DC2626"
                            prog["status"] = f"無法從 GitHub 取得 {OTA_ASSET_NAME}，請確認網路或改選本機 .bin 檔。"
                        else:
                            prog["ask"] = rel
                            prog["phase"] = "confirm"
                            prog["status"] = f"找到最新版 {rel[0]}，等待確認..."

                threading.Thread(target=_gh_fetch_worker, daemon=True).start()

            frm = tk.Frame(root, padx=16, pady=12)
            frm.pack(fill="both", expand=True)

            lbl_conn = tk.Label(frm, text=f"連線方式：{conn_label}（Wi-Fi 與設定皆會保留）", anchor="w")
            lbl_conn.pack(fill="x")

            lbl_status = tk.Label(frm, text="", anchor="w", justify="left", wraplength=340, pady=6)
            lbl_status.pack(fill="x")

            cv = tk.Canvas(frm, width=340, height=16, bg="#E5E7EB", highlightthickness=1, highlightbackground="#CBD5E1")
            cv.pack(fill="x", pady=(2, 4))
            bar_rect = cv.create_rectangle(0, 0, 0, 16, fill="#2563EB", width=0)

            lbl_detail = tk.Label(frm, text="", anchor="w", fg="#555555")
            lbl_detail.pack(fill="x")

            btn_close = tk.Button(frm, text="取消", width=10)
            btn_close.pack(anchor="e", pady=(8, 0))

            def on_close():
                with prog_lock:
                    if prog["phase"] == "flashing":
                        return
                    prog["closed"] = True
                root.destroy()

            btn_close.configure(command=on_close)
            root.protocol("WM_DELETE_WINDOW", on_close)

            def _gh_download_and_queue(tag: str, dl_url: str, size: int):
                try:
                    update_prog(0, size, "download", f"正在下載 {tag} ({OTA_ASSET_NAME})...")
                    fw_bytes = download_ota_bytes(
                        dl_url,
                        progress_cb=lambda d, tot: update_prog(d, tot, "download", f"正在下載 {tag} ({OTA_ASSET_NAME})..."),
                    )
                    with prog_lock:
                        if prog["closed"]:
                            return
                    ok, err = validate_ota_firmware(fw_bytes)
                    if not ok:
                        update_prog(0, 0, "error", err)
                        return
                    update_prog(0, len(fw_bytes), "flashing", f"下載完成，正在透過 {conn_label} 寫入 ESP32...")
                    with _state_lock:
                        _pending_ota = (fw_bytes, f"{tag} ({OTA_ASSET_NAME})", update_prog)
                except Exception as e:
                    update_prog(0, 0, "error", f"下載或更新失敗：{e}")

            def _poll():
                ask_info = None
                with prog_lock:
                    if prog["closed"]:
                        return
                    phase = prog["phase"]
                    pct = prog["pct"]
                    status = prog["status"]
                    detail = prog["detail"]
                    color = prog["color"]
                    if prog["ask"] is not None:
                        ask_info = prog["ask"]
                        prog["ask"] = None

                lbl_status.configure(text=status)
                lbl_detail.configure(text=detail)
                cv.coords(bar_rect, 0, 0, int(340 * pct / 100.0), 16)
                cv.itemconfigure(bar_rect, fill=color)
                if phase == "flashing":
                    btn_close.configure(state="disabled", text="寫入中...")
                elif phase in ("done", "error"):
                    btn_close.configure(state="normal", text="關閉")
                else:
                    btn_close.configure(state="normal", text="取消")

                if ask_info is not None:
                    tag, dl_url, size = ask_info
                    size_mb = size / (1024.0 * 1024.0) if size > 0 else 1.4
                    yes = messagebox.askyesno(
                        "確認無線 / USB 更新",
                        f"偵測到最新版 {tag}（{OTA_ASSET_NAME}，約 {size_mb:.2f} MB）。\n\n"
                        f"是否立即透過 {conn_label} 更新 ESP32？\n（所有 Wi-Fi、亮度與省電設定皆會保留）",
                        parent=root,
                    )
                    if not yes:
                        on_close()
                        return
                    threading.Thread(
                        target=_gh_download_and_queue,
                        args=(tag, dl_url, size),
                        daemon=True,
                    ).start()

                root.after(80, _poll)

            root.after(80, _poll)
            root.mainloop()
        finally:
            with _state_lock:
                _ota_win_open = False

    threading.Thread(target=_ui, daemon=True).start()


def run_tray(fixed_target: str | None):
    global _tray_icon, _display_mode, _video_path, _brightness
    global _switch_mode, _manual_page, _carousel_enabled, _carousel_interval, _carousel_pages, _weather_city, _stock_symbols
    global _eco_mode, _eco_brightness, _eco_dim_sec, _eco_off_sec

    cfg = load_config()
    _display_mode = cfg.get("display_mode", "cd")
    if _display_mode not in ("cd", "video"):
        _display_mode = "cd"
    _video_path = cfg.get("video_path")
    sm = cfg.get("switch_mode", "auto")
    _switch_mode = sm if sm in ("auto", "manual") else "auto"
    mp = cfg.get("manual_page", "music")
    _manual_page = mp if mp in PAGE_KEY_TO_ID else "music"
    _carousel_enabled = bool(cfg.get("carousel_enabled", True))
    _carousel_interval = normalize_carousel_interval(cfg.get("carousel_interval", 15))
    _carousel_pages = normalize_carousel_pages(cfg.get("carousel_pages"))
    if "stock_symbols" not in cfg and _carousel_pages == ["music", "usage", "weather"]:
        _carousel_pages.append("stock")
    if "yt_page_migrated" not in cfg and "youtube" not in _carousel_pages:
        ins_idx = _carousel_pages.index("music") + 1 if "music" in _carousel_pages else 0
        _carousel_pages.insert(ins_idx, "youtube")
    _weather_city = str(cfg.get("weather_city", "")).strip()
    _stock_symbols = normalize_stock_symbols(cfg.get("stock_symbols"))
    _brightness = normalize_brightness(cfg.get("brightness", 70))
    _eco_mode = normalize_eco_mode(cfg.get("eco_mode", "auto"))
    _eco_brightness = normalize_brightness(cfg.get("eco_brightness", 35), 35)
    _eco_dim_sec = normalize_eco_sec(cfg.get("eco_dim_sec", 60), 60)
    _eco_off_sec = normalize_eco_sec(cfg.get("eco_off_sec", 180), 180)
    if _eco_dim_sec > 0 and _eco_off_sec > 0 and _eco_dim_sec >= _eco_off_sec:
        _eco_dim_sec = _eco_off_sec - 1

    start_yt_caption_server()
    t = threading.Thread(target=lambda: asyncio.run(worker_main(fixed_target)), daemon=True)
    t.start()

    def set_switch_mode(mode: str, page: str | None = None):
        global _switch_mode, _manual_page, _pending_page_recalc
        with _state_lock:
            _switch_mode = mode
            if page is not None:
                _manual_page = page
            _pending_page_recalc = True
        persist_settings()
        if _tray_icon is not None:
            _tray_icon.update_menu()

    def on_toggle_carousel(icon, item):
        global _carousel_enabled, _pending_page_recalc, _pending_standalone_sync
        with _state_lock:
            _carousel_enabled = not _carousel_enabled
            _pending_page_recalc = True
            _pending_standalone_sync = True
        persist_settings()
        icon.update_menu()

    def set_carousel_sec(sec: int):
        global _carousel_interval, _pending_page_recalc, _pending_standalone_sync
        with _state_lock:
            _carousel_interval = sec
            _pending_page_recalc = True
            _pending_standalone_sync = True
        persist_settings()
        if _tray_icon is not None:
            _tray_icon.update_menu()

    def set_brightness_pct(pct: int):
        global _brightness, _pending_brightness
        p = normalize_brightness(pct)
        with _state_lock:
            _brightness = p
            _pending_brightness = p
        persist_settings()
        if _tray_icon is not None:
            _tray_icon.update_menu()

    def set_eco_mode(mode: str):
        global _eco_mode, _pending_eco_sync
        m = normalize_eco_mode(mode)
        with _state_lock:
            _eco_mode = m
            _pending_eco_sync = True
        persist_settings()
        if _tray_icon is not None:
            _tray_icon.update_menu()

    def on_mode_cd(icon, item):
        global _display_mode, _pending_mode_sync
        with _state_lock:
            _display_mode = "cd"
            _pending_mode_sync = True
        persist_settings()
        icon.update_menu()

    def on_mode_video(icon, item):
        global _display_mode, _pending_mode_sync, _pending_video_path
        if not _video_path or not os.path.isfile(_video_path):
            open_video_picker()
            return
        with _state_lock:
            _display_mode = "video"
            _pending_video_path = _video_path
            _pending_mode_sync = True
        persist_settings()
        icon.update_menu()

    def on_refresh_weather(icon, item):
        global _pending_weather_refresh
        with _state_lock:
            _pending_weather_refresh = True

    def on_refresh_stocks(icon, item):
        global _pending_stock_refresh
        with _state_lock:
            _pending_stock_refresh = True

    def on_open_log(icon, item):
        try:
            os.startfile(LOG_PATH)
        except Exception:
            pass

    def on_quit(icon, item):
        _stop_event.set()
        icon.stop()

    switch_menu = pystray.Menu(
        pystray.MenuItem(
            "自動 (Auto)",
            lambda icon, item: set_switch_mode("auto"),
            checked=lambda item: _switch_mode == "auto",
            radio=True,
        ),
        pystray.MenuItem(
            "手動: Spotify 音樂",
            lambda icon, item: set_switch_mode("manual", "music"),
            checked=lambda item: _switch_mode == "manual" and _manual_page == "music",
            radio=True,
        ),
        pystray.MenuItem(
            "手動: YouTube 影片",
            lambda icon, item: set_switch_mode("manual", "youtube"),
            checked=lambda item: _switch_mode == "manual" and _manual_page == "youtube",
            radio=True,
        ),
        pystray.MenuItem(
            "手動: AI 額度",
            lambda icon, item: set_switch_mode("manual", "usage"),
            checked=lambda item: _switch_mode == "manual" and _manual_page == "usage",
            radio=True,
        ),
        pystray.MenuItem(
            "手動: 天氣狀況",
            lambda icon, item: set_switch_mode("manual", "weather"),
            checked=lambda item: _switch_mode == "manual" and _manual_page == "weather",
            radio=True,
        ),
        pystray.MenuItem(
            "手動: 股票 / 虛擬幣",
            lambda icon, item: set_switch_mode("manual", "stock"),
            checked=lambda item: _switch_mode == "manual" and _manual_page == "stock",
            radio=True,
        ),
    )

    def make_sec_action(s: int):
        def _act(icon, item):
            set_carousel_sec(s)
        return _act

    def make_sec_checked(s: int):
        def _chk(item):
            return _carousel_interval == s
        return _chk

    carousel_menu = pystray.Menu(
        pystray.MenuItem("開啟輪播", on_toggle_carousel, checked=lambda item: _carousel_enabled),
        pystray.Menu.SEPARATOR,
        *[
            pystray.MenuItem(
                f"每 {sec} 秒",
                make_sec_action(sec),
                checked=make_sec_checked(sec),
                radio=True,
            )
            for sec in (5, 10, 15, 30, 60)
        ],
    )

    def make_bright_action(p: int):
        def _act(icon, item):
            set_brightness_pct(p)
        return _act

    def make_bright_checked(p: int):
        def _chk(item):
            return _brightness == p
        return _chk

    bright_menu = pystray.Menu(
        *[
            pystray.MenuItem(
                f"{pct}%",
                make_bright_action(pct),
                checked=make_bright_checked(pct),
                radio=True,
            )
            for pct in (10, 25, 50, 70, 85, 100)
        ],
    )

    def make_eco_action(m: str):
        def _act(icon, item):
            set_eco_mode(m)
        return _act

    def make_eco_checked(m: str):
        def _chk(item):
            return _eco_mode == m
        return _chk

    eco_menu = pystray.Menu(
        *[
            pystray.MenuItem(
                lbl,
                make_eco_action(m),
                checked=make_eco_checked(m),
                radio=True,
            )
            for m, lbl in (
                ("auto", "自動（用電池時）"),
                ("on", "強制開啟"),
                ("off", "關閉"),
            )
        ],
    )

    bg_menu = pystray.Menu(
        pystray.MenuItem("旋轉 CD 封面", on_mode_cd, checked=lambda item: _display_mode == "cd", radio=True),
        pystray.MenuItem("循環小影片 / GIF", on_mode_video, checked=lambda item: _display_mode == "video", radio=True),
        pystray.MenuItem("選擇影片 / GIF...", lambda icon, item: open_video_picker()),
    )

    ota_menu = pystray.Menu(
        pystray.MenuItem("檢查並無線更新 (GitHub 最新版)", lambda icon, item: open_ota_dialog("github")),
        pystray.MenuItem("選擇本機韌體檔更新 (.bin)...", lambda icon, item: open_ota_dialog("file")),
    )

    menu = pystray.Menu(
        pystray.MenuItem(lambda item: _status_text, None, enabled=False),
        pystray.Menu.SEPARATOR,
        pystray.MenuItem("顯示與輪播設定...", lambda icon, item: open_settings_dialog(), default=True),
        pystray.MenuItem("切換模式", switch_menu),
        pystray.MenuItem("輪播設定", carousel_menu),
        pystray.MenuItem("螢幕亮度", bright_menu),
        pystray.MenuItem("省電模式", eco_menu),
        pystray.MenuItem("音樂背景", bg_menu),
        pystray.MenuItem("立即更新天氣", on_refresh_weather),
        pystray.MenuItem("立即更新行情", on_refresh_stocks),
        pystray.Menu.SEPARATOR,
        pystray.MenuItem("設定 ESP32 Wi-Fi...", lambda icon, item: open_wifi_dialog()),
        pystray.MenuItem("更新 ESP32 韌體 (不掉設定)", ota_menu),
        pystray.MenuItem("開啟紀錄檔", on_open_log),
        pystray.MenuItem("結束", on_quit),
    )
    _tray_icon = pystray.Icon("NowPlayingPC", make_tray_icon(False), "NowPlaying - Starting...", menu)
    _tray_icon.run()


if __name__ == "__main__":
    fixed = sys.argv[1] if len(sys.argv) >= 2 else None
    run_tray(fixed)
