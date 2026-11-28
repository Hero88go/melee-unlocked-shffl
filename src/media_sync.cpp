// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_sync.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace media::sync {
namespace {

bool all_of_set(const std::string& s, bool allow_dash_underscore) {
  for (char c : s) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    (allow_dash_underscore && (c == '-' || c == '_'));
    if (!ok) return false;
  }
  return true;
}

void put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x); }
void put32(std::vector<uint8_t>& v, uint32_t x) {
  for (int s = 24; s >= 0; s -= 8) v.push_back((uint8_t)(x >> s));
}
uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// Titles are shown, never run: printable bytes only (UTF-8 continuation bytes kept), at most 96.
std::string clean_title(const std::string& s) {
  std::string out;
  for (unsigned char c : s) {
    if (out.size() >= 96) break;
    if (c >= 0x20 && c != 0x7F) out.push_back((char)c);
  }
  // Never end inside a UTF-8 sequence.
  size_t n = out.size(), back = 0;
  while (back < n && back < 4 && ((unsigned char)out[n - 1 - back] & 0xC0) == 0x80) ++back;
  if (back < n) {
    const unsigned char lead = (unsigned char)out[n - 1 - back];
    const size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    if (need != back + 1 && lead >= 0xC0) out.resize(n - 1 - back);
  }
  return out;
}

// The text after `key` up to the next '&', '#', '?' or '/'.
std::string take_until(const std::string& s, size_t from) {
  size_t end = from;
  while (end < s.size() && s[end] != '&' && s[end] != '#' && s[end] != '?' && s[end] != '/') ++end;
  return s.substr(from, end - from);
}

}  // namespace

bool valid_id(Service service, Kind kind, const std::string& id) {
  switch (service) {
    case Service::YouTube:
      return kind == Kind::Video && id.size() == 11 && all_of_set(id, true);
    case Service::Spotify:
      if (kind == Kind::Track || kind == Kind::Episode) return id.size() == 22 && all_of_set(id, false);
      if (kind == Kind::JamLink) return id.size() >= 6 && id.size() <= 20 && all_of_set(id, false);
      if (kind == Kind::Session) return id.size() >= 8 && id.size() <= 64 && all_of_set(id, false);
      return false;
    case Service::None: break;
  }
  return false;
}

std::string address(Service service, Kind kind, const std::string& id) {
  if (!valid_id(service, kind, id)) return {};
  if (service == Service::YouTube) return "https://www.youtube.com/watch?v=" + id;
  switch (kind) {
    case Kind::Track: return "https://open.spotify.com/track/" + id;
    case Kind::Episode: return "https://open.spotify.com/episode/" + id;
    case Kind::JamLink: return "https://spotify.link/" + id;
    case Kind::Session: return "https://open.spotify.com/socialsession/" + id;
    default: return {};
  }
}

