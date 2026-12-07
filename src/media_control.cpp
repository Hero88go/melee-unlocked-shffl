// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_control.h"

#include "media_sync.h"
#include "media_system.h"
#include "media_lyrics.h"
#include "test_env.h"
#include "mu_plugin.h"   // MU_MEDIA_KEY_PAD

#include <nlohmann/json.hpp>
#include "media_json.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <random>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace host {
void log(const char* fmt, ...);   // host.h
void* window_native();            // window.h: the game window (HWND)
uint32_t retrace_count();         // host.h
}
std::wstring plugin_dir();        // plugin_main.cpp: Mods/Plugins/SHFFL

namespace host::media {
namespace {
using json = nlohmann::json;
namespace msync = ::media::sync;

uint64_t now_ms() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- shared state (g_mu) ----
std::mutex g_mu;
struct WindowState {
  std::string service, kind, id, title, artist;
  uint32_t position_ms = 0, duration_ms = 0;
  bool playing = false, buffering = false;
  uint64_t at_ms = 0;
  std::string error;
};
struct ApiState {
  bool ok = false;
  std::string kind, id, title, artist, device;
  uint32_t position_ms = 0, duration_ms = 0;
  bool playing = false;
  uint64_t at_ms = 0;
  int volume = -1;
};
WindowState g_win;
ApiState g_api;
system::Session g_sys;
bool g_spotify_open = false;
bool g_window_running = false, g_window_ready = false, g_window_failed = false, g_browsing = false;
bool g_spotify_connected = false;
std::vector<Result> g_results;
bool g_searching = false;
std::deque<std::string> g_out;            // commands for the window, in order
std::deque<std::pair<std::string, json>> g_api_out;   // Spotify app remote ops
std::deque<system::Op> g_sys_out;
std::deque<uint32_t> g_sys_seek;
Source g_choice = Source::Auto;
View g_view = View::Audio;
int g_small[4] = {0, 0, 0, 0}, g_big[4] = {0, 0, 0, 0};
bool g_moved = false;
int g_moved_rect[4] = {0, 0, 0, 0};
std::atomic<int> g_volume{100};
std::atomic<int> g_quality{720};
std::atomic<bool> g_captions{false};
std::string g_caption_text;   // under g_mu
std::atomic<int> g_duck{1};
std::atomic<float> g_gain{1.0f};
std::atomic<bool> g_hidden{false};
std::atomic<bool> g_run{false};
std::thread g_thread;
// A thread still running at exit would end the program with std::terminate: stopped first (its loop wakes
// every 50 ms).
struct StopAtExit { ~StopAtExit(); } g_stop_at_exit;
bool g_wants_window = false;              // something asked for the window: start it
// Owner 11-26 "keep optimizing": the browser holds 600 to 800 MB while open. After kIdleCloseMs with nothing playing
// (and no browsing, no room session) it closes; what was loaded stays shown, paused, and Play loads it again there.
const uint64_t kIdleCloseMs = host::test_env::getenv("MELEE_TEST_MEDIA_IDLE_MS") ? (uint64_t)std::atoll(host::test_env::getenv("MELEE_TEST_MEDIA_IDLE_MS")) : 3 * 60 * 1000;
uint64_t g_idle_since = 0;
bool g_idle_closed = false;
std::string g_jam_clip;                   // a Jam invite on the clipboard (Spotify), "" none
bool g_spotify_window_known = false;      // Windows' media controls list the Spotify app
Queue g_queue;
enum class ListThen : uint8_t { Replace, Append };
ListThen g_list_then = ListThen::Replace;
std::string g_list_start;                 // the video a watch link with list= starts at
bool g_win_shuffle = false;               // the window's queue: shuffle and repeat (0 off, 1 the song, 2 the list)
int g_win_repeat = 0;
bool g_advance = false;                   // the song in the window ended: the worker moves the queue on
bool g_win_was_playing = false;
std::vector<uint8_t> g_win_cover, g_sys_cover;   // the window's cover (downloaded) and Windows' (from the app)
uint64_t g_win_cover_id = 0, g_sys_cover_id = 0;
std::string g_win_cover_url;
std::string g_watch_title;                // watch_here(): the browser's video, found by its title
uint32_t g_watch_pos = 0;
uint64_t g_watch_until = 0;
bool g_watch_go = false;

// ---- Together (game thread, g_mu) ----
msync::Session g_session;
Link g_link;
std::deque<std::vector<uint8_t>> g_send;  // to the room, flushed on the game thread
struct Inbound { int kind; uint8_t from; std::vector<uint8_t> data; };
std::deque<Inbound> g_in;
std::deque<std::pair<int, uint8_t>> g_left;

Source resolve_locked() {
  if (g_choice != Source::Auto) return g_choice;
  // Auto follows what plays now (owner 12-06: Spotify playing should show without opening the page and picking it):
  // the media window when it plays, else whatever Windows says is playing (the Spotify app first), then what is open.
  if (!g_win.id.empty() && g_win.playing) return Source::Window;
  if (g_sys.found && g_sys.playing) return g_sys.spotify ? Source::SpotifyApp : Source::Other;
  if (!g_win.id.empty()) return Source::Window;
  if (g_spotify_open) return Source::SpotifyApp;
  if (g_sys.found) return Source::Other;
  return Source::Window;
}
bool playing_locked() {
  switch (resolve_locked()) {
    case Source::Window: return g_win.playing;
    case Source::SpotifyApp: return g_api.ok ? g_api.playing : (g_sys.spotify && g_sys.playing);
    case Source::Other: return g_sys.playing;
    case Source::Auto: break;
  }
  return false;
}

void queue_window(const json& j) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_wants_window = true;
  if (g_out.size() < 64) g_out.push_back(j.dump());
}

#ifdef _WIN32
HWND g_host = nullptr;          // this side's message window (the media window reports to it)
HWND g_media = nullptr;         // the media window
HANDLE g_proc = nullptr;
constexpr ULONG_PTR kCommand = 1, kReport = 2;

std::wstring exe_dir() {
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring d = exe; d.resize(d.find_last_of(L"\\/"));
  return d;
}
std::wstring widen(const std::string& s) {
  if (s.empty()) return {};
  std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
  return w;
}
// The media window's browser profile. Tests (MELEE_TEST_MEDIA_DATA) give each game on one PC its own, as two
// players' PCs have: Spotify plays in one place per profile.
std::wstring data_dir() {
  if (const char* t = host::test_env::getenv("MELEE_TEST_MEDIA_DATA")) return widen(t);
  return exe_dir() + L"\\User\\MediaWeb";
}

// The media window: as a mod, its own exe in the plugin's folder (Mods/Plugins/SHFFL/MeleeUnlockedMedia.exe,
// the launcher's --media-window mode by itself). It runs in the game's folder, as the launcher's did.
std::wstring launcher_exe() {
  const std::wstring p = plugin_dir() + L"\\MeleeUnlockedMedia.exe";
  if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
  return {};
}

bool window_alive() {
  if (!g_proc) return false;
  DWORD code = 0;
  if (GetExitCodeProcess(g_proc, &code) && code == STILL_ACTIVE) return true;
  CloseHandle(g_proc);
  g_proc = nullptr;
  g_media = nullptr;
  return false;
}

void start_window() {
  if (window_alive()) return;
  const std::wstring exe = launcher_exe();
  if (exe.empty()) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_window_failed) host::log("media: no launcher beside the game: the media window cannot start");
    g_window_failed = true;
    return;
  }
  // Hidden test runs (the game's window not showing, or a media test): never seen, never heard.
  bool hidden = g_hidden.load();
  if (void* w = host::window_native()) hidden = hidden || !IsWindowVisible((HWND)w);
  std::wstring cmd = L"\"" + exe + L"\" --media-window --owner " + std::to_wstring((long long)(intptr_t)g_host) +
                     L" --parent " + std::to_wstring(GetCurrentProcessId()) + L" --data \"" + data_dir() + L"\"";
  if (hidden) cmd += L" --hidden-test";
  STARTUPINFOW si{sizeof si}; PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, BELOW_NORMAL_PRIORITY_CLASS, nullptr, exe_dir().c_str(), &si, &pi)) {
    host::log("media: the media window did not start (error %lu)", (unsigned long)GetLastError());
    std::lock_guard<std::mutex> lk(g_mu);
    g_window_failed = true;
    return;
  }
  CloseHandle(pi.hThread);
  g_proc = pi.hProcess;
  host::log("media: media window started (pid %lu)%s", (unsigned long)pi.dwProcessId, hidden ? ", hidden" : "");
  std::lock_guard<std::mutex> lk(g_mu);
  g_window_running = true;
}

