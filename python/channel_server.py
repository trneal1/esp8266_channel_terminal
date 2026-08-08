#!/usr/bin/env python3
"""
tcp_channel_pages_server.py

TCP publish/subscribe channel buffer with time-gap page retention.

Protocol:

  Publish:
    PUB <channel>\n
    <raw bytes until disconnect>

  Subscribe:
    SUB <channel>\n
    SWITCH <channel>\n may be sent later on the same socket

Behavior:

  - The server owns the channel gap setting via --gap.
  - Each channel retains one current page of content.
  - A publisher pause longer than gap seconds ends the current retained page.
  - When the publisher sends again after that long pause, the retained page is cleared
    and overwritten by the new page.
  - New subscribers receive the retained page immediately.
  - Connected subscribers then receive live updates in real time.
  - Only one publisher may publish to a channel at a time.
  - Multiple subscribers may subscribe to the same channel.
  - --no-greeting disables OK/status lines to clients, useful for raw/binary streams.

Example:

  python3 tcp_channel_pages_server.py --host 0.0.0.0 --port 9000 --gap 3 --no-greeting

  Inspector:
    http://<server-lan-ip>:9001/
"""

import argparse
import asyncio
import html
import json
import logging
import time
from dataclasses import dataclass, field
from typing import Optional
from urllib.parse import parse_qs, quote, unquote, urlsplit


DEFAULT_GAP_SECONDS = 2.0
DEFAULT_INSPECTOR_PORT = 9001
MAX_COMMAND_LINE = 4096
PUBLISH_READ_SIZE = 4096
SUBSCRIBER_QUEUE_LIMIT = 256
HTTP_READ_LIMIT = 8192
HTTP_BODY_LIMIT = 65536


@dataclass(eq=False)
class Subscriber:
    queue: asyncio.Queue[Optional[bytes]] = field(
        default_factory=lambda: asyncio.Queue(maxsize=SUBSCRIBER_QUEUE_LIMIT)
    )
    writer: asyncio.StreamWriter | None = None
    client_closed_task: asyncio.Task[bytes] | None = None

    def is_closed(self) -> bool:
        if self.writer is not None and self.writer.is_closing():
            return True

        if self.client_closed_task is None:
            return False

        if not self.client_closed_task.done():
            return False

        if self.client_closed_task.cancelled():
            return True

        try:
            data = self.client_closed_task.result()
        except ConnectionError:
            return True

        return not data

    def clear_queue(self) -> None:
        while True:
            try:
                self.queue.get_nowait()
            except asyncio.QueueEmpty:
                return


@dataclass
class Channel:
    name: str
    retained: bytearray = field(default_factory=bytearray)
    subscribers: set[Subscriber] = field(default_factory=set)
    publisher_active: bool = False
    last_publish_time: Optional[float] = None

    def should_start_new_page(self, now: float, gap_seconds: float) -> bool:
        if self.last_publish_time is None:
            return False
        return (now - self.last_publish_time) > gap_seconds

    def append_published_data(self, data: bytes, now: float, gap_seconds: float) -> bool:
        """
        Append data to the retained page.

        Returns True if this data started a new retained page.
        """
        new_page = self.should_start_new_page(now, gap_seconds)

        if new_page:
            self.retained.clear()

        self.retained.extend(data)
        self.last_publish_time = now

        return new_page

    def snapshot(self) -> bytes:
        return bytes(self.retained)


