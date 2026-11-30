// The plugin's view of the game's log (runtime/host/host.h). SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
namespace host {
void log(const char* fmt, ...);   // plugin_main.cpp: into the game's log
bool pad_api();                              // the game reads the controller for the plugin (1.0.47 and later)
uint32_t pad_buttons(int port);              // GameCube buttons held on port 0..3 (PAD bits)
void set_pad_action(int action, uint32_t buttons);   // MU_PAD_* -> one button or a combo
}
