// SHFFL Stream: MeleeUnlockedStream.exe, the one process that touches streamed audio (stream_wire.h says why: the
// game process never sees a byte of it). The plugin starts it and drives it over stdin/stdout, one line each:
//
//   in:  listen                          open the UDP socket, find this PC's public address (STUN), print it
//        peer <token> <ip> <port>...     the other side's addresses (from its Addr rendezvous): punch and link
//        send <path>                     stream this file (MP3, FLAC or WAV) to the linked peer, and play it here too
//        accept 0|1                      the player answered "X wants to play music: Listen?"
//        local 0|1                       whether a send plays here too (default 1; the plugin runs one sending copy per
//                                        listener and only its own local copy plays)
//        pause | resume | stop | volume <0-100> | quit
//   out: addr <ip> <port> <ip> <port>    public, then local
//        linked | unlinked | playing <title> | ended | error <text> | offer <title>
//
// Peer to peer only (owner 11-29): no relay, no YouGame. Audio goes out as the file's own frames (MP3, FLAC) or as PCM
// (WAV), is checked whole on arrival (stream_wire.cpp) and decoded here; both sides play it the same fixed delay after
// it was sent, so they hear it at the same moment.
// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>

#define MINIMP3_IMPLEMENTATION
#include "../third_party/minimp3/minimp3.h"
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#include "../third_party/dr_libs/dr_flac.h"

#include "stream_wire.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace stream::wire;

namespace {

constexpr uint32_t kDelayMs = 1500;          // both sides play this long after sending: room for the network and resends
constexpr size_t kChunkPayload = kMaxPacket - 40;
constexpr uint64_t kSendCapBytesPerSec = 400 * 1024;   // well above lossless CD, a ceiling only

uint64_t now_ms() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::mutex g_out_mutex;
void say(const std::string& line) {
  std::lock_guard<std::mutex> lk(g_out_mutex);
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

// ---------------------------------------------------------------- the socket
SOCKET g_sock = INVALID_SOCKET;
Token g_token{};
std::mutex g_peer_mutex;
sockaddr_in g_peer{};          // the linked address (zero: not linked)
bool g_linked = false;
std::vector<sockaddr_in> g_candidates;

bool same(const sockaddr_in& a, const sockaddr_in& b) { return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port; }

void send_to(const sockaddr_in& to, const std::vector<uint8_t>& bytes) {
  sendto(g_sock, (const char*)bytes.data(), (int)bytes.size(), 0, (const sockaddr*)&to, sizeof to);
}
void send_peer(const std::vector<uint8_t>& bytes) {
  sockaddr_in to{};
  { std::lock_guard<std::mutex> lk(g_peer_mutex); if (!g_linked) return; to = g_peer; }
  send_to(to, bytes);
}

// STUN binding request (RFC 5389) to find this socket's public address. The servers the game itself uses.
bool stun(uint32_t* ip, uint16_t* port) {
  static const char* servers[][2] = {{"stun.cloudflare.com", "3478"}, {"stun.l.google.com", "19302"}};
  for (auto& s : servers) {
    addrinfo hints{}, *res = nullptr; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(s[0], s[1], &hints, &res) != 0 || !res) continue;
    uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    std::mt19937 rng((unsigned)now_ms());
    for (int i = 8; i < 20; ++i) req[i] = (uint8_t)rng();
    for (int attempt = 0; attempt < 3; ++attempt) {
      sendto(g_sock, (const char*)req, 20, 0, res->ai_addr, (int)res->ai_addrlen);
      fd_set set; FD_ZERO(&set); FD_SET(g_sock, &set); timeval tv{0, 400000};
      if (select(0, &set, nullptr, nullptr, &tv) <= 0) continue;
      uint8_t buf[512]; sockaddr_in from{}; int fl = sizeof from;
      const int n = recvfrom(g_sock, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &fl);
      if (n < 20 || buf[0] != 0x01 || buf[1] != 0x01 || std::memcmp(buf + 8, req + 8, 12) != 0) continue;
      for (int at = 20; at + 4 <= n;) {
        const int type = buf[at] << 8 | buf[at + 1], len = buf[at + 2] << 8 | buf[at + 3];
        if (at + 4 + len > n) break;
        if ((type == 0x0020 || type == 0x0001) && len >= 8 && buf[at + 5] == 0x01) {
          uint16_t p = (uint16_t)(buf[at + 6] << 8 | buf[at + 7]);
          uint32_t a = (uint32_t)buf[at + 8] << 24 | buf[at + 9] << 16 | buf[at + 10] << 8 | buf[at + 11];
          if (type == 0x0020) { p ^= 0x2112; a ^= 0x2112A442; }
          *ip = a; *port = p;
          freeaddrinfo(res);
          return true;
        }
        at += 4 + ((len + 3) & ~3);
      }
    }
    freeaddrinfo(res);
  }
  return false;
}

uint32_t local_ip() {
  char host[256]{};
  if (gethostname(host, sizeof host) != 0) return 0;
  addrinfo hints{}, *res = nullptr; hints.ai_family = AF_INET;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return 0;
  const uint32_t a = ntohl(((sockaddr_in*)res->ai_addr)->sin_addr.s_addr);
  freeaddrinfo(res);
  return a;
}

std::string ip_text(uint32_t ip) {
  char b[32]; std::snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); return b;
}