class ChannelPageServer:
    def __init__(self, gap_seconds: float, send_greeting: bool = True):
        self.gap_seconds = gap_seconds
        self.send_greeting = send_greeting
        self.channels: dict[str, Channel] = {}
        self.lock = asyncio.Lock()

    async def get_or_create_channel(self, name: str) -> Channel:
        async with self.lock:
            channel = self.channels.get(name)

            if channel is None:
                channel = Channel(name=name)
                self.channels[name] = channel
                logging.info("created channel=%s", name)

            return channel

    async def inspect_channels(self) -> list[dict[str, object]]:
        async with self.lock:
            self.prune_closed_subscribers_locked()
            now = time.monotonic()
            return [
                {
                    "name": channel.name,
                    "retained_bytes": len(channel.retained),
                    "subscriber_count": len(channel.subscribers),
                    "publisher_active": channel.publisher_active,
                    "seconds_since_publish": (
                        None
                        if channel.last_publish_time is None
                        else max(0.0, now - channel.last_publish_time)
                    ),
                }
                for channel in sorted(self.channels.values(), key=lambda item: item.name)
            ]

    async def inspect_channel(self, name: str) -> dict[str, object] | None:
        async with self.lock:
            self.prune_closed_subscribers_locked()
            channel = self.channels.get(name)
            if channel is None:
                return None

            now = time.monotonic()
            return {
                "name": channel.name,
                "retained": channel.snapshot(),
                "subscriber_count": len(channel.subscribers),
                "publisher_active": channel.publisher_active,
                "seconds_since_publish": (
                    None
                    if channel.last_publish_time is None
                    else max(0.0, now - channel.last_publish_time)
                ),
            }

    async def create_channel(self, name: str, retained: bytes = b"") -> None:
        self.validate_channel_name(name)
        async with self.lock:
            if name in self.channels:
                raise ValueError("channel already exists")

            channel = Channel(name=name, retained=bytearray(retained))
            if retained:
                channel.last_publish_time = time.monotonic()
            self.channels[name] = channel
            logging.info("created channel=%s", name)

    async def update_channel(self, old_name: str, new_name: str, retained: bytes) -> None:
        self.validate_channel_name(new_name)
        async with self.lock:
            channel = self.channels.get(old_name)
            if channel is None:
                raise ValueError("channel does not exist")

            if new_name != old_name and new_name in self.channels:
                raise ValueError("channel already exists")

            if new_name != old_name:
                del self.channels[old_name]
                channel.name = new_name
                self.channels[new_name] = channel
                logging.info("renamed channel=%s to channel=%s", old_name, new_name)

            channel.retained = bytearray(retained)
            channel.last_publish_time = time.monotonic() if retained else None

            for subscriber in list(channel.subscribers):
                subscriber.clear_queue()
                if retained:
                    try:
                        subscriber.queue.put_nowait(retained)
                    except asyncio.QueueFull:
                        channel.subscribers.discard(subscriber)
                else:
                    try:
                        subscriber.queue.put_nowait(b"")
                    except asyncio.QueueFull:
                        channel.subscribers.discard(subscriber)

    async def delete_channel(self, name: str) -> None:
        async with self.lock:
            channel = self.channels.pop(name, None)
            if channel is None:
                raise ValueError("channel does not exist")

            for subscriber in list(channel.subscribers):
                try:
                    subscriber.queue.put_nowait(None)
                except asyncio.QueueFull:
                    pass

            channel.subscribers.clear()
            logging.info("deleted channel=%s", name)

    def prune_closed_subscribers_locked(self) -> None:
        for channel in self.channels.values():
            closed_subscribers = [
                subscriber
                for subscriber in channel.subscribers
                if subscriber.is_closed()
            ]

            for subscriber in closed_subscribers:
                channel.subscribers.discard(subscriber)
                try:
                    subscriber.queue.put_nowait(None)
                except asyncio.QueueFull:
                    pass

    async def handle_client(
        self,
        reader: asyncio.StreamReader,
        writer: asyncio.StreamWriter,
    ) -> None:
        peer = writer.get_extra_info("peername")
        logging.info("client connected peer=%s", peer)

        try:
            line = await reader.readline()

            if not line:
                return

            if len(line) > MAX_COMMAND_LINE:
                await self.write_error(writer, "command line too long")
                return

            try:
                command, channel_name = self.parse_command(line)
            except ValueError as exc:
                await self.write_error(writer, str(exc))
                return

            channel = await self.get_or_create_channel(channel_name)

            if command == "PUB":
                await self.handle_publisher(reader, writer, channel)
            elif command == "SUB":
                await self.handle_subscriber(reader, writer, channel)
            else:
                await self.write_error(writer, "SWITCH is only valid on subscriber sockets")

        except ConnectionResetError:
            logging.info("connection reset peer=%s", peer)
        except asyncio.CancelledError:
            raise
        except Exception:
            logging.exception("client error peer=%s", peer)
        finally:
            await close_stream_writer(writer)

            logging.info("client disconnected peer=%s", peer)

    @staticmethod
    def parse_command(line: bytes) -> tuple[str, str]:
        """
        Parse:
          PUB channel
          SUB channel
          SWITCH channel

        The gap is intentionally not accepted from clients.
        """
        try:
            text = line.decode("utf-8").strip()
        except UnicodeDecodeError:
            raise ValueError("command line must be UTF-8")

        parts = text.split()

        if len(parts) != 2:
            raise ValueError("usage: PUB channel, SUB channel, or SWITCH channel")

        command = parts[0].upper()
        channel_name = parts[1]

        if command not in {"PUB", "SUB", "SWITCH"}:
            raise ValueError("command must be PUB, SUB, or SWITCH")

        ChannelPageServer.validate_channel_name(channel_name)

        return command, channel_name

    @staticmethod
    def validate_channel_name(channel_name: str) -> None:
        if not channel_name:
            raise ValueError("channel name may not be empty")

        if any(ch.isspace() for ch in channel_name):
            raise ValueError("channel name may not contain whitespace")

    async def handle_publisher(
        self,
        reader: asyncio.StreamReader,
        writer: asyncio.StreamWriter,
        channel: Channel,
    ) -> None:
        """
        Enforce one active publisher per channel.

        The publisher's byte stream is split into retained pages by silence gaps.
        If time since previous received data exceeds self.gap_seconds, the next
        received data clears retained content and starts a new retained page.
        """

        async with self.lock:
            if channel.publisher_active:
                await self.write_error_locked(writer, "channel already has an active publisher")
                return

            channel.publisher_active = True

        if self.send_greeting:
            writer.write(
                f"OK publishing channel={channel.name} gap_seconds={self.gap_seconds:.3f}\n"
                .encode("utf-8")
            )
            await writer.drain()

        logging.info("publisher started channel=%s", channel.name)

        try:
            while True:
                data = await reader.read(PUBLISH_READ_SIZE)

                if not data:
                    break

                now = time.monotonic()

                async with self.lock:
                    new_page = channel.append_published_data(
                        data=data,
                        now=now,
                        gap_seconds=self.gap_seconds,
                    )

                    if new_page:
                        logging.info("new retained page channel=%s", channel.name)

                    dead_subscribers: list[Subscriber] = []

                    for subscriber in channel.subscribers:
                        try:
                            subscriber.queue.put_nowait(data)
                        except asyncio.QueueFull:
                            dead_subscribers.append(subscriber)

                    for subscriber in dead_subscribers:
                        channel.subscribers.discard(subscriber)
                        try:
                            subscriber.queue.put_nowait(None)
                        except asyncio.QueueFull:
                            pass

        finally:
            async with self.lock:
                channel.publisher_active = False

            logging.info("publisher stopped channel=%s", channel.name)

    async def handle_subscriber(
        self,
        reader: asyncio.StreamReader,
        writer: asyncio.StreamWriter,
        channel: Channel,
    ) -> None:
        """
        Subscriber receives:
          1. Current retained page.
          2. Future live published bytes.
        """

        subscriber = Subscriber(writer=writer)

        async with self.lock:
            retained = channel.snapshot()
            channel.subscribers.add(subscriber)

        logging.info(
            "subscriber started channel=%s retained_bytes=%d",
            channel.name,
            len(retained),
        )

        try:
            if self.send_greeting:
                writer.write(
                    f"OK subscribed channel={channel.name} retained_bytes={len(retained)} "
                    f"gap_seconds={self.gap_seconds:.3f}\n"
                    .encode("utf-8")
                )

            if retained:
                writer.write(retained)

            await writer.drain()

            client_closed_task = asyncio.create_task(reader.readline())
            subscriber.client_closed_task = client_closed_task

            while True:
                queue_task = asyncio.create_task(subscriber.queue.get())
                try:
                    done, pending = await asyncio.wait(
                        {queue_task, client_closed_task},
                        return_when=asyncio.FIRST_COMPLETED,
                    )

                    for task in pending:
                        if task is queue_task:
                            task.cancel()

                    if client_closed_task in done:
                        line_from_client = client_closed_task.result()
                        if not line_from_client:
                            break

                        try:
                            command, channel_name = self.parse_command(line_from_client)
                        except ValueError as exc:
                            await self.write_error(writer, str(exc))
                            break

                        if command != "SWITCH":
                            await self.write_error(
                                writer,
                                "subscriber sockets accept only SWITCH channel",
                            )
                            break

                        if queue_task.done():
                            queue_task.result()
                        subscriber.clear_queue()

                        channel, retained = await self.switch_subscriber(
                            subscriber,
                            channel,
                            channel_name,
                        )

                        if self.send_greeting:
                            writer.write(
                                f"OK subscribed channel={channel.name} "
                                f"retained_bytes={len(retained)} "
                                f"gap_seconds={self.gap_seconds:.3f}\n"
                                .encode("utf-8")
                            )

                        if retained:
                            writer.write(retained)
                        await writer.drain()

                        client_closed_task = asyncio.create_task(reader.readline())
                        subscriber.client_closed_task = client_closed_task
                        continue

                    if queue_task not in done:
                        continue

                    data = queue_task.result()
                finally:
                    if not queue_task.done():
                        queue_task.cancel()

                if data is None:
                    break

                writer.write(data)
                await writer.drain()

        except ConnectionResetError:
            pass
        finally:
            if "client_closed_task" in locals() and not client_closed_task.done():
                client_closed_task.cancel()

            async with self.lock:
                channel.subscribers.discard(subscriber)

            logging.info("subscriber stopped channel=%s", channel.name)

    async def switch_subscriber(
        self,
        subscriber: Subscriber,
        old_channel: Channel,
        new_channel_name: str,
    ) -> tuple[Channel, bytes]:
        async with self.lock:
            old_channel.subscribers.discard(subscriber)
            subscriber.clear_queue()

            new_channel = self.channels.get(new_channel_name)
            if new_channel is None:
                new_channel = Channel(name=new_channel_name)
                self.channels[new_channel_name] = new_channel
                logging.info("created channel=%s", new_channel_name)

            new_channel.subscribers.add(subscriber)
            retained = new_channel.snapshot()
            logging.info(
                "subscriber switched from channel=%s to channel=%s retained_bytes=%d",
                old_channel.name,
                new_channel.name,
                len(retained),
            )
            return new_channel, retained

    @staticmethod
    async def write_error(writer: asyncio.StreamWriter, message: str) -> None:
        writer.write(f"ERR {message}\n".encode("utf-8"))
        await writer.drain()

    @staticmethod
    async def write_error_locked(writer: asyncio.StreamWriter, message: str) -> None:
        writer.write(f"ERR {message}\n".encode("utf-8"))
        await writer.drain()


