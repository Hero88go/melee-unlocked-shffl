// Music and video while playing (owner 11-24): Spotify, YouTube and podcasts in the background or in a small
// window, controlled from the game, mixed from the game, and shared with the room (Together).
//
// Sources:
//  - Window: the media window (app/media_window.h, the launcher exe in --media-window mode): YouTube with no
//    account, Spotify podcasts with no account, Spotify music when signed in. Picture in picture.
//  - Spotify app: the installed app, through Windows' media controls (title, artist, play/pause, next,
//    previous, position) with no setup at all; and, when Spotify is connected in the launcher, Spotify's
//    Web API through the media window's signed-in page (track ids, seek, volume, search, play a given
//    track). That second part is not an official route and may stop working: the first keeps working.
//  - Other: whatever else Windows says is playing (a browser tab, another player): play/pause/next only.
//
// Everything runs on its own thread; the game thread only reads snapshots and queues commands. Nothing
// here ever touches the match, the wire or a replay (Together sends a few bytes beside them, see
// media_sync.h).
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace host::media {

enum class Source : uint8_t { Auto = 0, Window = 1, SpotifyApp = 2, Other = 3 };
enum class View : uint8_t { Audio = 0, Small = 1, Big = 2 };   // the window's picture

struct Now {
  Source source = Source::Auto;        // the one in use now (Auto resolved)
  std::string service;                 // "youtube", "spotify", "spotify-app", "other", "" nothing
  std::string kind, id;                // "video"/"track"/"episode" and the item id (Window, and the app with the API)
  std::string title, artist, app;      // app: Windows' name for the player ("Spotify.exe", "chrome.exe")
  std::string album;                   // the album (the Spotify app and other players, when they say)
  bool shuffle = false, can_shuffle = false;
  int repeat = 0;                      // 0 off, 1 this song, 2 the list
  bool can_repeat = false;
  uint32_t position_ms = 0, duration_ms = 0;
  bool playing = false, buffering = false;
  bool window_running = false;         // the media window's process is up
  bool window_ready = false;           // its player page answered
  bool window_failed = false;          // no WebView2 on this PC (the window could not start)
  bool spotify_connected = false;      // signed in to Spotify in the media window's profile
  bool spotify_app_found = false;      // the Spotify app is open (Windows lists it)
  bool spotify_api = false;            // the app's remote answers (way 3)
  View view = View::Audio;
  bool browsing = false;               // the window is on youtube.com / open.spotify.com for picking
  std::string error;
  uint64_t cover_id = 0;               // changes with the cover (cover() has its bytes)
  bool spotify_silent = false;         // the Spotify app runs but tells Windows nothing (its overlay setting is off)
};
Now now();
// The cover of what plays (PNG or JPEG bytes, "" none) and its id.
std::vector<uint8_t> cover(uint64_t* id);

struct Result { std::string service, kind, id, title, sub, length; };
std::vector<Result> results();         // the last search's list (YouTube without an account; Spotify with the API)

// The queue: what plays next in the media window. A pasted playlist or album fills it (its songs read from the
// site, no account); "Play now" puts an item right after the current one and plays it; "Add to queue" puts it at
// the end. Next and Previous walk it, and it moves on by itself when a song ends (not while following the room:
// the room's leader decides then).
struct Queue {
  std::string name;                    // the playlist's or album's name, "" for a queue made by hand
  std::vector<Result> items;
  int current = -1;
  bool loading = false;                // a playlist is being read
};
Queue queue();
void play_now(const Result& r);
void queue_add(const Result& r);
void queue_play(int index);
void queue_remove(int index);
void queue_clear();
// A link added to the end of the queue (a playlist or album: all of it). True when it was one.
bool add_link(const std::string& link);
bool searching();

// Playback (the source in use).
void play_pause();
void next();
void previous();
// Shuffle on / off and repeat off -> the list -> this song -> off (Spotify's order). The window's queue does them
// itself; the Spotify app and other players through Windows' media controls.
void toggle_shuffle();
void cycle_repeat();
void seek_relative(int seconds);
void seek_to(uint32_t ms);
// Loads an item into the media window (and starts the window when it is not running).
void load(const std::string& service, const std::string& kind, const std::string& id, uint32_t position_ms = 0, bool play = true);
// A YouTube or Spotify link the player pasted, played now: a video, track, episode, or a whole playlist or album
// (it becomes the queue). True when it was one.
bool load_link(const std::string& link);
void set_source(Source s);
Source chosen_source();
// The window's picture: audio only (off screen), small (picture in picture) or big (over the game's area).
void set_view(View v);
// Video quality cap for the window's YouTube and Spotify video, in lines: 0 none (1080p and up as the window needs),
// 360, 480, 720 (default: "Auto" follows the window's size up to 720p). Spotify's music quality is Spotify's own.
void set_quality(int lines);
// Captions (YouTube in the window): on or off, and the words showing now ("" none, lines by '\n').
void set_captions(bool on);
bool captions();
std::string caption_text();
int quality();
// Browse: youtube.com or open.spotify.com in the window, for searching and picking with the mouse.
void browse(const std::string& site, const std::string& query = {});
// A search for the controller's list (results()).
void search(const std::string& site, const std::string& query);
// Spotify: sign in (the window on Spotify's own sign-in page) and out.
void spotify_sign_in();
void spotify_sign_out();
void open_spotify_app();   // starts the installed app (spotify:), on the player's press only
// A video playing in a browser (Other): found on YouTube by its title, paused there, and continued in the game's
// picture in picture at the same spot. False when nothing with a title plays.
bool watch_here();

// The small window's place, in screen pixels (the game sets it from the corner and size settings; a drag
// with the mouse moves it and is kept).
void set_small_rect(int left, int top, int right, int bottom);
void set_big_rect(int left, int top, int right, int bottom);
bool take_moved_rect(int rect[4]);   // the player dragged or sized it: the new place, once

// ---- the mixer ----
// Media volume 0..100: the media window's sound, or the Spotify app's (its Windows audio session).
void set_media_volume(int percent);
int media_volume();
// Game music while media plays: 0 left alone, 1 muted (default; owner 11-24: "auto mute music, keep
// sound effects"), 2 lowered to a third.
void set_duck_mode(int mode);
int duck_mode();
// What the game's music is scaled by now (1 = as set), faded over half a second, back 2 s after the media
// stops. jukebox.cpp multiplies its Music level by it; the saved Music setting never changes.
float music_gain();

// ---- Together (media_sync.h) ----
// The link to the room: set by the Direct/Friends connection and the arena room while they are up
// (self: this player's id there), cleared when they end. send() puts a message on the wire to everyone.
struct Link {
  bool up = false;
  int kind = 0;                        // 1 Direct/Friends, 2 Arena
  uint8_t self = 0xFE;
  std::function<void(const std::vector<uint8_t>&)> send;
  std::function<std::string(uint8_t)> name;   // a peer's name for the invite ("" not known)
};
void set_link(const Link& link);
// A room code's own check, run once a frame from tick() (game thread): sets or clears its link.
void add_link_poller(void (*poll)());
void clear_link(int kind);
void receive(int kind, uint8_t from, const uint8_t* data, size_t size);   // any thread
void peer_left(int kind, uint8_t peer);
struct Together {
  bool linked = false;
  int role = 0;                        // media_sync::Role
  std::string leader_name, title, service;
  bool i_lead = false;
  bool jam_ready = false;               // a Spotify Jam invite is on the clipboard: "Share Jam with the room"
};
Together together();
void together_share();                 // share what this player plays with the room
void together_stop();
void together_accept();
void together_decline();
void together_catch_up();
void together_pass_remote(uint8_t peer);

// Once a frame from the game thread (drives Together and the window's place); cheap when nothing plays.
void tick();
// Media keys pressed in the game window (play/pause, next, previous, stop): handled here when the source
// is the media window (Windows' own media controls do not list it), left to Windows otherwise.
void media_key(unsigned vk);
void shutdown();

// Test runs: the window never shows and never sounds (--hidden-test), MELEE_TEST_MEDIA scripts.
void set_hidden_runs(bool hidden);
}  // namespace host::media
