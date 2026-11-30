// SHFFL Library: play songs from a folder on this PC and stream them, peer to peer, to the people on the game's link.
// This is the plugin's side. The game process only ever carries the rendezvous on the plugin link ('MUS' messages,
// at most 190 bytes, stream_wire.h). The audio itself goes between two copies of MeleeUnlockedStream.exe (stream_exe.cpp),
// started here hidden with pipes, one per listener: no stream byte ever reaches the game process, and nothing received
// is ever written to disk.
//
// The rendezvous: the sender says Offer (a session token T and the title) to everyone on the link. A player who
// presses Listen picks a fresh token L of their own and says Accept(L); both sides then start a stream exe, say
// Addr(L, where it listens) and punch to each other. L is known to only those two, so other players on the link
// ignore that pair's Addr messages. Stop(T) from the sender ends every listener; Stop(L) ends one.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace stream_ctl {

// The game's link (the plugin link of the Direct/Friends connection or the arena room). kind 0: none up.
struct LinkInfo {
  int kind = 0;
  uint8_t self = 0xFE;
  std::function<void(const uint8_t*, size_t)> send;   // to everyone there
  std::function<std::string(uint8_t)> name;           // a peer's name ("" when not known)
};
void set_link(const LinkInfo& link);                   // game thread, once a frame
bool is_stream_message(const uint8_t* data, size_t size);   // 'M' 'U' 'S'
void receive(int kind, uint8_t from, const uint8_t* data, size_t size);   // any thread
void tick();                                           // game thread, once a frame
void shutdown();

// ---- the library ----
std::string folder();                                  // UTF-8 ("" none chosen: the Music folder is offered)
void set_folder(const std::string& utf8);              // remembers it and lists it again
bool take_folder_changed();                            // media_panel saves it with SHFFL's settings
std::string default_folder();                          // this user's Music folder
void browse();                                         // the Windows folder picker, on its own thread
void rescan();
// The songs found (file names), copied only when they changed: *version tells.
void songs(std::vector<std::string>* names, uint64_t* version);

// ---- playing and listening ----
struct View {
  bool scanning = false;
  int current = -1;                // the song this player streams (index in songs()), -1 none
  bool playing = false, paused = false;
  std::string title;               // what this player streams
  int listeners = 0;               // linked listeners
  int joining = 0;                 // listeners still connecting
  bool link_up = false;
  bool offer = false;              // "<offer_from> wants to play music: Listen?"
  std::string offer_from, offer_title;
  bool listening = false, listen_linked = false;
  std::string listen_from, listen_title;
  std::string note;                // the last problem, plain text ("" none)
};
View view();
void play(int index);              // streams songs()[index] to the link (and plays it here)
void pause_resume();
void stop();
void listen(bool yes);             // the answer to the offer
void stop_listening();
bool audible();                    // a stream plays here now (the game's music ducks for it)

}  // namespace stream_ctl