def format_age(seconds: object) -> str:
    if seconds is None:
        return "never"
    return f"{float(seconds):.1f}s ago"


def render_page(title: str, body: str, *, auto_refresh: bool = True) -> bytes:
    refresh = '<meta http-equiv="refresh" content="2">' if auto_refresh else ""
    page = f"""<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  {refresh}
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>{html.escape(title)} - Channel Inspector</title>
  <style>
    :root {{ color-scheme: light; font-family: Arial, sans-serif; }}
    body {{ margin: 0; background: #f5f7fa; color: #17212b; }}
    header {{ background: #18354f; color: white; padding: 16px 22px; }}
    main {{ max-width: 1120px; margin: 0 auto; padding: 22px; }}
    h1 {{ margin: 0; font-size: 22px; }}
    h2 {{ margin: 0 0 14px; font-size: 19px; }}
    a {{ color: #0a638d; }}
    form {{ margin: 0; }}
    label {{ display: block; margin: 0 0 6px; font-weight: 700; font-size: 13px; color: #33485d; }}
    input, textarea {{ box-sizing: border-box; width: 100%; border: 1px solid #b9c6d3; border-radius: 6px; padding: 9px; font: inherit; }}
    textarea {{ min-height: 260px; resize: vertical; font-family: Consolas, monospace; }}
    table {{ width: 100%; border-collapse: collapse; background: white; box-shadow: 0 1px 4px rgba(20, 35, 50, 0.12); }}
    th, td {{ text-align: left; padding: 10px; border-bottom: 1px solid #d9e1e8; vertical-align: top; }}
    th {{ background: #e8eef4; font-size: 13px; }}
    .button {{ display: inline-block; border: 0; background: #0a638d; color: white; padding: 8px 11px; border-radius: 6px; text-decoration: none; font-size: 14px; cursor: pointer; }}
    .secondary {{ background: #52616f; }}
    .danger {{ background: #a82727; }}
    .empty, .panel {{ background: white; padding: 16px; box-shadow: 0 1px 4px rgba(20, 35, 50, 0.12); }}
    .panel {{ margin: 0 0 18px; }}
    .error {{ background: #fff0f0; border-left: 4px solid #a82727; padding: 12px; margin: 0 0 14px; }}
    .field {{ margin: 0 0 12px; }}
    .actions {{ display: flex; gap: 8px; flex-wrap: wrap; align-items: center; }}
    .row-actions {{ display: flex; gap: 8px; flex-wrap: wrap; }}
    .meta {{ display: flex; gap: 14px; flex-wrap: wrap; margin: 0 0 14px; color: #425365; font-size: 14px; }}
    pre {{ margin: 0; padding: 14px; overflow: auto; background: #111820; color: #e9f0f7; min-height: 180px; white-space: pre-wrap; word-break: break-word; }}
  </style>
</head>
<body>
  <header><h1>Channel Inspector</h1></header>
  <main>{body}</main>
</body>
</html>"""
    return page.encode("utf-8")


