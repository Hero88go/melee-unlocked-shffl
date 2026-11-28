// Together (media_sync.h): links read into ids, ids checked, the wire round trip and its refusals, and the
// room's state machine: invite, join, late join, pause, seek, drift, ads, passing the remote, the leader
// leaving, two players starting at once, declining, and a Jam invite opened once.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_sync.h"
#include <cstdio>
#include <functional>
#include <vector>

using namespace media::sync;

namespace {
int g_failed = 0, g_checks = 0;
const char* g_test = "";
#define CHECK(x) do { ++g_checks; if (!(x)) { std::printf("  FAIL %s line %d: %s\n", g_test, __LINE__, #x); ++g_failed; } } while (0)

struct Case { const char* name; std::function<void()> body; };
std::vector<Case>& cases() { static std::vector<Case> c; return c; }
struct Add { Add(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); } };
#define TEST(name) static void name(); static Add add_##name(#name, name); static void name()

const char* kYt = "jNQXAC9IVRw";
const char* kEp = "5CI7dWMxgkJgvX6cGAs1EA";
const char* kTr = "4cOdK2wGLETKBW3PvgPWqT";

Local yt(const char* id, uint32_t pos, bool playing = true) {
  Local l; l.service = Service::YouTube; l.kind = Kind::Video; l.id = id; l.position_ms = pos; l.playing = playing;
  l.duration_ms = 600000; l.title = "Me at the zoo"; return l;
}
// Delivers a leader's message (through the wire, as the transport does) to a follower.
bool deliver(Session& to, uint8_t from, const Message& m, uint64_t now) {
  const std::vector<uint8_t> bytes = encode(m);
  Message back;
  if (!decode(bytes.data(), bytes.size(), &back)) return false;
  return to.receive(from, back, now);
}
}  // namespace

TEST(links) {
  Service s; Kind k; std::string id;
  CHECK(parse_link("https://www.youtube.com/watch?v=jNQXAC9IVRw", &s, &k, &id) && s == Service::YouTube && id == kYt);
  CHECK(parse_link("https://www.youtube.com/watch?list=PL1&v=jNQXAC9IVRw&t=10", &s, &k, &id) && id == kYt);
  CHECK(parse_link("https://youtu.be/jNQXAC9IVRw?si=abc", &s, &k, &id) && id == kYt);
  CHECK(parse_link("https://m.youtube.com/shorts/jNQXAC9IVRw", &s, &k, &id) && id == kYt);
  CHECK(parse_link("  https://open.spotify.com/episode/5CI7dWMxgkJgvX6cGAs1EA?si=x \n", &s, &k, &id) && s == Service::Spotify && k == Kind::Episode && id == kEp);
  CHECK(parse_link("https://open.spotify.com/intl-de/track/4cOdK2wGLETKBW3PvgPWqT", &s, &k, &id) && k == Kind::Track && id == kTr);
  CHECK(parse_link("spotify:track:4cOdK2wGLETKBW3PvgPWqT", &s, &k, &id) && k == Kind::Track);
  CHECK(parse_link("https://spotify.link/AbC123xyz", &s, &k, &id) && k == Kind::JamLink && id == "AbC123xyz");
  CHECK(parse_link("https://open.spotify.com/socialsession/9f8e7d6c5b4a", &s, &k, &id) && k == Kind::Session);
  // Refused: other hosts, look-alike hosts, playlists, search pages, bad ids, other schemes.
  CHECK(!parse_link("https://www.youtube.com.evil.com/watch?v=jNQXAC9IVRw", &s, &k, &id));
  CHECK(!parse_link("https://evil.com/?u=https://youtu.be/jNQXAC9IVRw", &s, &k, &id));
  CHECK(!parse_link("https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M", &s, &k, &id));
  CHECK(!parse_link("https://www.youtube.com/results?search_query=melee", &s, &k, &id));
  CHECK(!parse_link("https://www.youtube.com/watch?v=short", &s, &k, &id));
  CHECK(!parse_link("javascript:alert(1)", &s, &k, &id));
  CHECK(!parse_link("file:///C:/x", &s, &k, &id));
}

