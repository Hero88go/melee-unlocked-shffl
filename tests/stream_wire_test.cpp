// SHFFL Stream's wire formats: round trips, and that every malformed or out-of-limits message is refused whole.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "../src/stream_wire.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

using namespace stream::wire;
static int checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

// A valid MPEG1 Layer III, 320 kbps, 44.1 kHz, stereo frame header (and its length: 144*320000/44100 = 1044).
static std::vector<uint8_t> mp3_frame_bytes() {
  std::vector<uint8_t> f(1044, 0);
  f[0] = 0xFF; f[1] = 0xFB; f[2] = 0xE0; f[3] = 0x00;
  return f;
}
static uint8_t crc8(const uint8_t* p, size_t n) {
  uint8_t c = 0;
  for (size_t i = 0; i < n; ++i) { c ^= p[i]; for (int b = 0; b < 8; ++b) c = (uint8_t)(c & 0x80 ? (c << 1) ^ 7 : c << 1); }
  return c;
}
// A FLAC frame header: block 4096 (code 12? no: 0b1100 = 4096 via 2^(n-8) with n=12), 44.1 kHz (9), stereo
// independent (1), 16 bit (4 -> 0b100), frame number 0, then its CRC-8.
static std::vector<uint8_t> flac_frame_bytes() {
  std::vector<uint8_t> f = {0xFF, 0xF8, (uint8_t)(12 << 4 | 9), (uint8_t)(1 << 4 | 4 << 1), 0x00};
  f.push_back(crc8(f.data(), f.size()));
  f.resize(400, 0x55);
  return f;
}