def render_error_page(message: str, back_href: str = "/") -> bytes:
    return render_page(
        "Error",
        f"""<p><a class="button secondary" href="{html.escape(back_href)}">Back</a></p>
<div class="error">{html.escape(message)}</div>""",
        auto_refresh=False,
    )


def render_channel_form(
    *,
    title: str,
    action: str,
    name: str = "",
    retained: bytes = b"",
    old_name: str | None = None,
) -> bytes:
    text = retained.decode("utf-8", errors="replace")
    old_name_input = (
        f'<input type="hidden" name="old_name" value="{html.escape(old_name, quote=True)}">'
        if old_name is not None
        else ""
    )
    return render_page(
        title,
        f"""<p><a class="button secondary" href="/">Back to channels</a></p>
<div class="panel">
  <h2>{html.escape(title)}</h2>
  <form method="post" action="{html.escape(action)}">
    {old_name_input}
    <div class="field">
      <label for="name">Channel name</label>
      <input id="name" name="name" value="{html.escape(name, quote=True)}" required>
    </div>
    <div class="field">
      <label for="retained">Retained contents</label>
      <textarea id="retained" name="retained">{html.escape(text)}</textarea>
    </div>
    <div class="actions">
      <button class="button" type="submit">Save channel</button>
      <a class="button secondary" href="/">Cancel</a>
    </div>
  </form>
</div>""",
        auto_refresh=False,
    )