TEST(playlist_links) {
  Service s; std::string k, id, start;
  CHECK(parse_list("https://www.youtube.com/playlist?list=PL62RmXgElQ1_zDpgj3DN_-s5FsLMOYKIX", &s, &k, &id, &start) &&
        s == Service::YouTube && k == "playlist" && id == "PL62RmXgElQ1_zDpgj3DN_-s5FsLMOYKIX" && start.empty());
  CHECK(parse_list("https://www.youtube.com/watch?v=jNQXAC9IVRw&list=PL62RmXgElQ1_zDpgj3DN_-s5FsLMOYKIX&index=3", &s, &k, &id, &start) &&
        id == "PL62RmXgElQ1_zDpgj3DN_-s5FsLMOYKIX" && start == kYt);
  CHECK(parse_list("https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M?si=abc", &s, &k, &id, &start) &&
        s == Service::Spotify && k == "playlist" && id == "37i9dQZF1DXcBWIGoYBM5M");
  CHECK(parse_list("https://open.spotify.com/intl-fr/album/4aawyAB9vmqN3uQ7FjRGTy", &s, &k, &id, &start) && k == "album");
  CHECK(parse_list("spotify:playlist:37i9dQZF1DXcBWIGoYBM5M", &s, &k, &id, &start) && k == "playlist");
  CHECK(!parse_list("https://www.youtube.com/watch?v=jNQXAC9IVRw", &s, &k, &id, &start));       // a single video
  CHECK(!parse_list("https://www.youtube.com/playlist?list=WL", &s, &k, &id, &start));          // too short (private lists)
  CHECK(!parse_list("https://evil.com/playlist?list=PL62RmXgElQ1_zDpgj3DN_-s5FsLMOYKIX", &s, &k, &id, &start));
  CHECK(!parse_list("https://open.spotify.com/artist/0TnOYISbd1XYRBk9myaseg", &s, &k, &id, &start));
}

TEST(ids_and_addresses) {
  CHECK(valid_id(Service::YouTube, Kind::Video, kYt));
  CHECK(!valid_id(Service::YouTube, Kind::Track, kYt));
  CHECK(!valid_id(Service::YouTube, Kind::Video, "jNQXAC9IVR\""));
  CHECK(!valid_id(Service::Spotify, Kind::Track, "4cOdK2wGLETKBW3PvgPWq-"));
  CHECK(address(Service::Spotify, Kind::Episode, kEp) == std::string("https://open.spotify.com/episode/") + kEp);
  CHECK(address(Service::YouTube, Kind::Video, "../../etc") == "");
}

TEST(wire_round_trip_and_refusals) {
  Message m; m.service = Service::Spotify; m.kind = Kind::Episode; m.id = kEp; m.playing = true;
  m.position_ms = 3600123; m.duration_ms = 10121224; m.epoch = 7; m.title = "#2585 - Sam Tripoli\x01\x7F & Eddie Bravo";
  const auto b = encode(m);
  CHECK(b.size() <= kMaxWire);
  Message d;
  CHECK(decode(b.data(), b.size(), &d));
  CHECK(d.id == kEp && d.position_ms == 3600123 && d.duration_ms == 10121224 && d.epoch == 7 && d.playing);
  CHECK(d.title == "#2585 - Sam Tripoli & Eddie Bravo");   // control bytes dropped
  for (size_t cut = 0; cut < b.size(); ++cut) CHECK(!decode(b.data(), cut, &d));   // every truncation refused
  auto bad = b; bad[3] = 2; CHECK(!decode(bad.data(), bad.size(), &d));            // another version
  bad = b; bad[12] = '/'; CHECK(!decode(bad.data(), bad.size(), &d));              // an id character out of set
  bad = b; bad[8] = 9; CHECK(!decode(bad.data(), bad.size(), &d));                 // unknown service
  // Long titles are cut on a character boundary.
  m.title = std::string(95, 'a') + "\xC3\xA9\xC3\xA9";
  const auto b2 = encode(m);
  CHECK(decode(b2.data(), b2.size(), &d) && d.title.size() == 95);
}