bool parse_link(const std::string& raw, Service* service, Kind* kind, std::string* id) {
  std::string s = raw;
  while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
  size_t lead = 0;
  while (lead < s.size() && (s[lead] == ' ' || s[lead] == '\t')) ++lead;
  s = s.substr(lead);
  auto set = [&](Service sv, Kind k, const std::string& v) {
    if (!valid_id(sv, k, v)) return false;
    *service = sv; *kind = k; *id = v;
    return true;
  };
  // spotify:track:<id> and spotify:episode:<id>
  if (s.rfind("spotify:track:", 0) == 0) return set(Service::Spotify, Kind::Track, take_until(s, 14));
  if (s.rfind("spotify:episode:", 0) == 0) return set(Service::Spotify, Kind::Episode, take_until(s, 16));
  // Only https (http is upgraded the same way by the sites), the host exactly one of theirs.
  std::string rest;
  if (s.rfind("https://", 0) == 0) rest = s.substr(8);
  else if (s.rfind("http://", 0) == 0) rest = s.substr(7);
  else return false;
  const size_t slash = rest.find('/');
  std::string host = rest.substr(0, slash);
  for (char& c : host) c = (char)std::tolower((unsigned char)c);
  const std::string path = slash == std::string::npos ? std::string() : rest.substr(slash);
  if (host == "youtu.be") return set(Service::YouTube, Kind::Video, take_until(path, 1));
  if (host == "www.youtube.com" || host == "youtube.com" || host == "m.youtube.com" || host == "music.youtube.com") {
    if (path.rfind("/watch", 0) == 0) {
      size_t v = path.find("?v=");
      if (v == std::string::npos) v = path.find("&v=");
      if (v == std::string::npos) return false;
      return set(Service::YouTube, Kind::Video, take_until(path, v + 3));
    }
    if (path.rfind("/shorts/", 0) == 0) return set(Service::YouTube, Kind::Video, take_until(path, 8));
    if (path.rfind("/embed/", 0) == 0) return set(Service::YouTube, Kind::Video, take_until(path, 7));
    if (path.rfind("/live/", 0) == 0) return set(Service::YouTube, Kind::Video, take_until(path, 6));
    return false;
  }
  if (host == "spotify.link") return set(Service::Spotify, Kind::JamLink, take_until(path, 1));
  if (host == "open.spotify.com") {
    std::string p = path;
    // /intl-de/track/... : the language part first
    if (p.rfind("/intl-", 0) == 0) {
      const size_t next = p.find('/', 1);
      if (next == std::string::npos) return false;
      p = p.substr(next);
    }
    if (p.rfind("/embed/", 0) == 0) p = p.substr(6);
    if (p.rfind("/track/", 0) == 0) return set(Service::Spotify, Kind::Track, take_until(p, 7));
    if (p.rfind("/episode/", 0) == 0) return set(Service::Spotify, Kind::Episode, take_until(p, 9));
    if (p.rfind("/socialsession/", 0) == 0) return set(Service::Spotify, Kind::Session, take_until(p, 15));
  }
  return false;
}

bool valid_list_id(Service service, const std::string& id) {
  if (service == Service::YouTube) return id.size() >= 10 && id.size() <= 64 && all_of_set(id, true);
  if (service == Service::Spotify) return id.size() == 22 && all_of_set(id, false);
  return false;
}

bool parse_list(const std::string& raw, Service* service, std::string* kind, std::string* id, std::string* start_video) {
  std::string s = raw;
  while (!s.empty() && (s.back() == 0x20 || s.back() == 0x0A || s.back() == 0x0D || s.back() == 0x09)) s.pop_back();
  size_t lead = 0;
  while (lead < s.size() && (s[lead] == 0x20 || s[lead] == 0x09)) ++lead;
  s = s.substr(lead);
  start_video->clear();
  for (const char* k : {"playlist", "album"}) {
    const std::string pre = std::string("spotify:") + k + ":";
    if (s.rfind(pre, 0) == 0) {
      const std::string v = take_until(s, pre.size());
      if (!valid_list_id(Service::Spotify, v)) return false;
      *service = Service::Spotify; *kind = k; *id = v;
      return true;
    }
  }
  std::string rest;
  if (s.rfind("https://", 0) == 0) rest = s.substr(8);
  else if (s.rfind("http://", 0) == 0) rest = s.substr(7);
  else return false;
  const size_t slash = rest.find('/');
  std::string host = rest.substr(0, slash);
  for (char& c : host) c = (char)std::tolower((unsigned char)c);
  std::string path = slash == std::string::npos ? std::string() : rest.substr(slash);
  if (host == "www.youtube.com" || host == "youtube.com" || host == "m.youtube.com" || host == "music.youtube.com") {
    size_t l = path.find("?list=");
    if (l == std::string::npos) l = path.find("&list=");
    if (l == std::string::npos) return false;
    const std::string v = take_until(path, l + 6);
    if (!valid_list_id(Service::YouTube, v)) return false;
    *service = Service::YouTube; *kind = "playlist"; *id = v;
    Service vs; Kind vk; std::string vid;
    if (path.rfind("/watch", 0) == 0 && parse_link(s, &vs, &vk, &vid)) *start_video = vid;
    return true;
  }
  if (host == "open.spotify.com") {
    if (path.rfind("/intl-", 0) == 0) { const size_t next = path.find('/', 1); if (next == std::string::npos) return false; path = path.substr(next); }
    if (path.rfind("/embed/", 0) == 0) path = path.substr(6);
    for (const char* k : {"playlist", "album"}) {
      const std::string pre = std::string("/") + k + "/";
      if (path.rfind(pre, 0) == 0) {
        const std::string v = take_until(path, pre.size());
        if (!valid_list_id(Service::Spotify, v)) return false;
        *service = Service::Spotify; *kind = k; *id = v;
        return true;
      }
    }
  }
  return false;
}