def render_channel_table(channels: list[dict[str, object]]) -> str:
    if not channels:
        return '<h2>Active Channels</h2><div class="empty">No channels have been created yet.</div>'

    rows = []
    for channel in channels:
        name = str(channel["name"])
        encoded_name = quote(name, safe="")
        rows.append(
            f"""<tr>
  <td>{html.escape(name)}</td>
  <td>{channel["retained_bytes"]}</td>
  <td>{channel["subscriber_count"]}</td>
  <td>{"yes" if channel["publisher_active"] else "no"}</td>
  <td>{format_age(channel["seconds_since_publish"])}</td>
  <td>
    <div class="row-actions">
      <a class="button" href="/channel/{encoded_name}">View</a>
      <a class="button secondary" href="/channel/{encoded_name}/edit">Edit</a>
      <form method="post" action="/channel/{encoded_name}/delete">
        <button class="button danger" type="submit">Delete</button>
      </form>
    </div>
  </td>
</tr>"""
        )

    return f"""<h2>Active Channels</h2>
<table>
  <thead>
    <tr><th>Name</th><th>Retained Bytes</th><th>Subscribers</th><th>Publishing</th><th>Last Publish</th><th>Actions</th></tr>
  </thead>
  <tbody>{''.join(rows)}</tbody>
</table>"""


