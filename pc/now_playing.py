"""Envia cancion actual de Windows (Spotify, YouTube Music, etc.) al ESP32.

pip install pyserial pillow numpy winsdk
python now_playing.py COM5
"""
import asyncio
import json
import shutil
import subprocess
import time
import struct
import sys

import numpy as np
import serial
from serial.tools import list_ports
from PIL import Image
from io import BytesIO
from winsdk.windows.media.control import (
    GlobalSystemMediaTransportControlsSessionManager as Manager,
)
from winsdk.windows.storage.streams import Buffer, InputStreamOptions

ART = 260
USAGE_EVERY = 60  # segundos entre consultas de `agy usage`
ESPRESSIF_VID = 0x303A
BRIDGE_VIDS = {0x10C4, 0x1A86, 0x0403}  # CP210x, CH340/CH343, FTDI


def _walk(o, out):
    """Recorre el JSON de `agy usage --json` buscando limites de cuota.

    El esquema exacto no esta documentado, asi que se buscan claves por
    nombre: etiqueta (model/group/name), restante (remaining/left) y reinicio
    (reset). Si no encuentra nada, imprime el JSON crudo para ajustar aqui.
    """
    if isinstance(o, list):
        for i in o:
            _walk(i, out)
    elif isinstance(o, dict):
        low = {k.lower(): v for k, v in o.items()}
        label = next((low[k] for k in ("model_group", "group", "model", "name", "label") if k in low), None)
        rem = next((low[k] for k in low if "remain" in k or "left" in k), None)
        reset = next((low[k] for k in low if "reset" in k), "")
        limit = next((low[k] for k in ("limit", "window", "period", "type") if k in low), "")
        if label is not None and isinstance(rem, (int, float, str)):
            try:
                pct = float(str(rem).strip("% "))
                if pct <= 1.0 and isinstance(rem, float):
                    pct *= 100  # fraccion 0..1
                out.append((f"{label} {limit}".strip(), int(pct), str(reset)))
                return
            except ValueError:
                pass
        for v in o.values():
            _walk(v, out)


def read_usage():
    exe = shutil.which("agy")
    if not exe:
        return None
    r = subprocess.run([exe, "usage", "--json"], capture_output=True, text=True, timeout=60)
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError:
        print("agy usage: salida no JSON:", r.stdout[:200])
        return None
    rows = []
    _walk(data, rows)
    if not rows:
        print("agy usage: esquema no reconocido, JSON crudo:", r.stdout[:500])
        return None
    return "\n".join(f"{a}|{b}|{c}" for a, b, c in rows[:5])


def packet(kind: int, payload: bytes) -> bytes:
    return b"\xAA\x55" + bytes([kind]) + struct.pack("<I", len(payload)) + payload


def to_rgb565(data: bytes) -> bytes:
    img = Image.open(BytesIO(data)).convert("RGB").resize((ART, ART), Image.LANCZOS)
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


def find_esp32_port() -> str | None:
    ports = list(list_ports.comports())
    esp = [p for p in ports if p.vid == ESPRESSIF_VID]
    if esp:
        return esp[0].device
    bridges = [
        p for p in ports
        if p.vid in BRIDGE_VIDS
        or any(k in (p.description or "").upper() for k in ("ESP32", "JTAG", "CH340", "CP210"))
    ]
    if bridges:
        return bridges[0].device
    return None


def open_serial(port: str) -> serial.Serial:
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 1
    ser.write_timeout = 10
    ser.dtr = False
    ser.rts = False
    ser.open()
    return ser


async def run_session(ser: serial.Serial, mgr):
    last = None
    was_playing = None
    next_usage = 0.0
    while True:
        if time.time() >= next_usage:
            next_usage = time.time() + USAGE_EVERY
            usage = await asyncio.to_thread(read_usage)
            if usage:
                ser.write(packet(4, usage.encode("utf-8")))
        s = mgr.get_current_session()
        # PlaybackStatus 4 = PLAYING
        is_playing = bool(s and s.get_playback_info().playback_status == 4)
        if is_playing != was_playing:
            was_playing = is_playing
            ser.write(packet(5, bytes([1 if is_playing else 0])))
            last = None  # al volver a sonar, reenviar portada y texto
        if s and is_playing:
            p = await s.try_get_media_properties_async()
            key = (p.title, p.artist)
            if key != last:
                last = key
                try:
                    art = to_rgb565(await read_thumb(p.thumbnail))
                    ser.write(packet(2, art))
                except Exception:
                    ser.write(packet(3, b""))
                ser.write(packet(1, f"{p.title}\n{p.artist}".encode("utf-8")))
                print("Now playing:", p.title, "-", p.artist)
        await asyncio.sleep(1)


async def main(fixed_port: str | None):
    mgr = await Manager.request_async()
    waiting_printed = False
    while True:
        port = fixed_port or find_esp32_port()
        if not port:
            if not waiting_printed:
                print("Waiting for ESP32-S3... (plug in USB)")
                waiting_printed = True
            await asyncio.sleep(2)
            continue
        waiting_printed = False
        ser = None
        try:
            ser = open_serial(port)
            print(f"Connected to {port}")
            await run_session(ser, mgr)
        except serial.SerialException as e:
            print(f"Serial disconnected ({port}): {e}. Reconnecting...")
        except Exception as e:
            print("Error:", e)
        finally:
            if ser is not None:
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

