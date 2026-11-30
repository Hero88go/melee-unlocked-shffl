// SHFFL Library: the plugin's side of streaming (stream_control.h).
// SPDX-License-Identifier: GPL-2.0-or-later
#include "stream_control.h"
#include "stream_wire.h"
#include "test_env.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <knownfolders.h>

namespace host { void log(const char* fmt, ...); void* window_native(); }
namespace host::media { int media_volume(); }
std::wstring plugin_dir();   // plugin_main.cpp: Mods/Plugins/SHFFL

namespace stream_ctl {
namespace {
namespace sw = stream::wire;
using sw::Endpoint;
using sw::Token;

constexpr size_t kMaxListeners = 3;           // a room holds at most 4 players
constexpr uint64_t kRestartForJoinMs = 20000;  // a listener who links this early in a song hears it from the start (all restart)
constexpr size_t kMaxSongs = 5000;

uint64_t now_ms() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n : 0, '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}
std::wstring widen(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  std::wstring w(n > 0 ? n : 0, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
  return w;
}
Token random_token() {
  std::random_device rd;   // the system's cryptographic generator on Windows
  Token t{};
  for (auto& b : t) b = (uint8_t)rd();
  return t;
}
std::string hex(const Token& t) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (uint8_t b : t) { s.push_back(d[b >> 4]); s.push_back(d[b & 15]); }
  return s;
}
std::string ip_text(uint32_t ip) {
  char b[32]; std::snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); return b;
}

// ---------------------------------------------------------------- MeleeUnlockedStream.exe, one copy
// Started hidden, its stdin and stdout on pipes; in a job that ends it with the game. Its stdout lines are read on
// their own thread and handled in tick().
struct Proc {
  HANDLE process = nullptr, in = nullptr;
  std::mutex m;
  std::deque<std::string> lines;
  bool gone = false;
  void write(const std::string& s) {
    if (!in) return;
    const std::string l = s + "\n";
    DWORD w = 0;
    WriteFile(in, l.data(), (DWORD)l.size(), &w, nullptr);
  }
  bool pop(std::string* line) {
    std::lock_guard<std::mutex> lk(m);
    if (lines.empty()) return false;
    *line = std::move(lines.front());
    lines.pop_front();
    return true;
  }
  void close() {
    if (in) { write("quit"); CloseHandle(in); in = nullptr; }   // its stdin ends: it says Bye and exits
    if (process) { CloseHandle(process); process = nullptr; }
  }
  ~Proc() { close(); }
};
using ProcPtr = std::shared_ptr<Proc>;

HANDLE g_job = nullptr;
std::string g_note;   // under g_mu

bool test_silent() {
  if (host::test_env::getenv("SHFFL_STREAM_TEST_SILENT")) return true;
  void* w = host::window_native();
  return w && !IsWindowVisible((HWND)w);   // hidden test runs: never heard
}

ProcPtr start_proc() {
  const std::wstring dir = plugin_dir();
  const std::wstring exe = dir + L"\\MeleeUnlockedStream.exe";
  if (dir.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    g_note = "MeleeUnlockedStream.exe is missing from the SHFFL folder.";
    return nullptr;
  }
  if (!g_job) {
    g_job = CreateJobObjectW(nullptr, nullptr);
    if (g_job) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
      li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
  }
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  HANDLE in_rd = nullptr, in_wr = nullptr, out_rd = nullptr, out_wr = nullptr;
  if (!CreatePipe(&in_rd, &in_wr, &sa, 0)) return nullptr;
  if (!CreatePipe(&out_rd, &out_wr, &sa, 0)) { CloseHandle(in_rd); CloseHandle(in_wr); return nullptr; }
  SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);
  // Only its two pipe ends are inherited (never any other handle of the game's).
  HANDLE inherit[2] = {in_rd, out_wr};
  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<uint8_t> attr_buf(attr_size);
  auto* attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_buf.data();
  const bool have_attrs = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
                          UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof si;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.StartupInfo.wShowWindow = SW_HIDE;
  si.StartupInfo.hStdInput = in_rd;
  si.StartupInfo.hStdOutput = out_wr;
  si.StartupInfo.hStdError = out_wr;
  si.lpAttributeList = have_attrs ? attrs : nullptr;
  // Its environment: the game's, plus SHFFL_STREAM_TEST_SILENT in a test (no sound device at all).
  std::vector<wchar_t> env;
  if (test_silent()) {
    if (wchar_t* block = GetEnvironmentStringsW()) {
      const wchar_t* p = block;
      while (*p) { const size_t n = wcslen(p) + 1; env.insert(env.end(), p, p + n); p += n; }
      FreeEnvironmentStringsW(block);
    }
    const wchar_t* add = L"SHFFL_STREAM_TEST_SILENT=1";
    env.insert(env.end(), add, add + wcslen(add) + 1);
    env.push_back(L'\0');
  }
  std::wstring cmd = L"\"" + exe + L"\"";
  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | (have_attrs ? EXTENDED_STARTUPINFO_PRESENT : 0);
  const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, env.empty() ? nullptr : env.data(),
                                 dir.c_str(), &si.StartupInfo, &pi);
  if (have_attrs) DeleteProcThreadAttributeList(attrs);
  CloseHandle(in_rd);
  CloseHandle(out_wr);
  if (!ok) {
    host::log("stream: MeleeUnlockedStream.exe did not start (error %lu)", (unsigned long)GetLastError());
    g_note = "The stream helper did not start.";
    CloseHandle(in_wr); CloseHandle(out_rd);
    return nullptr;
  }
  if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  auto p = std::make_shared<Proc>();
  p->process = pi.hProcess;
  p->in = in_wr;
  std::weak_ptr<Proc> weak = p;
  std::thread([weak, out_rd] {
    std::string buf;
    char chunk[1024];
    DWORD got = 0;
    while (ReadFile(out_rd, chunk, sizeof chunk, &got, nullptr) && got) {
      buf.append(chunk, got);
      for (size_t nl; (nl = buf.find('\n')) != std::string::npos;) {
        std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 512) continue;
        if (auto s = weak.lock()) { std::lock_guard<std::mutex> lk(s->m); s->lines.push_back(std::move(line)); }
      }
      if (buf.size() > 4096) buf.clear();
    }
    CloseHandle(out_rd);
    if (auto s = weak.lock()) { std::lock_guard<std::mutex> lk(s->m); s->gone = true; }
  }).detach();
  host::log("stream: helper started (pid %lu)", (unsigned long)pi.dwProcessId);
  return p;
}