// false: not delivered (the caller keeps it for the next pass). SMTO_NORMAL: while it waits, this thread still takes
// the window's own reports; with SMTO_BLOCK on both sides a report and a command crossing each other both timed out
// and the command was lost (11-27: a view change never reached the window).
bool send_to_window(const std::string& s) {
  if (!g_media) return false;
  COPYDATASTRUCT cds{kCommand, (DWORD)s.size(), (void*)s.data()};
  DWORD_PTR r = 0;
  return SendMessageTimeoutW(g_media, WM_COPYDATA, (WPARAM)g_host, (LPARAM)&cds, SMTO_ABORTIFHUNG | SMTO_NORMAL, 1000, &r) != 0;
}

bool spotify_running() {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W pe{sizeof pe};
  bool found = false;
  for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe)) found = _wcsicmp(pe.szExeFile, L"Spotify.exe") == 0;
  CloseHandle(snap);
  return found;
}

// A Windows audio session's volume, by process (the Spotify app). -1: none found.
int process_volume(const wchar_t* exe_name, int set_percent) {
  using Microsoft::WRL::ComPtr;
  std::vector<DWORD> pids;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return -1;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    if (_wcsicmp(pe.szExeFile, exe_name) == 0) pids.push_back(pe.th32ProcessID);
  CloseHandle(snap);
  if (pids.empty()) return -1;
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return -1;
  ComPtr<IMMDevice> dev;
  if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return -1;
  ComPtr<IAudioSessionManager2> mgr;
  if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf()))) return -1;
  ComPtr<IAudioSessionEnumerator> list;
  if (FAILED(mgr->GetSessionEnumerator(&list))) return -1;
  int n = 0, found = -1;
  list->GetCount(&n);
  for (int i = 0; i < n; ++i) {
    ComPtr<IAudioSessionControl> c; ComPtr<IAudioSessionControl2> c2; DWORD pid = 0;
    if (FAILED(list->GetSession(i, &c)) || FAILED(c.As(&c2)) || FAILED(c2->GetProcessId(&pid))) continue;
    if (std::find(pids.begin(), pids.end(), pid) == pids.end()) continue;
    ComPtr<ISimpleAudioVolume> v;
    if (FAILED(c.As(&v))) continue;
    if (set_percent >= 0) v->SetMasterVolume(set_percent / 100.0f, nullptr);
    float f = 0; v->GetMasterVolume(&f);
    found = (int)std::lround(f * 100.0f);
  }
  return found;
}

void on_report(const std::string& s) {
  json j = json::parse(s, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return;
  const std::string t = jv(j, "t", "");
  std::lock_guard<std::mutex> lk(g_mu);
  if (t == "state") {
    g_window_ready = true;
    g_win.service = jv(j, "service", "");
    g_win.kind = jv(j, "kind", "");
    g_win.id = jv(j, "id", "");
    g_win.title = jv(j, "title", "");
    g_win.artist = jv(j, "artist", "");
    g_win.position_ms = (uint32_t)std::max<int64_t>(0, jv(j, "pos", (int64_t)0));
    g_win.duration_ms = (uint32_t)std::max<int64_t>(0, jv(j, "dur", (int64_t)0));
    g_win.playing = jv(j, "playing", false);
    g_win.buffering = jv(j, "buffering", false);
    g_win.error = jv(j, "err", "");
    g_win.at_ms = now_ms();
    // The end of a song: it played, and now stands at its end. The worker plays the next one in the queue.
    const bool at_end = g_win.duration_ms && g_win.position_ms + 1500 >= g_win.duration_ms && !g_win.playing && !g_win.buffering;
    if (at_end && g_win_was_playing && g_queue.current >= 0 && g_queue.current < (int)g_queue.items.size() &&
        g_queue.items[g_queue.current].id == g_win.id && g_session.role() != msync::Role::Following)
      g_advance = true;
    g_win_was_playing = g_win.playing && !at_end;
  } else if (t == "cc") {
    g_caption_text = jv(j, "text", "");
  } else if (t == "ready" || t == "hello") {
    g_window_ready = true;
  } else if (t == "mode") {
    g_browsing = jv(j, "mode", "") == "browse";
  } else if (t == "spotify") {
    g_spotify_connected = jv(j, "signed_in", false);
  } else if (t == "picked") {
    // A pick in browse: played in the window, small, the way it was asked.
    json load = {{"cmd", "load"}, {"service", jv(j, "service", "")}, {"kind", jv(j, "kind", "")}, {"id", jv(j, "id", "")}, {"pos", 0}, {"play", true}};
    g_out.push_back(load.dump());
    if (g_choice != Source::Auto) g_choice = Source::Window;
    {
      const Result r{jv(j, "service", ""), jv(j, "kind", ""), jv(j, "id", ""), "", "", ""};
      const int at = std::min<int>(g_queue.current < 0 ? 0 : g_queue.current + 1, (int)g_queue.items.size());
      g_queue.items.insert(g_queue.items.begin() + at, r);
      g_queue.current = at;
    }
    if (g_view == View::Audio && jv(j, "service", "") == "youtube") g_view = View::Small;   // a video picked to be watched
    json mode = {{"cmd", "mode"}, {"mode", g_view == View::Small ? "mini" : g_view == View::Big ? "big" : "audio"}};
    const int* r = g_view == View::Big ? g_big : g_small;
    if (g_view != View::Audio && r[2] > r[0]) mode["rect"] = {r[0], r[1], r[2], r[3]};
    g_out.push_back(mode.dump());
    host::log("media: picked %s %s", jv(j, "service", "").c_str(), jv(j, "id", "").c_str());
  } else if (t == "results") {
    if (g_watch_until && now_ms() < g_watch_until) g_watch_go = true;   // watch_here(): the worker plays the match
    g_results.clear();
    for (const auto& it : jv(j, "items", json::array()))
      g_results.push_back({jv(it, "service", ""), jv(it, "kind", ""), jv(it, "id", ""), jv(it, "title", ""), jv(it, "sub", ""), jv(it, "len", "")});
    g_searching = false;
  } else if (t == "list") {
    std::vector<Result> items;
    for (const auto& it : jv(j, "items", json::array()))
      items.push_back({jv(it, "service", ""), jv(it, "kind", ""), jv(it, "id", ""), jv(it, "title", ""), jv(it, "sub", ""), jv(it, "len", "")});
    g_queue.loading = false;
    host::log("media: list \"%s\": %zu song(s)", jv(j, "name", "").c_str(), items.size());
    if (items.empty()) return;
    if (g_list_then == ListThen::Append) {
      g_queue.items.insert(g_queue.items.end(), items.begin(), items.end());
      return;
    }
    g_queue.name = jv(j, "name", "");
    g_queue.items = std::move(items);
    int start = 0;
    for (size_t i = 0; i < g_queue.items.size(); ++i) if (!g_list_start.empty() && g_queue.items[i].id == g_list_start) start = (int)i;
    g_queue.current = start;
    const Result& r = g_queue.items[start];
    g_out.push_back(json({{"cmd", "load"}, {"service", r.service}, {"kind", r.kind}, {"id", r.id}, {"pos", 0}, {"play", true}, {"title", r.title}}).dump());
    if (g_choice != Source::Auto) g_choice = Source::Window;
  } else if (t == "rect") {
    const auto r = jv(j, "rect", json::array());
    if (r.size() == 4) { for (int i = 0; i < 4; ++i) g_moved_rect[i] = r[i].is_number() ? r[i].get<int>() : 0; g_moved = true; }
  } else if (t == "api") {
    const std::string op = jv(j, "op", "");
    const int status = jv(j, "status", 0);
    if (op == "state") {
      if (status == 200 && j["body"].is_object()) {
        const json& b = j["body"];
        const json& item = jv(b, "item", json());
        g_api.ok = true;
        g_api.playing = jv(b, "is_playing", false);
        g_api.position_ms = (uint32_t)std::max<int64_t>(0, jv(b, "progress_ms", (int64_t)0));
        g_api.at_ms = now_ms();
        if (item.is_object()) {
          g_api.id = jv(item, "id", "");
          g_api.kind = jv(item, "type", "track");
          g_api.title = jv(item, "name", "");
          g_api.duration_ms = (uint32_t)std::max<int64_t>(0, jv(item, "duration_ms", (int64_t)0));
          const json artists = jv(item, "artists", json::array());
          g_api.artist = artists.is_array() && !artists.empty() ? jv(artists[0], "name", "") : jv(jv(item, "show", json::object()), "name", "");
        }
        const json dev = jv(b, "device", json());
        if (dev.is_object()) { g_api.device = jv(dev, "name", ""); g_api.volume = jv(dev, "volume_percent", -1); }
      } else if (status == 204) {
        g_api.ok = true;   // answered: nothing playing anywhere
        g_api.playing = false;
        g_api.id.clear();
      } else {
        if (g_api.ok) host::log("media: Spotify's remote stopped answering (status %d): Windows' media controls carry on", status);
        g_api.ok = false;
      }
    } else if (op == "search" && status == 200 && j["body"].is_object()) {
      g_results.clear();
      for (const char* key : {"tracks", "episodes"}) {
        const json list = jv(jv(j["body"], key, json::object()), "items", json::array());
        for (const auto& it : list) {
          if (!it.is_object()) continue;
          std::string sub;
          const json artists = jv(it, "artists", json::array());
          if (artists.is_array() && !artists.empty()) sub = jv(artists[0], "name", "");
          const int64_t ms = jv(it, "duration_ms", (int64_t)0);
          char len[16]; std::snprintf(len, sizeof len, "%d:%02d", (int)(ms / 60000), (int)(ms / 1000 % 60));
          g_results.push_back({"spotify", jv(it, "type", "track"), jv(it, "id", ""), jv(it, "name", ""), sub, len});
        }
      }
      g_searching = false;
    } else if (status != 200 && status != 202 && status != 204) {
      host::log("media: Spotify remote %s answered %d", op.c_str(), status);
    }
  } else if (t == "art") {
    // The player's cover, downloaded by the media window.
    const std::string b64 = jv(j, "b64", "");
    static const std::string k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> out; out.reserve(b64.size() * 3 / 4);
    uint32_t acc = 0; int bits = 0;
    for (char c : b64) {
      const size_t v = k.find(c);
      if (v == std::string::npos) continue;
      acc = acc << 6 | (uint32_t)v; bits += 6;
      if (bits >= 8) { bits -= 8; out.push_back((uint8_t)(acc >> bits)); }
    }
    if (!out.empty()) { g_win_cover = std::move(out); g_win_cover_url = jv(j, "url", ""); ++g_win_cover_id; }
  } else if (t == "diag") {
    host::log("media: window: %s", jv(j, "line", "").substr(0, 300).c_str());
  } else if (t == "fatal") {
    g_window_failed = true;
    host::log("media: the media window reports %s", jv(j, "error", "").c_str());
  } else if (t == "error") {
    host::log("media: player error %s", s.c_str());
  }
}

LRESULT CALLBACK host_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_COPYDATA) {
    const auto* cds = (const COPYDATASTRUCT*)l;
    if (cds && cds->dwData == kReport && cds->cbData < (1u << 20)) {
      // Only from our own media window (its process is the one this game started).
      DWORD pid = 0;
      GetWindowThreadProcessId((HWND)w, &pid);
      if (g_proc && pid == GetProcessId(g_proc)) {
        g_media = (HWND)w;
        on_report(std::string((const char*)cds->lpData, cds->cbData));
      }
    }
    return TRUE;
  }
  return DefWindowProcW(h, m, w, l);
}