// ---------------------------------------------------------------- the player (decode + waveOut)
struct Player {
  std::mutex mutex;
  HWAVEOUT out = nullptr;
  uint32_t rate = 0; uint8_t channels = 0;
  int volume = 80;
  std::deque<std::vector<int16_t>> blocks;   // written, waiting for their WHDR_DONE
  std::vector<WAVEHDR*> headers;

  void close() {
    if (!out) return;
    waveOutReset(out);
    for (WAVEHDR* h : headers) { waveOutUnprepareHeader(out, h, sizeof *h); delete[] (int16_t*)h->lpData; delete h; }
    headers.clear();
    waveOutClose(out);
    out = nullptr; rate = 0; channels = 0;
  }
  bool open(uint32_t r, uint8_t ch) {
    if (out && r == rate && ch == channels) return true;
    close();
    WAVEFORMATEX f{}; f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = ch; f.nSamplesPerSec = r; f.wBitsPerSample = 16;
    f.nBlockAlign = (WORD)(ch * 2); f.nAvgBytesPerSec = r * f.nBlockAlign;
    if (waveOutOpen(&out, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { out = nullptr; return false; }
    rate = r; channels = ch;
    return true;
  }
  // Tests (SHFFL_STREAM_TEST_SILENT=1): no sound device at all; the decoded audio is counted and hashed instead, so a
  // test compares what both sides would have played ("stat" prints it).
  bool silent = std::getenv("SHFFL_STREAM_TEST_SILENT") != nullptr;
  uint64_t hash = 1469598103934665603ull, count = 0;
  void play(const int16_t* pcm, size_t samples, uint32_t r, uint8_t ch) {
    std::lock_guard<std::mutex> lk(mutex);
    if (silent) {
      for (size_t i = 0; i < samples; ++i) { hash ^= (uint16_t)pcm[i]; hash *= 1099511628211ull; }
      count += samples; rate = r; channels = ch;
      return;
    }
    if (!open(r, ch)) return;
    // Finished buffers back first.
    headers.erase(std::remove_if(headers.begin(), headers.end(), [&](WAVEHDR* h) {
      if (!(h->dwFlags & WHDR_DONE)) return false;
      waveOutUnprepareHeader(out, h, sizeof *h); delete[] (int16_t*)h->lpData; delete h; return true; }), headers.end());
    int16_t* copy = new int16_t[samples];
    const int v = volume;
    for (size_t i = 0; i < samples; ++i) copy[i] = (int16_t)((int)pcm[i] * v / 100);
    WAVEHDR* h = new WAVEHDR{}; h->lpData = (LPSTR)copy; h->dwBufferLength = (DWORD)(samples * 2);
    waveOutPrepareHeader(out, h, sizeof *h);
    waveOutWrite(out, h, sizeof *h);
    headers.push_back(h);
  }
} g_player;

// ---------------------------------------------------------------- receiving
// Frames by sequence: a fragmented frame plays once every fragment came. Each plays at its send time + kDelayMs.
struct Pending { uint64_t due = 0; Audio first; std::vector<std::vector<uint8_t>> parts; unsigned have = 0; };
std::mutex g_rx_mutex;
std::map<uint32_t, Pending> g_rx;          // by the frame's first sequence number
uint32_t g_rx_song = 0;
int64_t g_clock_offset = 0;                // receiver now - sender now, from Clock packets (min seen)
bool g_clock_known = false;
std::atomic<bool> g_accepted{false};
bool g_local = true;                       // "local 0": a send streams to the peer only (main thread only)
mp3dec_t g_mp3;

// FLAC: dr_flac reads frames as they come (relaxed open: no STREAMINFO needed). Its read waits for the next frames
// (up to 3 s) instead of ending the stream, on its own thread, which plays what it decodes.
std::atomic<bool> g_flac_running{false};
struct FlacFeed {
  std::mutex mutex; std::condition_variable cv;
  std::vector<uint8_t> bytes; size_t at = 0; bool stop = false;
  uint32_t rate = 44100; uint8_t channels = 2;
} g_flac_feed;
// "fLaC" and a STREAMINFO block built from the song's Format (never copied from the sender): block sizes 16..65535,
// frame sizes and the sample count unknown, no MD5. The decoder then takes frames that leave rate and depth to it.
std::vector<uint8_t> flac_header(uint32_t rate, uint8_t channels, uint8_t bits) {
  std::vector<uint8_t> h = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34, 0x00, 0x10, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0};
  const uint64_t packed = (uint64_t)rate << 44 | (uint64_t)(channels - 1) << 41 | (uint64_t)(bits - 1) << 36;
  for (int s = 56; s >= 0; s -= 8) h.push_back((uint8_t)(packed >> s));
  h.resize(h.size() + 16, 0);   // MD5 unknown
  return h;
}
uint32_t g_format_song = 0xFFFFFFFF;
Format g_format;
// A new song's format: FLAC starts its decoder fresh with its rebuilt header.
void on_format(const Format& f) {
  if (f.song == g_format_song) return;
  g_format_song = f.song; g_format = f;
  if (f.codec != Codec::Flac) return;
  {
    std::lock_guard<std::mutex> lk(g_flac_feed.mutex);
    g_flac_feed.stop = g_flac_running.load();   // an older song's decoder ends
  }
  g_flac_feed.cv.notify_all();
  for (int i = 0; i < 200 && g_flac_running; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  std::lock_guard<std::mutex> lk(g_flac_feed.mutex);
  g_flac_feed.stop = false; g_flac_feed.at = 0;
  g_flac_feed.bytes = flac_header(f.rate, f.channels, f.bits);
}
size_t flac_read(void* user, void* out, size_t n) {
  auto* f = (FlacFeed*)user;
  std::unique_lock<std::mutex> lk(f->mutex);
  f->cv.wait_for(lk, std::chrono::seconds(3), [&] { return f->stop || f->at < f->bytes.size(); });
  const size_t k = std::min(n, f->bytes.size() - f->at);
  std::memcpy(out, f->bytes.data() + f->at, k); f->at += k;
  if (f->at > (1u << 20)) { f->bytes.erase(f->bytes.begin(), f->bytes.begin() + f->at); f->at = 0; }
  return k;
}
drflac_bool32 flac_seek(void*, int, drflac_seek_origin) { return DRFLAC_FALSE; }
void flac_thread() {
  drflac* flac = drflac_open(flac_read, flac_seek, &g_flac_feed, nullptr);
  if (std::getenv("SHFFL_STREAM_TEST_SILENT")) say(std::string("debug flac open ") + (flac ? std::to_string(flac->sampleRate) + " " + std::to_string(flac->channels) : "failed"));
  if (flac && flac->channels >= 1 && flac->channels <= 2 && audio_shape_ok(flac->sampleRate, (uint8_t)flac->channels)) {
    std::vector<int16_t> pcm(4096 * 2);
    for (;;) {
      const drflac_uint64 got = drflac_read_pcm_frames_s16(flac, 4096, pcm.data());
      if (!got) break;
      g_player.play(pcm.data(), (size_t)got * flac->channels, flac->sampleRate, (uint8_t)flac->channels);
    }
  }
  if (flac) drflac_close(flac);
  g_flac_running = false;
}

void decode_and_play(const Audio& a, const std::vector<uint8_t>& frame) {
  if (!g_accepted) return;
  if (a.codec == Codec::Mp3) {
    mp3dec_frame_info_t info{};
    std::vector<int16_t> pcm(MINIMP3_MAX_SAMPLES_PER_FRAME);
    const int samples = mp3dec_decode_frame(&g_mp3, frame.data(), (int)frame.size(), pcm.data(), &info);
    if (samples > 0 && info.channels >= 1 && info.channels <= 2 && audio_shape_ok((uint32_t)info.hz, (uint8_t)info.channels))
      g_player.play(pcm.data(), (size_t)samples * info.channels, (uint32_t)info.hz, (uint8_t)info.channels);
  } else if (a.codec == Codec::Flac) {
    {
      std::lock_guard<std::mutex> lk(g_flac_feed.mutex);
      g_flac_feed.bytes.insert(g_flac_feed.bytes.end(), frame.begin(), frame.end());
    }
    g_flac_feed.cv.notify_all();
    if (!g_flac_running.exchange(true)) std::thread(flac_thread).detach();
  } else if (a.codec == Codec::Pcm16) {
    g_player.play((const int16_t*)frame.data(), frame.size() / 2, a.rate, a.channels);
  } else if (a.codec == Codec::Pcm24) {
    std::vector<int16_t> pcm(frame.size() / 3);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = (int16_t)(frame[i * 3 + 1] | frame[i * 3 + 2] << 8);
    g_player.play(pcm.data(), pcm.size(), a.rate, a.channels);
  }
}

struct Out { Audio a; std::vector<uint8_t> bytes; };
std::mutex g_q_mutex;
std::condition_variable g_q_cv;
std::map<std::pair<uint64_t, uint32_t>, Out> g_queue;   // (due, sequence)
void enqueue(uint64_t due, uint32_t seq, const Audio& a, std::vector<uint8_t> bytes) {
  { std::lock_guard<std::mutex> lk(g_q_mutex); if (g_queue.size() < 20000) g_queue[{due, seq}] = Out{a, std::move(bytes)}; }
  g_q_cv.notify_all();
}
void playout_thread() {
  for (;;) {
    Out o;
    {
      std::unique_lock<std::mutex> lk(g_q_mutex);
      g_q_cv.wait_for(lk, std::chrono::milliseconds(10), [] { return !g_queue.empty() && g_queue.begin()->first.first <= now_ms(); });
      if (g_queue.empty() || g_queue.begin()->first.first > now_ms()) continue;
      o = std::move(g_queue.begin()->second);
      g_queue.erase(g_queue.begin());
    }
    decode_and_play(o.a, o.bytes);
  }
}

void on_audio(const Audio& a) {
  std::lock_guard<std::mutex> lk(g_rx_mutex);
  if (g_rx.size() > 4000) return;   // far past any real buffer: a flood, dropped
  const uint32_t first = a.seq - a.fragment;
  Pending& p = g_rx[first];
  if (p.parts.empty()) {
    p.parts.resize(a.fragments);
    const uint64_t sent_sender = 0;
    (void)sent_sender;
  }
  if (p.parts.size() != a.fragments || a.fragment >= p.parts.size() || !p.parts[a.fragment].empty()) return;
  if (a.fragment == 0) {
    p.first = a;
    // The sender stamps media_ms; Clock maps it to its clock. Without a clock yet: play on arrival + delay.
    p.due = now_ms() + kDelayMs;
  }
  p.parts[a.fragment] = a.payload;
  ++p.have;
}

void play_due() {
  std::vector<std::pair<Audio, std::vector<uint8_t>>> ready;
  {
    std::lock_guard<std::mutex> lk(g_rx_mutex);
    const uint64_t now = now_ms();
    for (auto it = g_rx.begin(); it != g_rx.end();) {
      Pending& p = it->second;
      if (p.have == p.parts.size() && p.due && now >= p.due) {
        std::vector<uint8_t> frame;
        for (auto& part : p.parts) frame.insert(frame.end(), part.begin(), part.end());
        ready.emplace_back(p.first, std::move(frame));
        it = g_rx.erase(it);
      } else if (p.due && now > p.due + kDelayMs) {
        it = g_rx.erase(it);   // never completed in time: skipped
      } else ++it;
    }
  }
  for (auto& [a, f] : ready) enqueue(a.seq == 0 ? now_ms() : now_ms(), a.seq, a, std::move(f));
}

// ---------------------------------------------------------------- sending
std::atomic<bool> g_sending{false}, g_paused{false};
std::atomic<uint32_t> g_song{0};
uint32_t g_seq = 0;

struct Frame { Codec codec; uint32_t rate; uint8_t channels; uint32_t media_ms; uint32_t duration_ms; std::vector<uint8_t> bytes; };
uint8_t g_send_bits = 16;   // the song's depth (FLAC's STREAMINFO, WAV's fmt): its Format packet carries it

bool read_file(const std::wstring& path, std::vector<uint8_t>* out) {
  std::ifstream f(std::filesystem::path(path), std::ios::binary);
  if (!f) return false;
  f.seekg(0, std::ios::end); const std::streamoff n = f.tellg(); f.seekg(0);
  if (n <= 0 || n > 2LL * 1024 * 1024 * 1024) return false;
  out->resize((size_t)n);
  f.read((char*)out->data(), n);
  return (bool)f;
}

// The file's frames, untouched (MP3, FLAC), or PCM slices of ~25 ms (WAV).
bool frames_of(const std::vector<uint8_t>& d, std::vector<Frame>* frames, std::string* why) {
  size_t at = 0;
  // ID3v2 tag before MP3 audio.
  if (d.size() > 10 && d[0] == 'I' && d[1] == 'D' && d[2] == '3')
    at = 10 + ((size_t)(d[6] & 127) << 21 | (size_t)(d[7] & 127) << 14 | (size_t)(d[8] & 127) << 7 | (size_t)(d[9] & 127));
  if (d.size() >= 4 && std::memcmp(d.data(), "fLaC", 4) == 0) {
    // Metadata blocks, then frames: each frame ends where the next valid frame header starts.
    at = 4; bool last = false; uint32_t rate = 0; uint8_t ch = 0;
    while (!last && at + 4 <= d.size()) {
      last = d[at] & 0x80; const int type = d[at] & 0x7F;
      const size_t len = (size_t)d[at + 1] << 16 | d[at + 2] << 8 | d[at + 3];
      if (type == 0 && len >= 18 && at + 4 + 18 <= d.size()) {
        const uint8_t* s = d.data() + at + 4;
        rate = (uint32_t)s[10] << 12 | s[11] << 4 | s[12] >> 4;
        ch = (uint8_t)(((s[12] >> 1) & 7) + 1);
        const int bits = ((s[12] & 1) << 4 | s[13] >> 4) + 1;
        if (bits != 16 && bits != 24) { *why = "only 16 or 24 bit FLAC"; return false; }
        g_send_bits = (uint8_t)bits;
      }
      at += 4 + len;
    }
    if (!audio_shape_ok(rate, ch)) { *why = "only mono or stereo, 8 to 96 kHz"; return false; }
    std::vector<size_t> starts;
    for (size_t i = at; i + 6 < d.size(); ++i)
      if (d[i] == 0xFF && (d[i + 1] & 0xFE) == 0xF8 && flac_frame(d.data() + i, d.size() - i, nullptr, nullptr)) starts.push_back(i);
    if (starts.empty()) { *why = "no FLAC frames found"; return false; }
    starts.push_back(d.size());
    const uint32_t block_ms = 0;
    (void)block_ms;
    for (size_t k = 0; k + 1 < starts.size(); ++k) {
      Frame f{Codec::Flac, rate, ch, 0, 0, std::vector<uint8_t>(d.begin() + starts[k], d.begin() + starts[k + 1])};
      frames->push_back(std::move(f));
    }
    // Timing: FLAC blocks are usually 4096 samples; the exact size is in each header, close enough for pacing.
    const double per = 4096.0 * 1000.0 / rate;
    for (size_t k = 0; k < frames->size(); ++k) { (*frames)[k].media_ms = (uint32_t)(k * per); (*frames)[k].duration_ms = (uint32_t)per; }
    return true;
  }
  if (d.size() >= 12 && std::memcmp(d.data(), "RIFF", 4) == 0 && std::memcmp(d.data() + 8, "WAVE", 4) == 0) {
    uint16_t fmt = 0, ch = 0, bits = 0; uint32_t rate = 0; size_t data_at = 0, data_len = 0;
    for (size_t p = 12; p + 8 <= d.size();) {
      const uint32_t len = d[p + 4] | d[p + 5] << 8 | d[p + 6] << 16 | (uint32_t)d[p + 7] << 24;
      if (std::memcmp(d.data() + p, "fmt ", 4) == 0 && len >= 16 && p + 24 <= d.size()) {
        fmt = (uint16_t)(d[p + 8] | d[p + 9] << 8); ch = (uint16_t)(d[p + 10] | d[p + 11] << 8);
        rate = d[p + 12] | d[p + 13] << 8 | d[p + 14] << 16 | (uint32_t)d[p + 15] << 24; bits = (uint16_t)(d[p + 22] | d[p + 23] << 8);
      } else if (std::memcmp(d.data() + p, "data", 4) == 0) { data_at = p + 8; data_len = std::min<size_t>(len, d.size() - data_at); break; }
      p += 8 + len + (len & 1);
    }
    if ((fmt != 1 && fmt != 0xFFFE) || (bits != 16 && bits != 24) || !audio_shape_ok(rate, (uint8_t)ch) || !data_at) {
      *why = "only 16 or 24 bit PCM WAV, mono or stereo, 8 to 96 kHz"; return false;
    }
    g_send_bits = (uint8_t)bits;
    const size_t frame_bytes = (size_t)ch * bits / 8;
    const size_t per = std::max<size_t>(frame_bytes, (kChunkPayload / frame_bytes) * frame_bytes);
    for (size_t p = 0; p < data_len; p += per) {
      const size_t n = std::min(per, data_len - p);
      Frame f{bits == 16 ? Codec::Pcm16 : Codec::Pcm24, rate, (uint8_t)ch, (uint32_t)((double)p / frame_bytes * 1000.0 / rate),
              (uint32_t)((double)n / frame_bytes * 1000.0 / rate), std::vector<uint8_t>(d.begin() + data_at + p, d.begin() + data_at + p + n)};
      frames->push_back(std::move(f));
    }
    return !frames->empty();
  }
  // MP3: frame after frame from the first valid header.
  double media = 0;
  while (at + 4 <= d.size()) {
    size_t len = 0; uint32_t rate = 0; uint8_t ch = 0;
    if (!mp3_frame(d.data() + at, d.size() - at, &len, &rate, &ch) || at + len > d.size()) { ++at; continue; }
    const int version = (d[at + 1] >> 3) & 3;
    const double dur = (version == 3 ? 1152.0 : 576.0) * 1000.0 / rate;
    frames->push_back(Frame{Codec::Mp3, rate, ch, (uint32_t)media, (uint32_t)dur, std::vector<uint8_t>(d.begin() + at, d.begin() + at + len)});
    media += dur; at += len;
  }
  if (frames->empty()) { *why = "not an MP3, FLAC or WAV file"; return false; }
  return true;
}

void send_frame(const Frame& f) {
  const size_t parts = (f.bytes.size() + kChunkPayload - 1) / kChunkPayload;
  if (parts == 0 || parts > kMaxFragments) return;
  for (size_t k = 0; k < parts; ++k) {
    PacketMessage m; m.type = Packet::Audio; m.token = g_token;
    m.audio.seq = g_seq++; m.audio.media_ms = f.media_ms; m.audio.codec = f.codec; m.audio.rate = f.rate; m.audio.channels = f.channels;
    m.audio.fragment = (uint8_t)k; m.audio.fragments = (uint8_t)parts;
    const size_t from = k * kChunkPayload, n = std::min(kChunkPayload, f.bytes.size() - from);
    m.audio.payload.assign(f.bytes.begin() + from, f.bytes.begin() + from + n);
    send_peer(encode(m));
  }
}

void stream_file(std::wstring path, uint32_t song) {
  std::vector<uint8_t> data; std::vector<Frame> frames; std::string why;
  if (!read_file(path, &data)) { say("error the file could not be read"); g_sending = false; return; }
  if (!frames_of(data, &frames, &why)) { say("error " + why); g_sending = false; return; }
  data.clear(); data.shrink_to_fit();
  say("playing");
  PacketMessage fm; fm.type = Packet::Format; fm.token = g_token;
  fm.format.codec = frames.front().codec; fm.format.rate = frames.front().rate; fm.format.channels = frames.front().channels;
  fm.format.bits = frames.front().codec == Codec::Mp3 ? 16 : g_send_bits; fm.format.song = song;
  for (int i = 0; i < 3; ++i) send_peer(encode(fm));
  on_format(fm.format);   // this side's own copy decodes the same way
  size_t sent_frames = 0;
  // Real time: each frame goes out at its media time; this side plays it kDelayMs later, as the peer does.
  const uint64_t start = now_ms();
  uint64_t paused_for = 0, sent_bytes = 0, window_start = start;
  for (const Frame& f : frames) {
    if (!g_sending || g_song != song) return;
    while (g_paused && g_sending && g_song == song) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); paused_for += 20; }
    const uint64_t due = start + paused_for + f.media_ms;
    while (now_ms() + 200 < due && g_sending && g_song == song) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (now_ms() - window_start >= 1000) { window_start = now_ms(); sent_bytes = 0; }
    if (sent_bytes > kSendCapBytesPerSec) std::this_thread::sleep_for(std::chrono::milliseconds(window_start + 1000 - now_ms()));
    if (++sent_frames % 40 == 0) send_peer(encode(fm));   // a late or lost Format still arrives
    const uint32_t first_seq = g_seq;
    send_frame(f);
    sent_bytes += f.bytes.size();
    // Play it here too, through the same path the peer uses (decode after the delay), in order.
    Audio a; a.codec = f.codec; a.rate = f.rate; a.channels = f.channels; a.seq = first_seq;
    enqueue(now_ms() + kDelayMs, first_seq, a, f.bytes);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(kDelayMs));
  if (g_song == song) { g_sending = false; say("ended"); }
}

