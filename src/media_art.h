// Sharp cover art for what plays (owner 12-01: "the album art still sucks"): Windows hands the Spotify app's cover
// as a small 300 px picture with its logo strip. The same song's 600 px cover from the iTunes Search API (open, no key,
// no sign-in), looked up by title and artist, as the lyrics are from LRCLIB. Only the song's names leave the PC.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace host::media::art {
// The cover's file bytes (JPEG) once found, empty until then or when there is none. Game thread, every frame: cheap;
// a new song starts a lookup in the background. *id changes when the bytes do.
std::vector<uint8_t> sharp(const std::string& title, const std::string& artist, uint64_t* id);
}  // namespace host::media::art