// The clipboard, for a Jam invite the player copied in Spotify (offered as "Share Jam with the room";
// read here, never sent anywhere until the player presses that).
void watch_clipboard() {
  static DWORD seq = 0;
  const DWORD now = GetClipboardSequenceNumber();
  if (now == seq) return;
  seq = now;
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(nullptr)) return;
  std::string text;
  if (HANDLE hdata = GetClipboardData(CF_UNICODETEXT)) {
    if (const wchar_t* p = (const wchar_t*)GlobalLock(hdata)) {
      const size_t n = wcsnlen(p, 512);
      if (n < 512) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, p, (int)n, nullptr, 0, nullptr, nullptr);
        text.resize(bytes > 0 ? bytes : 0);
        if (bytes > 0) WideCharToMultiByte(CP_UTF8, 0, p, (int)n, text.data(), bytes, nullptr, nullptr);
      }
      GlobalUnlock(hdata);
    }
  }
  CloseClipboard();
  msync::Service s; msync::Kind k; std::string id;
  const bool jam = msync::parse_link(text, &s, &k, &id) && (k == msync::Kind::JamLink || k == msync::Kind::Session);
  std::lock_guard<std::mutex> lk(g_mu);
  g_jam_clip = jam ? text : std::string();
}

void sys_op(system::Op op, uint32_t ms);
bool spotify_running();
// Owner 11-24: the Spotify slider "only takes effect when I let go". Its own thread now, which keeps the app's audio
// sessions (found again every 3 s) and applies each change within 15 ms of the slider moving.
std::atomic<bool> g_volume_target_spotify{false};
std::thread g_volume_thread;
void volume_worker() {
  using Microsoft::WRL::ComPtr;
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  std::vector<ComPtr<ISimpleAudioVolume>> sessions;
  uint64_t found_at = 0;
  int applied = -1;
  while (g_run.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    if (!g_volume_target_spotify.load()) { applied = -1; continue; }
    const int v = g_volume.load();
    const uint64_t t = now_ms();
    if (sessions.empty() || t - found_at > 3000) {
      sessions.clear();
      found_at = t;
      std::vector<DWORD> pids;
      HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
          if (_wcsicmp(pe.szExeFile, L"Spotify.exe") == 0) pids.push_back(pe.th32ProcessID);
        CloseHandle(snap);
      }
      ComPtr<IMMDeviceEnumerator> en; ComPtr<IMMDevice> dev; ComPtr<IAudioSessionManager2> mgr; ComPtr<IAudioSessionEnumerator> list;
      if (!pids.empty() && SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
          SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
          SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf())) &&
          SUCCEEDED(mgr->GetSessionEnumerator(&list))) {
        int n = 0; list->GetCount(&n);
        for (int i = 0; i < n; ++i) {
          ComPtr<IAudioSessionControl> c; ComPtr<IAudioSessionControl2> c2; DWORD pid = 0; ComPtr<ISimpleAudioVolume> sv;
          if (SUCCEEDED(list->GetSession(i, &c)) && SUCCEEDED(c.As(&c2)) && SUCCEEDED(c2->GetProcessId(&pid)) &&
              std::find(pids.begin(), pids.end(), pid) != pids.end() && SUCCEEDED(c.As(&sv)))
            sessions.push_back(sv);
        }
      }
      // Found again: Spotify's own volume is the truth (it, Windows' mixer or the launcher may have moved it).
      if (!sessions.empty()) {
        float f = 0;
        if (SUCCEEDED(sessions[0]->GetMasterVolume(&f))) {
          const int now_v = (int)std::lround(f * 100.0f);
          if (v == applied || applied < 0) { g_volume.store(now_v); applied = now_v; }
        }
      }
      continue;
    }
    // Only a move of the slider changes Spotify's volume.
    if (v == applied || sessions.empty()) continue;
    for (auto& sv : sessions) sv->SetMasterVolume(v / 100.0f, nullptr);
    applied = v;
  }
  sessions.clear();
  CoUninitialize();
}