// The helper's own "error <text>" line as shown: printable text only, capped.
std::string note_of(const std::string& line) {
  std::string out;
  for (char c : line.substr(6, 220)) if ((uint8_t)c >= 0x20 && c != 0x7F) out.push_back(c);
  if (!out.empty()) out[0] = (char)toupper((uint8_t)out[0]);
  return out + ".";
}

// "addr <ip> <port> <ip> <port>": the addresses the other side may punch to (zeros and unusable ones left out).
std::vector<Endpoint> parse_addr(const std::string& line) {
  std::vector<Endpoint> out;
  char ip1[32] = {}, ip2[32] = {};
  unsigned p1 = 0, p2 = 0;
  if (std::sscanf(line.c_str(), "addr %31s %u %31s %u", ip1, &p1, ip2, &p2) != 4) return out;
  for (auto [ip, port] : {std::pair<const char*, unsigned>(ip1, p1), std::pair<const char*, unsigned>(ip2, p2)}) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255 || port > 65535) continue;
    Endpoint e; e.ip = a << 24 | b << 16 | c << 8 | d; e.port = (uint16_t)port;
    if (!sw::endpoint_ok(e)) continue;
    bool dup = false;
    for (auto& o : out) dup |= o.ip == e.ip && o.port == e.port;
    if (!dup) out.push_back(e);
  }
  return out;
}

// ---------------------------------------------------------------- state (all under g_mu)
std::mutex g_mu;
LinkInfo g_link;
std::vector<std::vector<uint8_t>> g_out;   // to the link, sent in tick()

struct Pair {          // one stream connection: this side's exe and the other side's addresses
  uint8_t peer = 0xFE;
  Token token{};       // the listener's own token: only these two know it
  ProcPtr proc;
  std::vector<Endpoint> mine, theirs;
  bool peered = false, linked = false;
  uint64_t at = 0;     // when it started
};
struct Sender {
  bool on = false;
  Token token{};       // the offer
  ProcPtr local;       // plays here
  std::vector<Pair> listeners;
  std::wstring path;
  std::string title;
  int current = -1;
  bool playing = false, paused = false;
  uint64_t started_ms = 0;
} g_send;
struct Receiver {
  bool on = false;
  uint8_t from = 0xFE;
  Token offer{};
  Pair pair;
  std::string title, name;
} g_recv;
struct Offer { bool on = false; uint8_t from = 0xFE; Token token{}; std::string title, name; } g_offer;
std::vector<Token> g_declined;
int g_volume_sent = -1;