int main() {
  // ---- frame checks ----
  {
    auto f = mp3_frame_bytes();
    size_t len = 0; uint32_t rate = 0; uint8_t ch = 0;
    CHECK(mp3_frame(f.data(), f.size(), &len, &rate, &ch) && len == 1044 && rate == 44100 && ch == 2);
    f[1] = 0xFD;   // layer II
    CHECK(!mp3_frame(f.data(), f.size(), &len, &rate, &ch));
    f[1] = 0xFB; f[2] = 0xF0;   // bitrate index 15 (bad)
    CHECK(!mp3_frame(f.data(), f.size(), &len, &rate, &ch));
    f[2] = 0xEC;   // sample rate index 3 (reserved)
    CHECK(!mp3_frame(f.data(), f.size(), &len, &rate, &ch));
    CHECK(!mp3_frame(f.data(), 3, &len, &rate, &ch));
  }
  {
    auto f = flac_frame_bytes();
    uint32_t rate = 0; uint8_t ch = 0;
    CHECK(flac_frame(f.data(), f.size(), &rate, &ch) && rate == 44100 && ch == 2);
    f[5] ^= 1;   // the CRC-8 no longer matches
    CHECK(!flac_frame(f.data(), f.size(), &rate, &ch));
    f = flac_frame_bytes(); f[3] = (uint8_t)(5 << 4 | 4 << 1); f[5] = crc8(f.data(), 5);   // 6 channels
    CHECK(!flac_frame(f.data(), f.size(), &rate, &ch));
    f = flac_frame_bytes(); f[2] = (uint8_t)(12 << 4 | 3); f[5] = crc8(f.data(), 5);       // 192 kHz: past the limit
    CHECK(!flac_frame(f.data(), f.size(), &rate, &ch));
  }

  // ---- the rendezvous ----
  {
    LinkMessage m; m.type = Link::Offer; m.token = {1, 2, 3, 4, 5, 6, 7, 8}; m.title = "Song \x01Name\n";
    auto b = encode(m);
    LinkMessage o;
    CHECK(b.size() <= kMaxLink && decode(b.data(), b.size(), &o) && o.type == Link::Offer && o.title == "Song Name" && o.token == m.token);
    b.push_back(0); CHECK(!decode(b.data(), b.size(), &o));   // a trailing byte
    LinkMessage a; a.type = Link::Addr; a.token = m.token; a.addrs = {{0x01020304, 5000}, {0xC0A80001, 5001}};
    b = encode(a);
    CHECK(decode(b.data(), b.size(), &o) && o.addrs.size() == 2 && o.addrs[1].port == 5001);
    // Addresses a peer must not name: loopback, 0.x, multicast, broadcast, port 0. Each refuses the whole message.
    for (Endpoint bad : {Endpoint{0x7F000001, 5000}, Endpoint{0x00000001, 5000}, Endpoint{0xE0000001, 5000},
                         Endpoint{0xFFFFFFFF, 5000}, Endpoint{0x01020304, 0}}) {
      LinkMessage x = a; x.addrs.push_back(bad);
      const auto xb = encode(x);
      LinkMessage xo;
      CHECK(!decode(xb.data(), xb.size(), &xo));
      CHECK(!endpoint_ok(bad));
    }
    CHECK(endpoint_ok(Endpoint{0xC0A80001, 5001}));
    b[13] = 0; CHECK(!decode(b.data(), b.size(), &o));   // no addresses
    std::vector<uint8_t> together = {'M', 'U', 'M', 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!decode(together.data(), together.size(), &o));   // Together's own messages are not ours
  }

  // ---- the stream ----
  {
    PacketMessage m; m.type = Packet::Audio; m.token = {9, 9, 9, 9, 9, 9, 9, 9};
    m.audio.seq = 7; m.audio.media_ms = 1234; m.audio.codec = Codec::Mp3; m.audio.rate = 44100; m.audio.channels = 2;
    m.audio.payload = mp3_frame_bytes();
    auto b = encode(m);
    PacketMessage o;
    CHECK(b.size() <= kMaxPacket && decode(b.data(), b.size(), &o) && o.audio.seq == 7 && o.audio.payload.size() == 1044);
    m.audio.rate = 48000; b = encode(m); CHECK(!decode(b.data(), b.size(), &o));    // says 48k, the frame is 44.1k
    m.audio.rate = 44100; m.audio.channels = 6; b = encode(m); CHECK(!decode(b.data(), b.size(), &o));
    m.audio.channels = 2; m.audio.payload[0] = 0; b = encode(m); CHECK(!decode(b.data(), b.size(), &o));   // not a frame
    m.audio.payload = mp3_frame_bytes(); m.audio.fragment = 1; m.audio.fragments = 1; b = encode(m); CHECK(!decode(b.data(), b.size(), &o));
    m.audio.fragment = 1; m.audio.fragments = 3; m.audio.payload.assign(900, 0x11); b = encode(m);
    CHECK(decode(b.data(), b.size(), &o));   // a later fragment carries the frame's middle, no header
    m.audio.fragments = 200; b = encode(m); CHECK(!decode(b.data(), b.size(), &o));
    m.audio = {}; m.audio.codec = Codec::Pcm16; m.audio.channels = 2; m.audio.payload.assign(1001, 0); b = encode(m);
    CHECK(!decode(b.data(), b.size(), &o));   // not whole samples
    m.audio.payload.assign(1000, 0); b = encode(m); CHECK(decode(b.data(), b.size(), &o));
    std::vector<uint8_t> big(kMaxPacket + 1, 0); std::memcpy(big.data(), b.data(), 13);
    CHECK(!decode(big.data(), big.size(), &o));
    PacketMessage c; c.type = Packet::Clock; c.clock.sender_ms = 123456789012ull; c.clock.media_ms = 99; c.clock.playing = 1; c.clock.song = 4;
    b = encode(c); CHECK(decode(b.data(), b.size(), &o) && o.clock.sender_ms == 123456789012ull && o.clock.song == 4);
    PacketMessage n; n.type = Packet::Nack; n.nacks = {1, 2, 3}; b = encode(n);
    CHECK(decode(b.data(), b.size(), &o) && o.nacks.size() == 3);
  }

  // ---- random bytes never pass as audio a decoder would see unchecked ----
  {
    std::mt19937 rng(42);
    int passed = 0;
    for (int i = 0; i < 200000; ++i) {
      std::vector<uint8_t> b(13 + rng() % 1188);
      for (auto& x : b) x = (uint8_t)rng();
      b[0] = 'S'; b[1] = 'F'; b[2] = 'L'; b[3] = 1;
      PacketMessage o;
      if (decode(b.data(), b.size(), &o) && o.type == Packet::Audio) {
        ++passed;
        CHECK(audio_shape_ok(o.audio.rate, o.audio.channels) && o.audio.payload.size() <= kMaxPacket);
      }
    }
    std::printf("random packets accepted as audio: %d of 200000 (each inside the limits)\n", passed);
  }
  std::printf("stream wire: %d checks\n", checks);
  return 0;
}
