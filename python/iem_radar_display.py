#!/usr/bin/env python3
"""
iem_radar_display.py

Render a live IEM NEXRAD radar map into JSON drawing commands for the
ESP8266 channel-buffer TFT terminal firmware.

This script publishes to channel_server.py, not directly to the display:

  PUB tft/control
  ["radar"]

  PUB radar
  {"cmd":"fill_screen","color":"#203040"}{"cmd":"fill_rect",...}...

The firmware subscribes to the retained channel page and executes each JSON
object as it arrives.  Because the terminal has no bitmap command, the radar
image is reduced to small color cells and sent as merged fill_rect runs.

Requirements:
  pip install pillow requests

Examples:
  python python/iem_radar_display.py --zip 27587 --server t2.lan --port 12000
  python python/iem_radar_display.py --lat 35.98 --lon -78.51 --once
  python python/iem_radar_display.py --channel radar --cell 4 --palette 48
"""

from __future__ import annotations

import argparse
from collections import Counter
from datetime import datetime
import io
import json
import math
import socket
import sys
import time
from typing import Iterable

try:
    import requests
except ImportError:
    sys.exit("requests is required: pip install requests")

try:
    from PIL import Image, ImageDraw, ImageEnhance
except ImportError:
    sys.exit("Pillow is required: pip install pillow")


DEFAULT_SERVER = "t2.lan"
DEFAULT_PORT = 12000
DEFAULT_CHANNEL = "radar"
DEFAULT_CONTROL_CHANNEL = "tft/control"
DEFAULT_WIDTH = 320
DEFAULT_HEIGHT = 240

TILE_SIZE = 256
OSM_TILE_URL = "https://tile.openstreetmap.org/{z}/{x}/{y}.png"
NOMINATIM_URL = "https://nominatim.openstreetmap.org/search"
IEM_WMS_URL = "https://mesonet.agron.iastate.edu/cgi-bin/wms/nexrad/n0q.cgi"
IEM_LAYER = "nexrad-n0q-900913"

SESSION = requests.Session()
SESSION.headers.update(
    {
        "User-Agent": "esp8266-channel-terminal-iem-radar/1.0 "
        "(https://mesonet.agron.iastate.edu/)"
    }
)


def clamp(value: float, lo: float, hi: float) -> float:
    return max(lo, min(hi, value))


def zip_to_latlon(zipcode: str) -> tuple[float, float]:
    response = SESSION.get(
        NOMINATIM_URL,
        params={
            "postalcode": zipcode,
            "country": "US",
            "format": "jsonv2",
            "limit": 1,
        },
        timeout=15,
    )
    response.raise_for_status()
    matches = response.json()
    if not matches:
        raise ValueError(f"ZIP code {zipcode!r} was not found")
    return float(matches[0]["lat"]), float(matches[0]["lon"])


def deg2tile(lat: float, lon: float, zoom: int) -> tuple[int, int]:
    lat_rad = math.radians(clamp(lat, -85.05112878, 85.05112878))
    n = 1 << zoom
    x = int((lon + 180.0) / 360.0 * n)
    y = int((1.0 - math.asinh(math.tan(lat_rad)) / math.pi) / 2.0 * n)
    return max(0, min(n - 1, x)), max(0, min(n - 1, y))


def latlon_to_world_px(lat: float, lon: float, zoom: int) -> tuple[float, float]:
    lat_rad = math.radians(clamp(lat, -85.05112878, 85.05112878))
    scale = (1 << zoom) * TILE_SIZE
    x = (lon + 180.0) / 360.0 * scale
    y = (1.0 - math.asinh(math.tan(lat_rad)) / math.pi) / 2.0 * scale
    return x, y


def world_px_to_latlon(x: float, y: float, zoom: int) -> tuple[float, float]:
    scale = (1 << zoom) * TILE_SIZE
    lon = x / scale * 360.0 - 180.0
    merc = math.pi * (1.0 - 2.0 * y / scale)
    lat = math.degrees(math.atan(math.sinh(merc)))
    return lat, lon


def crop_bbox(crop_x: float, crop_y: float, width: int, height: int, zoom: int) -> tuple[float, float, float, float]:
    north, west = world_px_to_latlon(crop_x, crop_y, zoom)
    south, east = world_px_to_latlon(crop_x + width, crop_y + height, zoom)
    return south, west, north, east