std::vector<uint8_t> encode(const Message& m) {
  std::vector<uint8_t> v = {'M', 'U', 'M', 1, (uint8_t)m.type};
  put16(v, m.epoch);
  v.push_back(m.target);
  v.push_back((uint8_t)m.service);
  v.push_back((uint8_t)m.kind);
  v.push_back(m.playing ? 1 : 0);
  const std::string id = m.id.substr(0, 64);
  v.push_back((uint8_t)id.size());
  v.insert(v.end(), id.begin(), id.end());
  put32(v, m.position_ms);
  put32(v, m.duration_ms);
  const std::string title = clean_title(m.title);
  v.push_back((uint8_t)title.size());
  v.insert(v.end(), title.begin(), title.end());
  return v;
}

bool decode(const uint8_t* d, size_t n, Message* out) {
  if (!d || n < 13 || d[0] != 'M' || d[1] != 'U' || d[2] != 'M' || d[3] != 1 || n > kMaxWire + 16) return false;
  Message m;
  if (d[4] < 1 || d[4] > 3) return false;
  m.type = (Type)d[4];
  m.epoch = (uint16_t)(d[5] << 8 | d[6]);
  m.target = d[7];
  if (d[8] > 2 || d[9] > 4) return false;
  m.service = (Service)d[8];
  m.kind = (Kind)d[9];
  m.playing = (d[10] & 1) != 0;
  const size_t id_len = d[11];
  size_t at = 12;
  if (id_len > 64 || at + id_len + 8 + 1 > n) return false;
  m.id.assign((const char*)d + at, id_len);
  at += id_len;
  m.position_ms = get32(d + at); at += 4;
  m.duration_ms = get32(d + at); at += 4;
  const size_t title_len = d[at++];
  if (title_len > 96 || at + title_len > n) return false;
  m.title = clean_title(std::string((const char*)d + at, title_len));
  // A Stop or a Pass may come with nothing shared; anything that names an item must name a valid one.
  if (m.type == Type::State && !valid_id(m.service, m.kind, m.id)) return false;
  if (m.type != Type::State && !m.id.empty() && !valid_id(m.service, m.kind, m.id)) return false;
  *out = std::move(m);
  return true;
}

const char* role_name(Role r) {
  switch (r) {
    case Role::Off: return "off";
    case Role::Offered: return "offered";
    case Role::Following: return "following";
    case Role::Leading: return "leading";
    case Role::Declined: return "declined";
    case Role::OnMyOwn: return "on my own";
  }
  return "?";
}

void Session::reset(uint8_t self) { *this = Session{}; self_ = self; }

uint32_t Session::expected_position(uint64_t now_ms) const {
  uint64_t p = shared_.position_ms;
  if (shared_.playing && now_ms > shared_at_ms_) p += now_ms - shared_at_ms_;
  if (shared_.duration_ms && p > shared_.duration_ms) p = shared_.duration_ms;
  return (uint32_t)std::min<uint64_t>(p, 0xFFFFFFFFu);
}

