// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_native.h"

#ifdef _WIN32
#include <windows.h>
#include <urlmon.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <nlohmann/json.hpp>
#include "media_json.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "urlmon.lib")

using Microsoft::WRL::ComPtr;
using json = nlohmann::json;

namespace launcher::media_native {
namespace {

std::wstring wide(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

// A page or file (capped), "" on failure.
std::string fetch(const std::string& url, size_t cap) {
  IStream* st = nullptr;
  std::string out;
  if (FAILED(URLOpenBlockingStreamW(nullptr, wide(url).c_str(), &st, 0, nullptr)) || !st) return out;
  char buf[32768]; ULONG got = 0;
  while (SUCCEEDED(st->Read(buf, sizeof buf, &got)) && got && out.size() < cap) out.append(buf, got);
  st->Release();
  return out;
}

std::string url_encode(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') o.push_back((char)c);
    else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); o += b; }
  }
  return o;
}

// XML text: CDATA and the common entities undone.
std::string xml_text(std::string s) {
  if (s.rfind("<![CDATA[", 0) == 0) { s = s.substr(9); const size_t e = s.rfind("]]>"); if (e != std::string::npos) s.resize(e); }
  static const std::pair<const char*, const char*> ents[] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&#39;", "'"}, {"&#8217;", "\xE2\x80\x99"}};
  for (const auto& [a, b] : ents) for (size_t p; (p = s.find(a)) != std::string::npos;) s.replace(p, std::strlen(a), b);
  return s;
}

// Names compared as letters and digits only, lower case (quotes, dashes and spaces differ between Spotify and feeds).
std::string norm(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x80) { if (std::isalnum(c)) o.push_back((char)std::tolower(c)); }
    else if ((c & 0xE0) == 0xC0 || (c & 0xF0) == 0xE0 || (c & 0xF8) == 0xF0) {
      // UTF-8: letters beyond ASCII kept as they are; punctuation (U+2000 to U+206F) dropped
      const size_t n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;
      if (!(n == 3 && c == 0xE2 && i + 1 < s.size() && (unsigned char)s[i + 1] == 0x80)) o.append(s, i, n);
      i += n - 1;
    }
  }
  return o;
}

std::mutex g_cache_mu;
std::map<std::string, Episode> g_cache;

// ---- the player: Media Foundation's media engine, sound only ----
class Notify : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFMediaEngineNotify> {
 public:
  std::atomic<bool> buffering{false}, ended{false};
  std::atomic<int> error{0};
  STDMETHODIMP EventNotify(DWORD event, DWORD_PTR p1, DWORD) override {
    switch (event) {
      case MF_MEDIA_ENGINE_EVENT_WAITING: case MF_MEDIA_ENGINE_EVENT_LOADSTART: case MF_MEDIA_ENGINE_EVENT_SEEKING: buffering = true; break;
      case MF_MEDIA_ENGINE_EVENT_PLAYING: case MF_MEDIA_ENGINE_EVENT_CANPLAY: case MF_MEDIA_ENGINE_EVENT_SEEKED: buffering = false; break;
      case MF_MEDIA_ENGINE_EVENT_ENDED: ended = true; buffering = false; break;
      case MF_MEDIA_ENGINE_EVENT_ERROR: error = (int)p1; buffering = false; break;
      default: break;
    }
    return S_OK;
  }
};

std::mutex g_mu;
bool g_mf = false;
ComPtr<IMFMediaEngine> g_engine;
ComPtr<Notify> g_notify;
uint32_t g_start_ms = 0;      // where to start once the engine knows the length
bool g_start_pending = false;

}  // namespace