def fetch_osm_tile(zoom: int, x: int, y: int) -> Image.Image:
    url = OSM_TILE_URL.format(z=zoom, x=x, y=y)
    response = SESSION.get(url, timeout=15)
    response.raise_for_status()
    return Image.open(io.BytesIO(response.content)).convert("RGBA")


def build_osm_crop(lat: float, lon: float, zoom: int, width: int, height: int) -> tuple[Image.Image, float, float]:
    center_x, center_y = latlon_to_world_px(lat, lon, zoom)
    crop_x = center_x - width / 2
    crop_y = center_y - height / 2

    first_tile_x = math.floor(crop_x / TILE_SIZE)
    first_tile_y = math.floor(crop_y / TILE_SIZE)
    last_tile_x = math.floor((crop_x + width - 1) / TILE_SIZE)
    last_tile_y = math.floor((crop_y + height - 1) / TILE_SIZE)

    tiles_w = last_tile_x - first_tile_x + 1
    tiles_h = last_tile_y - first_tile_y + 1
    canvas = Image.new("RGBA", (tiles_w * TILE_SIZE, tiles_h * TILE_SIZE), (32, 42, 48, 255))

    n = 1 << zoom
    for tile_y in range(first_tile_y, last_tile_y + 1):
        if tile_y < 0 or tile_y >= n:
            continue
        for tile_x in range(first_tile_x, last_tile_x + 1):
            wrapped_x = tile_x % n
            try:
                tile = fetch_osm_tile(zoom, wrapped_x, tile_y)
            except Exception as exc:
                print(f"  OSM tile {zoom}/{wrapped_x}/{tile_y} failed: {exc}")
                continue
            px = (tile_x - first_tile_x) * TILE_SIZE
            py = (tile_y - first_tile_y) * TILE_SIZE
            canvas.alpha_composite(tile, (px, py))

    local_x = int(round(crop_x - first_tile_x * TILE_SIZE))
    local_y = int(round(crop_y - first_tile_y * TILE_SIZE))
    return canvas.crop((local_x, local_y, local_x + width, local_y + height)), crop_x, crop_y


def fetch_iem_radar(south: float, west: float, north: float, east: float, width: int, height: int) -> Image.Image:
    params = {
        "SERVICE": "WMS",
        "VERSION": "1.1.1",
        "REQUEST": "GetMap",
        "LAYERS": IEM_LAYER,
        "STYLES": "",
        "SRS": "EPSG:4326",
        "BBOX": f"{west},{south},{east},{north}",
        "WIDTH": str(width),
        "HEIGHT": str(height),
        "FORMAT": "image/png",
        "TRANSPARENT": "TRUE",
    }
    response = SESSION.get(IEM_WMS_URL, params=params, timeout=25)
    response.raise_for_status()
    content_type = response.headers.get("Content-Type", "")
    if "image" not in content_type.lower():
        raise RuntimeError(f"IEM WMS returned {content_type}: {response.text[:240]}")
    return Image.open(io.BytesIO(response.content)).convert("RGBA")


def build_radar_image(
    lat: float,
    lon: float,
    zoom: int,
    width: int,
    height: int,
    brightness: float,
    radar_opacity: float,
) -> tuple[Image.Image, bool]:
    base, crop_x, crop_y = build_osm_crop(lat, lon, zoom, width, height)
    base_rgb = ImageEnhance.Brightness(base.convert("RGB")).enhance(brightness).convert("RGBA")

    south, west, north, east = crop_bbox(crop_x, crop_y, width, height, zoom)
    radar_ok = False
    try:
        radar = fetch_iem_radar(south, west, north, east, width, height)
        if radar_opacity < 1.0:
            r, g, b, alpha = radar.split()
            alpha = alpha.point(lambda value: int(value * radar_opacity))
            radar = Image.merge("RGBA", (r, g, b, alpha))
        base_rgb.alpha_composite(radar)
        radar_ok = True
    except Exception as exc:
        print(f"  IEM radar fetch failed, using base map only: {exc}")

    return base_rgb.convert("RGB"), radar_ok


def rgb_to_hex(rgb: tuple[int, int, int]) -> str:
    return f"#{rgb[0]:02X}{rgb[1]:02X}{rgb[2]:02X}"


def compact_json(obj: dict[str, object]) -> bytes:
    return json.dumps(obj, separators=(",", ":")).encode("utf-8")