def render_channel_list(channels: list[dict[str, object]]) -> bytes:
    new_channel = """<div class="panel">
  <h2>Add Channel</h2>
  <form method="post" action="/channels">
    <div class="field">
      <label for="name">Channel name</label>
      <input id="name" name="name" required>
    </div>
    <div class="field">
      <label for="retained">Retained contents</label>
      <textarea id="retained" name="retained"></textarea>
    </div>
    <div class="actions"><button class="button" type="submit">Add channel</button></div>
  </form>
</div>"""
    live_refresh = """<script>
(() => {
  const target = document.getElementById("active-channels");
  if (!target) return;

  const escapeHtml = (value) => String(value)
    .replaceAll("&", "&amp;")
    .replaceAll("<", "&lt;")
    .replaceAll(">", "&gt;")
    .replaceAll('"', "&quot;")
    .replaceAll("'", "&#x27;");
  const age = (seconds) => seconds === null ? "never" : `${Number(seconds).toFixed(1)}s ago`;
  const row = (channel) => {
    const name = String(channel.name);
    const encoded = encodeURIComponent(name);
    return `<tr>
  <td>${escapeHtml(name)}</td>
  <td>${channel.retained_bytes}</td>
  <td>${channel.subscriber_count}</td>
  <td>${channel.publisher_active ? "yes" : "no"}</td>
  <td>${age(channel.seconds_since_publish)}</td>
  <td>
    <div class="row-actions">
      <a class="button" href="/channel/${encoded}">View</a>
      <a class="button secondary" href="/channel/${encoded}/edit">Edit</a>
      <form method="post" action="/channel/${encoded}/delete">
        <button class="button danger" type="submit">Delete</button>
      </form>
    </div>
  </td>
</tr>`;
  };
  const render = (channels) => {
    if (!channels.length) {
      return '<h2>Active Channels</h2><div class="empty">No channels have been created yet.</div>';
    }
    return `<h2>Active Channels</h2>
<table>
  <thead>
    <tr><th>Name</th><th>Retained Bytes</th><th>Subscribers</th><th>Publishing</th><th>Last Publish</th><th>Actions</th></tr>
  </thead>
  <tbody>${channels.map(row).join("")}</tbody>
</table>`;
  };
  const refresh = async () => {
    try {
      const response = await fetch("/channels.json", { cache: "no-store" });
      if (!response.ok) return;
      target.innerHTML = render(await response.json());
    } catch {
    }
  };
  setInterval(refresh, 2000);
})();
</script>"""
    return render_page(
        "Channels",
        f"""{new_channel}
<section id="active-channels">{render_channel_table(channels)}</section>
{live_refresh}""",
        auto_refresh=False,
    )


def render_channel_contents(channel: dict[str, object]) -> bytes:
    name = str(channel["name"])
    retained = bytes(channel["retained"])
    text = retained.decode("utf-8", errors="replace")
    return render_page(
        name,
        f"""<p>
  <a class="button secondary" href="/">Back to channels</a>
  <a class="button" href="/channel/{quote(name, safe="")}/edit">Edit channel</a>
</p>
<h2>{html.escape(name)}</h2>
<div class="meta">
  <span>{len(retained)} retained byte(s)</span>
  <span>{channel["subscriber_count"]} subscriber(s)</span>
  <span>publishing: {"yes" if channel["publisher_active"] else "no"}</span>
  <span>last publish: {format_age(channel["seconds_since_publish"])}</span>
</div>
<pre>{html.escape(text)}</pre>""",
    )


def render_not_found(path: str) -> bytes:
    return render_page(
        "Not Found",
        f"""<p><a class="button secondary" href="/">Back to channels</a></p>
<div class="empty">No inspector page exists for {html.escape(path)}.</div>""",
    )


async def write_http_response(
    writer: asyncio.StreamWriter,
    status: int,
    reason: str,
    body: bytes,
    *,
    content_type: str = "text/html; charset=utf-8",
) -> None:
    writer.write(
        (
            f"HTTP/1.1 {status} {reason}\r\n"
            f"Content-Type: {content_type}\r\n"
            f"Content-Length: {len(body)}\r\n"
            "Cache-Control: no-store, no-cache, must-revalidate, max-age=0\r\n"
            "Pragma: no-cache\r\n"
            "Expires: 0\r\n"
            "Connection: close\r\n"
            "\r\n"
        ).encode("ascii")
        + body
    )
    await writer.drain()