void worker() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // never in the game's way
  if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) host::log("media: COM did not start on the media thread");
  const bool sys_ok = system::init();
  if (!sys_ok) host::log("media: Windows' media controls are not available here (Windows 10 1809 or later)");
  WNDCLASSW wc{}; wc.lpfnWndProc = host_proc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"MeleeUnlockedMediaHost";
  RegisterClassW(&wc);
  g_host = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  uint64_t next_sys = 0, next_api = 0, next_clip = 0, quiet_since = 0;
  while (g_run.load()) {
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    const uint64_t t = now_ms();

    // The window: started when something needs it, commands sent once it has said hello.
    bool want_window, linked;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      want_window = g_wants_window;
      linked = g_link.up;
    }
    const bool alive = window_alive();
    if (!alive) {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_window_running) host::log("media: media window closed%s", g_idle_closed ? " (idle)" : "");
      g_window_running = g_window_ready = g_browsing = false;
      if (g_idle_closed) { g_win.playing = g_win.buffering = false; g_win.at_ms = t; }   // kept, paused
      else g_win = WindowState{};
    }
    // Idle: nothing playing for a while: the window closes (its memory back to the game and the PC).
    if (alive) {
      bool idle;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        idle = !g_win.playing && !g_win.buffering && !g_browsing && !g_link.up && g_session.role() == msync::Role::Off && g_out.empty();
      }
      if (!idle) g_idle_since = 0;
      else if (!g_idle_since) g_idle_since = t;
      else if (t - g_idle_since >= kIdleCloseMs) {
        host::log("media: nothing played for %llu s, closing the media window", (unsigned long long)(kIdleCloseMs / 1000));
        { std::lock_guard<std::mutex> lk(g_mu); g_idle_closed = true; g_wants_window = false; }
        send_to_window(json{{"cmd", "quit"}}.dump());
        g_idle_since = 0;
      }
    } else {
      g_idle_since = 0;
    }
    if (want_window && !alive) {
      bool failed;
      { std::lock_guard<std::mutex> lk(g_mu); failed = g_window_failed; }
      if (!failed) start_window();
    }
    {
      bool advance;
      int next_index = -1;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        advance = g_advance; g_advance = false;
        const int size = (int)g_queue.items.size();
        if (advance && size > 0) {
          if (g_win_repeat == 1) next_index = std::max(0, g_queue.current);   // the same song again
          else if (g_win_shuffle && size > 1) {
            static std::mt19937 rng{std::random_device{}()};
            do next_index = (int)(rng() % (unsigned)size); while (next_index == g_queue.current);
          } else if (g_queue.current + 1 < size) next_index = g_queue.current + 1;
          else if (g_win_repeat == 2) next_index = 0;   // around the list again
        }
      }
      if (next_index >= 0) { host::log("media: song ended, next in the queue (%d)", next_index + 1); queue_play(next_index); }
    }
    {
      Result pick; uint32_t at = 0; bool go = false;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_watch_go) {
          g_watch_go = false; g_watch_until = 0;
          // The result whose title is the browser's (else the first one).
          for (const Result& r : g_results) if (r.title == g_watch_title) { pick = r; break; }
          if (pick.id.empty() && !g_results.empty()) pick = g_results[0];
          at = g_watch_pos; go = !pick.id.empty();
        }
      }
      if (go) {
        sys_op(system::Op::Pause, 0);   // the browser's copy stops
        { std::lock_guard<std::mutex> lk(g_mu); g_view = View::Small; }
        play_now(pick);
        seek_to(at + 1500);
        host::log("media: watch here: %s at %u ms", pick.id.c_str(), at);
      }
    }
    if (g_media) {
      std::deque<std::string> out;
      { std::lock_guard<std::mutex> lk(g_mu); out.swap(g_out); }
      while (!out.empty()) {
        if (!send_to_window(out.front())) {   // kept, in order, ahead of anything newer
          std::lock_guard<std::mutex> lk(g_mu);
          g_out.insert(g_out.begin(), out.begin(), out.end());
          break;
        }
        out.pop_front();
      }
    }

    // Windows' media controls: once a second (four times while the Spotify app is the source).
    Source src;
    { std::lock_guard<std::mutex> lk(g_mu); src = resolve_locked(); }
    if (sys_ok && t >= next_sys) {
      bool spotify_open = false;
      system::Session s = system::poll(src != Source::Other, &spotify_open, true);
      // The Spotify app running without telling Windows what it plays (its "desktop overlay" setting is off).
      static uint64_t next_check = 0; static bool running = false;
      if (t >= next_check) { running = spotify_running(); next_check = t + 5000; }
      std::lock_guard<std::mutex> lk(g_mu);
      if (s.thumbnail_new) { g_sys_cover = std::move(s.thumbnail); ++g_sys_cover_id; }
      g_sys = s;
      g_spotify_open = spotify_open || running;
      g_spotify_window_known = spotify_open;
      next_sys = t + (src == Source::SpotifyApp ? 250 : 1000);
    }
    if (sys_ok) {
      std::deque<system::Op> ops; std::deque<uint32_t> seeks;
      { std::lock_guard<std::mutex> lk(g_mu); ops.swap(g_sys_out); seeks.swap(g_sys_seek); }
      for (system::Op op : ops) {
        uint32_t at = 0;
        if ((op == system::Op::Seek || op == system::Op::Shuffle || op == system::Op::Repeat) && !seeks.empty()) { at = seeks.front(); seeks.pop_front(); }
        system::command(src != Source::Other, op, at);
      }
    }
    // The Spotify app's remote (way 3): its state every 2 s while it is the source.
    {
      std::deque<std::pair<std::string, json>> api;
      bool connected;
      { std::lock_guard<std::mutex> lk(g_mu); api.swap(g_api_out); connected = g_spotify_connected; }
      if (connected && src == Source::SpotifyApp && t >= next_api) {
        api.push_back({"state", json()});
        next_api = t + 2000;
      }
      if (!api.empty()) {
        if (!window_alive()) { std::lock_guard<std::mutex> lk(g_mu); g_wants_window = true; }
        for (auto& [op, extra] : api) {
          json j = {{"cmd", "app"}, {"op", op}};
          if (extra.is_object()) for (auto it = extra.begin(); it != extra.end(); ++it) j[it.key()] = it.value();
          send_to_window(j.dump());
        }
      }
    }
    g_volume_target_spotify.store(src == Source::SpotifyApp);
    if (linked && t >= next_clip) { watch_clipboard(); next_clip = t + 1500; }

    // Game music while media plays: faded down at once, back 2 s after it stops.
    {
      bool playing;
      { std::lock_guard<std::mutex> lk(g_mu); playing = playing_locked(); }
      const int duck = g_duck.load();
      if (playing) quiet_since = 0;
      else if (!quiet_since) quiet_since = t;
      const bool hold = playing || (quiet_since && t - quiet_since < 2000);
      const float target = !hold || duck == 0 ? 1.0f : duck == 2 ? 0.33f : 0.0f;
      float g = g_gain.load();
      const float step = 0.05f / 0.5f;   // 50 ms of a half-second fade
      g = g < target ? std::min(target, g + step) : std::max(target, g - step);
      g_gain.store(g);
    }
  }
  if (g_proc) {
    // The window also ends by itself when this process does (it waits on it): no wait here, so quitting the
    // game is never held up by it.
    if (g_media) PostMessageW(g_media, WM_CLOSE, 0, 0);
    CloseHandle(g_proc);
    g_proc = nullptr;
  }
  if (g_host) DestroyWindow(g_host);
  g_host = nullptr;
  system::shutdown();
  CoUninitialize();
}
#else
void worker() {
  // Linux: MPRIS (D-Bus) and the WebKitGTK window are not built yet. The mixer's game sliders work.
  while (g_run.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
}
#endif

void ensure_started() {
  bool expected = false;
  if (g_run.compare_exchange_strong(expected, true)) {
    if (host::test_env::getenv("MELEE_TEST_MEDIA")) g_hidden.store(true);
    g_thread = std::thread(worker);
#ifdef _WIN32
    g_volume_thread = std::thread(volume_worker);
#endif
    host::log("media: started");
  }
}

void sys_op(system::Op op, uint32_t ms = 0) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_sys_out.push_back(op);
  if (op == system::Op::Seek || op == system::Op::Shuffle || op == system::Op::Repeat) g_sys_seek.push_back(ms);
}
void api_op(const std::string& op, json extra = json()) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_api_out.push_back({op, std::move(extra)});
}
bool api_usable() { std::lock_guard<std::mutex> lk(g_mu); return g_api.ok && g_spotify_connected; }

uint32_t current_position() {
  std::lock_guard<std::mutex> lk(g_mu);
  switch (resolve_locked()) {
    case Source::Window: {
      uint64_t p = g_win.position_ms;
      if (g_win.playing) p += now_ms() - g_win.at_ms;
      return (uint32_t)p;
    }
    case Source::SpotifyApp: {
      if (!g_api.ok) return g_sys.position_ms;
      uint64_t p = g_api.position_ms;
      if (g_api.playing) p += now_ms() - g_api.at_ms;
      return (uint32_t)p;
    }
    default: return g_sys.position_ms;
  }
}

// The window's place for the view asked.
json view_command(View v) {
  std::lock_guard<std::mutex> lk(g_mu);
  json j = {{"cmd", "mode"}};
  if (v == View::Small) { j["mode"] = "mini"; if (g_small[2] > g_small[0]) j["rect"] = {g_small[0], g_small[1], g_small[2], g_small[3]}; }
  else if (v == View::Big) { j["mode"] = "big"; if (g_big[2] > g_big[0]) j["rect"] = {g_big[0], g_big[1], g_big[2], g_big[3]}; }
  else j["mode"] = "audio";
  return j;
}

}  // namespace