def image_to_rect_commands(img: Image.Image, cell: int, palette: int) -> tuple[list[dict[str, object]], str]:
    width, height = img.size
    grid_w = math.ceil(width / cell)
    grid_h = math.ceil(height / cell)

    small = img.resize((grid_w, grid_h), Image.Resampling.BILINEAR)
    small = small.quantize(colors=palette, method=Image.Quantize.FASTOCTREE).convert("RGB")
    pixels = small.load()

    counts = Counter(pixels[x, y] for y in range(grid_h) for x in range(grid_w))
    bg_rgb, _ = counts.most_common(1)[0]
    bg_hex = rgb_to_hex(bg_rgb)
    commands: list[dict[str, object]] = [{"cmd": "fill_screen", "color": bg_hex}]

    for gy in range(grid_h):
        run_rgb = pixels[0, gy]
        run_start = 0

        def flush(end_x: int) -> None:
            if run_rgb == bg_rgb:
                return
            x = run_start * cell
            y = gy * cell
            w = min(end_x * cell, width) - x
            h = min((gy + 1) * cell, height) - y
            if w > 0 and h > 0:
                commands.append(
                    {
                        "cmd": "fill_rect",
                        "x": x,
                        "y": y,
                        "w": w,
                        "h": h,
                        "color": rgb_to_hex(run_rgb),
                    }
                )

        for gx in range(1, grid_w):
            current = pixels[gx, gy]
            if current != run_rgb:
                flush(gx)
                run_rgb = current
                run_start = gx
        flush(grid_w)

    return commands, bg_hex


def overlay_commands(width: int, height: int, label: str, radar_ok: bool) -> list[dict[str, object]]:
    cx = width // 2
    cy = height // 2
    cross = "#FFFF00" if radar_ok else "#FF4040"
    footer_y = max(0, height - 18)
    return [
        {"cmd": "line", "x0": cx - 12, "y0": cy, "x1": cx + 12, "y1": cy, "color": cross},
        {"cmd": "line", "x0": cx, "y0": cy - 12, "x1": cx, "y1": cy + 12, "color": cross},
        {"cmd": "circle", "x": cx, "y": cy, "r": 12, "color": cross},
        {"cmd": "fill_rect", "x": 0, "y": footer_y, "w": width, "h": height - footer_y, "color": "#000000"},
        {"cmd": "text", "x": 3, "y": footer_y + 4, "text": label[:52], "size": 1, "color": "#FFFFFF"},
    ]


def encode_page(commands: Iterable[dict[str, object]]) -> bytes:
    page = bytearray()
    for command in commands:
        payload = compact_json(command)
        if len(payload) > 2048:
            raise ValueError(f"command exceeds firmware MAX_PAYLOAD_LEN: {payload[:120]!r}")
        page.extend(payload)
    return bytes(page)


def read_greeting(sock: socket.socket) -> None:
    old_timeout = sock.gettimeout()
    try:
        sock.settimeout(0.2)
        try:
            data = sock.recv(4096)
        except socket.timeout:
            return
        if data:
            text = data.decode("utf-8", errors="replace").strip()
            if text:
                print(f"  server: {text}")
    finally:
        sock.settimeout(old_timeout)


