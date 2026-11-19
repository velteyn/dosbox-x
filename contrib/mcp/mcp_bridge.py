#!/usr/bin/env python3
"""MCP stdio bridge for the DOSBox-X control server.

DOSBox-X serves MCP over TCP on loopback (start it with ``-mcp <port>``).
This bridge exposes that server over stdio, for MCP clients that only speak
stdio.

    python3 mcp_bridge.py [--port 8386] [--host 127.0.0.1]

No state is kept here: messages are forwarded line by line, in both
directions, and the connection is closed when stdin closes.
"""

import argparse
import json
import socket
import sys
import threading


def pump(sock: socket.socket, out) -> None:
    pending = b""
    while True:
        try:
            data = sock.recv(65536)
        except OSError:
            break
        if not data:
            break
        pending += data
        while b"\n" in pending:
            line, pending = pending.split(b"\n", 1)
            if line.strip():
                out.write(line.decode("utf-8", "replace") + "\n")
                out.flush()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8386)
    args = parser.parse_args()

    try:
        sock = socket.create_connection((args.host, args.port), timeout=10)
    except OSError as exc:
        sys.stderr.write(f"mcp_bridge: cannot reach {args.host}:{args.port}: {exc}\n")
        return 1
    sock.settimeout(None)

    thread = threading.Thread(target=pump, args=(sock, sys.stdout), daemon=True)
    thread.start()

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            json.loads(line)          # reject junk before it reaches the guest
        except json.JSONDecodeError:
            continue
        sock.sendall(line.encode("utf-8") + b"\n")

    try:
        sock.shutdown(socket.SHUT_WR)
    except OSError:
        pass
    thread.join(timeout=2)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
