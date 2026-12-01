// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_system.h"

#ifdef _WIN32
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#pragma comment(lib, "windowsapp.lib")

#include <algorithm>
#include <cctype>

namespace host::media::system {
namespace {
using namespace winrt::Windows::Media::Control;
GlobalSystemMediaTransportControlsSessionManager g_mgr{nullptr};
std::string g_thumb_key;   // the item whose cover was last read

bool is_spotify(const std::string& app) {
  std::string a = app;
  for (char& c : a) c = (char)std::tolower((unsigned char)c);
  return a.find("spotify") != std::string::npos;
}

GlobalSystemMediaTransportControlsSession pick(bool prefer_spotify, bool* spotify_open) {
  if (spotify_open) *spotify_open = false;
  if (!g_mgr) return nullptr;
  GlobalSystemMediaTransportControlsSession spotify{nullptr};
  const auto sessions = g_mgr.GetSessions();
  if (!sessions) return g_mgr.GetCurrentSession();
  for (const auto& s : sessions) {
    if (!s) continue;
    if (is_spotify(winrt::to_string(s.SourceAppUserModelId()))) { spotify = s; if (spotify_open) *spotify_open = true; break; }
  }
  if (prefer_spotify && spotify) return spotify;
  // Auto (owner 12-01: "on auto it said nothing playing, I had to click Spotify"): Windows' current session is often
  // a browser tab or another app with nothing playing. The current one when it plays, else any session that plays,
  // else Spotify when it is open, else the current one.
  using Status = GlobalSystemMediaTransportControlsSessionPlaybackStatus;
  auto playing = [](const GlobalSystemMediaTransportControlsSession& s) {
    if (!s) return false;
    const auto pb = s.GetPlaybackInfo();
    return pb && pb.PlaybackStatus() == Status::Playing;
  };
  const auto current = g_mgr.GetCurrentSession();
  if (playing(current)) return current;
  for (const auto& s : sessions) if (playing(s)) return s;
  if (spotify) return spotify;
  return current;
}
}  // namespace

bool init() {
  if (g_mgr) return true;
  try {
    g_mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    return (bool)g_mgr;
  } catch (...) {
    g_mgr = nullptr;
    return false;
  }
}

Session poll(bool prefer_spotify, bool* spotify_open, bool want_thumbnail) {
  Session out;
  try {
    auto s = pick(prefer_spotify, spotify_open);
    if (!s) return out;
    // Every object Windows hands back here can be null for a session that is closing or misbehaves (11-27: a
    // null playback info crashed the media thread). A call on a null one is an access violation, which no
    // catch stops, so each is checked before use.
    out.found = true;
    out.app = winrt::to_string(s.SourceAppUserModelId());
    out.spotify = is_spotify(out.app);
    try {
      auto p = s.TryGetMediaPropertiesAsync().get();
      if (!p) throw winrt::hresult_error();
      out.title = winrt::to_string(p.Title());
      out.artist = winrt::to_string(p.Artist());
      out.album = winrt::to_string(p.AlbumTitle());
      // The cover, read once per item (a few KB): only for the launcher's mini player.
      const std::string key = out.app + "|" + out.title + "|" + out.artist;
      if (want_thumbnail && key != g_thumb_key) {
        g_thumb_key = key;
        out.thumbnail_new = true;
        if (auto ref = p.Thumbnail()) {
          auto stream = ref.OpenReadAsync().get();
          if (!stream) throw winrt::hresult_error();
          const uint32_t size = (uint32_t)std::min<uint64_t>(stream.Size(), 4u << 20);
          winrt::Windows::Storage::Streams::DataReader reader(stream);
          reader.LoadAsync(size).get();
          out.thumbnail.resize(size);
          reader.ReadBytes(out.thumbnail);
        }
      }
    } catch (...) {}
    const auto pb = s.GetPlaybackInfo();
    if (!pb) return out;
    out.playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
    try {
      const auto ctl = pb.Controls();
      if (!ctl) throw winrt::hresult_error();
      out.can_shuffle = ctl.IsShuffleEnabled();
      out.can_repeat = ctl.IsRepeatEnabled();
      if (auto sh = pb.IsShuffleActive()) out.shuffle = sh.Value();
      if (auto rp = pb.AutoRepeatMode()) {
        using winrt::Windows::Media::MediaPlaybackAutoRepeatMode;
        out.repeat = rp.Value() == MediaPlaybackAutoRepeatMode::Track ? 1 : rp.Value() == MediaPlaybackAutoRepeatMode::List ? 2 : 0;
      }
    } catch (...) {}
    const auto tl = s.GetTimelineProperties();
    if (!tl) return out;
    using ms = std::chrono::milliseconds;
    out.duration_ms = (uint32_t)std::max<int64_t>(0, std::chrono::duration_cast<ms>(tl.EndTime() - tl.StartTime()).count());
    int64_t pos = std::chrono::duration_cast<ms>(tl.Position()).count();
    // The position is as of LastUpdatedTime: carried forward while playing.
    if (out.playing) {
      const auto since = winrt::clock::now() - tl.LastUpdatedTime();
      pos += std::chrono::duration_cast<ms>(since).count();
    }
    out.position_ms = (uint32_t)std::clamp<int64_t>(pos, 0, out.duration_ms ? out.duration_ms : INT32_MAX);
  } catch (...) {
    out = Session{};
  }
  return out;
}

bool command(bool prefer_spotify, Op op, uint32_t position_ms) {
  try {
    auto s = pick(prefer_spotify, nullptr);
    if (!s) return false;
    switch (op) {
      case Op::Toggle: return s.TryTogglePlayPauseAsync().get();
      case Op::Play: return s.TryPlayAsync().get();
      case Op::Pause: return s.TryPauseAsync().get();
      case Op::Next: return s.TrySkipNextAsync().get();
      case Op::Previous: return s.TrySkipPreviousAsync().get();
      case Op::Seek: return s.TryChangePlaybackPositionAsync((int64_t)position_ms * 10000).get();
      case Op::Shuffle: return s.TryChangeShuffleActiveAsync(position_ms != 0).get();
      case Op::Repeat: {
        using winrt::Windows::Media::MediaPlaybackAutoRepeatMode;
        return s.TryChangeAutoRepeatModeAsync(position_ms == 1 ? MediaPlaybackAutoRepeatMode::Track
                                              : position_ms == 2 ? MediaPlaybackAutoRepeatMode::List : MediaPlaybackAutoRepeatMode::None).get();
      }
    }
  } catch (...) {}
  return false;
}

void shutdown() { g_mgr = nullptr; }
}  // namespace host::media::system

#else

namespace host::media::system {
bool init() { return false; }
Session poll(bool, bool* spotify_open, bool) { if (spotify_open) *spotify_open = false; return {}; }
bool command(bool, Op, uint32_t) { return false; }
void shutdown() {}
}  // namespace host::media::system

#endif
