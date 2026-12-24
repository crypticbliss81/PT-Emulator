// The window of the debugger: code, registers, memory and the state of all chips.
// The load of the processor and the chips has a second window; either works alone.
#pragma once
#include "debug.h"

#include <functional>
#include <windows.h>

// How the window reaches the machine, which runs on another thread
struct DebugHost
{
    std::function<void(std::function<void(Soc&, Debugger&)>)> post;
    std::function<void(bool)> opened;          // snapshots are only made for an open window
    std::function<bool(DebugSnapshot&)> take;  // the newest snapshot; false: none since the last call
    std::function<void()> restartStopped;      // power on again and stop before the first instruction
};
void openDebugWindow(HINSTANCE instance, const DebugHost& host);
void openLoadWindow(HINSTANCE instance, const DebugHost& host);
bool debugWindowOpen();  // the debugger
bool debugWindowsOpen(); // any of the two
// There is a new snapshot
void refreshDebugWindow();
// For the message loop: true when the message was for one of these windows and is done
bool debugWindowMessage(MSG& msg);