Now now() {
  std::lock_guard<std::mutex> lk(g_mu);
  Now n;
  n.source = resolve_locked();
  n.window_running = g_window_running;
  n.window_ready = g_window_ready;
  n.window_failed = g_window_failed;
  n.spotify_connected = g_spotify_connected;
  n.spotify_app_found = g_spotify_open;
  n.spotify_api = g_api.ok && g_spotify_connected;
  n.view = g_view;
  n.browsing = g_browsing;
  switch (n.source) {
    case Source::Window:
      n.service = g_win.service; n.kind = g_win.kind; n.id = g_win.id; n.title = g_win.title; n.artist = g_win.artist;
      n.position_ms = g_win.position_ms + (g_win.playing ? (uint32_t)(now_ms() - g_win.at_ms) : 0);
      n.duration_ms = g_win.duration_ms; n.playing = g_win.playing; n.buffering = g_win.buffering; n.error = g_win.error;
      break;
    case Source::SpotifyApp:
      n.service = "spotify-app"; n.app = "Spotify";
      if (g_api.ok && !g_api.id.empty()) {
        n.kind = g_api.kind; n.id = g_api.id; n.title = g_api.title; n.artist = g_api.artist;
        n.position_ms = g_api.position_ms + (g_api.playing ? (uint32_t)(now_ms() - g_api.at_ms) : 0);
        n.duration_ms = g_api.duration_ms; n.playing = g_api.playing;
      } else if (g_sys.spotify) {
        n.title = g_sys.title; n.artist = g_sys.artist; n.position_ms = g_sys.position_ms; n.duration_ms = g_sys.duration_ms; n.playing = g_sys.playing;
      }
      break;
    case Source::Other:
      n.service = g_sys.found ? "other" : ""; n.app = g_sys.app; n.title = g_sys.title; n.artist = g_sys.artist;
      n.position_ms = g_sys.position_ms; n.duration_ms = g_sys.duration_ms; n.playing = g_sys.playing;
      break;
    case Source::Auto: break;
  }
  if (n.duration_ms && n.position_ms > n.duration_ms) n.position_ms = n.duration_ms;
  if (n.source == Source::Window) {
    n.shuffle = g_win_shuffle; n.repeat = g_win_repeat; n.can_shuffle = n.can_repeat = true;
  } else if (g_sys.found && (n.source == Source::Other || g_sys.spotify)) {
    n.album = g_sys.album; n.shuffle = g_sys.shuffle; n.repeat = g_sys.repeat; n.can_shuffle = g_sys.can_shuffle; n.can_repeat = g_sys.can_repeat;
    // Spotify's app says it can, then ignores Windows' shuffle and repeat: only its remote (Spotify connected) does them.
    if (g_sys.spotify) n.can_shuffle = n.can_repeat = g_api.ok && g_spotify_connected;
  }
  n.cover_id = n.source == Source::Window ? g_win_cover_id * 2 : g_sys_cover_id * 2 + 1;
  if (n.source == Source::Window && g_win.id.empty()) n.cover_id = 0;
  if (n.source == Source::SpotifyApp && !g_sys.spotify) n.cover_id = 0;
  n.spotify_silent = n.source == Source::SpotifyApp && !g_spotify_window_known && !(g_api.ok && g_spotify_connected);
  // Windows' names for apps, as people say them ("chrome.exe" -> "Chrome").
  std::string a = n.app;
  if (a.size() > 4 && (a.compare(a.size() - 4, 4, ".exe") == 0 || a.compare(a.size() - 4, 4, ".EXE") == 0)) a.resize(a.size() - 4);
  std::string lower = a; for (char& c : lower) c = (char)std::tolower((unsigned char)c);
  static const std::pair<const char*, const char*> names[] = {{"chrome", "Chrome"}, {"msedge", "Edge"}, {"firefox", "Firefox"},
      {"spotify", "Spotify"}, {"opera", "Opera"}, {"brave", "Brave"}, {"vlc", "VLC"}, {"applemusic", "Apple Music"}};
  for (const auto& [k, v] : names) if (lower.find(k) != std::string::npos) { a = v; break; }
  if (!a.empty() && a.find('!') != std::string::npos) a = a.substr(a.find('!') + 1);   // store apps' long ids
  n.app = a;
  return n;
}

std::vector<uint8_t> cover(uint64_t* id) {
  std::lock_guard<std::mutex> lk(g_mu);
  const Source s = resolve_locked();
  if (s == Source::Window) { if (id) *id = g_win.id.empty() ? 0 : g_win_cover_id * 2; return g_win.id.empty() ? std::vector<uint8_t>() : g_win_cover; }
  if (s == Source::SpotifyApp && !g_sys.spotify) { if (id) *id = 0; return {}; }   // Spotify silent: not Chrome's picture
  if (id) *id = g_sys_cover_id * 2 + 1;
  return g_sys_cover;
}

std::vector<Result> results() { std::lock_guard<std::mutex> lk(g_mu); return g_results; }
bool searching() { std::lock_guard<std::mutex> lk(g_mu); return g_searching; }

void play_pause() {
  ensure_started();
  Source s; bool playing;
  { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); playing = playing_locked(); }
  // An explicit play or pause, never a toggle: a press repeated (or late) must not flip it back (owner 11-24: "I paused
  // it, a minute later it unpaused").
  host::log("media: %s (%s)", playing ? "pause" : "play", s == Source::Window ? "window" : s == Source::SpotifyApp ? "Spotify app" : "other player");
  if (s == Source::Window && !playing) {
    WindowState parked; bool closed;
    { std::lock_guard<std::mutex> lk(g_mu); closed = g_idle_closed && !g_window_running; parked = g_win; }
    if (closed && !parked.id.empty()) {
      const bool at_end = parked.duration_ms && parked.position_ms + 2000 >= parked.duration_ms;   // it had finished: from the top
      load(parked.service, parked.kind, parked.id, at_end ? 0 : parked.position_ms, true);
      return;
    }
  }
  if (s == Source::Window) queue_window({{"cmd", playing ? "pause" : "play"}});
  else if (s == Source::SpotifyApp && api_usable()) api_op(playing ? "pause" : "play");
  else sys_op(playing ? system::Op::Pause : system::Op::Play);
  // Following the room and pausing or playing on your own: you leave the room's clock ("Catch up" rejoins).
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_session.role() == msync::Role::Following) g_session.go_own_way();
}
void next() {
  ensure_started();
  Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
  if (s == Source::Window) {
    int at, size; { std::lock_guard<std::mutex> lk(g_mu); at = g_queue.current; size = (int)g_queue.items.size(); }
    bool shuffle; int repeat; { std::lock_guard<std::mutex> lk(g_mu); shuffle = g_win_shuffle; repeat = g_win_repeat; }
    if (shuffle && size > 1) {
      static std::mt19937 rng{std::random_device{}()};
      int pick; do pick = (int)(rng() % (unsigned)size); while (pick == at);
      queue_play(pick);
    } else if (at + 1 < size) queue_play(at + 1);
    else if (size > 0 && repeat == 2) queue_play(0);
    else seek_relative(30);   // nothing queued: 30 s on
  }
  else if (s == Source::SpotifyApp && api_usable()) api_op("next");
  else sys_op(system::Op::Next);
}
void previous() {
  ensure_started();
  Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
  if (s == Source::Window) {
    // As players do: past the first 3 s back to its start, else the song before.
    int at; { std::lock_guard<std::mutex> lk(g_mu); at = g_queue.current; }
    if (current_position() > 3000 || at <= 0) seek_to(0);
    else queue_play(at - 1);
  }
  else if (s == Source::SpotifyApp && api_usable()) api_op("previous");
  else sys_op(system::Op::Previous);
}
void toggle_shuffle() {
  ensure_started();
  Source s; bool on;
  { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); on = s == Source::Window ? g_win_shuffle : g_sys.shuffle; }
  host::log("media: shuffle %s", on ? "off" : "on");
  if (s == Source::Window) { std::lock_guard<std::mutex> lk(g_mu); g_win_shuffle = !on; return; }
  { std::lock_guard<std::mutex> lk(g_mu); g_sys.shuffle = !on; }   // shown at once
  // Spotify's app takes no shuffle from Windows' media controls (owner 12-01: "shuffle doesn't work"): its remote does.
  if (s == Source::SpotifyApp && api_usable()) api_op("shuffle", {{"on", !on}});
  else sys_op(system::Op::Shuffle, on ? 0 : 1);
}
void cycle_repeat() {
  ensure_started();
  Source s; int r;
  { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); r = s == Source::Window ? g_win_repeat : g_sys.repeat; }
  r = r == 0 ? 2 : r == 2 ? 1 : 0;
  host::log("media: repeat %s", r == 0 ? "off" : r == 1 ? "the song" : "the list");
  if (s == Source::Window) { std::lock_guard<std::mutex> lk(g_mu); g_win_repeat = r; return; }
  { std::lock_guard<std::mutex> lk(g_mu); g_sys.repeat = r; }
  // Nor repeat (owner 12-01: "loop button doesn't work"; every press read "off" again): its remote does.
  if (s == Source::SpotifyApp && api_usable()) api_op("repeat", {{"r", r}});
  else sys_op(system::Op::Repeat, (uint32_t)r);
}
void seek_to(uint32_t ms) {
  ensure_started();
  Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
  if (s == Source::Window) queue_window({{"cmd", "seek"}, {"pos", ms}});
  else if (s == Source::SpotifyApp && api_usable()) api_op("seek", {{"pos", ms}});
  else sys_op(system::Op::Seek, ms);
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_session.role() == msync::Role::Following) g_session.go_own_way();
}
void seek_relative(int seconds) {
  const int64_t p = (int64_t)current_position() + (int64_t)seconds * 1000;
  seek_to((uint32_t)std::max<int64_t>(0, p));
}

