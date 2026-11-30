// SHFFL Stream's wire formats and checks (stream_wire.h).
// SPDX-License-Identifier: GPL-2.0-or-later
#include "stream_wire.h"

namespace stream::wire {
namespace {

void put16(std::vector<uint8_t>& o, uint16_t v) { o.push_back((uint8_t)(v >> 8)); o.push_back((uint8_t)v); }
void put32(std::vector<uint8_t>& o, uint32_t v) { for (int s = 24; s >= 0; s -= 8) o.push_back((uint8_t)(v >> s)); }
void put64(std::vector<uint8_t>& o, uint64_t v) { for (int s = 56; s >= 0; s -= 8) o.push_back((uint8_t)(v >> s)); }

struct Reader {
  const uint8_t* p; size_t n, at = 0; bool bad = false;
  bool need(size_t k) { if (bad || n - at < k) { bad = true; return false; } return true; }
  uint8_t u8() { return need(1) ? p[at++] : 0; }
  uint16_t u16() { if (!need(2)) return 0; uint16_t v = (uint16_t)(p[at] << 8 | p[at + 1]); at += 2; return v; }
  uint32_t u32() { uint32_t v = 0; if (!need(4)) return 0; for (int i = 0; i < 4; ++i) v = v << 8 | p[at++]; return v; }
  uint64_t u64() { uint64_t v = 0; if (!need(8)) return 0; for (int i = 0; i < 8; ++i) v = v << 8 | p[at++]; return v; }
  bool done() const { return !bad && at == n; }
};

bool valid_utf8(const std::string& s) {
  for (size_t i = 0; i < s.size();) {
    const uint8_t c = (uint8_t)s[i];
    size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (!len || i + len > s.size()) return false;
    for (size_t k = 1; k < len; ++k) if (((uint8_t)s[i + k] & 0xC0) != 0x80) return false;
    i += len;
  }
  return true;
}

}  // namespace

std::string clean_title(const std::string& in) {
  std::string out;
  for (size_t i = 0; i < in.size();) {
    const uint8_t c = (uint8_t)in[i];
    size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (!len || i + len > in.size()) { ++i; continue; }
    bool ok = true;
    for (size_t k = 1; k < len; ++k) if (((uint8_t)in[i + k] & 0xC0) != 0x80) ok = false;
    if (!ok) { ++i; continue; }
    if (len == 1 && (c < 0x20 || c == 0x7F)) { ++i; continue; }
    if (out.size() + len > kMaxTitle) break;
    out.append(in, i, len);
    i += len;
  }
  return out;
}

bool endpoint_ok(const Endpoint& e) {
  const uint32_t top = e.ip >> 24;
  return e.port != 0 && top != 0 && top != 127 && top < 224;
}

// ---- the rendezvous ----
std::vector<uint8_t> encode(const LinkMessage& m) {
  std::vector<uint8_t> o = {'M', 'U', 'S', kVersion, (uint8_t)m.type};
  o.insert(o.end(), m.token.begin(), m.token.end());
  if (m.type == Link::Offer) {
    const std::string t = clean_title(m.title);
    o.push_back((uint8_t)t.size());
    o.insert(o.end(), t.begin(), t.end());
  } else if (m.type == Link::Addr) {
    const size_t n = m.addrs.size() < kMaxAddrs ? m.addrs.size() : kMaxAddrs;
    o.push_back((uint8_t)n);
    for (size_t i = 0; i < n; ++i) { put32(o, m.addrs[i].ip); put16(o, m.addrs[i].port); }
  }
  return o;
}

bool decode(const uint8_t* data, size_t size, LinkMessage* out) {
  if (!data || !out || size < 13 || size > kMaxLink || data[0] != 'M' || data[1] != 'U' || data[2] != 'S' || data[3] != kVersion) return false;
  Reader r{data, size, 4};
  LinkMessage m;
  const uint8_t type = r.u8();
  if (type < 1 || type > 5) return false;
  m.type = (Link)type;
  for (auto& b : m.token) b = r.u8();
  if (m.type == Link::Offer) {
    const uint8_t len = r.u8();
    if (len > kMaxTitle || !r.need(len)) return false;
    m.title.assign((const char*)data + r.at, len);
    r.at += len;
    if (!valid_utf8(m.title) || clean_title(m.title) != m.title) return false;
  } else if (m.type == Link::Addr) {
    const uint8_t n = r.u8();
    if (n == 0 || n > kMaxAddrs) return false;
    for (uint8_t i = 0; i < n; ++i) {
      Endpoint e; e.ip = r.u32(); e.port = r.u16();
      if (!endpoint_ok(e)) return false;
      m.addrs.push_back(e);
    }
  }
  if (!r.done()) return false;
  *out = std::move(m);
  return true;
}

// ---- the stream ----
std::vector<uint8_t> encode(const PacketMessage& m) {
  std::vector<uint8_t> o = {'S', 'F', 'L', kVersion, (uint8_t)m.type};
  o.insert(o.end(), m.token.begin(), m.token.end());
  if (m.type == Packet::Audio) {
    const Audio& a = m.audio;
    put32(o, a.seq); put32(o, a.media_ms); o.push_back((uint8_t)a.codec); put32(o, a.rate);
    o.push_back(a.channels); o.push_back(a.fragment); o.push_back(a.fragments);
    put16(o, (uint16_t)a.payload.size());
    o.insert(o.end(), a.payload.begin(), a.payload.end());
  } else if (m.type == Packet::Nack) {
    const size_t n = m.nacks.size() < kMaxNacks ? m.nacks.size() : kMaxNacks;
    o.push_back((uint8_t)n);
    for (size_t i = 0; i < n; ++i) put32(o, m.nacks[i]);
  } else if (m.type == Packet::Clock) {
    put64(o, m.clock.sender_ms); put32(o, m.clock.media_ms); o.push_back(m.clock.playing ? 1 : 0); put32(o, m.clock.song);
  } else if (m.type == Packet::Format) {
    o.push_back((uint8_t)m.format.codec); put32(o, m.format.rate); o.push_back(m.format.channels); o.push_back(m.format.bits); put32(o, m.format.song);
  }
  return o;
}

bool decode(const uint8_t* data, size_t size, PacketMessage* out) {
  if (!data || !out || size < 13 || size > kMaxPacket || data[0] != 'S' || data[1] != 'F' || data[2] != 'L' || data[3] != kVersion) return false;
  Reader r{data, size, 4};
  PacketMessage m;
  const uint8_t type = r.u8();
  if (type < 1 || type > 7) return false;
  m.type = (Packet)type;
  for (auto& b : m.token) b = r.u8();
  if (m.type == Packet::Audio) {
    Audio& a = m.audio;
    a.seq = r.u32(); a.media_ms = r.u32();
    const uint8_t codec = r.u8();
    if (codec < 1 || codec > 4) return false;
    a.codec = (Codec)codec;
    a.rate = r.u32(); a.channels = r.u8(); a.fragment = r.u8(); a.fragments = r.u8();
    const uint16_t len = r.u16();
    if (r.bad || !audio_shape_ok(a.rate, a.channels)) return false;
    if (a.fragments == 0 || a.fragments > kMaxFragments || a.fragment >= a.fragments) return false;
    if (len == 0 || !r.need(len)) return false;
    a.payload.assign(data + r.at, data + r.at + len);
    r.at += len;
    // A frame's first fragment must start with that codec's own header; PCM is whole samples.
    if (a.fragment == 0) {
      size_t flen = 0; uint32_t rate = 0; uint8_t ch = 0;
      if (a.codec == Codec::Mp3 && (!mp3_frame(a.payload.data(), a.payload.size(), &flen, &rate, &ch) || rate != a.rate || ch != a.channels)) return false;
      if (a.codec == Codec::Flac && !flac_frame(a.payload.data(), a.payload.size(), &rate, &ch)) return false;
      if (a.codec == Codec::Flac && ((rate && rate != a.rate) || (ch && ch != a.channels))) return false;
    }
    const size_t sample = (a.codec == Codec::Pcm16 ? 2 : a.codec == Codec::Pcm24 ? 3 : 1) * (size_t)a.channels;
    if ((a.codec == Codec::Pcm16 || a.codec == Codec::Pcm24) && a.payload.size() % sample) return false;
  } else if (m.type == Packet::Nack) {
    const uint8_t n = r.u8();
    if (n == 0 || n > kMaxNacks) return false;
    for (uint8_t i = 0; i < n; ++i) m.nacks.push_back(r.u32());
  } else if (m.type == Packet::Clock) {
    m.clock.sender_ms = r.u64(); m.clock.media_ms = r.u32();
    const uint8_t playing = r.u8();
    if (playing > 1) return false;
    m.clock.playing = playing; m.clock.song = r.u32();
  } else if (m.type == Packet::Format) {
    const uint8_t codec = r.u8();
    if (codec < 1 || codec > 4) return false;
    m.format.codec = (Codec)codec; m.format.rate = r.u32(); m.format.channels = r.u8(); m.format.bits = r.u8(); m.format.song = r.u32();
    if (r.bad || !audio_shape_ok(m.format.rate, m.format.channels) || (m.format.bits != 16 && m.format.bits != 24)) return false;
  }
  if (!r.done()) return false;
  *out = std::move(m);
  return true;
}

// ---- frame checks ----
bool mp3_frame(const uint8_t* p, size_t size, size_t* length, uint32_t* rate, uint8_t* channels) {
  if (!p || size < 4) return false;
  if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return false;
  const int version = (p[1] >> 3) & 3;           // 0 MPEG2.5, 1 reserved, 2 MPEG2, 3 MPEG1
  const int layer = (p[1] >> 1) & 3;             // 1 = Layer III
  const int bitrate_index = (p[2] >> 4) & 15, rate_index = (p[2] >> 2) & 3, padding = (p[2] >> 1) & 1;
  if (version == 1 || layer != 1 || bitrate_index == 0 || bitrate_index == 15 || rate_index == 3) return false;
  static const uint16_t kbps1[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
  static const uint16_t kbps2[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
  static const uint32_t rates[3][3] = {{11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}};
  static const uint32_t rates1[3] = {44100, 48000, 32000};
  const uint32_t sr = version == 3 ? rates1[rate_index] : rates[version][rate_index];
  const uint32_t br = (version == 3 ? kbps1[bitrate_index] : kbps2[bitrate_index]) * 1000u;
  const size_t len = version == 3 ? 144u * br / sr + padding : 72u * br / sr + padding;
  if (len < 4 || len > 2881) return false;
  if (length) *length = len;
  if (rate) *rate = sr;
  if (channels) *channels = ((p[3] >> 6) & 3) == 3 ? 1 : 2;
  return true;
}

bool flac_frame(const uint8_t* p, size_t size, uint32_t* rate, uint8_t* channels) {
  if (!p || size < 6) return false;
  if (p[0] != 0xFF || (p[1] & 0xFE) != 0xF8) return false;   // sync 0b11111111111110, reserved 0
  const int block = p[2] >> 4, rate_code = p[2] & 15, ch_code = p[3] >> 4, depth = (p[3] >> 1) & 7;
  if (block == 0 || rate_code == 15 || ch_code > 10 || depth == 3 || depth == 7 || (p[3] & 1)) return false;
  // The UTF-8-like frame or sample number.
  size_t at = 4;
  const uint8_t lead = p[at];
  int extra = lead < 0x80 ? 0 : (lead & 0xE0) == 0xC0 ? 1 : (lead & 0xF0) == 0xE0 ? 2 : (lead & 0xF8) == 0xF0 ? 3 :
              (lead & 0xFC) == 0xF8 ? 4 : (lead & 0xFE) == 0xFC ? 5 : (lead == 0xFE ? 6 : -1);
  if (extra < 0 || at + 1 + extra > size) return false;
  for (int k = 1; k <= extra; ++k) if ((p[at + k] & 0xC0) != 0x80) return false;
  at += 1 + extra;
  if (block == 6) at += 1; else if (block == 7) at += 2;
  if (rate_code == 12) at += 1; else if (rate_code == 13 || rate_code == 14) at += 2;
  if (at + 1 > size) return false;
  // CRC-8 (poly 0x07) of everything before it.
  uint8_t crc = 0;
  for (size_t i = 0; i < at; ++i) {
    crc ^= p[i];
    for (int b = 0; b < 8; ++b) crc = (uint8_t)(crc & 0x80 ? (crc << 1) ^ 0x07 : crc << 1);
  }
  if (crc != p[at]) return false;
  static const uint32_t rates[12] = {0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
  uint32_t sr = rate_code < 12 ? rates[rate_code] : 0;
  if (sr && (sr < 8000 || sr > 96000)) return false;   // 176.4 and 192 kHz are past the stream's limit
  if (rate) *rate = sr;
  if (channels) *channels = (uint8_t)(ch_code <= 7 ? ch_code + 1 : 2);
  if (ch_code <= 7 && ch_code + 1 > 2) return false;   // more than 2 channels
  return true;
}

}  // namespace stream::wire