// The library.
std::string g_folder;
bool g_folder_changed = false;
std::vector<std::wstring> g_paths;
std::vector<std::string> g_names;
uint64_t g_songs_version = 0;
bool g_scanning = false;
uint64_t g_scan_gen = 0;

// Incoming rendezvous messages (any thread), handled in tick().
std::mutex g_in_mu;
struct In { int kind; uint8_t from; std::vector<uint8_t> bytes; };
std::deque<In> g_in;

void say(const sw::LinkMessage& m) {
  if (g_link.kind) g_out.push_back(sw::encode(m));
}
void say(sw::Link type, const Token& t, const std::string& title = {}, const std::vector<Endpoint>& addrs = {}) {
  sw::LinkMessage m; m.type = type; m.token = t; m.title = title; m.addrs = addrs;
  say(m);
}
void try_peer(Pair& p, bool listener_side) {
  if (p.peered || !p.proc || p.mine.empty() || p.theirs.empty()) return;
  std::string cmd = "peer " + hex(p.token);
  for (auto& e : p.theirs) cmd += " " + ip_text(e.ip) + " " + std::to_string(e.port);
  p.proc->write(cmd);
  if (listener_side) p.proc->write("accept 1");
  p.peered = true;
}
void send_song(const ProcPtr& p) { if (p && !g_send.path.empty()) p->write("send " + utf8(g_send.path)); }
void end_pair(Pair& p) { if (p.proc) p.proc->close(); p = Pair{}; }

void end_sender(bool tell) {
  if (!g_send.on) return;
  if (tell) say(sw::Link::Stop, g_send.token);
  if (g_send.local) g_send.local->close();
  for (auto& l : g_send.listeners) end_pair(l);
  g_send = Sender{};
}
void end_receiver(bool tell) {
  if (!g_recv.on) return;
  if (tell) say(sw::Link::Stop, g_recv.pair.token);
  end_pair(g_recv.pair);
  g_recv = Receiver{};
}

int index_of(const std::wstring& path) {
  for (size_t i = 0; i < g_paths.size(); ++i) if (g_paths[i] == path) return (int)i;
  return -1;
}
std::string title_of(int i) { return sw::clean_title(g_names[i]); }

void play_locked(int index) {
  if (index < 0 || index >= (int)g_paths.size()) return;
  end_receiver(true);   // one stream at a time: hearing two at once helps no one
  if (!g_send.on) {
    g_send.local = start_proc();
    if (!g_send.local) return;
    g_send.on = true;
    g_send.token = random_token();
    g_send.local->write("volume " + std::to_string(host::media::media_volume()));
    g_send.local->write("listen");
  }
  g_send.current = index;
  g_send.path = g_paths[index];
  g_send.title = title_of(index);
  g_send.playing = false;
  g_send.paused = false;
  g_send.started_ms = now_ms();
  g_note.clear();
  send_song(g_send.local);
  for (auto& l : g_send.listeners) if (l.linked) send_song(l.proc);
  say(sw::Link::Offer, g_send.token, g_send.title);
}