void load(const std::string& service, const std::string& kind, const std::string& id, uint32_t pos, bool play) {
  ensure_started();
  const msync::Service sv = service == "youtube" ? msync::Service::YouTube : service == "spotify" ? msync::Service::Spotify : msync::Service::None;
  const msync::Kind k = kind == "track" ? msync::Kind::Track : kind == "episode" ? msync::Kind::Episode : msync::Kind::Video;
  if (!msync::valid_id(sv, k, id)) return;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_choice != Source::Auto) g_choice = Source::Window;
    g_idle_closed = false;
  }
  queue_window({{"cmd", "load"}, {"service", service}, {"kind", kind}, {"id", id}, {"pos", pos}, {"play", play}});
  queue_window(view_command(g_view));
  queue_window({{"cmd", "volume"}, {"v", g_volume.load()}});
  queue_window({{"cmd", "quality"}, {"px", g_quality.load()}});
  if (g_captions.load()) queue_window({{"cmd", "captions"}, {"on", true}});
}

namespace {
void fetch_list(msync::Service service, const std::string& kind, const std::string& id, ListThen then, const std::string& start) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_list_then = then;
    g_list_start = start;
    g_queue.loading = true;
    if (g_choice != Source::Auto) g_choice = Source::Window;
  }
  queue_window({{"cmd", "list"}, {"service", service == msync::Service::YouTube ? "youtube" : "spotify"}, {"kind", kind}, {"id", id}});
}
}  // namespace

Queue queue() { std::lock_guard<std::mutex> lk(g_mu); return g_queue; }

bool watch_here() {
  std::string title; uint32_t pos;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_sys.found || g_sys.title.empty()) return false;
    title = g_sys.title; pos = g_sys.position_ms;
    g_watch_title = title; g_watch_pos = pos; g_watch_until = now_ms() + 15000;
  }
  host::log("media: watch here: \"%s\" at %u ms", title.c_str(), pos);
  search("youtube", title);
  return true;
}

void queue_play(int index) {
  Result r;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (index < 0 || index >= (int)g_queue.items.size()) return;
    g_queue.current = index;
    r = g_queue.items[index];
    if (g_session.role() == msync::Role::Following) g_session.go_own_way();   // your own pick leaves the room's clock
  }
  load(r.service, r.kind, r.id, 0, true);
}
void play_now(const Result& r) {
  int at;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    at = std::min<int>(g_queue.current < 0 ? 0 : g_queue.current + 1, (int)g_queue.items.size());
    g_queue.items.insert(g_queue.items.begin() + at, r);
  }
  queue_play(at);
}
void queue_add(const Result& r) {
  int start = -1;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_queue.items.push_back(r);
    if (g_queue.current < 0 && g_win.id.empty()) start = (int)g_queue.items.size() - 1;   // nothing playing: it plays
  }
  if (start >= 0) queue_play(start);
}
void queue_remove(int index) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (index < 0 || index >= (int)g_queue.items.size()) return;
  g_queue.items.erase(g_queue.items.begin() + index);
  if (index < g_queue.current) --g_queue.current;
  else if (index == g_queue.current) --g_queue.current;   // the song playing stays until Next
}
void queue_clear() { std::lock_guard<std::mutex> lk(g_mu); g_queue = Queue{}; }

bool add_link(const std::string& link) {
  ensure_started();
  msync::Service ls; std::string lkind, lid, start;
  if (msync::parse_list(link, &ls, &lkind, &lid, &start)) { fetch_list(ls, lkind, lid, ListThen::Append, ""); return true; }
  msync::Service s; msync::Kind k; std::string id;
  if (!msync::parse_link(link, &s, &k, &id) || k == msync::Kind::JamLink || k == msync::Kind::Session) return false;
  queue_add({s == msync::Service::YouTube ? "youtube" : "spotify", k == msync::Kind::Video ? "video" : k == msync::Kind::Track ? "track" : "episode", id, "", "", ""});
  return true;
}

bool load_link(const std::string& link) {
  ensure_started();
  {
    msync::Service ls; std::string lkind, lid, start;
    if (msync::parse_list(link, &ls, &lkind, &lid, &start)) { fetch_list(ls, lkind, lid, ListThen::Replace, start); return true; }
  }
  msync::Service s; msync::Kind k; std::string id;
  if (!msync::parse_link(link, &s, &k, &id)) return false;
  if (k == msync::Kind::JamLink || k == msync::Kind::Session) {
#ifdef _WIN32
    const std::string a = msync::address(s, k, id);
    ShellExecuteW(nullptr, L"open", widen(a).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
    return true;
  }
  play_now({s == msync::Service::YouTube ? "youtube" : "spotify", k == msync::Kind::Video ? "video" : k == msync::Kind::Track ? "track" : "episode", id, "", "", ""});
  return true;
}

void set_source(Source s) { ensure_started(); std::lock_guard<std::mutex> lk(g_mu); g_choice = s; }
Source chosen_source() { std::lock_guard<std::mutex> lk(g_mu); return g_choice; }

void set_view(View v) {
  ensure_started();
  { std::lock_guard<std::mutex> lk(g_mu); g_view = v; }
  bool running; { std::lock_guard<std::mutex> lk(g_mu); running = g_window_running; }
  if (running) queue_window(view_command(v));   // the window starts only when something plays
}

void browse(const std::string& site, const std::string& query) {
  ensure_started();
  queue_window({{"cmd", "mode"}, {"mode", "browse"}, {"site", site == "spotify" ? "spotify" : "youtube"}, {"q", query.substr(0, 200)}});
}

void search(const std::string& site, const std::string& query) {
  ensure_started();
  if (query.empty()) return;
  { std::lock_guard<std::mutex> lk(g_mu); g_searching = true; g_results.clear(); }
  // Both read inside the hidden media window: no account, no window shown.
  queue_window({{"cmd", "results"}, {"site", site == "spotify" ? "spotify" : "youtube"}, {"q", query.substr(0, 200)}});
  host::log("media: search %s \"%s\"", site.c_str(), query.substr(0, 80).c_str());
}

void spotify_sign_in() { ensure_started(); queue_window({{"cmd", "spotify_signin"}}); }
void spotify_sign_out() { ensure_started(); queue_window({{"cmd", "spotify_signout"}}); }
void open_spotify_app() {
#ifdef _WIN32
  ShellExecuteW(nullptr, L"open", L"spotify:", nullptr, nullptr, SW_SHOWNOACTIVATE);
#endif
  set_source(Source::SpotifyApp);
}

void set_small_rect(int l, int t, int r, int b) {
  bool changed;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    changed = g_small[0] != l || g_small[1] != t || g_small[2] != r || g_small[3] != b;
    g_small[0] = l; g_small[1] = t; g_small[2] = r; g_small[3] = b;
  }
  if (changed && g_run.load()) {
    bool in_small; { std::lock_guard<std::mutex> lk(g_mu); in_small = g_view == View::Small && g_window_running; }
    if (in_small) queue_window(view_command(View::Small));
  }
}
void set_big_rect(int l, int t, int r, int b) {
  bool changed;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    changed = g_big[0] != l || g_big[1] != t || g_big[2] != r || g_big[3] != b;
    g_big[0] = l; g_big[1] = t; g_big[2] = r; g_big[3] = b;
  }
  if (changed && g_run.load()) {
    bool big; { std::lock_guard<std::mutex> lk(g_mu); big = g_view == View::Big && g_window_running; }
    if (big) queue_window(view_command(View::Big));
  }
}
bool take_moved_rect(int rect[4]) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_moved) return false;
  g_moved = false;
  for (int i = 0; i < 4; ++i) { rect[i] = g_moved_rect[i]; g_small[i] = g_moved_rect[i]; }
  return true;
}