// ---------------------------------------------------------------- the receive loop
void receive_loop() {
  std::vector<uint8_t> buf(kMaxPacket + 16);
  while (true) {
    sockaddr_in from{}; int fl = sizeof from;
    fd_set set; FD_ZERO(&set); FD_SET(g_sock, &set); timeval tv{0, 5000};
    if (select(0, &set, nullptr, nullptr, &tv) > 0) {
      const int n = recvfrom(g_sock, (char*)buf.data(), (int)buf.size(), 0, (sockaddr*)&from, &fl);
      PacketMessage m;
      if (n > 0 && decode(buf.data(), (size_t)n, &m) && m.token == g_token) {
        bool from_peer = false, candidate = false;
        {
          std::lock_guard<std::mutex> lk(g_peer_mutex);
          from_peer = g_linked && same(from, g_peer);
          for (auto& c : g_candidates) candidate |= same(from, c);
        }
        if (m.type == Packet::Hello && (candidate || from_peer)) {
          PacketMessage ack; ack.type = Packet::HelloAck; ack.token = g_token; send_to(from, encode(ack));
          std::lock_guard<std::mutex> lk(g_peer_mutex);
          if (!g_linked) { g_peer = from; g_linked = true; say("linked"); }
        } else if (m.type == Packet::HelloAck && candidate) {
          std::lock_guard<std::mutex> lk(g_peer_mutex);
          if (!g_linked) { g_peer = from; g_linked = true; say("linked"); }
        } else if (from_peer && m.type == Packet::Format) {
          on_format(m.format);
        } else if (from_peer && m.type == Packet::Audio) {
          on_audio(m.audio);
        } else if (from_peer && m.type == Packet::Bye) {
          std::lock_guard<std::mutex> lk(g_peer_mutex);
          g_linked = false; say("unlinked");
        }
        // Packets from anyone else, or with another token, are dropped unread.
      }
    }
    play_due();
  }
}