// ---- the rendezvous, received ----
void on_link_message(uint8_t from, const std::vector<uint8_t>& bytes) {
  sw::LinkMessage m;
  if (!sw::decode(bytes.data(), bytes.size(), &m)) return;   // refused whole
  if (from == g_link.self) return;
  switch (m.type) {
    case sw::Link::Offer: {
      if (g_recv.on && g_recv.from == from && g_recv.offer == m.token) { g_recv.title = m.title; return; }
      if (g_recv.on) return;   // already listening to someone
      if (std::find(g_declined.begin(), g_declined.end(), m.token) != g_declined.end()) return;
      g_offer.on = true; g_offer.from = from; g_offer.token = m.token; g_offer.title = m.title;
      g_offer.name = g_link.name ? sw::clean_title(g_link.name(from)) : std::string();
      return;
    }
    case sw::Link::Accept: {
      if (!g_send.on) return;
      // A player listens once: a repeat within a few seconds is ignored (no helper started for each of a flood).
      for (auto& l : g_send.listeners) if (l.peer == from && now_ms() - l.at < 5000) return;
      for (auto& l : g_send.listeners) if (l.peer == from) end_pair(l);
      g_send.listeners.erase(std::remove_if(g_send.listeners.begin(), g_send.listeners.end(), [](const Pair& p) { return !p.proc; }),
                             g_send.listeners.end());
      if (g_send.listeners.size() >= kMaxListeners) return;
      Pair p; p.peer = from; p.token = m.token; p.at = now_ms();
      p.proc = start_proc();
      if (!p.proc) return;
      p.proc->write("local 0");   // only the local copy plays here
      p.proc->write("listen");
      g_send.listeners.push_back(std::move(p));
      return;
    }
    case sw::Link::Decline:
      return;
    case sw::Link::Addr: {
      if (g_send.on)
        for (auto& l : g_send.listeners)
          if (l.peer == from && l.token == m.token) { l.theirs = m.addrs; try_peer(l, false); }
      if (g_recv.on && g_recv.from == from && g_recv.pair.token == m.token) { g_recv.pair.theirs = m.addrs; try_peer(g_recv.pair, true); }
      return;
    }
    case sw::Link::Stop: {
      if (g_recv.on && g_recv.from == from && g_recv.offer == m.token) { end_receiver(false); g_note = "The music stopped."; }
      if (g_offer.on && g_offer.from == from && g_offer.token == m.token) g_offer.on = false;
      if (g_send.on)
        for (auto& l : g_send.listeners) if (l.peer == from && l.token == m.token) end_pair(l);
      return;
    }
  }
}

// ---- the helpers' lines ----
// One listener pair's line: true while the pair stays.
bool on_pair_line(Pair& p, const std::string& line, bool listener_side) {
  if (line.rfind("addr ", 0) == 0) {
    p.mine = parse_addr(line);
    if (p.mine.empty()) { g_note = "No network for the stream."; return false; }
    say(sw::Link::Addr, p.token, {}, p.mine);
    try_peer(p, listener_side);
  } else if (line == "linked") {
    p.linked = true;
  } else if (line == "unlinked") {
    if (listener_side) g_note = "The music stopped.";
    return false;
  } else if (line.rfind("error ", 0) == 0) {
    g_note = note_of(line);
    return false;
  }
  return true;
}

void pump_procs() {
  std::string line;
  if (g_send.on && g_send.local) {
    while (g_send.local && g_send.local->pop(&line)) {
      if (line == "playing") g_send.playing = true;
      else if (line == "ended") {
        // The next song in the folder, as a player's library plays; the session stays after the last one.
        const int i = index_of(g_send.path);
        if (i >= 0 && i + 1 < (int)g_paths.size()) play_locked(i + 1);
        else { g_send.playing = false; g_send.current = -1; g_send.title.clear(); }
      } else if (line.rfind("error ", 0) == 0) g_note = note_of(line);
    }
    bool gone = false;
    if (g_send.local) { std::lock_guard<std::mutex> lk(g_send.local->m); gone = g_send.local->gone && g_send.local->lines.empty(); }
    if (gone) { end_sender(true); g_note = "The stream helper stopped."; }
  }
  if (g_send.on) {
    for (auto& l : g_send.listeners) {
      bool keep = true;
      while (keep && l.proc && l.proc->pop(&line)) {
        const bool was_linked = l.linked;
        keep = on_pair_line(l, line, false);
        if (keep && l.linked && !was_linked) {
          // A listener just linked: early in the song everyone starts it again together, later it joins at the next.
          if (!g_send.path.empty() && now_ms() - g_send.started_ms < kRestartForJoinMs) {
            g_send.started_ms = now_ms();
            send_song(g_send.local);
            for (auto& o : g_send.listeners) if (o.linked) send_song(o.proc);
          }
        }
      }
      if (keep && l.proc) { std::lock_guard<std::mutex> lk(l.proc->m); keep = !(l.proc->gone && l.proc->lines.empty()); }
      if (!keep) { say(sw::Link::Stop, l.token); end_pair(l); }
    }
    g_send.listeners.erase(std::remove_if(g_send.listeners.begin(), g_send.listeners.end(), [](const Pair& p) { return !p.proc; }),
                           g_send.listeners.end());
  }
  if (g_recv.on) {
    bool keep = true;
    while (keep && g_recv.pair.proc && g_recv.pair.proc->pop(&line)) keep = on_pair_line(g_recv.pair, line, true);
    if (keep && g_recv.pair.proc) { std::lock_guard<std::mutex> lk(g_recv.pair.proc->m); keep = !(g_recv.pair.proc->gone && g_recv.pair.proc->lines.empty()); }
    if (!keep) end_receiver(true);
  }
}