Names spotify_names(const std::string& kind, const std::string& id) {
  Names n;
  if (kind != "track" && kind != "episode") return n;
  for (char c : id) if (!std::isalnum((unsigned char)c)) return n;
  const std::string page = fetch("https://open.spotify.com/embed/" + kind + "/" + id, 4u << 20);
  const size_t a = page.find("<script id=\"__NEXT_DATA__\" type=\"application/json\">");
  if (a == std::string::npos) return n;
  const size_t b = page.find("</script>", a);
  json d = json::parse(page.substr(a + 51, b - a - 51), nullptr, false);
  try {
    const json& ent = d["props"]["pageProps"]["state"]["data"]["entity"];
    n.title = jv(ent, "name", "");
    n.subtitle = jv(ent, "subtitle", "");
    if (n.subtitle.empty() && ent.count("artists") && ent["artists"].is_array() && !ent["artists"].empty()) {
      for (const auto& ar : ent["artists"]) { if (!n.subtitle.empty()) n.subtitle += ", "; n.subtitle += jv(ar, "name", ""); }
    }
    n.duration_ms = jv(ent, "duration", 0u);
  } catch (...) {}
  return n;
}

Episode resolve(const std::string& id) {
  {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    auto it = g_cache.find(id);
    if (it != g_cache.end()) return it->second;
  }
  Episode e;
  e.id = id;
  auto done = [&]() { std::lock_guard<std::mutex> lk(g_cache_mu); g_cache[id] = e; return e; };
  // 1. Spotify's embed page: the episode's name, its show, its length and the show's cover.
  const std::string page = fetch("https://open.spotify.com/embed/episode/" + id, 4u << 20);
  const size_t a = page.find("<script id=\"__NEXT_DATA__\" type=\"application/json\">");
  if (a == std::string::npos) { e.why = "no embed data"; return done(); }
  const size_t b = page.find("</script>", a);
  json d = json::parse(page.substr(a + 51, b - a - 51), nullptr, false);
  try {
    const json& ent = d["props"]["pageProps"]["state"]["data"]["entity"];
    e.title = jv(ent, "name", "");
    e.show = jv(ent, "subtitle", "");
    e.duration_ms = jv(ent, "duration", 0u);
    if (ent.count("relatedEntityCoverArt") && ent["relatedEntityCoverArt"].is_array() && !ent["relatedEntityCoverArt"].empty())
      e.art = jv(ent["relatedEntityCoverArt"][std::min<size_t>(1, ent["relatedEntityCoverArt"].size() - 1)], "url", "");
  } catch (...) {}
  if (e.title.empty() || e.show.empty()) { e.why = "no names in the embed data"; return done(); }
  // 2. Apple's open podcast directory: the show's feed (the same name, else the first answer).
  json found = json::parse(fetch("https://itunes.apple.com/search?media=podcast&entity=podcast&limit=8&term=" + url_encode(e.show), 1u << 20), nullptr, false);
  std::vector<std::string> feeds;
  if (found.is_object() && found.count("results") && found["results"].is_array()) {
    for (const auto& r : found["results"]) if (norm(jv(r, "collectionName", "")) == norm(e.show) && !jv(r, "feedUrl", "").empty()) feeds.push_back(jv(r, "feedUrl", ""));
  }
  if (feeds.empty()) { e.why = "no open feed for \"" + e.show + "\" (a Spotify-only show)"; return done(); }
  // 3. The feed: the episode of the same name (or, failing that, the same length within 2 s and a shared start).
  const std::string want = norm(e.title);
  for (const std::string& feed_url : feeds) {
    if (feed_url.rfind("https://", 0) != 0 && feed_url.rfind("http://", 0) != 0) continue;
    const std::string feed = fetch(feed_url, 40u << 20);
    for (size_t p = 0; (p = feed.find("<item", p)) != std::string::npos;) {
      const size_t q = feed.find("</item>", p);
      if (q == std::string::npos) break;
      const std::string item = feed.substr(p, q - p);
      p = q;
      const size_t t0 = item.find("<title>"), t1 = item.find("</title>");
      if (t0 == std::string::npos || t1 == std::string::npos) continue;
      if (norm(xml_text(item.substr(t0 + 7, t1 - t0 - 7))) != want) continue;
      const size_t en = item.find("<enclosure");
      if (en == std::string::npos) continue;
      const size_t u0 = item.find("url=\"", en), u1 = u0 == std::string::npos ? u0 : item.find('"', u0 + 5);
      if (u0 == std::string::npos || u1 == std::string::npos) continue;
      const std::string url = xml_text(item.substr(u0 + 5, u1 - u0 - 5));
      if (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0) { e.audio = url; return done(); }
    }
  }
  e.why = "the episode is not in the show's open feed";
  return done();
}

