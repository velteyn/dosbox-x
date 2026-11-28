/*
 * In-process MCP (Model Context Protocol) control server for DOSBox-X.
 *
 * The point of doing this inside the emulator, rather than through the host
 * window system:
 *
 *   - Mouse buttons are delivered with Mouse_ButtonPressed/Released, the same
 *     functions a real click reaches. Nothing is swallowed by mouse-capture
 *     logic, and press/hold/release are separate states the guest can poll.
 *   - Keys go through the mapper's key events, which end in KEYBOARD_AddKey.
 *   - Screenshots come from the renderer's own buffer at native resolution,
 *     with no window chrome and no host pointer.
 *
 * Transport is newline-delimited JSON-RPC 2.0 over TCP on loopback. Requests
 * are handled on a server thread; anything that touches emulator state is
 * queued and executed by MCP_Poll() on the emulation thread.
 */

#include "dosbox.h"
#include "logging.h"
#include "control.h"
#include "cpu.h"
#include "mem.h"
#include "mapper.h"
#include "mouse.h"
#include "hardware.h"
#include "mcp_server.h"
#include "agent/agent_protocol.h"

#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <direct.h>
typedef SOCKET mcp_socket_t;
#define MCP_INVALID_SOCKET INVALID_SOCKET
#define mcp_close_socket closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
typedef int mcp_socket_t;
#define MCP_INVALID_SOCKET (-1)
#define mcp_close_socket ::close
#endif

extern void GFX_ForceRedrawScreen(void);
extern void GFX_CaptureMouse(void);
extern bool DOSBox_Paused(void);

using dosbox_agent::JsonValue;

/* ------------------------------------------------------------------------ */
/* emulation-thread command queue                                            */
/* ------------------------------------------------------------------------ */

namespace {

struct PendingCommand {
    std::function<void()> run;
    std::atomic<bool> done;
    PendingCommand() : done(false) {}
};

std::mutex g_queue_mutex;
std::condition_variable g_queue_cv;
std::deque<std::shared_ptr<PendingCommand> > g_queue;

/* Outcome of asking the emulation thread to do something.
 *
 * `cancelled` matters: a request that times out must not stay queued, because
 * MCP_Poll() would happily run it seconds later - that is how a stale key press
 * ends up landing in the middle of campaign generation. */
enum class QueueResult { ok, cancelled, timeout };

QueueResult RunOnEmulationThreadEx(const std::function<void()> &fn,
                                   int timeout_ms)
{
    std::shared_ptr<PendingCommand> command(new PendingCommand());
    command->run = fn;
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        g_queue.push_back(command);
    }
    std::unique_lock<std::mutex> lock(g_queue_mutex);
    if (g_queue_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&command]() { return command->done.load(); }))
        return QueueResult::ok;

    /* Not started yet? Withdraw it so it never runs. MCP_Poll() swaps the
     * queue out under this same mutex, so either we erase it here or it is
     * already on its way to the emulation thread. */
    for (std::deque<std::shared_ptr<PendingCommand> >::iterator it =
             g_queue.begin();
         it != g_queue.end(); ++it) {
        if (*it == command) {
            g_queue.erase(it);
            return QueueResult::cancelled;
        }
    }
    /* Already handed over: wait longer rather than abandon a half-done move. */
    if (g_queue_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms * 4),
                            [&command]() { return command->done.load(); }))
        return QueueResult::ok;
    return QueueResult::timeout;
}

bool RunOnEmulationThread(const std::function<void()> &fn, int timeout_ms)
{
    return RunOnEmulationThreadEx(fn, timeout_ms) == QueueResult::ok;
}

/* ------------------------------------------------------------------------ */
/* frame tracking                                                            */
/* ------------------------------------------------------------------------ */

std::atomic<unsigned long long> g_frame_counter(0);
std::atomic<unsigned long long> g_frame_hash(0);
std::atomic<bool> g_hash_watch(false);
std::atomic<unsigned int> g_frame_width(0);
std::atomic<unsigned int> g_frame_height(0);

unsigned long long HashFrame(unsigned int width, unsigned int height,
                             unsigned int pitch, const unsigned char *data)
{
    /* FNV-1a over every fourth row. Enough to notice a menu highlight or a
     * blinking cursor, cheap enough to run per frame while a client waits. */
    unsigned long long hash = 1469598103934665603ULL;
    const unsigned int limit = pitch > 8192 ? 8192 : pitch;
    for (unsigned int y = 0; y < height; y += 4) {
        const unsigned char *row = data + (size_t)y * pitch;
        for (unsigned int x = 0; x < limit; ++x) {
            hash ^= row[x];
            hash *= 1099511628211ULL;
        }
    }
    hash ^= width;
    hash *= 1099511628211ULL;
    hash ^= height;
    return hash;
}

/* ------------------------------------------------------------------------ */
/* instruction trace                                                         */
/* ------------------------------------------------------------------------ */

