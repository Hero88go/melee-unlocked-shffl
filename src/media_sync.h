// Together: everyone in a Direct, Friends or Arena room watches the same video or hears the same
// track. Nothing but "what and where" crosses the wire: the service, the item's id, the position and
// whether it plays. Each player's own media window (host/media_control.h) loads that id from
// youtube.com or open.spotify.com itself, so no audio or video ever rides the game's connection and
// nothing reaches a replay. This file is the pure part: the wire format, the id checks and the state
// machine (who leads, who follows, when to seek). Time comes in as milliseconds; no clock, no I/O.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace media::sync {

enum class Service : uint8_t { None = 0, YouTube = 1, Spotify = 2 };
// Kind of item: a video (YouTube), a track, a podcast episode, or a Spotify Jam invite (Spotify keeps
// a Jam in sync itself: the game only passes the invite on).
enum class Kind : uint8_t { Video = 0, Track = 1, Episode = 2, JamLink = 3, Session = 4 };

// The item's id, checked before anything uses it: the wire carries ids only, never an address, and the
// address is built here for youtube.com or open.spotify.com alone.
bool valid_id(Service service, Kind kind, const std::string& id);
// https://www.youtube.com/watch?v=<id>, https://open.spotify.com/<track|episode>/<id>,
// https://spotify.link/<id> (Jam invite), https://open.spotify.com/socialsession/<id>. "" when invalid.
std::string address(Service service, Kind kind, const std::string& id);
// The reverse: a link the player pasted or the media window navigated to, read into service, kind and
// id. False for anything else (other sites, playlists, search pages).
bool parse_link(const std::string& link, Service* service, Kind* kind, std::string* id);

// A playlist or album link: YouTube playlist (list=, 10 to 64 of A-Z a-z 0-9 _ -; a watch link with list= also names
// the video to start at), Spotify playlist or album (22 base62). kind: "playlist" or "album". False for anything else.
bool parse_list(const std::string& link, Service* service, std::string* kind, std::string* id, std::string* start_video);
bool valid_list_id(Service service, const std::string& id);

enum class Type : uint8_t { State = 1, Stop = 2, Pass = 3 };
struct Message {
  Type type = Type::State;
  uint16_t epoch = 0;       // bumped whenever someone takes the lead; the higher one wins
  uint8_t target = 0xFF;    // Pass: the peer handed the remote
  Service service = Service::None;
  Kind kind = Kind::Video;
  std::string id;
  bool playing = false;
  uint32_t position_ms = 0;
  uint32_t duration_ms = 0;
  std::string title;        // shown in the invite; at most 96 bytes, control characters dropped
};
constexpr size_t kMaxWire = 160;
std::vector<uint8_t> encode(const Message& m);
// False for anything malformed, from another version, or with an id valid_id() refuses.
bool decode(const uint8_t* data, size_t size, Message* out);

// What the player's media should be doing now (the state machine's answer to media_control).
struct Want {
  bool active = false;      // following or leading something
  Service service = Service::None;
  Kind kind = Kind::Video;
  std::string id;
  bool playing = false;
  uint32_t position_ms = 0; // where it should be at the moment asked
  std::string title;
};
// What the player's own media is doing (media_control reads it from the window).
struct Local {
  Service service = Service::None;
  Kind kind = Kind::Video;
  std::string id;
  bool playing = false;
  uint32_t position_ms = 0;
  uint32_t duration_ms = 0;
  std::string title;
};

enum class Role : uint8_t { Off, Offered, Following, Leading, Declined, OnMyOwn };

class Session {
 public:
  // self: this player's peer id on the transport (port, or arena member id); its own messages never
  // come back to it.
  void reset(uint8_t self);
  uint8_t self() const { return self_; }
  Role role() const { return role_; }
  uint8_t leader() const { return leader_; }
  const Message& shared() const { return shared_; }   // the last state the leader sent (or this player sent)

  // A message from another player. Returns true when it changed what this player sees (an invite, a
  // new item, play, pause, seek).
  bool receive(uint8_t from, const Message& m, uint64_t now_ms);
  // The leader left the room: nobody leads now (followers keep playing on their own).
  void peer_left(uint8_t peer);

  // The player answered the invite.
  void accept(uint64_t now_ms);
  void decline();
  // Paused or skipped on their own while following: they leave the session's clock until catch_up().
  void go_own_way();
  void catch_up(uint64_t now_ms);
  // Shares what this player plays with the room (takes the lead, epoch + 1). The broadcast follows from
  // lead_tick() at once.
  void start_sharing(const Local& local, uint64_t now_ms);
  // Stops sharing: a Stop for everyone (only the leader).
  std::optional<Message> stop_sharing();
  // Hands the remote to `peer`. The message to send; the receiver takes the lead itself.
  std::optional<Message> pass_remote(uint8_t peer);

  // Leading: the message to broadcast now, if any (on every change, and every 5 s for late joiners and
  // drift). `local` is what this player's media does.
  std::optional<Message> lead_tick(const Local& local, uint64_t now_ms);
  // Following: what the media should do, with the position advanced to now.
  Want want(uint64_t now_ms) const;
  // Following: whether `local` is far enough off to seek (more than 1.5 s, at most once every 4 s so an
  // ad or a slow buffer is not fought), or the wrong item / play state. Updates its own throttle.
  enum class Fix : uint8_t { None, Load, Seek, Play, Pause };
  Fix follow_tick(const Local& local, uint64_t now_ms);

  static constexpr uint32_t kDriftMs = 1500;
  static constexpr uint32_t kSeekGapMs = 4000;
  static constexpr uint32_t kResendMs = 5000;
  static constexpr uint32_t kPlayGapMs = 1500;

 private:
  uint32_t expected_position(uint64_t now_ms) const;
  uint8_t self_ = 0xFE;
  Role role_ = Role::Off;
  uint8_t leader_ = 0xFF;
  uint16_t epoch_ = 0;
  Message shared_;
  uint64_t shared_at_ms_ = 0;     // when shared_ arrived (or was sent)
  uint64_t last_seek_ms_ = 0;
  uint64_t last_play_ms_ = 0;
  bool last_play_was_play_ = false;     // the last play/pause fix: a loading player is not told again every frame
  bool seeked_ = false;
  // Leading: what was last sent, to send again only on a change.
  bool sent_any_ = false;
  Message sent_;
  uint64_t sent_at_ms_ = 0;
  std::string declined_id_;
};

const char* role_name(Role r);

}  // namespace media::sync
