import asyncio
import unittest

from channel_server import (
    Channel,
    ChannelPageServer,
    Subscriber,
    close_stream_writer,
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

    def test_channel_list_auto_refreshes(self) -> None:
        page = render_channel_list([])

        self.assertIn(b'<meta http-equiv="refresh" content="2">', page)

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