void set_media_volume(int percent) {
  percent = std::clamp(percent, 0, 100);
  if (g_volume.exchange(percent) == percent) return;
  bool running; { std::lock_guard<std::mutex> lk(g_mu); running = g_window_running; }
  if (running) queue_window({{"cmd", "volume"}, {"v", percent}});
}
int media_volume() { return g_volume.load(); }
void set_duck_mode(int mode) { g_duck.store(std::clamp(mode, 0, 2)); }
void set_quality(int lines) {
  lines = lines <= 0 ? 0 : std::clamp(lines, 144, 2160);
  if (g_quality.exchange(lines) == lines) return;
  bool running; { std::lock_guard<std::mutex> lk(g_mu); running = g_window_running; }
  if (running) queue_window({{"cmd", "quality"}, {"px", lines}});
}
int quality() { return g_quality.load(); }
void set_captions(bool on) {
  if (g_captions.exchange(on) == on) return;
  bool running; { std::lock_guard<std::mutex> lk(g_mu); running = g_window_running; if (!on) g_caption_text.clear(); }
  if (running) queue_window({{"cmd", "captions"}, {"on", on}});
}
bool captions() { return g_captions.load(); }
std::string caption_text() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_captions.load() || resolve_locked() != Source::Window || g_win.service != "youtube") return {};
  return g_caption_text;
}
int duck_mode() { return g_duck.load(); }
float music_gain() { return g_gain.load(std::memory_order_relaxed); }

// ---- Together ----
std::vector<void (*)()>& pollers() { static std::vector<void (*)()> p; return p; }
void add_link_poller(void (*poll)()) { pollers().push_back(poll); }
void set_link(const Link& link) {
  ensure_started();
  std::lock_guard<std::mutex> lk(g_mu);
  // The party covers its players through every match it plays: no match or arena link replaces it. An arena room
  // covers everyone in it: a Direct connection inside it (two of its fighters) never replaces it.
  if (g_link.up && g_link.kind == 3 && link.kind != 3) return;
  if (g_link.up && g_link.kind == 2 && link.kind == 1) return;
  if (g_link.up && g_link.kind == link.kind && g_link.self == link.self) { g_link.send = link.send; g_link.name = link.name; return; }
  g_link = link;
  g_link.up = true;
  g_session.reset(link.self);
  host::log("media: together linked (%s, me %u)", link.kind == 3 ? "party" : link.kind == 2 ? "arena room" : "direct", link.self);
}
void clear_link(int kind) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_link.up || g_link.kind != kind) return;
  g_link = Link{};
  g_session.reset(0xFE);
  g_send.clear();
  g_in.clear();
  host::log("media: together unlinked");
}
void receive(int kind, uint8_t from, const uint8_t* data, size_t size) {
  if (!data || size > msync::kMaxWire + 16) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_in.size() < 64) g_in.push_back({kind, from, std::vector<uint8_t>(data, data + size)});
}
void peer_left(int kind, uint8_t peer) { std::lock_guard<std::mutex> lk(g_mu); g_left.push_back({kind, peer}); }

Together together() {
  std::lock_guard<std::mutex> lk(g_mu);
  Together t;
  t.linked = g_link.up;
  t.role = (int)g_session.role();
  t.i_lead = g_session.role() == msync::Role::Leading;
  t.title = g_session.shared().title;
  t.service = g_session.shared().service == msync::Service::YouTube ? "youtube" : g_session.shared().service == msync::Service::Spotify ? "spotify" : "";
  if (g_link.up && g_link.name && g_session.leader() != 0xFF && g_session.leader() != g_session.self()) t.leader_name = g_link.name(g_session.leader());
  t.jam_ready = !g_jam_clip.empty() && g_link.up;
  return t;
}

namespace {
msync::Local local_locked() {
  msync::Local l;
  const Source s = resolve_locked();
  if (s == Source::Window && !g_win.id.empty()) {
    l.service = g_win.service == "youtube" ? msync::Service::YouTube : msync::Service::Spotify;
    l.kind = g_win.kind == "track" ? msync::Kind::Track : g_win.kind == "episode" ? msync::Kind::Episode : msync::Kind::Video;
    l.id = g_win.id;
    l.playing = g_win.playing || g_win.buffering;
    l.position_ms = g_win.position_ms + (g_win.playing ? (uint32_t)(now_ms() - g_win.at_ms) : 0);
    l.duration_ms = g_win.duration_ms;
    l.title = g_win.title;
  } else if (s == Source::SpotifyApp && g_api.ok && !g_api.id.empty()) {
    l.service = msync::Service::Spotify;
    l.kind = g_api.kind == "episode" ? msync::Kind::Episode : msync::Kind::Track;
    l.id = g_api.id;
    l.playing = g_api.playing;
    l.position_ms = g_api.position_ms + (g_api.playing ? (uint32_t)(now_ms() - g_api.at_ms) : 0);
    l.duration_ms = g_api.duration_ms;
    l.title = g_api.title + (g_api.artist.empty() ? "" : " - " + g_api.artist);
  }
  return l;
}
}  // namespace

void together_share() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_link.up) return;
  // A Jam invite on the clipboard is shared as itself: Spotify keeps a Jam in step.
  if (!g_jam_clip.empty() && resolve_locked() != Source::Window) {
    msync::Local jam;
    msync::Service s; msync::Kind k; std::string id;
    if (msync::parse_link(g_jam_clip, &s, &k, &id)) {
      jam.service = s; jam.kind = k; jam.id = id; jam.title = "Spotify Jam";
      g_session.start_sharing(jam, now_ms());
      host::log("media: together: sharing a Spotify Jam");
      return;
    }
  }
  const msync::Local l = local_locked();
  if (l.id.empty()) return;
  g_session.start_sharing(l, now_ms());
  host::log("media: together: sharing %s", l.id.c_str());
}
void together_stop() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (auto m = g_session.stop_sharing()) g_send.push_back(msync::encode(*m));
  else if (g_session.role() != msync::Role::Off) g_session.go_own_way();
}
void together_accept() { std::lock_guard<std::mutex> lk(g_mu); g_session.accept(now_ms()); host::log("media: together: joined"); }
void together_decline() { std::lock_guard<std::mutex> lk(g_mu); g_session.decline(); }
void together_catch_up() { std::lock_guard<std::mutex> lk(g_mu); g_session.catch_up(now_ms()); }
void together_pass_remote(uint8_t peer) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (auto m = g_session.pass_remote(peer)) g_send.push_back(msync::encode(*m));
}

