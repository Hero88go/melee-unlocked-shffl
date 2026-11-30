// The SHFFL panel over the game (host/media_control.h): what plays, play/pause/next, the
// mixer (Game, Game music, Spotify / YouTube), the source, the picture (audio only, small, big), search
// with the controller's on-screen keyboard, and Together with the room. F3, Start + D-pad Right + Z, or
// a click on the now-playing card opens it. Mouse, keyboard and controller: ImGui widgets on the routed
// pad navigation (as the YouGame sign-in box), and the game gets no input while it is up.
// Closed, it shows the now-playing card for a few seconds when the song changes and a room's invite.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

struct ImFont;
namespace media_panel {
// Settings' accent colour and heading font, so the panel looks like the rest of the menus (owner 11-25).
void set_style(unsigned accent, ImFont* heading);
bool open();
void toggle();
void back();   // B or Esc: the keyboard first, then the panel
// The game picture is the rectangle x0,y0 to x1,y1 (UI pixels). Once per presented frame.
void draw(float x0, float y0, float x1, float y1);
// A game setting changed here (Volume): pc_settings saves it with the rest.
bool take_settings_changed();
// From the Esc menu and Settings > Audio: open on a page (0 NOW, 1 UP NEXT, 2 FIND, 3 TOGETHER, 4 LIBRARY).
void open_at(int page);
// The mini player shown beside Settings (owner 11-24): what plays, Prev / Play / Next, seek, volume, Open.
void draw_mini(float x0, float y0, float x1, float y1);
// Whether that mini player shows (its x hides it).
bool settings_mini();
void set_settings_mini(bool on);
// The panel's own choices, shown in Settings > Audio too (saved in User\media.ini).
int duck_mode();             // game music while media plays: 0 unchanged, 1 muted, 2 lowered
void set_duck_mode(int mode);
bool lyrics();               // synced lyrics in the captions strip (off unless turned on)
void set_lyrics(bool on);
bool captions();             // captions for YouTube (off unless turned on)
void set_captions(bool on);
bool toast();                // the now-playing card when the song changes
void set_toast(bool on);
// The now-playing card was clicked while closed (opens the panel).
}  // namespace media_panel
