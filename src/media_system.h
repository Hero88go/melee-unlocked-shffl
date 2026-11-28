// Windows' own media controls (the volume flyout's player): what any media app says it plays, and its
// play/pause/next/previous/seek. Kept apart from media_control.cpp so only this file needs C++/WinRT.
// Call on media_control's worker thread only (a multithreaded apartment: the blocking waits are allowed there).
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace host::media::system {
struct Session {
  bool found = false;
  std::string app;              // the app's id as Windows gives it ("Spotify.exe", "Chrome", ...)
  std::string title, artist, album;
  bool playing = false;
  uint32_t position_ms = 0, duration_ms = 0;
  bool spotify = false;         // it is the Spotify app
  std::vector<uint8_t> thumbnail;   // the cover (PNG or JPEG bytes), only when asked for and it changed
  bool thumbnail_new = false;
  bool can_shuffle = false, shuffle = false;   // the app offers shuffle / it is on
  bool can_repeat = false;
  int repeat = 0;                              // 0 off, 1 this song, 2 the list
};
bool init();                    // false: not available (Windows before 10 1809)
// The Spotify app's session when `prefer_spotify` and it is open, else the session Windows calls current.
Session poll(bool prefer_spotify, bool* spotify_open, bool want_thumbnail = false);
// Shuffle: `value` 0 off, 1 on. Repeat: `value` 0 off, 1 this song, 2 the list.
enum class Op { Toggle, Play, Pause, Next, Previous, Seek, Shuffle, Repeat };
bool command(bool prefer_spotify, Op op, uint32_t position_ms = 0);
void shutdown();
}  // namespace host::media::system
