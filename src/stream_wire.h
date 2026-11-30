// SHFFL Stream: live music from a player's own library to the people they play with, peer to peer.
// This file is the pure part: the two wire formats and the checks every byte goes through before anything uses
// it. No sockets, no files, no clock.
//
//  1. The rendezvous, on the game's plugin link (at most 190 bytes, works over Slippi, YouGame and Arena alike):
//     'M' 'U' 'S' 1, type, token[8], then per type (below). Together's messages start 'M' 'U' 'M': an older SHFFL
//     reads neither as the other.
//  2. The stream, on SHFFL's own UDP socket straight between the two PCs (never the game's connection, never a server):
//     'S' 'F' 'L' 1, type, token[8], then per type. At most kMaxPacket bytes.
//
// Safety (owner 11-29: "make sure they can't send malicious files"): nothing here is ever a file. Audio packets carry
// MP3 frames, FLAC frames or plain PCM only, each frame header checked here before a decoder sees it, inside strict
// limits (2 channels, 8-96 kHz, 16 or 24 bit). A packet that fails any check is refused whole.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace stream::wire {

constexpr uint8_t kVersion = 1;
constexpr size_t kMaxLink = 190;        // the plugin link's message size
constexpr size_t kMaxPacket = 1200;     // under every path's MTU
constexpr size_t kMaxTitle = 96;        // bytes of UTF-8, control characters dropped
constexpr size_t kMaxAddrs = 4;         // public + local addresses offered
constexpr size_t kMaxNacks = 32;
constexpr unsigned kMaxFragments = 64;  // one FLAC frame at most 64 packets
using Token = std::array<uint8_t, 8>;

// ---- 1. the rendezvous (plugin link) ----
enum class Link : uint8_t { Offer = 1, Accept = 2, Decline = 3, Stop = 4, Addr = 5 };
struct Endpoint { uint32_t ip = 0; uint16_t port = 0; };   // IPv4, host order
struct LinkMessage {
  Link type = Link::Offer;
  Token token{};                   // one stream session; every UDP packet carries it
  std::string title;               // Offer: what plays (plain text, shown as text only)
  std::vector<Endpoint> addrs;     // Addr: where this side listens (its STUN-found public address first)
};
std::vector<uint8_t> encode(const LinkMessage& m);
bool decode(const uint8_t* data, size_t size, LinkMessage* out);

// ---- 2. the stream (UDP) ----
enum class Packet : uint8_t { Hello = 1, HelloAck = 2, Audio = 3, Nack = 4, Bye = 5, Clock = 6, Format = 7 };
enum class Codec : uint8_t { Mp3 = 1, Flac = 2, Pcm16 = 3, Pcm24 = 4 };
struct Audio {
  uint32_t seq = 0;                // per stream, +1 a packet (fragments each count)
  uint32_t media_ms = 0;           // where the frame (its first fragment) starts in the song
  Codec codec = Codec::Mp3;
  uint32_t rate = 44100;
  uint8_t channels = 2;
  uint8_t fragment = 0, fragments = 1;   // a frame bigger than one packet goes as several
  std::vector<uint8_t> payload;
};
struct Clock {
  uint64_t sender_ms = 0;          // the sender's steady clock
  uint32_t media_ms = 0;           // the song position at sender_ms
  uint8_t playing = 0;
  uint32_t song = 0;               // +1 a song: a new number drops what the buffer holds
};
// A song's format, sent before its audio and again every few seconds: FLAC frames often leave the rate and depth to
// the file's own header, which the receiver rebuilds from this (never from the sender's file).
struct Format {
  Codec codec = Codec::Mp3;
  uint32_t rate = 44100;
  uint8_t channels = 2;
  uint8_t bits = 16;              // 16 or 24
  uint32_t song = 0;
};
struct PacketMessage {
  Packet type = Packet::Hello;
  Token token{};
  Audio audio;                     // Audio
  std::vector<uint32_t> nacks;     // Nack: sequence numbers to send again
  Clock clock;                     // Clock
  Format format;                   // Format
};
std::vector<uint8_t> encode(const PacketMessage& m);
bool decode(const uint8_t* data, size_t size, PacketMessage* out);

// ---- the frame checks (before any decoder) ----
// An MPEG audio Layer III frame header at p (4 bytes): valid sync, version, layer, bitrate, rate. Its whole
// frame length in bytes (header included) in *length, its sample rate and channels.
bool mp3_frame(const uint8_t* p, size_t size, size_t* length, uint32_t* rate, uint8_t* channels);
// A FLAC frame header at p: the sync code, reserved bits zero and its CRC-8 right. Rate and channels when the header
// says them (0 when the stream info gives them).
bool flac_frame(const uint8_t* p, size_t size, uint32_t* rate, uint8_t* channels);
// An address a peer may name in its Addr: a real unicast IPv4 address and port (never 0.x, loopback, multicast,
// reserved or broadcast), so a peer cannot point this side's punch packets at anything else.
bool endpoint_ok(const Endpoint& e);
// The limits every stream keeps.
inline bool audio_shape_ok(uint32_t rate, uint8_t channels) { return rate >= 8000 && rate <= 96000 && channels >= 1 && channels <= 2; }
// A title as shown: valid UTF-8 only, no control characters, at most kMaxTitle bytes.
std::string clean_title(const std::string& in);

}  // namespace stream::wire