bool Session::receive(uint8_t from, const Message& m, uint64_t now_ms) {
  if (from == self_) return false;
  if (m.type == Type::Pass) {
    if (m.epoch < epoch_) return false;
    if (m.target == self_) {
      epoch_ = (uint16_t)(m.epoch + 1);
      leader_ = self_;
      role_ = Role::Leading;
      if (valid_id(m.service, m.kind, m.id)) { shared_ = m; shared_.type = Type::State; shared_at_ms_ = now_ms; }
      sent_any_ = false;
      return true;
    }
    leader_ = m.target;
    epoch_ = m.epoch;
    return false;
  }
  if (m.type == Type::Stop) {
    if (m.epoch < epoch_ || from != leader_) return false;
    leader_ = 0xFF;
    shared_ = Message{};
    if (role_ != Role::Leading) role_ = Role::Off;
    declined_id_.clear();
    return true;
  }
  // State: a higher epoch wins; on the same epoch only the leader speaks, and two players who began at
  // the same moment are settled by the lower id.
  const bool accept = m.epoch > epoch_ || (m.epoch == epoch_ && (from == leader_ || leader_ == 0xFF || from < leader_));
  if (!accept) return false;
  const bool new_item = shared_.service != m.service || shared_.id != m.id;
  leader_ = from;
  epoch_ = m.epoch;
  shared_ = m;
  shared_at_ms_ = now_ms;
  switch (role_) {
    case Role::Off: role_ = Role::Offered; break;
    case Role::Declined: if (new_item && m.id != declined_id_) role_ = Role::Offered; break;
    case Role::Leading: role_ = Role::Following; seeked_ = false; break;   // someone else took it on
    case Role::Offered: case Role::Following: case Role::OnMyOwn: break;
  }
  if (new_item) seeked_ = false;
  return true;
}

void Session::peer_left(uint8_t peer) {
  if (peer != leader_ || leader_ == self_) return;
  leader_ = 0xFF;
  if (role_ == Role::Offered || role_ == Role::Declined) { role_ = Role::Off; shared_ = Message{}; }
  else if (role_ == Role::Following) role_ = Role::OnMyOwn;   // keeps playing, nobody to follow
}

void Session::accept(uint64_t now_ms) {
  if (role_ != Role::Offered && role_ != Role::Declined) return;
  role_ = Role::Following;
  seeked_ = false;
  last_seek_ms_ = 0;
  (void)now_ms;
}

void Session::decline() {
  if (role_ != Role::Offered) return;
  role_ = Role::Declined;
  declined_id_ = shared_.id;
}

void Session::go_own_way() { if (role_ == Role::Following) role_ = Role::OnMyOwn; }

void Session::catch_up(uint64_t now_ms) {
  if ((role_ == Role::OnMyOwn || role_ == Role::Declined) && leader_ != 0xFF && !shared_.id.empty()) {
    role_ = Role::Following;
    seeked_ = false;
    last_seek_ms_ = 0;
  }
  (void)now_ms;
}

void Session::start_sharing(const Local& local, uint64_t now_ms) {
  if (!valid_id(local.service, local.kind, local.id)) return;
  epoch_ = (uint16_t)(epoch_ + 1);
  leader_ = self_;
  role_ = Role::Leading;
  shared_ = Message{};
  shared_.service = local.service;
  shared_.kind = local.kind;
  shared_.id = local.id;
  shared_.playing = local.playing;
  shared_.position_ms = local.position_ms;
  shared_.duration_ms = local.duration_ms;
  shared_.title = local.title;
  shared_.epoch = epoch_;
  shared_at_ms_ = now_ms;
  sent_any_ = false;
  declined_id_.clear();
}

std::optional<Message> Session::stop_sharing() {
  if (role_ != Role::Leading) return std::nullopt;
  Message m;
  m.type = Type::Stop;
  m.epoch = epoch_;
  role_ = Role::Off;
  leader_ = 0xFF;
  shared_ = Message{};
  sent_any_ = false;
  return m;
}

std::optional<Message> Session::pass_remote(uint8_t peer) {
  if (role_ != Role::Leading || peer == self_ || peer == 0xFF) return std::nullopt;
  Message m = shared_;
  m.type = Type::Pass;
  m.epoch = epoch_;
  m.target = peer;
  leader_ = peer;
  role_ = Role::Following;
  seeked_ = false;
  sent_any_ = false;
  return m;
}

