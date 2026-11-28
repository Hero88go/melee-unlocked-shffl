// Spotify podcasts with no browser (owner 11-27: "is it possible to not have a browser at all"). Most shows on Spotify
// also publish an open podcast feed; sound only, the episode is found in that feed and played by Windows' own media
// engine (Media Foundation): a few MB and next to no CPU, instead of a browser. Spotify-only shows have no feed: those
// stay in the browser.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>

namespace launcher::media_native {
struct Episode {
  std::string id, show, title, art;   // art: the show's cover (Spotify's image host)
  uint32_t duration_ms = 0;
  std::string audio;                  // the feed's address for the episode's sound ("" none found)
  std::string why;                    // when not found: why (for the log)
};
// Blocking (network): Spotify's embed page for the names, Apple's podcast directory for the feed, the feed for the
// episode. Call off the window's thread. Results are kept, so a second ask is instant.
Episode resolve(const std::string& spotify_episode_id);

// A Spotify track's or episode's names from its embed page (the open oEmbed gives the title alone): blocking.
struct Names { std::string title, subtitle, art; uint32_t duration_ms = 0; };
Names spotify_names(const std::string& kind, const std::string& id);

// The player (one at a time). Any thread may call these; it plays on Windows' own threads.
bool open(const std::string& url, uint32_t position_ms, bool play, bool muted);
bool active();
void play();
void pause();
void seek(uint32_t position_ms);
void volume(int percent);
void stop();
struct State { uint32_t position_ms = 0, duration_ms = 0; bool playing = false, buffering = false, ended = false; std::string error; };
State state();
void rate(double r);                // playback speed (the video follows this clock; this never follows the video)

// ---- YouTube with no browser (owner 11-27: "native video player plus YouTube"): yt-dlp finds the video's own
// streams (sound and picture apart, as YouTube serves them); the sound plays on the player above, the picture on the
// video player below, which follows the sound's clock. Live streams and anything yt-dlp cannot read: the browser.
struct Video {
  std::string id, title, uploader, thumbnail, audio, picture;   // audio / picture: the streams' addresses
  uint32_t duration_ms = 0;
  bool live = false;
  std::string why;                  // when not found: why (for the log)
};
// Blocking (runs yt-dlp, a few seconds): picture at most `max_lines` tall (0: up to 1080), H.264 first (every PC
// decodes it on the graphics card). Results are kept for a while (the addresses expire after hours).
Video resolve_youtube(const std::string& video_id, int max_lines);
bool ytdlp_found();

// The picture, drawn into `window` (the media window), following the sound player's clock. One at a time.
bool video_open(void* window, const std::string& url, uint32_t position_ms, bool play);
bool video_active();
void video_play();
void video_pause();
void video_seek(uint32_t position_ms);
void video_stop();
uint64_t video_frames();   // pictures drawn so far (for the log)
}  // namespace launcher::media_native