async def write_http_redirect(writer: asyncio.StreamWriter, location: str) -> None:
    writer.write(
        (
            "HTTP/1.1 303 See Other\r\n"
            f"Location: {location}\r\n"
            "Content-Length: 0\r\n"
            "Cache-Control: no-store, no-cache, must-revalidate, max-age=0\r\n"
            "Pragma: no-cache\r\n"
            "Expires: 0\r\n"
            "Connection: close\r\n"
            "\r\n"
        ).encode("ascii")
    )
    await writer.drain()


def parse_http_headers(request: bytes) -> dict[str, str]:
    headers: dict[str, str] = {}
    for raw_line in request.split(b"\r\n")[1:]:
        if not raw_line:
            continue

        name, separator, value = raw_line.decode("ascii", errors="replace").partition(":")
        if separator:
            headers[name.strip().lower()] = value.strip()

    return headers


async def read_form_data(
    reader: asyncio.StreamReader,
    headers: dict[str, str],
) -> dict[str, str]:
    content_type = headers.get("content-type", "")
    if "application/x-www-form-urlencoded" not in content_type:
        raise ValueError("form content type must be application/x-www-form-urlencoded")

    try:
        length = int(headers.get("content-length", "0"))
    except ValueError:
        raise ValueError("invalid content length")

    if length > HTTP_BODY_LIMIT:
        raise ValueError("form body is too large")

    body = await reader.readexactly(length) if length else b""
    parsed = parse_qs(body.decode("utf-8"), keep_blank_values=True)
    return {key: values[-1] if values else "" for key, values in parsed.items()}


async def close_stream_writer(writer: asyncio.StreamWriter) -> None:
    writer.close()


async def handle_inspector_client(
    server_obj: ChannelPageServer,
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
) -> None:
    try:
        request = await reader.readuntil(b"\r\n\r\n")
        if len(request) > HTTP_READ_LIMIT:
            await write_http_response(writer, 431, "Request Header Fields Too Large", b"request too large\n")
            return

        request_line = request.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
        headers = parse_http_headers(request)
        parts = request_line.split()
        if len(parts) < 2:
            await write_http_response(writer, 400, "Bad Request", b"bad request\n")
            return

        method, target = parts[0], parts[1]
        if method not in {"GET", "POST"}:
            await write_http_response(writer, 405, "Method Not Allowed", b"GET or POST only\n", content_type="text/plain; charset=utf-8")
            return

        path = urlsplit(target).path
        if method == "POST":
            try:
                form = await read_form_data(reader, headers)

                if path == "/channels":
                    await server_obj.create_channel(
                        form.get("name", "").strip(),
                        form.get("retained", "").encode("utf-8"),
                    )
                    await write_http_redirect(writer, "/")
                    return

                if path.startswith("/channel/") and path.endswith("/edit"):
                    old_name = unquote(path.removeprefix("/channel/").removesuffix("/edit"))
                    form_old_name = form.get("old_name", old_name)
                    if form_old_name != old_name:
                        raise ValueError("channel form target does not match request path")

                    new_name = form.get("name", "").strip()
                    await server_obj.update_channel(
                        old_name,
                        new_name,
                        form.get("retained", "").encode("utf-8"),
                    )
                    await write_http_redirect(writer, f"/channel/{quote(new_name, safe='')}")
                    return

                if path.startswith("/channel/") and path.endswith("/delete"):
                    name = unquote(path.removeprefix("/channel/").removesuffix("/delete"))
                    await server_obj.delete_channel(name)
                    await write_http_redirect(writer, "/")
                    return

                await write_http_response(writer, 404, "Not Found", render_not_found(path))
                return
            except ValueError as exc:
                await write_http_response(writer, 400, "Bad Request", render_error_page(str(exc)))
                return

        if path == "/":
            await write_http_response(writer, 200, "OK", render_channel_list(await server_obj.inspect_channels()))
            return

        if path == "/channels.json":
            body = json.dumps(await server_obj.inspect_channels()).encode("utf-8")
            await write_http_response(
                writer,
                200,
                "OK",
                body,
                content_type="application/json; charset=utf-8",
            )
            return

        if path.startswith("/channel/"):
            if path.endswith("/edit"):
                name = unquote(path.removeprefix("/channel/").removesuffix("/edit"))
                channel = await server_obj.inspect_channel(name)
                if channel is None:
                    await write_http_response(writer, 404, "Not Found", render_not_found(path))
                    return

                await write_http_response(
                    writer,
                    200,
                    "OK",
                    render_channel_form(
                        title="Edit Channel",
                        action=f"/channel/{quote(name, safe='')}/edit",
                        name=name,
                        retained=bytes(channel["retained"]),
                        old_name=name,
                    ),
                )
                return

            name = unquote(path.removeprefix("/channel/"))
            channel = await server_obj.inspect_channel(name)
            if channel is None:
                await write_http_response(writer, 404, "Not Found", render_not_found(path))
                return

            await write_http_response(writer, 200, "OK", render_channel_contents(channel))
            return

        await write_http_response(writer, 404, "Not Found", render_not_found(path))

    except asyncio.IncompleteReadError:
        pass
    except Exception:
        logging.exception("inspector client error")
    finally:
        await close_stream_writer(writer)