TEST(invite_join_and_follow) {
  Session lead, guest; lead.reset(0); guest.reset(1);
  lead.start_sharing(yt(kYt, 0), 1000);
  CHECK(lead.role() == Role::Leading);
  auto m = lead.lead_tick(yt(kYt, 0), 1000);
  CHECK(m.has_value());
  CHECK(!lead.lead_tick(yt(kYt, 100), 1100).has_value());   // nothing new: nothing sent
  CHECK(deliver(guest, 0, *m, 1050));
  CHECK(guest.role() == Role::Offered);
  CHECK(guest.follow_tick(Local{}, 1100) == Session::Fix::None);   // nothing until accepted
  guest.accept(3000);
  CHECK(guest.role() == Role::Following);
  CHECK(guest.follow_tick(Local{}, 3000) == Session::Fix::Load);
  const Want w = guest.want(3000);
  CHECK(w.active && w.id == kYt && w.position_ms == 1950);   // advanced from the moment it arrived
  CHECK(guest.follow_tick(yt(kYt, 1950), 3010) == Session::Fix::None);
}

TEST(late_joiner_gets_state_within_5s) {
  Session lead, late; lead.reset(0); late.reset(2);
  lead.start_sharing(yt(kYt, 0), 0);
  CHECK(lead.lead_tick(yt(kYt, 0), 0).has_value());
  std::optional<Message> again;
  for (uint64_t t = 16; t <= 6000 && !again; t += 16) again = lead.lead_tick(yt(kYt, (uint32_t)t), t);
  CHECK(again.has_value());
  CHECK(deliver(late, 0, *again, 5100));
  CHECK(late.role() == Role::Offered);
}

TEST(pause_seek_and_drift) {
  Session lead, g; lead.reset(0); g.reset(1);
  lead.start_sharing(yt(kYt, 0), 0);
  CHECK(deliver(g, 0, *lead.lead_tick(yt(kYt, 0), 0), 0));
  g.accept(0);
  CHECK(g.follow_tick(Local{}, 10) == Session::Fix::Load);
  // Leader pauses at 10 s: sent at once, follower pauses.
  auto p = lead.lead_tick(yt(kYt, 10000, false), 10000);
  CHECK(p.has_value() && !p->playing);
  CHECK(deliver(g, 0, *p, 10020));
  CHECK(g.follow_tick(yt(kYt, 10020, true), 10030) == Session::Fix::Pause);
  // Leader seeks to 60 s and plays: sent at once (more than 2 s off the prediction).
  CHECK(!lead.lead_tick(yt(kYt, 10000, false), 10500).has_value());
  auto s = lead.lead_tick(yt(kYt, 60000, true), 11000);
  CHECK(s.has_value() && s->position_ms == 60000);
  CHECK(deliver(g, 0, *s, 11030));
  CHECK(g.follow_tick(yt(kYt, 10000, false), 11040) == Session::Fix::Play);
  CHECK(g.follow_tick(yt(kYt, 10000, true), 15000) == Session::Fix::Seek);   // 50 s off, past the 4 s gap
  // Small drift is left alone; over 1.5 s is fixed, but not twice within 4 s (an ad or a buffer).
  CHECK(g.follow_tick(yt(kYt, 64000 - 1000), 15030) == Session::Fix::None);
  CHECK(g.follow_tick(yt(kYt, 64000 - 3000), 16000) == Session::Fix::None);
  CHECK(g.follow_tick(yt(kYt, 64000 - 3000), 19500) == Session::Fix::Seek);
}

TEST(play_fix_not_every_frame) {
  Session lead, g; lead.reset(0); g.reset(1);
  lead.start_sharing(yt(kYt, 0), 0);
  deliver(g, 0, *lead.lead_tick(yt(kYt, 0), 0), 0);
  g.accept(0);
  CHECK(g.follow_tick(Local{}, 0) == Session::Fix::Load);
  // Loaded but still paused (buffering): Play once, then not again for 1.5 s.
  CHECK(g.follow_tick(yt(kYt, 0, false), 100) == Session::Fix::Play);
  int plays = 0;
  for (uint64_t t = 116; t < 1600; t += 16) plays += g.follow_tick(yt(kYt, 0, false), t) == Session::Fix::Play;
  CHECK(plays == 0);
  CHECK(g.follow_tick(yt(kYt, 0, false), 1700) == Session::Fix::Play);
}

