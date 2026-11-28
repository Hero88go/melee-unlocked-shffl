// SHFFL: the media window (media_window.cpp) as its own small exe in the plugin's folder. The plugin starts it
// with the game's folder as its working folder; it ends when the game does.
// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdlib>
#include "media_window.h"
#include "test_env.h"

// This process has no YouGame session of its own: its test settings are the environment it was started with.
const char* host::test_env::getenv(const char* name) { return std::getenv(name); }

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmdline, int) {
  int code = 0;
  if (launcher::media_window::main(cmdline, &code)) return code;
  return 1;   // only the media window lives here
}