async def main() -> None:
    parser = argparse.ArgumentParser(
        description="TCP channel buffer with time-gap retained pages"
    )

    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=9000)
    parser.add_argument(
        "--http-host",
        default="0.0.0.0",
        help="HTTP inspector host. Default: 0.0.0.0",
    )
    parser.add_argument(
        "--http-port",
        type=int,
        default=DEFAULT_INSPECTOR_PORT,
        help=f"HTTP inspector port. Default: {DEFAULT_INSPECTOR_PORT}",
    )
    parser.add_argument(
        "--no-http-inspector",
        action="store_true",
        help="disable the read-only HTTP channel inspector",
    )
    parser.add_argument(
        "--gap",
        type=float,
        default=DEFAULT_GAP_SECONDS,
        help="server-owned silence gap in seconds that separates retained pages",
    )
    parser.add_argument(
        "--no-greeting",
        action="store_true",
        help="do not send OK greeting/status lines to clients after PUB or SUB",
    )
    parser.add_argument(
        "--log",
        default="INFO",
        choices=["DEBUG", "INFO", "WARNING", "ERROR"],
    )

    args = parser.parse_args()

    if args.gap <= 0:
        raise SystemExit("--gap must be > 0")

    logging.basicConfig(
        level=getattr(logging, args.log),
        format="%(asctime)s %(levelname)s %(message)s",
    )

    server_obj = ChannelPageServer(
        gap_seconds=args.gap,
        send_greeting=not args.no_greeting,
    )

    server = await asyncio.start_server(
        server_obj.handle_client,
        host=args.host,
        port=args.port,
    )

    inspector_server: asyncio.Server | None = None
    if not args.no_http_inspector:
        inspector_server = await asyncio.start_server(
            lambda reader, writer: handle_inspector_client(server_obj, reader, writer),
            host=args.http_host,
            port=args.http_port,
        )

    addrs = ", ".join(str(sock.getsockname()) for sock in server.sockets or [])
    logging.info(
        "serving on %s gap_seconds=%.3f greeting=%s",
        addrs,
        args.gap,
        not args.no_greeting,
    )
    if inspector_server is not None:
        inspector_addrs = ", ".join(
            str(sock.getsockname()) for sock in inspector_server.sockets or []
        )
        logging.info("HTTP inspector serving on %s", inspector_addrs)
        if args.http_host in ("0.0.0.0", "::"):
            logging.info(
                "HTTP inspector is reachable from external hosts at "
                "http://<this-machine-lan-ip>:%d/",
                args.http_port,
            )

    servers = [server]
    if inspector_server is not None:
        servers.append(inspector_server)

    try:
        await asyncio.gather(*(item.serve_forever() for item in servers))
    finally:
        for item in servers:
            item.close()
        await asyncio.gather(*(item.wait_closed() for item in servers))


if __name__ == "__main__":
    asyncio.run(main())
