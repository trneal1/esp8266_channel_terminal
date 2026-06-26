#!/usr/bin/env python3
"""
tcp_channel_client.py

Client for tcp_channel_pages_server.py.

Modes:

  Publisher:
    python3 tcp_channel_client.py pub demo --host 127.0.0.1 --port 9000

  Subscriber:
    python3 tcp_channel_client.py sub demo --host 127.0.0.1 --port 9000

Publisher mode:
  - Reads from keyboard interactively.
  - Each line you type is sent to the channel.
  - Ctrl-D / Ctrl-Z exits.

Subscriber mode:
  - Prints retained channel content immediately.
  - Then prints live updates as they arrive.

Server protocol:

  PUB <channel>\n
  SUB <channel>\n

The client does not set the gap. The server owns the gap via its --gap option.
"""

import argparse
import socket
import sys


RECV_SIZE = 4096


def make_command(mode: str, channel: str) -> bytes:
    command = "PUB" if mode == "pub" else "SUB"
    return f"{command} {channel}\n".encode("utf-8")


def run_publisher(host: str, port: int, channel: str, raw: bool) -> None:
    with socket.create_connection((host, port)) as sock:
        sock.sendall(make_command("pub", channel))

        if not raw:
            print(f"Publishing to channel '{channel}' on {host}:{port}")
            print("Type text and press Enter to publish. Ctrl-D exits.")
            print()

            # Best effort: display server greeting/error if the server sends one.
            # If server was started with --no-greeting, this times out harmlessly.
            try_read_initial_server_message(sock)

        try:
            while True:
                line = input("" if raw else "> ")
                sock.sendall(line.encode("utf-8") + b"\n")

        except EOFError:
            if not raw:
                print()
                print("publisher exiting")

        except KeyboardInterrupt:
            if not raw:
                print()
                print("publisher interrupted")


def run_subscriber(host: str, port: int, channel: str, raw: bool) -> None:
    with socket.create_connection((host, port)) as sock:
        sock.sendall(make_command("sub", channel))

        if not raw:
            print(f"Subscribed to channel '{channel}' on {host}:{port}")
            print("Waiting for retained content and live updates. Ctrl-C exits.")
            print()

        try:
            while True:
                data = sock.recv(RECV_SIZE)

                if not data:
                    if not raw:
                        print()
                        print("server closed connection")
                    break

                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()

        except KeyboardInterrupt:
            if not raw:
                print()
                print("subscriber interrupted")


def try_read_initial_server_message(sock: socket.socket) -> None:
    """
    Try to display an initial server greeting or error.

    This is intentionally best-effort because the server may be running with
    --no-greeting, in which case there may be nothing to read.
    """
    old_timeout = sock.gettimeout()

    try:
        sock.settimeout(0.2)

        try:
            data = sock.recv(RECV_SIZE)
        except socket.timeout:
            return

        if data:
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()

    finally:
        sock.settimeout(old_timeout)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Publisher/subscriber client for TCP channel page server"
    )

    parser.add_argument(
        "mode",
        choices=["pub", "sub"],
        help="connect as publisher or subscriber",
    )

    parser.add_argument(
        "channel",
        help="channel name",
    )

    parser.add_argument(
        "--host",
        default="127.0.0.1",
        help="server hostname or IP address",
    )

    parser.add_argument(
        "--port",
        type=int,
        default=9000,
        help="server TCP port",
    )

    parser.add_argument(
        "--raw",
        action="store_true",
        help="suppress local client prompts/status text",
    )

    args = parser.parse_args()

    if args.mode == "pub":
        run_publisher(args.host, args.port, args.channel, args.raw)
    else:
        run_subscriber(args.host, args.port, args.channel, args.raw)


if __name__ == "__main__":
    main()