void tick() {
  for (auto poll : pollers()) poll();   // the rooms set or clear their links (cheap: a few checks)
  // Started with the game (owner 12-06): Windows' media controls are watched from the first frame, so music already
  // playing (Spotify) shows on its own. The media window still opens only when something needs it.
  if (!g_run.load(std::memory_order_relaxed)) ensure_started();
  // Test script (MELEE_TEST_MEDIA="<frame>:<action>[:arg];..."), hidden runs only.
  {
    static std::vector<std::pair<uint32_t, std::string>> script;
    static bool parsed = false;
    // Frames are the game's retraces (tick() runs more than once a frame on the Static Recomp).
    const uint32_t frame = host::retrace_count();
    if (!parsed) {
      parsed = true;
      if (const char* v = host::test_env::getenv("MELEE_TEST_MEDIA")) {
        std::string s = v; size_t at = 0;
        while (at < s.size()) {
          size_t end = s.find(';', at); if (end == std::string::npos) end = s.size();
          const std::string part = s.substr(at, end - at);
          const size_t c = part.find(':');
          if (c != std::string::npos) script.push_back({(uint32_t)std::strtoul(part.c_str(), nullptr, 10), part.substr(c + 1)});
          at = end + 1;
        }
      }
    }
    for (auto& [f, action] : script) {
      if (f == 0 || frame < f) continue;
      f = 0;
      host::log("media test: frame %u: %s", frame, action.c_str());
      const size_t c = action.find(':');
      const std::string verb = action.substr(0, c), arg = c == std::string::npos ? std::string() : action.substr(c + 1);
      if (verb == "link") load_link(arg);
      else if (verb == "toggle") play_pause();
      else if (verb == "seek") seek_to((uint32_t)std::strtoul(arg.c_str(), nullptr, 10));
      else if (verb == "view") set_view(arg == "small" ? View::Small : arg == "big" ? View::Big : View::Audio);
      else if (verb == "share") together_share();
      else if (verb == "accept") together_accept();
      else if (verb == "decline") together_decline();
      else if (verb == "stop") together_stop();
      else if (verb == "volume") set_media_volume(std::atoi(arg.c_str()));
      else if (verb == "duck") set_duck_mode(std::atoi(arg.c_str()));
      else if (verb == "quality") set_quality(std::atoi(arg.c_str()));
      else if (verb == "captions") set_captions(std::atoi(arg.c_str()) != 0);
      else if (verb == "lyrics") lyrics::set_enabled(std::atoi(arg.c_str()) != 0);
      else if (verb == "shuffle") toggle_shuffle();
      else if (verb == "repeat") cycle_repeat();
      else if (verb == "source") set_source(arg == "app" ? Source::SpotifyApp : arg == "other" ? Source::Other : arg == "window" ? Source::Window : Source::Auto);
      else if (verb == "search") search("youtube", arg);
      else if (verb == "add") add_link(arg);
      else if (verb == "next") next();
      else if (verb == "prev") previous();
      else if (verb == "queue") {
        const Queue q = queue();
        const bool has = q.current >= 0 && q.current < (int)q.items.size();
        host::log("media test: queue \"%s\" %zu item(s), current %d%s%s", q.name.c_str(), q.items.size(), q.current,
                  has ? ": " : "", has ? q.items[q.current].title.c_str() : "");
      }
      else if (verb == "log") {
        const Now n = now(); const Together t = together();
        const long long wall = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        host::log("media test: now %s %s %s \"%s\" pos %u/%u playing %d gain %.2f | together linked %d role %s leader \"%s\" \"%s\" at %lld",
                  n.service.c_str(), n.kind.c_str(), n.id.c_str(), n.title.c_str(), n.position_ms, n.duration_ms, (int)n.playing,
                  music_gain(), (int)t.linked, msync::role_name((msync::Role)t.role), t.leader_name.c_str(), t.title.c_str(), wall);
        std::string cc = caption_text(); for (char& c : cc) if (c == '\n') c = '|';
        host::log("media test: shuffle %d repeat %d album \"%s\" captions %d \"%s\"", (int)n.shuffle, n.repeat, n.album.c_str(), (int)captions(), cc.c_str());
        { const auto l = lyrics::at(n.title, n.artist, n.kind.empty() ? std::string("track") : n.kind, n.duration_ms, n.position_ms);
          host::log("media test: lyrics %d found %d now \"%s\" next \"%s\"", (int)lyrics::enabled(), (int)l.found, l.now.c_str(), l.next.c_str()); }
      }
    }
  }

  // Together: messages in, the state machine, messages out (on this thread: the arena's links live here).
  std::vector<std::vector<uint8_t>> out;
  std::function<void(const std::vector<uint8_t>&)> send;
  msync::Session::Fix fix = msync::Session::Fix::None;
  msync::Want want;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_link.up) { g_in.clear(); g_left.clear(); return; }
    const uint64_t t = now_ms();
    for (const Inbound& in : g_in) {
      if (in.kind != g_link.kind) continue;
      msync::Message m;
      if (!msync::decode(in.data.data(), in.data.size(), &m)) { host::log("media: together: a malformed message from %u, ignored", in.from); continue; }
      const msync::Role before = g_session.role();
      if (g_session.receive(in.from, m, t) && g_session.role() != before)
        host::log("media: together: %s -> %s (from %u)", msync::role_name(before), msync::role_name(g_session.role()), in.from);
    }
    g_in.clear();
    for (const auto& [kind, peer] : g_left) if (kind == g_link.kind) g_session.peer_left(peer);
    g_left.clear();
    if (auto m = g_session.lead_tick(local_locked(), t)) g_send.push_back(msync::encode(*m));
    fix = g_session.follow_tick(local_locked(), t);
    want = g_session.want(t);
    out.assign(g_send.begin(), g_send.end());
    g_send.clear();
    send = g_link.send;
  }
  if (send) for (const auto& m : out) send(m);
  switch (fix) {
    case msync::Session::Fix::Load: {
      if (want.kind == msync::Kind::JamLink || want.kind == msync::Kind::Session) {
        load_link(msync::address(want.service, want.kind, want.id));
        break;
      }
      // Spotify with the app's remote working and the app as the source: the app plays it (Premium); else the window.
      Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
      const std::string kind = want.kind == msync::Kind::Video ? "video" : want.kind == msync::Kind::Track ? "track" : "episode";
      if (want.service == msync::Service::Spotify && s == Source::SpotifyApp && api_usable())
        api_op("play_item", {{"kind", kind}, {"id", want.id}, {"pos", want.position_ms}});
      else
        load(want.service == msync::Service::YouTube ? "youtube" : "spotify", kind, want.id, want.position_ms, want.playing);
      break;
    }
    case msync::Session::Fix::Seek: {
      Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
      if (s == Source::Window) queue_window({{"cmd", "seek"}, {"pos", want.position_ms}});
      else if (api_usable()) api_op("seek", {{"pos", want.position_ms}});
      break;
    }
    case msync::Session::Fix::Play: case msync::Session::Fix::Pause: {
      Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
      const bool play = fix == msync::Session::Fix::Play;
      if (s == Source::Window) queue_window({{"cmd", play ? "play" : "pause"}});
      else if (api_usable()) api_op(play ? "play" : "pause");
      break;
    }
    case msync::Session::Fix::None: break;
  }
}

void media_key(unsigned vk) {
#ifdef _WIN32
  // A real key reached Windows too, which drives the other players itself. A controller's D-pad never did, so for that
  // one the plugin acts whatever is playing (Spotify, a browser, its own window).
  const bool pad = (vk & MU_MEDIA_KEY_PAD) != 0;
  vk &= 0xFFFFu;
  Source s; { std::lock_guard<std::mutex> lk(g_mu); s = resolve_locked(); }
  if (pad) host::log("media: controller %s%s", vk == VK_MEDIA_NEXT_TRACK ? "next" : vk == VK_MEDIA_PREV_TRACK ? "previous" :
                     vk == VK_MEDIA_PLAY_PAUSE ? "play/pause" : vk == VK_VOLUME_UP ? "volume up" : vk == VK_VOLUME_DOWN ? "volume down" : "key",
                     g_run.load() ? "" : " (nothing playing: no player to skip)");
  if (pad && (vk == VK_VOLUME_UP || vk == VK_VOLUME_DOWN)) {   // the media's own volume, 10 at a time
    set_media_volume(std::clamp(media_volume() + (vk == VK_VOLUME_UP ? 10 : -10), 0, 100));
    return;
  }
  if (!g_run.load() || (!pad && s != Source::Window)) return;
  if (vk == VK_MEDIA_PLAY_PAUSE) play_pause();
  else if (vk == VK_MEDIA_NEXT_TRACK) next();
  else if (vk == VK_MEDIA_PREV_TRACK) previous();
  else if (vk == VK_MEDIA_STOP) queue_window({{"cmd", "pause"}});
#else
  (void)vk;
#endif
}

void shutdown() {
  if (!g_run.exchange(false)) return;
  if (g_thread.joinable()) g_thread.join();
#ifdef _WIN32
  if (g_volume_thread.joinable()) g_volume_thread.join();
#endif
}

void set_hidden_runs(bool hidden) { g_hidden.store(hidden); }

}  // namespace host::media

namespace host::media { namespace {
StopAtExit::~StopAtExit() {
  g_run.store(false);
  if (g_thread.joinable()) g_thread.join();
#ifdef _WIN32
  if (g_volume_thread.joinable()) g_volume_thread.join();
#endif
}
} }  // namespace host::media
