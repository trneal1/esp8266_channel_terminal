import asyncio
import json
import unittest

from channel_server import (
    Channel,
    ChannelPageServer,
    Subscriber,
    close_stream_writer,
    handle_inspector_client,
    render_channel_list,
    write_http_response,
)


async def wait_for(predicate, timeout: float = 1.0) -> None:
    loop = asyncio.get_running_loop()
    deadline = loop.time() + timeout

    while loop.time() < deadline:
        if await predicate():
            return
        await asyncio.sleep(0.01)

    raise AssertionError("condition was not met before timeout")


async def http_request(port: int, request: bytes) -> bytes:
    reader, writer = await asyncio.open_connection("127.0.0.1", port)
    try:
        writer.write(request)
        await writer.drain()
        return await reader.read()
    finally:
        await close_stream_writer(writer)


class ChannelPageServerTests(unittest.IsolatedAsyncioTestCase):
    async def test_inspector_prunes_closing_subscriber(self) -> None:
        channel_server = ChannelPageServer(gap_seconds=2.0, send_greeting=False)

        class ClosingWriter:
            def is_closing(self) -> bool:
                return True

        channel = Channel(name="demo")
        channel.subscribers.add(Subscriber(writer=ClosingWriter()))
        channel_server.channels[channel.name] = channel

        channels = await channel_server.inspect_channels()

        self.assertEqual(0, channels[0]["subscriber_count"])

    async def test_inspector_retained_bytes_updates_after_publish(self) -> None:
        channel_server = ChannelPageServer(gap_seconds=2.0, send_greeting=False)
        server = await asyncio.start_server(channel_server.handle_client, "127.0.0.1", 0)
        port = server.sockets[0].getsockname()[1]

        try:
            reader, writer = await asyncio.open_connection("127.0.0.1", port)
            del reader
            writer.write(b"PUB demo\nhello")
            await writer.drain()

            async def has_retained_bytes() -> bool:
                channels = await channel_server.inspect_channels()
                return bool(channels) and channels[0]["retained_bytes"] == 5

            await wait_for(has_retained_bytes)
        finally:
            await close_stream_writer(writer)
            server.close()
            await server.wait_closed()

    async def test_subscriber_switches_channel_on_same_socket(self) -> None:
        channel_server = ChannelPageServer(gap_seconds=2.0, send_greeting=False)
        channel_server.channels["ch1"] = Channel(name="ch1", retained=bytearray(b"one"))
        channel_server.channels["ch2"] = Channel(name="ch2", retained=bytearray(b"two"))

        server = await asyncio.start_server(channel_server.handle_client, "127.0.0.1", 0)
        port = server.sockets[0].getsockname()[1]

        try:
            reader, writer = await asyncio.open_connection("127.0.0.1", port)
            writer.write(b"SUB ch1\n")
            await writer.drain()
            self.assertEqual(b"one", await reader.readexactly(3))

            writer.write(b"SWITCH ch2\n")
            await writer.drain()
            self.assertEqual(b"two", await reader.readexactly(3))

            channels = {
                item["name"]: item["subscriber_count"]
                for item in await channel_server.inspect_channels()
            }
            self.assertEqual(0, channels["ch1"])
            self.assertEqual(1, channels["ch2"])
        finally:
            await close_stream_writer(writer)
            server.close()
            await server.wait_closed()

    async def test_create_update_delete_channel_methods(self) -> None:
        channel_server = ChannelPageServer(gap_seconds=2.0, send_greeting=False)

        await channel_server.create_channel("demo", b"hello")
        channel = await channel_server.inspect_channel("demo")
        self.assertIsNotNone(channel)
        self.assertEqual(b"hello", channel["retained"])

        await channel_server.update_channel("demo", "renamed", b"updated")
        self.assertIsNone(await channel_server.inspect_channel("demo"))
        renamed = await channel_server.inspect_channel("renamed")
        self.assertIsNotNone(renamed)
        self.assertEqual(b"updated", renamed["retained"])

        await channel_server.delete_channel("renamed")
        self.assertEqual([], await channel_server.inspect_channels())

    async def test_inspector_post_can_create_edit_and_delete_channel(self) -> None:
        channel_server = ChannelPageServer(gap_seconds=2.0, send_greeting=False)
        server = await asyncio.start_server(
            lambda reader, writer: handle_inspector_client(channel_server, reader, writer),
            "127.0.0.1",
            0,
        )
        port = server.sockets[0].getsockname()[1]

        try:
            create_body = b"name=demo&retained=hello"
            response = await http_request(
                port,
                b"POST /channels HTTP/1.1\r\n"
                b"Host: test\r\n"
                b"Content-Type: application/x-www-form-urlencoded\r\n"
                b"Content-Length: " + str(len(create_body)).encode("ascii") + b"\r\n"
                b"\r\n" + create_body,
            )
            self.assertIn(b"303 See Other", response)
            self.assertIsNotNone(await channel_server.inspect_channel("demo"))

            edit_body = b"old_name=demo&name=renamed&retained=updated"
            response = await http_request(
                port,
                b"POST /channel/demo/edit HTTP/1.1\r\n"
                b"Host: test\r\n"
                b"Content-Type: application/x-www-form-urlencoded\r\n"
                b"Content-Length: " + str(len(edit_body)).encode("ascii") + b"\r\n"
                b"\r\n" + edit_body,
            )
            self.assertIn(b"Location: /channel/renamed", response)
            self.assertIsNone(await channel_server.inspect_channel("demo"))
            renamed = await channel_server.inspect_channel("renamed")
            self.assertIsNotNone(renamed)
            self.assertEqual(b"updated", renamed["retained"])

            response = await http_request(
                port,
                b"POST /channel/renamed/delete HTTP/1.1\r\n"
                b"Host: test\r\n"
                b"Content-Type: application/x-www-form-urlencoded\r\n"
                b"Content-Length: 0\r\n"
                b"\r\n",
            )
            self.assertIn(b"303 See Other", response)
            self.assertIsNone(await channel_server.inspect_channel("renamed"))
        finally:
            server.close()
            await server.wait_closed()

    def test_channel_list_does_not_auto_refresh_over_forms(self) -> None:
        page = render_channel_list([])

        self.assertNotIn(b'<meta http-equiv="refresh" content="2">', page)
        self.assertIn(b'fetch("/channels.json"', page)

    async def test_inspector_channels_json_returns_live_summaries(self) -> None:
        channel_server = ChannelPageServer(gap_seconds=2.0, send_greeting=False)
        await channel_server.create_channel("demo", b"hello")
        server = await asyncio.start_server(
            lambda reader, writer: handle_inspector_client(channel_server, reader, writer),
            "127.0.0.1",
            0,
        )
        port = server.sockets[0].getsockname()[1]

        try:
            response = await http_request(
                port,
                b"GET /channels.json HTTP/1.1\r\n"
                b"Host: test\r\n"
                b"\r\n",
            )
            headers, body = response.split(b"\r\n\r\n", 1)
            self.assertIn(b"Content-Type: application/json", headers)
            payload = json.loads(body.decode("utf-8"))
            self.assertEqual("demo", payload[0]["name"])
            self.assertEqual(5, payload[0]["retained_bytes"])
            self.assertEqual(0, payload[0]["subscriber_count"])
        finally:
            server.close()
            await server.wait_closed()

    async def test_http_responses_disable_browser_cache(self) -> None:
        class FakeWriter:
            def __init__(self) -> None:
                self.data = bytearray()

            def write(self, data: bytes) -> None:
                self.data.extend(data)

            async def drain(self) -> None:
                pass

        writer = FakeWriter()
        await write_http_response(writer, 200, "OK", b"body")
        response = bytes(writer.data)

        self.assertIn(b"Cache-Control: no-store", response)
        self.assertIn(b"Pragma: no-cache", response)
        self.assertIn(b"Expires: 0", response)


if __name__ == "__main__":
    unittest.main()
