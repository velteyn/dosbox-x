#!/usr/bin/env python3
"""Smoke test for the DOSBox-X MCP control server.

Talks JSON-RPC directly over TCP so no MCP client is needed:

    python3 mcp_smoketest.py --port 8386 --shot /tmp/opencode/native.png

Exits non-zero on the first failure, and prints each step so a partial run is
still informative.
"""

import argparse
import json
import socket
import sys


class Client:
    def __init__(self, host: str, port: int):
        self.sock = socket.create_connection((host, port), timeout=10)
        self.buffer = b""
        self.next_id = 1

    def call(self, method: str, params=None):
        request = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            request["params"] = params
        self.next_id += 1
        self.sock.sendall(json.dumps(request).encode() + b"\n")
        while True:
            while b"\n" in self.buffer:
                line, self.buffer = self.buffer.split(b"\n", 1)
                if not line.strip():
                    continue
                message = json.loads(line)
                if message.get("id") == request["id"]:
                    if "error" in message:
                        raise RuntimeError(message["error"])
                    return message["result"]
            chunk = self.sock.recv(65536)
            if not chunk:
                raise RuntimeError("connection closed")
            self.buffer += chunk

    def tool(self, name: str, **arguments):
        result = self.call("tools/call", {"name": name, "arguments": arguments})
        payload = json.loads(result["content"][0]["text"])
        return payload, result.get("isError", False)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8386)
    parser.add_argument("--shot", default="")
    args = parser.parse_args()

    client = Client(args.host, args.port)

    init = client.call("initialize", {
        "protocolVersion": "2025-03-26",
        "capabilities": {},
        "clientInfo": {"name": "smoketest", "version": "1"},
    })
    print("initialize           ", init["serverInfo"]["name"],
          init["serverInfo"]["version"])

    tools = client.call("tools/list")["tools"]
    print("tools/list           ", ", ".join(t["name"] for t in tools))

    status, error = client.tool("status")
    if error:
        print("status failed:", status)
        return 1
    print("status               ", json.dumps(status))

    path = args.shot or "/tmp/dosbox-x-mcp/smoketest.png"
    shot, error = client.tool("screenshot", path=path)
    if error:
        print("screenshot failed:", shot)
        return 1
    print("screenshot           ", f"{shot['width']}x{shot['height']}",
          f"{shot['bytes']} bytes -> {shot['path']}")

    stable, error = client.tool("wait_stable", timeout_ms=5000, interval_ms=100)
    if error:
        print("wait_stable failed:", stable)
        return 1
    print("wait_stable          ", json.dumps(stable))

    moved, error = client.tool("mouse_move", x=320, y=200)
    if error:
        print("mouse_move failed:", moved)
        return 1
    mouse, error = client.tool("status")
    if error:
        print("status failed:", mouse)
        return 1
    mouse = mouse["mouse"]
    print("mouse_move           ", json.dumps(mouse))
    # The guest reports its own coordinate space (often 640x200), so compare
    # normalised positions rather than raw pixels.
    expected_x = 320.0 / 639.0 * mouse["max_x"]
    expected_y = 200.0 / 399.0 * mouse["max_y"]
    if abs(mouse["x"] - expected_x) > 8 or abs(mouse["y"] - expected_y) > 8:
        print("FAIL: pointer did not land near the requested position")
        return 1

    keyed, error = client.tool("key", keys="shift+F10")
    if error:
        print("key failed:", keyed)
        return 1
    print("key                  ", json.dumps(keyed))

    print("smoketest: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
