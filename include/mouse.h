/*
 *  Copyright (C) 2002-2021  The DOSBox Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */



#ifndef DOSBOX_MOUSE_H
#define DOSBOX_MOUSE_H

enum MOUSE_EMULATION
{
    MOUSE_EMULATION_NEVER,
    MOUSE_EMULATION_ALWAYS,
    MOUSE_EMULATION_INTEGRATION,
    MOUSE_EMULATION_LOCKED,
};

bool Mouse_SetPS2State(bool use);
void Mouse_PS2ResetFrame(void);

void Mouse_ChangePS2Callback(uint16_t pseg, uint16_t pofs);


void Mouse_CursorMoved(float xrel,float yrel,float x,float y,bool emulate);
const char* Mouse_GetSelected(int x1, int y1, int x2, int y2, int w, int h, uint16_t *textlen);
#if defined(WIN32) || defined(MACOSX) || defined(C_SDL2)
void Mouse_Select(int x1, int y1, int x2, int y2, int w, int h, bool select);
#endif
void Mouse_ButtonPressed(uint8_t button);
void Mouse_ButtonReleased(uint8_t button);
void Mouse_WheelMoved(int32_t scroll);

/* Control-server input. These are the same entry points real input uses,
 * exposed so an automated client can deliver a press and a release as two
 * distinct guest states instead of one host-level click. */
void Mouse_InjectPosition(int x,int y,int width,int height);
void Mouse_InjectButton(uint8_t button,bool pressed);
void Mouse_GetInjectedState(int *x,int *y,int *buttons,int *max_x,int *max_y);
void Mouse_GetCallStats(unsigned long *total,unsigned long *polls,unsigned long *callbacks);
void Mouse_GetCallProfile(unsigned long *counts);
unsigned long Mouse_GetPressedPolls(void);
void Mouse_GetRuntimeState(int *locked,int *aux,int *ps2,int *events,long *mickey_x,long *mickey_y);

void Mouse_AutoLock(bool enable);
bool Mouse_IsLocked();
void Mouse_BeforeNewVideoMode(bool setmode);
void Mouse_AfterNewVideoMode(bool setmode);

void UpdateMouseReportRate(void);
void ChangeMouseReportRate(unsigned int new_rate);

#endif