// ---- the library ----
bool is_song(const std::filesystem::path& p) {
  std::wstring e = p.extension().wstring();
  for (auto& c : e) c = (wchar_t)towlower(c);
  return e == L".mp3" || e == L".flac" || e == L".wav";
}
void scan_locked() {
  const uint64_t gen = ++g_scan_gen;
  const std::wstring root = widen(g_folder.empty() ? default_folder() : g_folder);
  g_scanning = true;
  std::thread([gen, root] {
    std::vector<std::pair<std::wstring, std::wstring>> found;   // relative path (sort key), full path
    std::error_code ec;
    if (!root.empty() && std::filesystem::is_directory(root, ec)) {
      std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec), end;
      for (; !ec && it != end && found.size() < kMaxSongs; it.increment(ec)) {
        if (it.depth() > 6) { it.disable_recursion_pending(); continue; }
        std::error_code fe;
        if (!it->is_regular_file(fe) || !is_song(it->path())) continue;
        found.emplace_back(it->path().lexically_relative(root).wstring(), it->path().wstring());
      }
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0; });
    std::lock_guard<std::mutex> lk(g_mu);
    if (gen != g_scan_gen) return;
    g_paths.clear(); g_names.clear();
    for (auto& f : found) {
      g_paths.push_back(f.second);
      g_names.push_back(utf8(std::filesystem::path(f.second).stem().wstring()));
    }
    ++g_songs_version;
    g_scanning = false;
    if (g_send.on) g_send.current = index_of(g_send.path);
  }).detach();
}

}  // namespace

// ---------------------------------------------------------------- the interface
void set_link(const LinkInfo& link) {
  std::lock_guard<std::mutex> lk(g_mu);
  const bool changed = link.kind != g_link.kind || (link.kind && link.self != g_link.self);
  if (changed && g_link.kind) {
    // The link went away (or became another one): every listener and stream on it ends.
    for (auto& l : g_send.listeners) end_pair(l);
    g_send.listeners.clear();
    end_receiver(false);
    g_offer.on = false;
  }
  g_link = link;
  if (changed && g_link.kind && g_send.on && !g_send.title.empty()) say(sw::Link::Offer, g_send.token, g_send.title);
}

bool is_stream_message(const uint8_t* data, size_t size) {
  return data && size >= 3 && data[0] == 'M' && data[1] == 'U' && data[2] == 'S';
}

void receive(int kind, uint8_t from, const uint8_t* data, size_t size) {
  if (!is_stream_message(data, size) || size > sw::kMaxLink) return;
  std::lock_guard<std::mutex> lk(g_in_mu);
  if (g_in.size() >= 64) return;   // a flood is dropped, never queued without end
  g_in.push_back(In{kind, from, std::vector<uint8_t>(data, data + size)});
}

void tick() {
  std::deque<In> in;
  { std::lock_guard<std::mutex> lk(g_in_mu); in.swap(g_in); }
  std::vector<std::vector<uint8_t>> out;
  LinkInfo link;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& m : in) if (m.kind == g_link.kind) on_link_message(m.from, m.bytes);   // only the link the stream uses
    pump_procs();
    const int v = host::media::media_volume();
    if (v != g_volume_sent) {
      g_volume_sent = v;
      if (g_send.local) g_send.local->write("volume " + std::to_string(v));
      if (g_recv.pair.proc) g_recv.pair.proc->write("volume " + std::to_string(v));
    }
    out.swap(g_out);
    link = g_link;
  }
  if (link.kind && link.send)
    for (auto& m : out) if (!m.empty() && m.size() <= sw::kMaxLink) link.send(m.data(), m.size());
}

void shutdown() {
  std::lock_guard<std::mutex> lk(g_mu);
  end_sender(false);
  end_receiver(false);
  if (g_job) { CloseHandle(g_job); g_job = nullptr; }   // ends any copy still running
}

