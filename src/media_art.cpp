// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_art.h"
#include "media_json.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

namespace host::media::art {
namespace {
std::mutex g_mu;
std::string g_key;
std::vector<uint8_t> g_bytes;
uint64_t g_id = 0, g_generation = 0;

#ifdef _WIN32
std::wstring wide(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}
// GET https://<host><path>, the body ("" on failure), at most 4 MB.
std::string get(const std::string& host, const std::string& path) {
  std::string out;
  HINTERNET s = WinHttpOpen(L"MeleeUnlocked (cover art)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!s) return out;
  WinHttpSetTimeouts(s, 5000, 5000, 8000, 8000);
  if (HINTERNET c = WinHttpConnect(s, wide(host).c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0)) {
    if (HINTERNET r = WinHttpOpenRequest(c, L"GET", wide(path).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
      DWORD status = 0, size = sizeof status;
      if (WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr) &&
          WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) &&
          status == 200) {
        char buf[16384]; DWORD got = 0;
        while (WinHttpReadData(r, buf, sizeof buf, &got) && got && out.size() < (4u << 20)) out.append(buf, got);
      }
      WinHttpCloseHandle(r);
    }
    WinHttpCloseHandle(c);
  }
  WinHttpCloseHandle(s);
  return out;
}
#else
std::string get(const std::string&, const std::string&) { return {}; }   // Linux: not yet (no HTTP client there)
#endif

std::string enc(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') o.push_back((char)c);
    else if (c == ' ') o.push_back('+');
    else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); o += b; }
  }
  return o;
}
std::string lower(std::string s) { for (char& c : s) c = (char)std::tolower((unsigned char)c); return s; }

void lookup(uint64_t gen, std::string title, std::string artist) {
  const std::string body = get("itunes.apple.com", "/search?entity=song&limit=5&term=" + enc(artist + " " + title));
  const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
  std::string url;
  if (j.is_object() && j.count("results") && j["results"].is_array()) {
    // The first result whose artist matches (a cover song by someone else is not this one), else the first.
    for (const auto& r : j["results"]) {
      const std::string a = jv(r, "artistName", ""), u = jv(r, "artworkUrl100", "");
      if (u.empty()) continue;
      if (url.empty()) url = u;
      if (!artist.empty() && lower(a).find(lower(artist)) != std::string::npos) { url = u; break; }
    }
  }
  std::vector<uint8_t> bytes;
  if (url.rfind("https://", 0) == 0) {
    const size_t at = url.find("100x100");
    if (at != std::string::npos) url.replace(at, 7, "600x600");
    const std::string rest = url.substr(8);
    const size_t slash = rest.find('/');
    if (slash != std::string::npos) {
      const std::string img = get(rest.substr(0, slash), rest.substr(slash));
      bytes.assign(img.begin(), img.end());
    }
  }
  std::lock_guard<std::mutex> lk(g_mu);
  if (gen != g_generation) return;   // another song since
  g_bytes = std::move(bytes);
  ++g_id;
}
}  // namespace

std::vector<uint8_t> sharp(const std::string& title, const std::string& artist, uint64_t* id) {
  std::lock_guard<std::mutex> lk(g_mu);
  const std::string key = title + "|" + artist;
  if (title.empty()) { if (id) *id = 0; return {}; }
  if (key != g_key) {
    g_key = key;
    g_bytes.clear();
    ++g_id;
    std::thread(lookup, ++g_generation, title, artist).detach();
  }
  if (id) *id = g_id;
  return g_bytes;
}
}  // namespace host::media::art
