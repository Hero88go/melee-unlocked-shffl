// The media window: YouTube with no account, Spotify podcasts with no account, Spotify music once
// signed in, all in a small browser view the game drives (host/media_control.h). A mode of the
// launcher's own exe (MeleeUnlockedLauncher.exe --media-window), so nothing new ships: Microsoft Edge
// WebView2 is already the launcher's browser engine (launcher_yougame_web.cpp).
//
// Two views on one browser profile (User\MediaWeb):
//  - the player: our own page, https://mu.media/player.html (a folder mapped to that name, never on the
//    network), with YouTube's IFrame Player API and Spotify's Embed iFrame API, both official. Plays in
//    the small window (picture in picture), the big window, or parked off screen (audio only: a hidden
//    window would stall the video, measured 11-24).
//  - browse: youtube.com or open.spotify.com themselves, for searching and for signing in to Spotify.
//    Picking a video, track or episode there (its address, media_sync::parse_link) plays it in the
//    player instead; browse itself stays muted.
// Spotify app control (owner 11-24, "use the API anyway"): a third view stays on open.spotify.com
// (muted, off screen) when signed in, and asks Spotify's Web API with the session that page already
// has. Not an official route: it can
// stop working any day, and everything else keeps working without it. The session never leaves that
// page.
//
// Talks to the game with WM_COPYDATA: commands in (dwData 1, JSON), state out (dwData 2, JSON).
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string>

namespace launcher::media_window {
// Runs the media window when the command line asks for it (--media-window), and returns true with the
// exit code; false for any other command line.
bool main(const wchar_t* cmdline, int* code);
// The launcher's Spotify row: signed in to Spotify in the media window's profile (read from the file
// the window leaves, User\MediaWeb\spotify.txt). Any thread.
bool spotify_connected(const std::string& launcher_dir);
// Opens the media window on Spotify's sign-in page (Connect) and returns at once.
void spotify_connect(const std::string& launcher_dir);
// Signs out: the window clears Spotify's cookies (Sign out). Returns at once.
void spotify_sign_out(const std::string& launcher_dir);
}  // namespace launcher::media_window