std::string folder() { std::lock_guard<std::mutex> lk(g_mu); return g_folder; }
void set_folder(const std::string& utf8_path) {
  std::lock_guard<std::mutex> lk(g_mu);
  std::string f = utf8_path;
  while (!f.empty() && (f.back() == ' ' || f.back() == '\r' || f.back() == '\n')) f.pop_back();
  while (!f.empty() && f.front() == ' ') f.erase(0, 1);
  if (f == g_folder && g_songs_version) return;
  if (f != g_folder) g_folder_changed = true;
  g_folder = f;
  scan_locked();
}
bool take_folder_changed() { std::lock_guard<std::mutex> lk(g_mu); const bool c = g_folder_changed; g_folder_changed = false; return c; }
std::string default_folder() {
  static const std::string music = [] {
    PWSTR p = nullptr;
    std::string out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Music, 0, nullptr, &p)) && p) out = utf8(p);
    if (p) CoTaskMemFree(p);
    return out;
  }();
  return music;
}
void rescan() { std::lock_guard<std::mutex> lk(g_mu); scan_locked(); }

void browse() {
  static std::atomic<bool> open{false};
  if (open.exchange(true)) return;
  const std::wstring start = widen(folder().empty() ? default_folder() : folder());
  std::thread([start] {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog* d = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) {
      DWORD opts = 0;
      d->GetOptions(&opts);
      d->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
      d->SetTitle(L"SHFFL: your music folder");
      IShellItem* at = nullptr;
      if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&at)))) { d->SetFolder(at); at->Release(); }
      if (SUCCEEDED(d->Show(nullptr))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(d->GetResult(&item))) {
          PWSTR path = nullptr;
          if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) { set_folder(utf8(path)); CoTaskMemFree(path); }
          item->Release();
        }
      }
      d->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    open = false;
  }).detach();
}

void songs(std::vector<std::string>* names, uint64_t* version) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_songs_version && !g_scanning) scan_locked();   // first look: list the folder
  if (*version == g_songs_version) return;
  *names = g_names;
  *version = g_songs_version;
}

View view() {
  std::lock_guard<std::mutex> lk(g_mu);
  View v;
  v.scanning = g_scanning;
  v.link_up = g_link.kind != 0;
  if (g_send.on) {
    v.current = g_send.current;
    v.playing = g_send.playing && !g_send.title.empty();
    v.paused = g_send.paused;
    v.title = g_send.title;
    for (auto& l : g_send.listeners) (l.linked ? v.listeners : v.joining)++;
  }
  v.offer = g_offer.on && !g_recv.on;
  v.offer_from = g_offer.name;
  v.offer_title = g_offer.title;
  v.listening = g_recv.on;
  v.listen_linked = g_recv.pair.linked;
  v.listen_from = g_recv.name;
  v.listen_title = g_recv.title;
  v.note = g_note;
  return v;
}

void play(int index) { std::lock_guard<std::mutex> lk(g_mu); play_locked(index); }
void pause_resume() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_send.on) return;
  g_send.paused = !g_send.paused;
  const char* c = g_send.paused ? "pause" : "resume";
  if (g_send.local) g_send.local->write(c);
  for (auto& l : g_send.listeners) if (l.proc) l.proc->write(c);
}
void stop() { std::lock_guard<std::mutex> lk(g_mu); end_sender(true); }

void listen(bool yes) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_offer.on) return;
  g_offer.on = false;
  if (!yes) {
    say(sw::Link::Decline, g_offer.token);
    g_declined.push_back(g_offer.token);
    if (g_declined.size() > 32) g_declined.erase(g_declined.begin());
    return;
  }
  end_sender(true);
  Receiver r;
  r.from = g_offer.from; r.offer = g_offer.token; r.title = g_offer.title; r.name = g_offer.name;
  r.pair.peer = g_offer.from;
  r.pair.token = random_token();
  r.pair.proc = start_proc();
  if (!r.pair.proc) return;
  r.on = true;
  r.pair.proc->write("volume " + std::to_string(host::media::media_volume()));
  r.pair.proc->write("listen");
  g_note.clear();
  say(sw::Link::Accept, r.pair.token);
  g_recv = std::move(r);
}
void stop_listening() { std::lock_guard<std::mutex> lk(g_mu); end_receiver(true); }
bool audible() {
  std::lock_guard<std::mutex> lk(g_mu);
  return (g_send.on && g_send.playing && !g_send.paused) || (g_recv.on && g_recv.pair.linked);
}

}  // namespace stream_ctl