def publish_page(host: str, port: int, channel: str, page: bytes, timeout: float = 20.0) -> None:
    with socket.create_connection((host, port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(f"PUB {channel}\n".encode("utf-8"))
        read_greeting(sock)
        sock.sendall(page)


def publish_json(host: str, port: int, channel: str, value: object) -> None:
    publish_page(host, port, channel, json.dumps(value, separators=(",", ":")).encode("utf-8"))


def make_frame(args: argparse.Namespace, lat: float, lon: float) -> tuple[bytes, int, bool]:
    img, radar_ok = build_radar_image(
        lat=lat,
        lon=lon,
        zoom=args.zoom,
        width=args.width,
        height=args.height,
        brightness=args.brightness,
        radar_opacity=args.radar_opacity,
    )

    commands, _ = image_to_rect_commands(img, cell=args.cell, palette=args.palette)
    stamp = datetime.now().strftime("%m/%d %H:%M")
    status = "IEM N0Q" if radar_ok else "IEM FAIL"
    label = f"{status} z{args.zoom} {stamp}"
    commands.extend(overlay_commands(args.width, args.height, label, radar_ok))
    return encode_page(commands), len(commands), radar_ok


def positive_int(text: str) -> int:
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError("must be > 0")
    return value


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Publish IEM radar as ESP8266 channel-terminal drawing commands."
    )
    location = parser.add_mutually_exclusive_group(required=True)
    location.add_argument("--zip", help="US ZIP code to center the radar view")
    location.add_argument("--latlon", help="Center as 'lat,lon'")
    parser.add_argument("--server", "--host", default=DEFAULT_SERVER, help=f"channel_server host (default: {DEFAULT_SERVER})")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help=f"channel_server port (default: {DEFAULT_PORT})")
    parser.add_argument("--channel", default=DEFAULT_CHANNEL, help=f"display channel (default: {DEFAULT_CHANNEL})")
    parser.add_argument("--control-channel", default=DEFAULT_CONTROL_CHANNEL, help=f"control channel (default: {DEFAULT_CONTROL_CHANNEL})")
    parser.add_argument("--no-control", action="store_true", help="do not publish the control channel list")
    parser.add_argument(
        "--control-channels",
        default=None,
        help="comma-separated channel list to publish; default is the display channel only",
    )
    parser.add_argument("--width", type=positive_int, default=DEFAULT_WIDTH, help=f"display width (default: {DEFAULT_WIDTH})")
    parser.add_argument("--height", type=positive_int, default=DEFAULT_HEIGHT, help=f"display height (default: {DEFAULT_HEIGHT})")
    parser.add_argument("--zoom", type=int, default=8, choices=range(5, 13), help="map zoom 5-12 (default: 8)")
    parser.add_argument("--cell", type=int, default=6, choices=range(2, 13), help="raster cell size in pixels (default: 6)")
    parser.add_argument("--palette", type=int, default=48, choices=range(8, 129), help="quantized color count (default: 48)")
    parser.add_argument("--brightness", type=float, default=0.92, help="base map brightness (default: 0.92)")
    parser.add_argument("--radar-opacity", type=float, default=1.0, dest="radar_opacity", help="radar overlay opacity 0-1 (default: 1)")
    parser.add_argument("--interval", type=int, default=300, help="seconds between updates (default: 300)")
    parser.add_argument("--once", action="store_true", help="publish one frame and exit")
    return parser.parse_args()


def resolve_location(args: argparse.Namespace) -> tuple[float, float, str]:
    if args.zip:
        lat, lon = zip_to_latlon(args.zip)
        return lat, lon, args.zip
    try:
        lat_text, lon_text = args.latlon.split(",", 1)
        lat = float(lat_text.strip())
        lon = float(lon_text.strip())
    except ValueError as exc:
        raise ValueError("--latlon must look like 35.98,-78.51") from exc
    return lat, lon, f"{lat:.4f},{lon:.4f}"


def main() -> None:
    args = parse_args()
    args.radar_opacity = clamp(args.radar_opacity, 0.0, 1.0)
    args.brightness = clamp(args.brightness, 0.2, 2.0)

    lat, lon, place = resolve_location(args)
    print(f"Center: {place} ({lat:.4f}, {lon:.4f})")
    print(f"Channel server: {args.server}:{args.port}")
    print(f"Display channel: {args.channel}")

    if not args.no_control:
        channels = (
            [item.strip() for item in args.control_channels.split(",") if item.strip()]
            if args.control_channels
            else [args.channel]
        )
        if args.channel not in channels:
            channels.insert(0, args.channel)
        print(f"Publishing control channel list: {channels}")
        publish_json(args.server, args.port, args.control_channel, channels)
        time.sleep(0.35)

    while True:
        started = time.monotonic()
        print(f"\nFrame {datetime.now().strftime('%Y-%m-%d %H:%M:%S')}")
        page, count, radar_ok = make_frame(args, lat, lon)
        print(f"  commands: {count}, retained page: {len(page):,} bytes")
        publish_page(args.server, args.port, args.channel, page)
        print(f"  published {'with radar' if radar_ok else 'without radar overlay'}")

        if args.once:
            break

        elapsed = time.monotonic() - started
        wait_for = max(1.0, args.interval - elapsed)
        print(f"  next update in {wait_for:.0f}s")
        time.sleep(wait_for)


if __name__ == "__main__":
    main()