bool open(const std::string& url, uint32_t position_ms, bool play_now, bool muted) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_mf) { if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false; g_mf = true; }
  if (g_engine) { g_engine->Shutdown(); g_engine.Reset(); }
  ComPtr<IMFMediaEngineClassFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return false;
  ComPtr<IMFAttributes> attrs;
  if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
  g_notify = Microsoft::WRL::Make<Notify>();
  attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, g_notify.Get());
  if (FAILED(factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attrs.Get(), &g_engine))) return false;
  g_engine->SetMuted(muted ? TRUE : FALSE);
  g_engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  BSTR src = SysAllocString(wide(url).c_str());
  const HRESULT hr = g_engine->SetSource(src);
  SysFreeString(src);
  if (FAILED(hr)) { g_engine->Shutdown(); g_engine.Reset(); return false; }
  g_notify->buffering = true;
  g_start_ms = position_ms;
  g_start_pending = position_ms > 0;
  if (g_start_pending) g_engine->SetCurrentTime(position_ms / 1000.0);   // honoured once the length is known
  if (play_now) g_engine->Play();
  return true;
}
bool active() { std::lock_guard<std::mutex> lk(g_mu); return (bool)g_engine; }
void play() { std::lock_guard<std::mutex> lk(g_mu); if (g_engine) { if (g_notify) g_notify->ended = false; g_engine->Play(); } }
void pause() { std::lock_guard<std::mutex> lk(g_mu); if (g_engine) g_engine->Pause(); }
void seek(uint32_t ms) { std::lock_guard<std::mutex> lk(g_mu); if (g_engine) { if (g_notify) g_notify->ended = false; g_engine->SetCurrentTime(ms / 1000.0); } }
void rate(double r) { std::lock_guard<std::mutex> lk(g_mu); if (g_engine) g_engine->SetPlaybackRate(r); }
void volume(int percent) { std::lock_guard<std::mutex> lk(g_mu); if (g_engine) g_engine->SetVolume(std::clamp(percent, 0, 100) / 100.0); }
void stop() { std::lock_guard<std::mutex> lk(g_mu); if (g_engine) { g_engine->Shutdown(); g_engine.Reset(); } g_notify.Reset(); }
State state() {
  std::lock_guard<std::mutex> lk(g_mu);
  State s;
  if (!g_engine) return s;
  const double dur = g_engine->GetDuration();
  // the start spot, once the engine can seek (its length known)
  if (g_start_pending && dur > 0 && std::isfinite(dur)) { g_engine->SetCurrentTime(g_start_ms / 1000.0); g_start_pending = false; }
  const double at = g_engine->GetCurrentTime();
  s.duration_ms = dur > 0 && std::isfinite(dur) ? (uint32_t)(dur * 1000) : 0;
  s.position_ms = at > 0 && std::isfinite(at) ? (uint32_t)(at * 1000) : 0;
  s.ended = g_notify && g_notify->ended.load();
  s.playing = !g_engine->IsPaused() && !s.ended;
  s.buffering = g_notify && g_notify->buffering.load();
  if (g_notify && g_notify->error.load()) s.error = "native:" + std::to_string(g_notify->error.load());
  return s;
}
}  // namespace launcher::media_native

#else
namespace launcher::media_native {
Names spotify_names(const std::string&, const std::string&) { return {}; }
Episode resolve(const std::string& id) { Episode e; e.id = id; e.why = "not on this system"; return e; }
bool open(const std::string&, uint32_t, bool, bool) { return false; }
bool active() { return false; }
void play() {}
void pause() {}
void seek(uint32_t) {}
void rate(double) {}
void volume(int) {}
void stop() {}
State state() { return {}; }
}  // namespace launcher::media_native
#endif