TEST(no_seek_at_the_end) {
  Session lead, g; lead.reset(0); g.reset(1);
  Local end = yt(kYt, 600000, false);   // the video ended (duration 600 s)
  lead.start_sharing(end, 0);
  deliver(g, 0, *lead.lead_tick(end, 0), 0);
  g.accept(0);
  g.follow_tick(Local{}, 0);
  CHECK(g.follow_tick(yt(kYt, 597000, false), 9000) == Session::Fix::None);   // ended a little earlier here: left alone
}

TEST(ended_first_is_not_restarted) {
  Session lead, g; lead.reset(0); g.reset(1);
  lead.start_sharing(yt(kYt, 598000), 0);
  deliver(g, 0, *lead.lead_tick(yt(kYt, 598000), 0), 0);
  g.accept(0);
  g.follow_tick(Local{}, 0);
  // The follower's copy ended (600 s) while the leader's still plays: no Play (it would start over), no seek.
  CHECK(g.follow_tick(yt(kYt, 600000, false), 1000) == Session::Fix::None);
  CHECK(g.follow_tick(yt(kYt, 600000, false), 9000) == Session::Fix::None);
}

TEST(new_item_reloads) {
  Session lead, g; lead.reset(0); g.reset(1);
  lead.start_sharing(yt(kYt, 0), 0);
  deliver(g, 0, *lead.lead_tick(yt(kYt, 0), 0), 0);
  g.accept(0);
  g.follow_tick(Local{}, 0);
  Local ep; ep.service = Service::Spotify; ep.kind = Kind::Episode; ep.id = kEp; ep.playing = true;
  auto m = lead.lead_tick(ep, 9000);
  CHECK(m.has_value() && m->id == kEp);
  CHECK(deliver(g, 0, *m, 9000));
  CHECK(g.follow_tick(yt(kYt, 9000), 9000) == Session::Fix::Load);
}

TEST(own_way_and_catch_up) {
  Session lead, g; lead.reset(0); g.reset(1);
  lead.start_sharing(yt(kYt, 0), 0);
  deliver(g, 0, *lead.lead_tick(yt(kYt, 0), 0), 0);
  g.accept(0);
  g.go_own_way();
  CHECK(g.role() == Role::OnMyOwn);
  CHECK(g.follow_tick(yt(kYt, 99999), 5000) == Session::Fix::None);   // left alone
  g.catch_up(6000);
  CHECK(g.role() == Role::Following);
  CHECK(g.follow_tick(yt(kYt, 99999), 6000) == Session::Fix::Seek);
}

TEST(decline_then_new_item_asks_again) {
  Session lead, g; lead.reset(0); g.reset(1);
  lead.start_sharing(yt(kYt, 0), 0);
  deliver(g, 0, *lead.lead_tick(yt(kYt, 0), 0), 0);
  g.decline();
  CHECK(g.role() == Role::Declined);
  deliver(g, 0, *lead.lead_tick(yt(kYt, 30000), 30000), 30000);
  CHECK(g.role() == Role::Declined);   // same item: not asked again
  Local ep; ep.service = Service::Spotify; ep.kind = Kind::Episode; ep.id = kEp; ep.playing = true;
  deliver(g, 0, *lead.lead_tick(ep, 31000), 31000);
  CHECK(g.role() == Role::Offered);
}