namespace {

const unsigned TRACE_CAPACITY = 32768;

struct TraceEntry {
    unsigned short cs;
    unsigned int eip;
    unsigned int eax, ebx, ecx, edx, esi, edi, ebp, esp;
    unsigned char op[6];
};

TraceEntry g_trace[TRACE_CAPACITY];
std::atomic<unsigned> g_trace_pos(0);   /* entries written this capture */
std::atomic<unsigned> g_trace_budget(0);/* instructions left to record */
std::atomic<unsigned> g_trace_total(0);
std::atomic<bool> g_trace_on_poll(false);
std::atomic<int> g_trace_poll_count(0);

void TraceReset(unsigned budget)
{
    g_trace_pos.store(0);
    g_trace_total.store(0);
    g_trace_budget.store(budget);
}

void TraceAppend(unsigned short cs, unsigned int eip,
                 unsigned int eax, unsigned int ebx, unsigned int ecx,
                 unsigned int edx, unsigned int esi, unsigned int edi,
                 unsigned int ebp, unsigned int esp)
{
    const unsigned pos = g_trace_pos.load(std::memory_order_relaxed);
    if (pos >= TRACE_CAPACITY) return;
    TraceEntry &entry = g_trace[pos];
    entry.cs = cs;
    entry.eip = eip;
    entry.eax = eax; entry.ebx = ebx; entry.ecx = ecx; entry.edx = edx;
    entry.esi = esi; entry.edi = edi; entry.ebp = ebp; entry.esp = esp;
    g_trace_pos.store(pos + 1, std::memory_order_relaxed);
    g_trace_total.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

/* Called from the emulation loop before each instruction. The normal core
 * executes one instruction per call, so this is a true instruction trace. */
void TraceInstructionInternal(void)
{
    if (g_trace_budget.load(std::memory_order_relaxed) == 0) return;
    TraceAppend(SegValue(cs), reg_eip, reg_eax, reg_ebx, reg_ecx, reg_edx,
                reg_esi, reg_edi, reg_ebp, reg_esp);
    const unsigned pos = g_trace_pos.load(std::memory_order_relaxed);
    if (pos > 0 && pos <= TRACE_CAPACITY) {
        TraceEntry &entry = g_trace[pos - 1];
        const PhysPt base = (PhysPt)(SegPhys(cs) + (uint64_t)reg_eip);
        for (int i = 0; i < 6; ++i) {
            try { entry.op[i] = mem_readb((PhysPt)(base + (unsigned)i)); }
            catch (...) { entry.op[i] = 0; }
        }
    }
    g_trace_budget.fetch_sub(1, std::memory_order_relaxed);
}

/* Called from the INT 33h handler. A marker entry records what the handler is
 * about to return, so the trace shows the value the guest will read. */
void NoteButtonInternal(int buttons)
{
    if (g_trace_budget.load(std::memory_order_relaxed) == 0) return;
    TraceAppend(0xF00E, (unsigned)buttons, 0, (unsigned)buttons, 0, 0, 0, 0, 0, 0);
}

void NoteInt33Internal(int fn, int bx, int cx, int dx)
{
    if (fn == 3 && g_trace_on_poll.exchange(false)) {
        const int count = g_trace_poll_count.load();
        TraceReset(count > 0 ? (unsigned)count : 512u);
        TraceAppend(0xF00D, 3, 3, (unsigned)(bx & 0xFFFF),
                    (unsigned)(cx & 0xFFFF), (unsigned)(dx & 0xFFFF), 0, 0, 0, 0);
    }
}

/* ------------------------------------------------------------------------ */
/* key and mouse injection                                                   */
/* ------------------------------------------------------------------------ */

std::string Lowercase(const std::string &value)
{
    std::string out(value);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = (char)tolower((unsigned char)out[i]);
    return out;
}

std::string Trim(const std::string &value)
{
    size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::string();
    size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

/* Accept the names a person or an MCP client is likely to use and translate
 * them to the mapper's key_<name> events. */
bool KeyAliasKnown(const std::string &name)
{
    static const char *aliases[] = {
        "return", "enter", "escape", "esc", "backspace", "bksp", "space",
        "spacebar", "tab", "up", "down", "left", "right", "home", "end",
        "insert", "ins", "delete", "del", "pageup", "pgup", "pagedown",
        "pgdn", "minus", "plus", "equals", "comma", "period", "dot", "slash",
        "semicolon", "quote", "backslash", "lbracket", "rbracket", "grave"};
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i)
        if (name == aliases[i]) return true;
    /* Single letters, digits and the ctrl/shift/alt modifiers are accepted by
     * MAPPER_InjectKey directly. */
    if (name.size() == 1) {
        const char c = name[0];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' ||
            c == '-' || c == '=' || c == ',' || c == '.' || c == '/')
            return true;
    }
    return name == "ctrl" || name == "control" || name == "shift" ||
           name == "alt";
}

const char *KeyAlias(const std::string &name)
{
    static const struct { const char *alias; const char *event; } table[] = {
        {"return", "enter"}, {"enter", "enter"}, {"escape", "esc"},
        {"esc", "esc"}, {"backspace", "bspace"}, {"bksp", "bspace"},
        {"space", "space"}, {"spacebar", "space"}, {"tab", "tab"},
        {"ctrl", "lctrl"}, {"control", "lctrl"}, {"shift", "lshift"},
        {"alt", "lalt"}, {"del", "delete"}, {"ins", "insert"},
        {"pgup", "pageup"}, {"pgdn", "pagedown"}, {"pageup", "pageup"},
        {"pagedown", "pagedown"}, {"up", "up"}, {"down", "down"},
        {"left", "left"}, {"right", "right"}, {"home", "home"},
        {"end", "end"}, {"insert", "insert"}, {"delete", "delete"},
        {"minus", "minus"}, {"plus", "equals"}, {"equals", "equals"},
        {"comma", "comma"}, {"period", "period"}, {"dot", "period"},
        {"slash", "slash"}, {"semicolon", "semicolon"}, {"quote", "quote"},
        {"backslash", "backslash"}, {"lbracket", "lbracket"},
        {"rbracket", "rbracket"}, {"grave", "grave"},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (name == table[i].alias) return table[i].event;

    static std::string scratch;
    scratch = name;
    return scratch.c_str();
}

bool InjectKeyEvent(const std::string &name, bool pressed)
{
    bool ok = false;
    const std::string event = name;
    RunOnEmulationThread([&ok, &event, pressed]() {
        ok = MAPPER_InjectKey(event.c_str(), pressed);
    }, 10000);
    return ok;
}

/* Press, hold long enough for the guest to scan the key, release, then stay
 * idle so the guest sees a quiescent keyboard. A press without a matching
 * release leaves the key logically down and the menu ignores everything after
 * it, which is exactly the failure we were chasing. */
bool InjectKeyPress(const std::string &name, int hold_ms)
{
    if (!InjectKeyEvent(name, true)) return false;
    if (hold_ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
    bool released = false;
    for (int attempt = 0; attempt < 3 && !released; ++attempt) {
        released = InjectKeyEvent(name, false);
        if (!released)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (!released) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    return true;
}

/* One character of text, with shift applied where a US layout needs it. */
bool InjectChar(char ch)
{
    std::string key;
    bool shift = false;

    if (ch >= 'a' && ch <= 'z') key.assign(1, ch);
    else if (ch >= 'A' && ch <= 'Z') { key.assign(1, (char)tolower(ch)); shift = true; }
    else if (ch >= '0' && ch <= '9') key.assign(1, ch);
    else switch (ch) {
        case ' ': key = "space"; break;
        case '\n': key = "enter"; break;
        case '\t': key = "tab"; break;
        case '-': key = "minus"; break;
        case '=': key = "equals"; break;
        case '[': key = "lbracket"; break;
        case ']': key = "rbracket"; break;
        case '\\': key = "backslash"; break;
        case ';': key = "semicolon"; break;
        case '\'': key = "quote"; break;
        case ',': key = "comma"; break;
        case '.': key = "period"; break;
        case '/': key = "slash"; break;
        case '`': key = "grave"; break;
        case '!': key = "1"; shift = true; break;
        case '@': key = "2"; shift = true; break;
        case '#': key = "3"; shift = true; break;
        case '$': key = "4"; shift = true; break;
        case '%': key = "5"; shift = true; break;
        case '^': key = "6"; shift = true; break;
        case '&': key = "7"; shift = true; break;
        case '*': key = "8"; shift = true; break;
        case '(': key = "9"; shift = true; break;
        case ')': key = "0"; shift = true; break;
        case '_': key = "minus"; shift = true; break;
        case '+': key = "equals"; shift = true; break;
        case '{': key = "lbracket"; shift = true; break;
        case '}': key = "rbracket"; shift = true; break;
        case '|': key = "backslash"; shift = true; break;
        case ':': key = "semicolon"; shift = true; break;
        case '"': key = "quote"; shift = true; break;
        case '<': key = "comma"; shift = true; break;
        case '>': key = "period"; shift = true; break;
        case '?': key = "slash"; shift = true; break;
        case '~': key = "grave"; shift = true; break;
        default: return false;
    }

    if (shift) InjectKeyEvent("lshift", true);
    bool ok = InjectKeyPress(key, 12);
    if (shift) InjectKeyEvent("lshift", false);
    return ok;
}

int ButtonIndex(const std::string &name)
{
    if (name.empty() || name == "left" || name == "l") return 0;
    if (name == "right" || name == "r") return 1;
    if (name == "middle" || name == "m" || name == "center") return 2;
    return -1;
}

bool InjectMouseButton(int button, bool pressed)
{
    bool ok = false;
    RunOnEmulationThread([&ok, button, pressed]() {
        if (!Mouse_IsLocked()) GFX_CaptureMouse();
        if (pressed) Mouse_ButtonPressed((uint8_t)button);
        else Mouse_ButtonReleased((uint8_t)button);
        ok = true;
    }, 2000);
    return ok;
}

bool InjectMouseMove(int x, int y, int width, int height)
{
    bool ok = false;
    RunOnEmulationThread([&ok, x, y, width, height]() {
        /* Relative motion counters (INT 33h 0x0B) are only populated while the
         * mouse is captured, which is also what a real user does by clicking
         * into the window. Capture here so guests that track motion rather
         * than polling the absolute position see the movement. */
        if (!Mouse_IsLocked()) GFX_CaptureMouse();
        Mouse_InjectPosition(x, y, width, height);
        ok = true;
    }, 2000);
    return ok;
}

/* A real mouse emits a stream of small deltas, sampled once per frame. A
 * single jump is not the same input: guests that integrate the counters and
 * clamp per-frame movement will undershoot or ignore it. So walk to the
 * target, one small step per emulated frame. */
bool GlideTo(int x, int y, int width, int height, int requested_steps)
{
    if (width < 2) width = 2;
    if (height < 2) height = 2;

    int start_x = 0, start_y = 0, buttons = 0, max_x = 0, max_y = 0;
    RunOnEmulationThread([&]() {
        Mouse_GetInjectedState(&start_x, &start_y, &buttons, &max_x, &max_y);
    }, 2000);

    if (max_x <= 0) max_x = width - 1;
    if (max_y <= 0) max_y = height - 1;

    const double sx = (double)start_x / (double)max_x * (width - 1);
    const double sy = (double)start_y / (double)max_y * (height - 1);
    const double dx = (double)x - sx;
    const double dy = (double)y - sy;
    const double distance = sqrt(dx * dx + dy * dy);

    int steps = requested_steps;
    if (steps <= 0) {
        steps = (int)(distance / 4.0);
        if (steps < 2) steps = 2;
        if (steps > 160) steps = 160;
    }
    if (steps < 1) steps = 1;

    bool ok = true;
    for (int i = 1; i <= steps; ++i) {
        const double t = (double)i / (double)steps;
        const int step_x = (int)(sx + dx * t + 0.5);
        const int step_y = (int)(sy + dy * t + 0.5);
        ok = InjectMouseMove(step_x, step_y, width, height) && ok;
    }
    return ok;
}

/* Wait until the guest has rendered this many frames, so a press spans real
 * input polls rather than a wall-clock estimate that may fall between them. */
void WaitFrames(int frames, int timeout_ms)
{
    if (frames <= 0) return;
    const unsigned long long start = g_frame_counter.load();
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (g_frame_counter.load() - start < (unsigned long long)frames) {
        if (std::chrono::steady_clock::now() >= deadline) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

/* ------------------------------------------------------------------------ */
/* screenshot                                                                */
/* ------------------------------------------------------------------------ */

std::atomic<unsigned int> g_shot_sequence(0);

std::string DefaultShotPath()
{
    const char *dir =
#ifdef WIN32
        "C:\\DOSBox-X-MCP";
#else
        "/tmp/dosbox-x-mcp";
#endif
#ifdef WIN32
    _mkdir(dir);
#else
    mkdir(dir, 0755);
#endif
    char name[512];
    snprintf(name, sizeof(name), "%s%cshot-%lu-%u.png", dir,
#ifdef WIN32
             '\\',
#else
             '/',
#endif
             (unsigned long)
#ifdef WIN32
             GetCurrentProcessId()
#else
             getpid()
#endif
             , (unsigned int)++g_shot_sequence);
    return std::string(name);
}

bool CaptureScreenshot(const std::string &path, int timeout_ms,
                       unsigned int *width, unsigned int *height,
                       long *bytes)
{
    bool armed = false;
    RunOnEmulationThread([&armed, &path]() {
        armed = CAPTURE_RequestScreenShot(path.c_str());
        if (armed) GFX_ForceRedrawScreen();
    }, 10000);
    if (!armed) return false;
    if (!CAPTURE_WaitScreenShot(timeout_ms)) return false;

    *width = g_frame_width.load();
    *height = g_frame_height.load();

    FILE *fp = fopen(path.c_str(), "rb");
    if (fp == NULL) return false;
    unsigned char header[24];
    const size_t got = fread(header, 1, sizeof(header), fp);
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long size = ftell(fp);
    fclose(fp);
    if (size <= 0 || got < 24) return false;

    /* IHDR follows the 8-byte signature and the 4-byte chunk length. */
    static const unsigned char signature[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (memcmp(header, signature, 8) != 0) return false;
    *width  = ((unsigned int)header[16] << 24) | ((unsigned int)header[17] << 16) |
              ((unsigned int)header[18] << 8)  |  (unsigned int)header[19];
    *height = ((unsigned int)header[20] << 24) | ((unsigned int)header[21] << 16) |
              ((unsigned int)header[22] << 8)  |  (unsigned int)header[23];
    *bytes = size;
    g_frame_width.store(*width);
    g_frame_height.store(*height);
    return true;
}

/* ------------------------------------------------------------------------ */
/* JSON helpers                                                              */
/* ------------------------------------------------------------------------ */

JsonValue Obj() { return JsonValue::Object(); }
JsonValue Arr() { return JsonValue::Array(); }
JsonValue Str(const std::string &value) { return JsonValue::String(value); }
JsonValue Num(long long value) { return JsonValue::Number(std::to_string(value)); }
JsonValue Boolean(bool value) { return JsonValue::Bool(value); }

std::string StringArg(const JsonValue &args, const char *name,
                      const std::string &fallback = std::string())
{
    const JsonValue *value = args.Find(name);
    if (value == NULL || value->type != dosbox_agent::JsonType::String)
        return fallback;
    return value->text;
}

long long NumberArg(const JsonValue &args, const char *name, long long fallback)
{
    const JsonValue *value = args.Find(name);
    if (value == NULL || value->type != dosbox_agent::JsonType::Number)
        return fallback;
    return atoll(value->text.c_str());
}

bool BoolArg(const JsonValue &args, const char *name, bool fallback)
{
    const JsonValue *value = args.Find(name);
    if (value == NULL || value->type != dosbox_agent::JsonType::Bool)
        return fallback;
    return value->boolean;
}

const char *Base64Chars =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64(const std::vector<unsigned char> &data)
{
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < data.size()) {
        unsigned int v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out.push_back(Base64Chars[(v >> 18) & 63]);
        out.push_back(Base64Chars[(v >> 12) & 63]);
        out.push_back(Base64Chars[(v >> 6) & 63]);
        out.push_back(Base64Chars[v & 63]);
        i += 3;
    }
    if (i + 1 == data.size()) {
        unsigned int v = data[i] << 16;
        out.push_back(Base64Chars[(v >> 18) & 63]);
        out.push_back(Base64Chars[(v >> 12) & 63]);
        out += "==";
    } else if (i + 2 == data.size()) {
        unsigned int v = (data[i] << 16) | (data[i + 1] << 8);
        out.push_back(Base64Chars[(v >> 18) & 63]);
        out.push_back(Base64Chars[(v >> 12) & 63]);
        out.push_back(Base64Chars[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

/* ------------------------------------------------------------------------ */
/* tools                                                                     */
/* ------------------------------------------------------------------------ */

struct ToolOutcome {
    bool error;
    JsonValue payload;
    ToolOutcome() : error(false), payload(Obj()) {}
};

JsonValue SchemaProperty(const char *type, const char *description)
{
    JsonValue prop = Obj();
    prop.object["type"] = Str(type);
    if (description != NULL)
        prop.object["description"] = Str(description);
    return prop;
}

JsonValue ToolDefinition(const char *name, const char *description,
                         const JsonValue &properties, const JsonValue &required)
{
    JsonValue tool = Obj();
    tool.object["name"] = Str(name);
    tool.object["description"] = Str(description);
    JsonValue schema = Obj();
    schema.object["type"] = Str("object");
    schema.object["properties"] = properties;
    schema.object["required"] = required;
    tool.object["inputSchema"] = schema;
    return tool;
}

JsonValue ToolList()
{
    JsonValue tools = Arr();

    {
        JsonValue props = Obj();
        props.object["path"] = SchemaProperty("string",
            "Destination PNG path. Defaults to /tmp/dosbox-x-mcp/shot-*.png");
        props.object["inline"] = SchemaProperty("boolean",
            "Also return the PNG as base64 (default false)");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("screenshot",
            "Capture the guest screen at native resolution, exactly as the "
            "emulator renders it.", props, required));
    }
    {
        JsonValue props = Obj();
        props.object["keys"] = SchemaProperty("string",
            "Key or combination, e.g. \"Return\", \"ctrl+F10\", \"shift+F7\"");
        JsonValue required = Arr();
        required.array.push_back(Str("keys"));
        tools.array.push_back(ToolDefinition("key",
            "Press and release a key or key combination inside the guest.",
            props, required));
    }
    {
        JsonValue props = Obj();
        props.object["text"] = SchemaProperty("string", "Text to type");
        JsonValue required = Arr();
        required.array.push_back(Str("text"));
        tools.array.push_back(ToolDefinition("type",
            "Type text into the guest, one keystroke at a time.", props, required));
    }
    {
        JsonValue props = Obj();
        props.object["x"] = SchemaProperty("integer", "Guest X coordinate");
        props.object["y"] = SchemaProperty("integer", "Guest Y coordinate");
        props.object["width"] = SchemaProperty("integer",
            "Guest screen width in pixels (default 640)");
        props.object["height"] = SchemaProperty("integer",
            "Guest screen height in pixels (default 400)");
        props.object["steps"] = SchemaProperty("integer",
            "Intermediate moves, one per emulated frame (default: distance/4)");
        JsonValue required = Arr();
        required.array.push_back(Str("x"));
        required.array.push_back(Str("y"));
        tools.array.push_back(ToolDefinition("mouse_move",
            "Move the guest pointer to a pixel coordinate by gliding there in "
            "small per-frame steps, the way a real mouse reports motion.",
            props, required));
    }
    {
        JsonValue props = Obj();
        props.object["x"] = SchemaProperty("integer", "Guest X coordinate (optional)");
        props.object["y"] = SchemaProperty("integer", "Guest Y coordinate (optional)");
        props.object["width"] = SchemaProperty("integer", "Guest screen width (default 640)");
        props.object["height"] = SchemaProperty("integer", "Guest screen height (default 400)");
        props.object["button"] = SchemaProperty("string", "left, right or middle");
        props.object["hold_ms"] = SchemaProperty("integer",
            "How long the button stays down (default 80)");
        props.object["hold_frames"] = SchemaProperty("integer",
            "Rendered frames the button stays down (default 4)");
        props.object["steps"] = SchemaProperty("integer",
            "Intermediate moves for the pointer, one per emulated frame");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("mouse_click",
            "Move (optionally) and click. Press and release are delivered as "
            "separate states, which is what release-triggered widgets need.",
            props, required));
    }
    {
        JsonValue props = Obj();
        props.object["button"] = SchemaProperty("string", "left, right or middle");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("mouse_down",
            "Press and hold a mouse button.", props, required));
        tools.array.push_back(ToolDefinition("mouse_up",
            "Release a mouse button.", props, required));
    }
    {
        JsonValue props = Obj();
        props.object["timeout_ms"] = SchemaProperty("integer", "Default 5000");
        props.object["interval_ms"] = SchemaProperty("integer", "Default 150");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("wait_stable",
            "Block until the guest screen stops changing.", props, required));
    }
    {
        JsonValue props = Obj();
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("status",
            "Report emulator, screen and mouse state.", props, required));
    }
    {
        JsonValue props = Obj();
        props.object["instructions"] = SchemaProperty("integer",
            "Instructions to record (default 512)");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("trace_start",
            "Start recording guest instructions now (use core=normal).",
            props, required));
    }
    {
        JsonValue props = Obj();
        props.object["instructions"] = SchemaProperty("integer",
            "Instructions to record after the poll (default 512)");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("trace_on_poll",
            "Record instructions immediately after the next INT 33h function 3, "
            "with a marker holding the registers the handler returned.",
            props, required));
    }
    {
        JsonValue props = Obj();
        props.object["count"] = SchemaProperty("integer",
            "Maximum entries to return (default 256)");
        JsonValue required = Arr();
        tools.array.push_back(ToolDefinition("trace_read",
            "Return the recorded instructions.", props, required));
    }
    {
        JsonValue props = Obj();
        props.object["address"] = SchemaProperty("integer", "Linear address");
        props.object["length"] = SchemaProperty("integer", "Bytes (max 4096)");
        JsonValue required = Arr();
        required.array.push_back(Str("address"));
        tools.array.push_back(ToolDefinition("mem_read",
            "Read guest linear memory as hex.", props, required));
    }
    {
        JsonValue props = Obj();
        props.object["address"] = SchemaProperty("integer", "Linear address");
        props.object["bytes"] = SchemaProperty("string", "Hex byte string");
        JsonValue required = Arr();
        required.array.push_back(Str("address"));
        required.array.push_back(Str("bytes"));
        tools.array.push_back(ToolDefinition("mem_write",
            "Write guest linear memory.", props, required));
    }

    return tools;
}

ToolOutcome RunTool(const std::string &name, const JsonValue &args,
                    std::string *protocol_error)
{
    ToolOutcome out;

    if (name == "screenshot") {
        std::string path = StringArg(args, "path");
        if (path.empty()) path = DefaultShotPath();
        unsigned int width = 0, height = 0;
        long bytes = 0;
        if (!CaptureScreenshot(path, 8000, &width, &height, &bytes)) {
            out.error = true;
            out.payload.object["error"] = Str(
                "screenshot failed: the renderer produced no frame "
                "(is the emulator paused?)");
            return out;
        }
        out.payload.object["path"] = Str(path);
        out.payload.object["width"] = Num(width);
        out.payload.object["height"] = Num(height);
        out.payload.object["bytes"] = Num(bytes);
        if (BoolArg(args, "inline", false)) {
            FILE *fp = fopen(path.c_str(), "rb");
            if (fp != NULL) {
                std::vector<unsigned char> data;
                data.resize((size_t)bytes);
                if (fread(&data[0], 1, (size_t)bytes, fp) == (size_t)bytes)
                    out.payload.object["base64"] = Str(Base64(data));
                fclose(fp);
            }
        }
        return out;
    }

    if (name == "key") {
        std::string combo = StringArg(args, "keys");
        if (combo.empty()) {
            out.error = true;
            out.payload.object["error"] = Str("keys is required");
            return out;
        }
        std::vector<std::string> parts;
        std::string current;
        for (size_t i = 0; i < combo.size(); ++i) {
            if (combo[i] == '+') { parts.push_back(current); current.clear(); }
            else current.push_back(combo[i]);
        }
        parts.push_back(current);
        for (size_t i = 0; i < parts.size(); ++i)
            parts[i] = Lowercase(Trim(parts[i]));

        for (size_t i = 0; i < parts.size(); ++i) {
            if (!KeyAliasKnown(parts[i])) {
                out.error = true;
                out.payload.object["error"] = Str("unknown key: " + parts[i]);
                return out;
            }
        }

        bool ok = true;
        for (size_t i = 0; i + 1 < parts.size(); ++i)
            ok = InjectKeyEvent(KeyAlias(parts[i]), true) && ok;
        /* 80 ms hold: the guest scans the keyboard once per frame, and a
         * 30 ms press could be missed entirely on a busy frame. */
        const int hold_ms = 80;
        ok = InjectKeyPress(KeyAlias(parts.back()), hold_ms) && ok;
        for (size_t i = parts.size() - 1; i-- > 0; )
            ok = InjectKeyEvent(KeyAlias(parts[i]), false) && ok;

        if (!ok) {
            out.error = true;
            out.payload.object["error"] =
                Str("keyboard injection timed out for: " + combo);
            return out;
        }
        out.payload.object["sent"] = Str(combo);
        out.payload.object["hold_ms"] = Num(hold_ms);
        out.payload.object["released"] = Boolean(true);
        return out;
    }

    if (name == "type") {
        std::string text = StringArg(args, "text");
        int typed = 0;
        for (size_t i = 0; i < text.size(); ++i) {
            if (InjectChar(text[i])) typed++;
            else {
                out.error = true;
                out.payload.object["error"] = Str("cannot type character");
                out.payload.object["typed"] = Num(typed);
                return out;
            }
        }
        out.payload.object["typed"] = Num(typed);
        return out;
    }

    if (name == "mouse_move") {
        int x = (int)NumberArg(args, "x", 0);
        int y = (int)NumberArg(args, "y", 0);
        int width = (int)NumberArg(args, "width", 640);
        int height = (int)NumberArg(args, "height", 400);
        if (!GlideTo(x, y, width, height, (int)NumberArg(args, "steps", 0))) {
            out.error = true;
            out.payload.object["error"] = Str("emulator did not respond");
            return out;
        }
        out.payload.object["x"] = Num(x);
        out.payload.object["y"] = Num(y);
        return out;
    }

    if (name == "mouse_click") {
        const JsonValue *xp = args.Find("x");
        const JsonValue *yp = args.Find("y");
        if (xp != NULL && yp != NULL) {
            GlideTo((int)NumberArg(args, "x", 0),
                    (int)NumberArg(args, "y", 0),
                    (int)NumberArg(args, "width", 640),
                    (int)NumberArg(args, "height", 400),
                    (int)NumberArg(args, "steps", 0));
        }
        int button = ButtonIndex(Lowercase(StringArg(args, "button", "left")));
        if (button < 0) {
            out.error = true;
            out.payload.object["error"] = Str("button must be left, right or middle");
            return out;
        }
        long long hold = NumberArg(args, "hold_ms", 80);
        if (hold < 1) hold = 1;
        if (hold > 10000) hold = 10000;
        long long hold_frames = NumberArg(args, "hold_frames", 4);
        if (hold_frames < 1) hold_frames = 1;
        if (hold_frames > 240) hold_frames = 240;

        InjectMouseButton(button, true);
        WaitFrames((int)hold_frames, (int)hold + 2000);
        std::this_thread::sleep_for(std::chrono::milliseconds(hold));
        InjectMouseButton(button, false);
        WaitFrames(2, 500);

        out.payload.object["button"] = Num(button);
        out.payload.object["hold_ms"] = Num(hold);
        out.payload.object["hold_frames"] = Num(hold_frames);
        return out;
    }

    if (name == "mouse_down" || name == "mouse_up") {
        int button = ButtonIndex(Lowercase(StringArg(args, "button", "left")));
        if (button < 0) {
            out.error = true;
            out.payload.object["error"] = Str("button must be left, right or middle");
            return out;
        }
        InjectMouseButton(button, name == "mouse_down");
        out.payload.object["button"] = Num(button);
        out.payload.object["pressed"] = Boolean(name == "mouse_down");
        return out;
    }

    if (name == "wait_stable") {
        const long long timeout = NumberArg(args, "timeout_ms", 5000);
        long long interval = NumberArg(args, "interval_ms", 150);
        if (interval < 20) interval = 20;
        if (interval > 2000) interval = 2000;

        const std::chrono::steady_clock::time_point started =
            std::chrono::steady_clock::now();
        g_hash_watch.store(true);
        unsigned long long last_counter = g_frame_counter.load();
        unsigned long long last_hash = g_frame_hash.load();
        bool stable = false;
        while (true) {
            const long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();
            if (elapsed >= timeout) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(interval));
            unsigned long long counter = g_frame_counter.load();
            unsigned long long hash = g_frame_hash.load();
            if (counter == last_counter || hash == last_hash) {
                stable = true;
                break;
            }
            last_counter = counter;
            last_hash = hash;
        }
        g_hash_watch.store(false);

        out.payload.object["stable"] = Boolean(stable);
        out.payload.object["elapsed_ms"] = Num(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count());
        out.payload.object["frames"] = Num((long long)g_frame_counter.load());
        out.payload.object["hash"] = Str(std::to_string(g_frame_hash.load()));
        return out;
    }

    if (name == "trace_start") {
        int count = (int)NumberArg(args, "instructions", 512);
        if (count < 1) count = 1;
        if (count > 32768) count = 32768;
        TraceReset((unsigned)count);
        out.payload.object["instructions"] = Num(count);
        return out;
    }

    if (name == "trace_on_poll") {
        int count = (int)NumberArg(args, "instructions", 512);
        if (count < 1) count = 1;
        if (count > 32768) count = 32768;
        g_trace_poll_count.store(count);
        g_trace_on_poll.store(true);
        out.payload.object["armed"] = Boolean(true);
        out.payload.object["instructions"] = Num(count);
        return out;
    }

    if (name == "trace_read") {
        int count = (int)NumberArg(args, "count", 256);
        if (count < 1) count = 1;
        const unsigned available = g_trace_pos.load();
        unsigned start = 0;
        if ((unsigned)count < available) start = available - (unsigned)count;
        JsonValue entries = Arr();
        for (unsigned i = start; i < available; ++i) {
            const TraceEntry &e = g_trace[i];
            JsonValue item = Obj();
            item.object["cs"] = Num(e.cs);
            item.object["eip"] = Num(e.eip);
            item.object["eax"] = Num(e.eax);
            item.object["ebx"] = Num(e.ebx);
            item.object["ecx"] = Num(e.ecx);
            item.object["edx"] = Num(e.edx);
            item.object["esi"] = Num(e.esi);
            item.object["edi"] = Num(e.edi);
            item.object["ebp"] = Num(e.ebp);
            item.object["esp"] = Num(e.esp);
            {
                static const char digits[] = "0123456789abcdef";
                std::string op;
                for (int k = 0; k < 6; ++k) {
                    op.push_back(digits[e.op[k] >> 4]);
                    op.push_back(digits[e.op[k] & 0xF]);
                }
                item.object["op"] = Str(op);
            }
            if (e.cs == 0xF00D) item.object["marker"] = Boolean(true);
            entries.array.push_back(item);
        }
        out.payload.object["entries"] = entries;
        out.payload.object["count"] = Num((long long)entries.array.size());
        return out;
    }

    if (name == "mem_read") {
        unsigned long long address = (unsigned long long)NumberArg(args, "address", 0);
        int length = (int)NumberArg(args, "length", 64);
        if (length < 1) length = 1;
        if (length > 4096) length = 4096;
        std::string hex;
        hex.reserve((size_t)length * 2);
        for (int i = 0; i < length; ++i) {
            unsigned char value = 0;
            try {
                value = mem_readb((LinearPt)(address + (unsigned)i));
            } catch (...) {
                value = 0;
            }
            static const char digits[] = "0123456789abcdef";
            hex.push_back(digits[value >> 4]);
            hex.push_back(digits[value & 0xF]);
        }
        out.payload.object["address"] = Num((long long)address);
        out.payload.object["length"] = Num(length);
        out.payload.object["hex"] = Str(hex);
        return out;
    }

    if (name == "mem_write") {
        unsigned long long address = (unsigned long long)NumberArg(args, "address", 0);
        std::string hex = StringArg(args, "bytes");
        if (hex.size() % 2 != 0 || hex.empty()) {
            out.error = true;
            out.payload.object["error"] = Str("bytes must be an even-length hex string");
            return out;
        }
        for (size_t i = 0; i + 1 < hex.size(); i += 2) {
            char pair[3] = { hex[i], hex[i + 1], 0 };
            unsigned int value = 0;
            if (sscanf(pair, "%2x", &value) != 1) {
                out.error = true;
                out.payload.object["error"] = Str("invalid hex byte");
                return out;
            }
            try {
                mem_writeb((LinearPt)(address + i / 2), (uint8_t)value);
            } catch (...) {
                out.error = true;
                out.payload.object["error"] = Str("write fault");
                return out;
            }
        }
        out.payload.object["written"] = Num((long long)(hex.size() / 2));
        return out;
    }

    if (name == "status") {
        bool paused = false;
        RunOnEmulationThread([&paused]() { paused = DOSBox_Paused(); }, 2000);

        int mouse_x = 0, mouse_y = 0, mouse_buttons = 0, max_x = 0, max_y = 0;
        unsigned long int33_total = 0, int33_polls = 0, int33_callbacks = 0;
        unsigned long int33_profile[256];
        int runtime_locked = 0, runtime_aux = 0, runtime_ps2 = 0, runtime_events = 0;
        long runtime_mickey_x = 0, runtime_mickey_y = 0;
        unsigned long int33_pressed_polls = 0;
        RunOnEmulationThread([&]() {
            Mouse_GetInjectedState(&mouse_x, &mouse_y, &mouse_buttons, &max_x, &max_y);
            Mouse_GetCallStats(&int33_total, &int33_polls, &int33_callbacks);
            Mouse_GetCallProfile(int33_profile);
            Mouse_GetRuntimeState(&runtime_locked, &runtime_aux, &runtime_ps2,
                                  &runtime_events, &runtime_mickey_x, &runtime_mickey_y);
            int33_pressed_polls = Mouse_GetPressedPolls();
        }, 2000);

        out.payload.object["paused"] = Boolean(paused);
        out.payload.object["frames"] = Num((long long)g_frame_counter.load());
        out.payload.object["code_base"] = Num((long long)SegPhys(cs));
        out.payload.object["data_base"] = Num((long long)SegPhys(ds));
        out.payload.object["screen_width"] = Num((long long)g_frame_width.load());
        out.payload.object["screen_height"] = Num((long long)g_frame_height.load());
        JsonValue mouse = Obj();
        mouse.object["x"] = Num(mouse_x);
        mouse.object["y"] = Num(mouse_y);
        mouse.object["buttons"] = Num(mouse_buttons);
        mouse.object["max_x"] = Num(max_x);
        mouse.object["max_y"] = Num(max_y);
        out.payload.object["mouse"] = mouse;
        JsonValue int33 = Obj();
        int33.object["calls"] = Num((long long)int33_total);
        int33.object["polls"] = Num((long long)int33_polls);
        int33.object["callbacks"] = Num((long long)int33_callbacks);
        JsonValue profile = Obj();
        for (int i = 0; i < 256; ++i) {
            if (int33_profile[i] == 0) continue;
            char key[16];
            snprintf(key, sizeof(key), "0x%02x", i);
            profile.object[key] = Num((long long)int33_profile[i]);
        }
        int33.object["by_function"] = profile;
        int33.object["locked"] = Boolean(runtime_locked != 0);
        int33.object["aux_active"] = Boolean(runtime_aux != 0);
        int33.object["ps2_callback"] = Boolean(runtime_ps2 != 0);
        int33.object["events"] = Num(runtime_events);
        int33.object["mickey_x"] = Num(runtime_mickey_x);
        int33.object["mickey_y"] = Num(runtime_mickey_y);
        int33.object["polls_while_pressed"] = Num((long long)int33_pressed_polls);
        out.payload.object["int33"] = int33;
        return out;
    }

    *protocol_error = "unknown tool: " + name;
    out.error = true;
    out.payload.object["error"] = Str(*protocol_error);
    return out;
}

/* ------------------------------------------------------------------------ */
/* protocol                                                                  */
/* ------------------------------------------------------------------------ */

const char *kProtocolVersion = "2025-03-26";

std::string HandleRequest(const std::string &line, bool *respond)
{
    JsonValue request;
    std::string error;
    if (!dosbox_agent::AGENT_ParseJson(line, &request, &error)) {
        *respond = true;
        return dosbox_agent::AGENT_MakeJsonRpcError(
            JsonValue::Null(), -32700, "parse error: " + error);
    }

    const JsonValue *method_field = request.Find("method");
    const JsonValue *id_field = request.Find("id");
    const JsonValue *params_field = request.Find("params");

    const std::string method =
        (method_field != NULL && method_field->type == dosbox_agent::JsonType::String)
            ? method_field->text : std::string();
    const JsonValue id = id_field != NULL ? *id_field : JsonValue::Null();
    *respond = id_field != NULL;

    if (method.empty()) {
        *respond = true;
        return dosbox_agent::AGENT_MakeJsonRpcError(id, -32600, "invalid request");
    }

    if (method == "initialize") {
        JsonValue result = Obj();
        result.object["protocolVersion"] = Str(kProtocolVersion);
        JsonValue capabilities = Obj();
        capabilities.object["tools"] = Obj();
        result.object["capabilities"] = capabilities;
        JsonValue info = Obj();
        info.object["name"] = Str("dosbox-x");
        info.object["version"] = Str("1.0.0");
        result.object["serverInfo"] = info;
        result.object["instructions"] =
            Str("Controls a running DOSBox-X instance. Coordinates are guest "
                "screen pixels. Mouse presses are injected through the mouse "
                "driver, so press and release are distinct guest states.");
        return dosbox_agent::AGENT_MakeJsonRpcResult(id, result);
    }

    if (method == "notifications/initialized" || method == "initialized")
        return std::string();

    if (method == "ping") {
        *respond = true;
        return dosbox_agent::AGENT_MakeJsonRpcResult(id, Obj());
    }

    if (method == "tools/list") {
        JsonValue result = Obj();
        result.object["tools"] = ToolList();
        return dosbox_agent::AGENT_MakeJsonRpcResult(id, result);
    }

    if (method == "tools/call") {
        std::string tool_name;
        JsonValue args = Obj();
        if (params_field != NULL) {
            const JsonValue *name_field = params_field->Find("name");
            const JsonValue *args_field = params_field->Find("arguments");
            if (name_field != NULL && name_field->type == dosbox_agent::JsonType::String)
                tool_name = name_field->text;
            if (args_field != NULL && args_field->type == dosbox_agent::JsonType::Object)
                args = *args_field;
        }

        std::string protocol_error;
        ToolOutcome outcome = RunTool(tool_name, args, &protocol_error);

        JsonValue result = Obj();
        JsonValue content = Arr();
        JsonValue text = Obj();
        text.object["type"] = Str("text");
        text.object["text"] = Str(dosbox_agent::AGENT_SerializeJson(outcome.payload));
        content.array.push_back(text);
        result.object["content"] = content;
        result.object["isError"] = Boolean(outcome.error);
        return dosbox_agent::AGENT_MakeJsonRpcResult(id, result);
    }

    *respond = true;
    return dosbox_agent::AGENT_MakeJsonRpcError(id, -32601,
                                                "method not found: " + method);
}

/* ------------------------------------------------------------------------ */
/* transport                                                                 */
/* ------------------------------------------------------------------------ */

std::atomic<bool> g_running(false);
std::atomic<bool> g_stop(false);
std::thread g_thread;
mcp_socket_t g_listen_socket = MCP_INVALID_SOCKET;
std::atomic<mcp_socket_t> g_client_socket((mcp_socket_t)MCP_INVALID_SOCKET);

bool SendAll(mcp_socket_t socket, const std::string &data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        int n = send(socket, data.data() + sent, (int)(data.size() - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

void ServeClient(mcp_socket_t client)
{
    g_client_socket.store(client);
    std::string buffer;
    char chunk[4096];

    while (!g_stop.load()) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(client, &readable);
        timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 200000;

        int ready = select((int)client + 1, &readable, NULL, NULL, &timeout);
        if (ready < 0) {
#ifdef WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            break;
        }
        if (ready == 0) continue;

        int n = recv(client, chunk, (int)sizeof(chunk), 0);
        if (n <= 0) break;
        buffer.append(chunk, (size_t)n);

        size_t newline;
        while ((newline = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, newline);
            buffer.erase(0, newline + 1);
            if (Trim(line).empty()) continue;
            bool respond = false;
            std::string response = HandleRequest(line, &respond);
            if (respond && !response.empty())
                if (!SendAll(client, response + "\n")) { g_stop.store(true); break; }
        }
    }

    g_client_socket.store((mcp_socket_t)MCP_INVALID_SOCKET);
    mcp_close_socket(client);
}

void AcceptLoop()
{
    while (!g_stop.load()) {
        sockaddr_in address;
#ifdef WIN32
        int length = sizeof(address);
#else
        socklen_t length = sizeof(address);
#endif
        mcp_socket_t client = accept(g_listen_socket, (sockaddr *)&address, &length);
        if (client == MCP_INVALID_SOCKET) {
            if (g_stop.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        LOG_MSG("MCP: client connected");
        ServeClient(client);
        LOG_MSG("MCP: client disconnected");
    }
}

} // namespace

/* ------------------------------------------------------------------------ */
/* public API                                                                */
/* ------------------------------------------------------------------------ */

/* Public entry points, outside the anonymous namespace. */
void MCP_TraceInstruction(void)
{
    TraceInstructionInternal();
}

void MCP_NoteInt33(int fn, int bx, int cx, int dx)
{
    NoteInt33Internal(fn, bx, cx, dx);
}

void MCP_NoteButton(int buttons)
{
    NoteButtonInternal(buttons);
}

void MCP_Poll(void)
{
    std::deque<std::shared_ptr<PendingCommand> > local;
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        local.swap(g_queue);
    }
    if (local.empty()) return;

    for (size_t i = 0; i < local.size(); ++i) {
        try {
            local[i]->run();
        } catch (...) {
            /* A failed request must not take the emulator down. */
        }
        local[i]->done.store(true);
    }
    g_queue_cv.notify_all();
}

bool MCP_IsRunning(void)
{
    return g_running.load();
}

bool MCP_WantsFrameHash(void)
{
    return g_hash_watch.load();
}

void MCP_NotifyFrame(unsigned int width, unsigned int height,
                     unsigned int pitch, const unsigned char *data)
{
    g_frame_counter.fetch_add(1);
    g_frame_width.store(width);
    g_frame_height.store(height);
    if (!g_hash_watch.load() || data == NULL) return;
    g_frame_hash.store(HashFrame(width, height, pitch, data));
}

void MCP_Init(const std::string &option)
{
    if (option.empty()) return;

    std::string host = "127.0.0.1";
    int port = 8386;
    std::string value = Trim(option);
    size_t colon = value.find(':');
    if (colon != std::string::npos) {
        host = value.substr(0, colon);
        port = atoi(value.substr(colon + 1).c_str());
    } else if (!value.empty()) {
        port = atoi(value.c_str());
    }
    if (port <= 0 || port > 65535) {
        LOG_MSG("MCP: invalid port, server not started");
        return;
    }

#ifdef WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        LOG_MSG("MCP: WSAStartup failed");
        return;
    }
#endif

    g_listen_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_socket == MCP_INVALID_SOCKET) {
        LOG_MSG("MCP: could not create socket");
        return;
    }

    int reuse = 1;
    setsockopt(g_listen_socket, SOL_SOCKET, SO_REUSEADDR,
               (const char *)&reuse, sizeof(reuse));

    sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1)
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(g_listen_socket, (sockaddr *)&address, sizeof(address)) != 0) {
        LOG_MSG("MCP: could not bind %s:%d", host.c_str(), port);
        mcp_close_socket(g_listen_socket);
        g_listen_socket = MCP_INVALID_SOCKET;
        return;
    }
    if (listen(g_listen_socket, 4) != 0) {
        LOG_MSG("MCP: could not listen on %s:%d", host.c_str(), port);
        mcp_close_socket(g_listen_socket);
        g_listen_socket = MCP_INVALID_SOCKET;
        return;
    }

    g_stop.store(false);
    g_running.store(true);
    g_thread = std::thread(AcceptLoop);
    LOG_MSG("MCP: listening on %s:%d", host.c_str(), port);
}

void MCP_Shutdown(void)
{
    if (!g_running.exchange(false)) return;
    g_stop.store(true);

    /* Break accept() and any in-flight recv(). */
    mcp_socket_t listen_socket = g_listen_socket;
    g_listen_socket = MCP_INVALID_SOCKET;
    if (listen_socket != MCP_INVALID_SOCKET)
        mcp_close_socket(listen_socket);

    mcp_socket_t client = g_client_socket.exchange((mcp_socket_t)MCP_INVALID_SOCKET);
    if (client != MCP_INVALID_SOCKET)
        mcp_close_socket(client);

    if (g_thread.joinable())
        g_thread.join();

    /* Release anything still queued. */
    std::deque<std::shared_ptr<PendingCommand> > local;
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        local.swap(g_queue);
    }
    for (size_t i = 0; i < local.size(); ++i)
        local[i]->done.store(true);
    g_queue_cv.notify_all();
}
