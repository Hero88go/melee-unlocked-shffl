// The plugin's view of the game's log (runtime/host/host.h). SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
namespace host {
void log(const char* fmt, ...);   // plugin_main.cpp: into the game's log
}