TEST(pass_the_remote) {
  Session a, b, c; a.reset(0); b.reset(1); c.reset(2);
  a.start_sharing(yt(kYt, 0), 0);
  auto s = *a.lead_tick(yt(kYt, 0), 0);
  deliver(b, 0, s, 0); deliver(c, 0, s, 0);
  b.accept(0); c.accept(0);
  auto pass = a.pass_remote(1);
  CHECK(pass.has_value() && a.role() == Role::Following);
  CHECK(deliver(b, 0, *pass, 100));
  CHECK(b.role() == Role::Leading);
  deliver(c, 0, *pass, 100);
  CHECK(c.leader() == 1);
  auto from_b = b.lead_tick(yt(kYt, 100), 100);
  CHECK(from_b.has_value() && from_b->epoch == pass->epoch + 1);
  CHECK(deliver(a, 1, *from_b, 120) && a.leader() == 1);
  CHECK(deliver(c, 1, *from_b, 120) && c.leader() == 1);
  // An old message from the former leader is ignored now.
  CHECK(!deliver(c, 0, s, 200));
}

TEST(two_start_at_once_lower_id_wins) {
  Session a, b; a.reset(0); b.reset(1);
  a.start_sharing(yt(kYt, 0), 0);
  Local ep; ep.service = Service::Spotify; ep.kind = Kind::Episode; ep.id = kEp; ep.playing = true;
  b.start_sharing(ep, 0);
  auto ma = *a.lead_tick(yt(kYt, 0), 0);
  auto mb = *b.lead_tick(ep, 0);
  CHECK(ma.epoch == mb.epoch);
  CHECK(!deliver(a, 1, mb, 10));       // a keeps the lead (lower id)
  CHECK(a.role() == Role::Leading);
  CHECK(deliver(b, 0, ma, 10));        // b follows a
  CHECK(b.role() == Role::Following && b.leader() == 0);
}

TEST(leader_leaves_and_stop) {
  Session a, b, c; a.reset(0); b.reset(1); c.reset(2);
  a.start_sharing(yt(kYt, 0), 0);
  auto s = *a.lead_tick(yt(kYt, 0), 0);
  deliver(b, 0, s, 0); deliver(c, 0, s, 0);
  b.accept(0);
  b.peer_left(0); c.peer_left(0);
  CHECK(b.role() == Role::OnMyOwn);   // keeps playing on its own
  CHECK(c.role() == Role::Off);       // never joined: the invite goes away
  // Stop from the leader ends it for followers.
  Session d; d.reset(3);
  a.lead_tick(yt(kYt, 0), 9000);
  deliver(d, 0, s, 9000); d.accept(9000);
  auto stop = a.stop_sharing();
  CHECK(stop.has_value() && a.role() == Role::Off);
  CHECK(deliver(d, 0, *stop, 9100) && d.role() == Role::Off);
  CHECK(!d.want(9100).active);
}

TEST(stop_from_non_leader_ignored) {
  Session a, b; a.reset(0); b.reset(1);
  a.start_sharing(yt(kYt, 0), 0);
  deliver(b, 0, *a.lead_tick(yt(kYt, 0), 0), 0);
  b.accept(0);
  Message stop; stop.type = Type::Stop; stop.epoch = 99;
  CHECK(!deliver(b, 5, stop, 10));
  CHECK(b.role() == Role::Following);
}

TEST(jam_opened_once) {
  Session a, b; a.reset(0); b.reset(1);
  Local jam; jam.service = Service::Spotify; jam.kind = Kind::JamLink; jam.id = "AbC123xyz";
  a.start_sharing(jam, 0);
  auto m = a.lead_tick(jam, 0);
  CHECK(m.has_value());
  deliver(b, 0, *m, 0);
  b.accept(10);
  CHECK(b.follow_tick(Local{}, 10) == Session::Fix::Load);
  CHECK(b.follow_tick(Local{}, 20000) == Session::Fix::None);
}

TEST(own_messages_ignored) {
  Session a; a.reset(0);
  a.start_sharing(yt(kYt, 0), 0);
  auto m = *a.lead_tick(yt(kYt, 0), 0);
  CHECK(!a.receive(0, m, 10));
}

int main() {
  for (const Case& c : cases()) {
    g_test = c.name;
    const int before = g_failed;
    c.body();
    std::printf("%s %s\n", g_failed == before ? "PASS" : "FAIL", c.name);
  }
  std::printf("%d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
