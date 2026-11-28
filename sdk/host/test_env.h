// The plugin's view of the game's test settings (runtime/host/test_env.h): asked of the game, which keeps them off
// in a YouGame session. SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
namespace host::test_env {
const char* getenv(const char* name);   // plugin_main.cpp
}
