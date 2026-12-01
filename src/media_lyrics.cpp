// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_lyrics.h"
#include "host.h"

#include <nlohmann/json.hpp>
#include "media_json.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

using json = nlohmann::json;

namespace host::media::lyrics {
namespace {
std::atomic<bool> g_on{false};
std::mutex g_mu;
std::string g_key;                                   // the song asked for (title|artist|length)
std::vector<std::pair<uint32_t, std::string>> g_lines;   // time (ms) and words
bool g_found = false;
uint64_t g_generation = 0;

#ifdef _WIN32
std::wstring wide(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}
// GET https://lrclib.net<path>, the body ("" on failure). LRCLIB asks clients to name themselves.
std::string get(const std::string& path) {
  std::string out;
  HINTERNET s = WinHttpOpen(L"MeleeUnlocked (lyrics)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!s) return out;
  WinHttpSetTimeouts(s, 5000, 5000, 8000, 8000);
  if (HINTERNET c = WinHttpConnect(s, L"lrclib.net", INTERNET_DEFAULT_HTTPS_PORT, 0)) {
    if (HINTERNET r = WinHttpOpenRequest(c, L"GET", wide(path).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
      DWORD status = 0, size = sizeof status;
      if (WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr) &&
          WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) &&
          status == 200) {
        char buf[16384]; DWORD got = 0;
        while (WinHttpReadData(r, buf, sizeof buf, &got) && got && out.size() < (2u << 20)) out.append(buf, got);
      }
      WinHttpCloseHandle(r);
    }
    WinHttpCloseHandle(c);
  }
  WinHttpCloseHandle(s);
  return out;
}
#else
std::string get(const std::string&) { return {}; }   // Linux: not yet (no HTTP client in the runtime there)
#endif

std::string enc(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') o.push_back((char)c);
    else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); o += b; }
  }
  return o;
}

// "[mm:ss.xx] words" lines.
std::vector<std::pair<uint32_t, std::string>> parse_lrc(const std::string& lrc) {
  std::vector<std::pair<uint32_t, std::string>> out;
  size_t p = 0;
  while (p < lrc.size()) {
    size_t e = lrc.find('\n', p); if (e == std::string::npos) e = lrc.size();
    std::string line = lrc.substr(p, e - p);
    p = e + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.size() < 10 || line[0] != '[') continue;
    const size_t close = line.find(']');
    unsigned mm = 0; double ss = 0;
    if (close == std::string::npos || std::sscanf(line.c_str() + 1, "%u:%lf", &mm, &ss) != 2) continue;
    std::string words = line.substr(close + 1);
    while (!words.empty() && words.front() == ' ') words.erase(words.begin());
    out.push_back({(uint32_t)(mm * 60000 + ss * 1000), words});
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  return out;
}

// YouTube names: "Artist - Song (Official Video) [4K]" by "ArtistVEVO" / "Artist - Topic".
void clean(std::string& title, std::string& artist) {
  auto strip = [](std::string s, char open, char close) {
    for (size_t a; (a = s.find(open)) != std::string::npos;) { const size_t b = s.find(close, a); if (b == std::string::npos) break; s.erase(a, b - a + 1); }
    return s;
  };
  title = strip(strip(title, '(', ')'), '[', ']');
  for (const char* cut : {" ft. ", " feat. ", " ft ", " | "}) { const size_t a = title.find(cut); if (a != std::string::npos) title.resize(a); }
  const size_t dash = title.find(" - ");
  if (dash != std::string::npos) { artist = title.substr(0, dash); title = title.substr(dash + 3); }
  for (const char* tail : {" - Topic", "VEVO"}) { const size_t a = artist.rfind(tail); if (a != std::string::npos && a + std::strlen(tail) == artist.size()) artist.resize(a); }
  auto trim = [](std::string& s) { while (!s.empty() && s.back() == ' ') s.pop_back(); while (!s.empty() && s.front() == ' ') s.erase(s.begin()); };
  trim(title); trim(artist);
}

void lookup(uint64_t gen, std::string title, std::string artist, std::string kind, uint32_t duration_ms) {
  if (kind == "video") clean(title, artist);
  std::vector<std::pair<uint32_t, std::string>> lines;
  const unsigned secs = duration_ms / 1000;
  // exact match first (title, artist, length), then a search close in length
  json j = json::parse(get("/api/get?track_name=" + enc(title) + "&artist_name=" + enc(artist) + (secs ? "&duration=" + std::to_string(secs) : "")), nullptr, false);
  if (j.is_object() && jv(j, "syncedLyrics", json()).is_string()) lines = parse_lrc(j["syncedLyrics"].get<std::string>());
  if (lines.empty()) {
    json r = json::parse(get("/api/search?track_name=" + enc(title) + "&artist_name=" + enc(artist)), nullptr, false);
    if (r.is_array())
      for (const auto& x : r) {
        if (!jv(x, "syncedLyrics", json()).is_string()) continue;
        const double d = jv(x, "duration", 0.0);
        if (secs && d > 0 && std::abs(d - secs) > 4) continue;
        lines = parse_lrc(x["syncedLyrics"].get<std::string>());
        if (!lines.empty()) break;
      }
  }
  host::log("media: lyrics for \"%s\" by \"%s\": %zu lines", title.c_str(), artist.c_str(), lines.size());
  std::lock_guard<std::mutex> lk(g_mu);
  if (gen != g_generation) return;
  g_lines = std::move(lines);
  g_found = !g_lines.empty();
}
}  // namespace

void set_enabled(bool on) { g_on.store(on); }
bool enabled() { return g_on.load(); }

Line at(const std::string& title, const std::string& artist, const std::string& kind, uint32_t duration_ms, uint32_t position_ms) {
  Line out;
  if (!g_on.load() || title.empty() || kind == "episode") return out;
  const std::string key = title + "|" + artist + "|" + std::to_string(duration_ms / 2000);   // lengths read a second apart are one song
  std::lock_guard<std::mutex> lk(g_mu);
  if (key != g_key) {
    g_key = key;
    g_lines.clear();
    g_found = false;
    const uint64_t gen = ++g_generation;
    std::thread(lookup, gen, title, artist, kind, duration_ms).detach();
    return out;
  }
  out.found = g_found;
  if (g_lines.empty()) return out;
  const uint32_t t = position_ms + 150;   // a touch early, as lyric apps show them
  auto it = std::upper_bound(g_lines.begin(), g_lines.end(), t, [](uint32_t v, const auto& l) { return v < l.first; });
  if (it == g_lines.begin()) { out.next = g_lines.front().second; return out; }
  out.now = std::prev(it)->second;
  out.start_ms = std::prev(it)->first;
  out.end_ms = it != g_lines.end() ? it->first : out.start_ms + 5000;
  out.at_ms = t;
  if (it != g_lines.end()) out.next = it->second;
  return out;
}
}  // namespace host::media::lyrics