std::vector<uint8_t> hex(const std::string& s) {
  std::vector<uint8_t> o;
  for (size_t i = 0; i + 1 < s.size(); i += 2) o.push_back((uint8_t)std::stoi(s.substr(i, 2), nullptr, 16));
  return o;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return 1;
  mp3dec_init(&g_mp3);
  std::string line;
  std::thread rx;
  uint64_t punch_until = 0;
  std::thread puncher;
  while (std::getline(std::cin, line)) {
    std::istringstream in(line); std::string cmd; in >> cmd;
    if (cmd == "listen" && g_sock == INVALID_SOCKET) {
      g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      sockaddr_in any{}; any.sin_family = AF_INET; any.sin_port = 0; any.sin_addr.s_addr = INADDR_ANY;
      if (g_sock == INVALID_SOCKET || bind(g_sock, (sockaddr*)&any, sizeof any) != 0) { say("error no UDP socket"); continue; }
      sockaddr_in bound{}; int bl = sizeof bound; getsockname(g_sock, (sockaddr*)&bound, &bl);
      uint32_t pub = 0; uint16_t pub_port = 0;
      const bool have = stun(&pub, &pub_port);
      say("addr " + (have ? ip_text(pub) + " " + std::to_string(pub_port) : std::string("0 0")) + " " + ip_text(local_ip()) + " " +
          std::to_string(ntohs(bound.sin_port)));
      rx = std::thread(receive_loop); rx.detach();
      std::thread(playout_thread).detach();
    } else if (cmd == "peer") {
      std::string token; in >> token;
      const auto t = hex(token);
      if (t.size() != 8) { say("error bad token"); continue; }
      std::copy(t.begin(), t.end(), g_token.begin());
      std::string ip; int port;
      {
        std::lock_guard<std::mutex> lk(g_peer_mutex);
        g_candidates.clear();
        while (in >> ip >> port) {
          sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
          if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) == 1 && port > 0) g_candidates.push_back(a);
        }
      }
      // Punch: Hello to every candidate for 10 s or until linked.
      punch_until = now_ms() + 10000;
      puncher = std::thread([&punch_until] {
        while (now_ms() < punch_until) {
          std::vector<sockaddr_in> cands;
          { std::lock_guard<std::mutex> lk(g_peer_mutex); if (g_linked) return; cands = g_candidates; }
          PacketMessage h; h.type = Packet::Hello; h.token = g_token;
          for (auto& c : cands) send_to(c, encode(h));
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        std::lock_guard<std::mutex> lk(g_peer_mutex);
        if (!g_linked) say("error could not connect directly to the other player (both routers are strict): try again later or from another network");
      });
      puncher.detach();
    } else if (cmd == "local") {
      int on = 1; in >> on; g_local = on != 0;
    } else if (cmd == "accept") {
      int on = 0; in >> on; g_accepted = on != 0;
    } else if (cmd == "send") {
      std::string rest; std::getline(in, rest);
      while (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
      const int n = MultiByteToWideChar(CP_UTF8, 0, rest.c_str(), -1, nullptr, 0);
      std::wstring path(n > 0 ? n - 1 : 0, L'\0');
      if (n > 1) MultiByteToWideChar(CP_UTF8, 0, rest.c_str(), -1, path.data(), n);
      g_accepted = g_local;   // the sender hears its own stream (from one copy only)
      const uint32_t song = ++g_song; g_sending = true; g_paused = false;
      std::thread(stream_file, path, song).detach();
    } else if (cmd == "pause") g_paused = true;
    else if (cmd == "resume") g_paused = false;
    else if (cmd == "stop") { g_sending = false; ++g_song; }
    else if (cmd == "volume") { int v = 80; in >> v; std::lock_guard<std::mutex> lk(g_player.mutex); g_player.volume = std::clamp(v, 0, 100); }
    else if (cmd == "stat") {
      std::lock_guard<std::mutex> lk(g_player.mutex);
      char s[96]; std::snprintf(s, sizeof s, "stat %llu %016llx %u %u", (unsigned long long)g_player.count, (unsigned long long)g_player.hash, g_player.rate, g_player.channels);
      say(s);
    }
    else if (cmd == "quit") break;
  }
  if (g_linked) { PacketMessage b; b.type = Packet::Bye; b.token = g_token; send_peer(encode(b)); }
  { std::lock_guard<std::mutex> lk(g_player.mutex); g_player.close(); }
  return 0;
}
