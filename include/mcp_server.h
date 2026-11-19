#ifndef DOSBOX_MCP_SERVER_H
#define DOSBOX_MCP_SERVER_H

#include <string>

/* In-process MCP (Model Context Protocol) control server.
 *
 * Why in-process: driving DOSBox-X through the host window system is lossy.
 * The emulator swallows the first click to capture the mouse, synthetic
 * pointer events are not always delivered, and a screenshot of the host
 * window includes its chrome. Here the same functions used for real input are
 * called directly, and frames come from the renderer.
 *
 * Enabled with -mcp [port] (default 8386, loopback only).
 */

void MCP_Init(const std::string &option);
void MCP_Shutdown(void);

/* Called from the emulation thread once per main loop iteration. Executes
 * control requests queued by the server thread. */
void MCP_Poll(void);

bool MCP_IsRunning(void);

/* Renderer -> server. Records that a frame was produced and, while a client
 * is waiting for the picture to settle, a hash of its pixels. */
bool MCP_WantsFrameHash(void);

/* Instruction trace. Called from the emulation loop before each instruction
 * and from the INT 33h handler when a poll happens. */
void MCP_TraceInstruction(void);
void MCP_NoteInt33(int fn,int bx,int cx,int dx);
void MCP_NoteButton(int buttons);
void MCP_NotifyFrame(unsigned int width,unsigned int height,
                     unsigned int pitch,const unsigned char *data);

#endif
