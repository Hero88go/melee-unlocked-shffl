// Synced lyrics for what plays (owner 11-27: "yea i want the lyrics"), shown in the captions strip. From LRCLIB
// (lrclib.net: open, free, no key, no sign-in), looked up by title, artist and length; works for the Spotify app,
// Spotify songs in the window and YouTube music videos. Only the song's names leave the PC.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>

namespace host::media::lyrics {
void set_enabled(bool on);
bool enabled();
// The line sung now and the next one ("" none). Game thread, every frame: cheap; a new song starts a lookup in the
// background. kind: "track", "video", "episode" ("episode" never has lyrics).
// start_ms and end_ms: when the line now is sung (end: the next line's start, or 5 s on); at_ms: the position asked.
struct Line { std::string now, next; bool found = false; uint32_t start_ms = 0, end_ms = 0, at_ms = 0; };
Line at(const std::string& title, const std::string& artist, const std::string& kind, uint32_t duration_ms, uint32_t position_ms);
}  // namespace host::media::lyrics