std::optional<Message> Session::lead_tick(const Local& local, uint64_t now_ms) {
  if (role_ != Role::Leading) return std::nullopt;
  if (!valid_id(local.service, local.kind, local.id)) return std::nullopt;   // nothing loaded yet
  shared_.type = Type::State;
  shared_.epoch = epoch_;
  shared_.service = local.service;
  shared_.kind = local.kind;
  shared_.id = local.id;
  shared_.playing = local.playing;
  shared_.position_ms = local.position_ms;
  if (local.duration_ms) shared_.duration_ms = local.duration_ms;
  if (!local.title.empty()) shared_.title = local.title;
  shared_at_ms_ = now_ms;
  bool send = !sent_any_ || now_ms - sent_at_ms_ >= kResendMs || sent_.id != shared_.id ||
              sent_.service != shared_.service || sent_.playing != shared_.playing;
  if (!send && shared_.kind != Kind::JamLink && shared_.kind != Kind::Session) {
    uint64_t predicted = sent_.position_ms;
    if (sent_.playing && now_ms > sent_at_ms_) predicted += now_ms - sent_at_ms_;
    const int64_t off = (int64_t)shared_.position_ms - (int64_t)predicted;
    if (off > 2000 || off < -2000) send = true;   // the leader seeked
  }
  if (!send) return std::nullopt;
  sent_any_ = true;
  sent_ = shared_;
  sent_at_ms_ = now_ms;
  return shared_;
}

Want Session::want(uint64_t now_ms) const {
  Want w;
  w.active = (role_ == Role::Following || role_ == Role::Leading) && !shared_.id.empty();
  if (!w.active) return w;
  w.service = shared_.service;
  w.kind = shared_.kind;
  w.id = shared_.id;
  w.playing = shared_.playing;
  w.position_ms = expected_position(now_ms);
  w.title = shared_.title;
  return w;
}

Session::Fix Session::follow_tick(const Local& local, uint64_t now_ms) {
  if (role_ != Role::Following || shared_.id.empty()) return Fix::None;
  const bool gap_ok = !seeked_ || now_ms - last_seek_ms_ >= kSeekGapMs;
  // A Jam is Spotify's own: opened once, then Spotify keeps it in step.
  if (shared_.kind == Kind::JamLink || shared_.kind == Kind::Session) {
    if (seeked_) return Fix::None;
    seeked_ = true;
    last_seek_ms_ = now_ms;
    return Fix::Load;
  }
  if (local.service != shared_.service || local.id != shared_.id) {
    if (!gap_ok) return Fix::None;
    seeked_ = true;
    last_seek_ms_ = now_ms;
    return Fix::Load;
  }
  // Ended here a moment before the leader: play() would start it over. It waits at its end.
  const bool local_at_end = local.duration_ms && local.position_ms + kDriftMs >= local.duration_ms;
  if (local_at_end && !local.playing) return Fix::None;
  if (local.playing != shared_.playing) {
    // Once per 1.5 s at most: a player still loading reads as paused, and Spotify's play() starts the item over.
    if (last_play_ms_ && last_play_was_play_ == shared_.playing && now_ms - last_play_ms_ < kPlayGapMs) return Fix::None;
    last_play_ms_ = now_ms;
    last_play_was_play_ = shared_.playing;
    return shared_.playing ? Fix::Play : Fix::Pause;
  }
  // The room's item paused at its end: nothing to line up (a seek to the end of an ended video starts it over).
  if (!shared_.playing && shared_.duration_ms && expected_position(now_ms) + kDriftMs >= shared_.duration_ms) return Fix::None;
  const int64_t off = (int64_t)local.position_ms - (int64_t)expected_position(now_ms);
  if ((off > (int64_t)kDriftMs || off < -(int64_t)kDriftMs) && gap_ok) {
    seeked_ = true;
    last_seek_ms_ = now_ms;
    return Fix::Seek;
  }
  return Fix::None;
}

}  // namespace media::sync
