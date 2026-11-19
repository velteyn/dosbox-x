# MCP control server

DOSBox-X can expose a [Model Context Protocol](https://modelcontextprotocol.io)
server that lets an agent start/observe/drive the emulated machine: take
screenshots, send keys, move the pointer, click, and wait for the screen to
settle.

It is built in, not a wrapper around the window manager, for one reason:
input delivered through the host window system is not equivalent to input
delivered by the emulator. In particular:

- DOSBox-X **swallows the first click** on its window to capture the mouse.
  A host-level click can therefore move the pointer and do nothing else.
- Pointer motion needs window focus; synthetic events sometimes arrive before
  focus handover.
- A screenshot of the host window contains window chrome, the host pointer,
  and whatever scaling the desktop compositor applies.

Inside the emulator none of that applies. The server calls the same functions
real input reaches (`Mouse_ButtonPressed`, `Mouse_ButtonReleased`,
`Mapper_InjectKey` → `KEYBOARD_AddKey`), and captures frames from the renderer
at native resolution.

## Starting it

```bash
dosbox-x -conf your.conf -mcp 8386
```

`-mcp` takes `port` or `host:port`; it binds to loopback unless a host is given.
The rest of the command line is unchanged.

## Connecting

Any MCP client that supports stdio can use the bridge:

```json
{
  "mcpServers": {
    "dosbox-x": {
      "command": "python3",
      "args": ["/path/to/contrib/mcp/mcp_bridge.py", "--port", "8386"]
    }
  }
}
```

Or speak JSON-RPC 2.0 over TCP directly, one message per line:

```bash
python3 contrib/mcp/mcp_smoketest.py --port 8386
```

## Tools

| Tool | Arguments | Purpose |
|---|---|---|
| `screenshot` | `path?`, `inline?` | Capture the guest screen (PNG, native size) |
| `key` | `keys` | Press and release a key or combination |
| `type` | `text` | Type text, one keystroke at a time |
| `mouse_move` | `x`, `y`, `width?`, `height?` | Position the guest pointer |
| `mouse_click` | `x?`, `y?`, `button?`, `hold_ms?`, `hold_frames?` | Move, press, hold, release |
| `mouse_down` / `mouse_up` | `button?` | Hold or release a button |
| `wait_stable` | `timeout_ms?`, `interval_ms?` | Block until the picture settles |
| `status` | — | Paused state, frame count, pointer position |

Coordinates are **guest pixels**: `x` in `0..width-1`, `y` in `0..height-1`,
with `640x400` as the default screen size.

`mouse_click` is a full click: press, hold for `hold_frames` rendered frames
(default 4) and at least `hold_ms`, then release. Guests that poll the driver
once per frame must observe the pressed state before they can see the release,
so the hold is counted in frames rather than estimated in wall-clock time.

## Verifying it

```bash
python3 contrib/mcp/mcp_smoketest.py --port 8386 --shot /tmp/shot.png
```

The smoke test initialises the session, lists tools, takes a screenshot, waits
for the screen to settle, moves the pointer and checks that the guest reports
the new position.

## Notes

- The server never touches emulator state from its own thread. Requests are
  queued and executed by `MCP_Poll()` on the emulation thread.
- Screenshots are written by the renderer into an exact path, and the caller
  waits on a condition variable — the image is never a partial file.
- `wait_stable` hashes every fourth row of each rendered frame; the hash is
  only computed while a client is waiting.
- The JSON parser is the one from the debugger agent (`agent_protocol.cpp`,
  now built unconditionally).
- `mouse_move` glides: it sends one small step per emulated frame rather than
  teleporting. Guests that integrate the relative counters clamp large jumps,
  so a single move does not arrive where a stream of small moves does.
- `status` reports INT 33h call counts by function. That is how you tell
  whether a guest reads absolute position (function 3) or relative motion
  (function 0x0B) — the two need different injection.
- **Limits.** The server delivers what the emulated hardware would deliver.
  It cannot make a guest act on input its own logic ignores; if `status` shows
  polls while a button is held and the guest still does nothing, the guest is
  not using that channel.
