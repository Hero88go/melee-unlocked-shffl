// SHFFL as a mod: the plugin's side of MU_PLUGIN_API 1 (sdk/host/mu_plugin.h). The feature's own code
// (media_control, media_panel, media_lyrics, media_system, media_sync) is the built-in one as it is; this file gives it
// the few game services it calls (the log, test settings, the game window, the volume sliders) through the game's
// table, links the game's rooms to it, and answers the game's calls.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "mu_plugin.h"   // sdk/host: the game's plugin interface
#include "media_control.h"
#include "media_panel.h"
#include "media_lyrics.h"
#include "stream_control.h"
#include "test_env.h"

#include <imgui.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
const MuPluginHost* H = nullptr;

void use_context() {
  if (void* c = H->imgui_context()) ImGui::SetCurrentContext((ImGuiContext*)c);
}
}  // namespace

// ---- the game services the feature's code calls (declared by it as the game's own) ----
namespace host {
void log(const char* fmt, ...) {
  char buf[2048];
  va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  if (H) H->log(buf);
}
void* window_native() { return H ? H->game_window() : nullptr; }
uint32_t retrace_count() { return H ? H->retrace_count() : 0; }
int audio_volume() { return H ? H->game_volume() : 100; }
void audio_set_volume(int volume) { if (H) H->set_game_volume(volume); }
// The controller (games from 1.0.47; an older game has no such entries and these do nothing).
bool pad_api() { return H && H->size >= offsetof(MuPluginHost, set_pad_action) + sizeof(H->set_pad_action) && H->pad_buttons && H->set_pad_action; }
uint32_t pad_buttons(int port) { return pad_api() ? H->pad_buttons(port) : 0u; }
void set_pad_action(int action, uint32_t buttons) { if (pad_api()) H->set_pad_action(action, buttons); }
namespace test_env {
// Before the game has called in (the DLL's own statics): the process environment, as the game reads it at start.
const char* getenv(const char* name) { return H ? H->test_getenv(name) : std::getenv(name); }
}
}  // namespace host
namespace slippi::jukebox {
int user_volume() { return H ? H->music_volume() : 100; }
void set_user_volume(int percent) { if (H) H->set_music_volume(percent); }
}  // namespace slippi::jukebox
std::wstring plugin_dir() { return H ? std::wstring(H->plugin_dir()) : std::wstring(); }

namespace {
namespace md = host::media;

// The game's Direct / Friends connection (1), arena room (2) and party (3: its Friends lobby or Doubles home, games
// from 1.0.61; older games answer 0), as the built-in feature's link pollers saw them.
void link_poll(int kind) {
  uint8_t self = 0xFE;
  if (!H->link_up(kind, &self)) { md::clear_link(kind); return; }
  md::Link link;
  link.up = true;
  link.kind = kind;
  link.self = self;
  link.send = [kind](const std::vector<uint8_t>& bytes) { if (!bytes.empty()) H->link_send(kind, bytes.data(), bytes.size()); };
  link.name = [kind](uint8_t id) -> std::string {
    char buf[128];
    return H->link_name(kind, id, buf, sizeof buf) ? std::string(buf) : std::string();
  };
  md::set_link(link);
}
// The order: the party's poller (it outlives each match: the party stays in sync through rematches and requeues),
// then the arena room's, then the Direct connection's (an arena link covers a Direct one).
void poll_party() { link_poll(3); }
void poll_arena() { link_poll(2); }
void poll_direct() { link_poll(1); }
const bool g_pollers = (md::add_link_poller(&poll_party), md::add_link_poller(&poll_arena), md::add_link_poller(&poll_direct), true);

// The Library stream's link: the party's, else the arena room's, else the Direct connection's (Together's order).
// It carries only the stream's rendezvous ('MUS'); the audio goes peer to peer between the stream helpers.
void stream_link_poll() {
  stream_ctl::LinkInfo info;
  for (int kind : {3, 2, 1}) {
    uint8_t self = 0xFE;
    if (!H->link_up(kind, &self)) continue;
    info.kind = kind;
    info.self = self;
    info.send = [kind](const uint8_t* data, size_t size) { if (data && size) H->link_send(kind, data, size); };
    info.name = [kind](uint8_t id) -> std::string {
      char buf[128];
      return H->link_name(kind, id, buf, sizeof buf) ? std::string(buf) : std::string();
    };
    break;
  }
  stream_ctl::set_link(info);
}

void p_tick() {
  // The saved controller buttons reach the game at the start, before the panel is first opened.
  static const bool pad_pushed = (media_panel::settings_mini(), true);
  (void)pad_pushed;
  md::tick();
  stream_link_poll();
  stream_ctl::tick();
  // The jukebox scales the game's music by it (as host::media::music_gain()); a Library stream ducks it the same way.
  float gain = md::music_gain();
  if (stream_ctl::audible()) {
    const int duck = md::duck_mode();
    gain = std::min(gain, duck == 1 ? 0.0f : duck == 2 ? 0.33f : 1.0f);
  }
  H->set_music_duck(gain);
}
int p_panel_open() { return media_panel::open() ? 1 : 0; }
void p_panel_toggle() { media_panel::toggle(); }
void p_panel_back() { media_panel::back(); }
void p_panel_open_at(int page) { media_panel::open_at(page); }
void p_draw_overlay(float x0, float y0, float x1, float y1, uint32_t accent, void* heading) {
  use_context();
  media_panel::set_style(accent, (ImFont*)heading);
  media_panel::draw(x0, y0, x1, y1);
}
void p_draw_mini(float x0, float y0, float x1, float y1) {
  use_context();
  media_panel::draw_mini(x0, y0, x1, y1);
}
int p_take_settings_changed() { return media_panel::take_settings_changed() ? 1 : 0; }
// Settings > Audio: the same rows as the built-in feature, in the game's widgets.
void p_settings_section() {
  use_context();
  ImGui::SeparatorText("SHFFL (Spotify, YouTube)");
  if (H->ui_button("Open SHFFL (F3)")) media_panel::open_at(0);
  ImGui::SameLine();
  if (H->ui_button("Search or paste a playlist")) media_panel::open_at(2);
  ImGui::SameLine();
  if (H->ui_button("Library (your songs)")) media_panel::open_at(4);
  int media_volume = md::media_volume();
  if (H->ui_slider("Spotify / YouTube volume", &media_volume, 0, 100, "%d%%")) md::set_media_volume(media_volume);
  static const char* kDuck[] = {"Unchanged", "Muted (sound effects stay)", "Lowered"};
  int duck = media_panel::duck_mode();
  if (ImGui::Combo("Game music while media plays", &duck, kDuck, 3)) media_panel::set_duck_mode(duck);
  int toast = media_panel::toast() ? 1 : 0;
  if (H->ui_toggle("Show the song when it changes", &toast)) media_panel::set_toast(toast != 0);
  int cc = media_panel::captions() ? 1 : 0;
  if (H->ui_toggle("Captions (YouTube)", &cc)) media_panel::set_captions(cc != 0);
  int ly = media_panel::lyrics() ? 1 : 0;
  if (H->ui_toggle("Lyrics (synced)", &ly)) media_panel::set_lyrics(ly != 0);
  int mini = media_panel::settings_mini() ? 1 : 0;
  if (H->ui_toggle("Mini player beside Settings", &mini)) media_panel::set_settings_mini(mini != 0);
  ImGui::TextDisabled("Controller: Start + D-pad Right + Z opens it. YouTube needs no account; Spotify plays full songs once connected.");
}
void p_media_key(unsigned vk) { md::media_key(vk); }
// 'MUS' is the Library stream's rendezvous; everything else (Together's 'MUM') goes where it always did.
void p_room_message(int kind, uint8_t from, const uint8_t* data, size_t size) {
  if (stream_ctl::is_stream_message(data, size)) { stream_ctl::receive(kind, from, data, size); return; }
  md::receive(kind, from, data, size);
}
void p_shutdown() { stream_ctl::shutdown(); md::shutdown(); }
}  // namespace

extern "C" {
// Test builds only (build.py --refusal-tests): a plugin that says another interface version, or that was built with
// another Dear ImGui, to prove the game refuses it and runs as without it.
#ifndef MU_MEDIA_TEST_API
#define MU_MEDIA_TEST_API MU_PLUGIN_API
#endif
#ifndef MU_MEDIA_TEST_IMGUI
#define MU_MEDIA_TEST_IMGUI IMGUI_VERSION
#endif
__declspec(dllexport) extern const uint32_t mu_plugin_api = MU_MEDIA_TEST_API;

__declspec(dllexport) int mu_plugin_init(const MuPluginHost* host, MuPlugin* out) {
  if (!host || !out || host->api != MU_PLUGIN_API || host->size < sizeof(MuPluginHost)) return 0;
  // The game's Dear ImGui must be this one (the plugin draws in its context).
  if (!host->imgui_version || std::strcmp(host->imgui_version, MU_MEDIA_TEST_IMGUI) != 0) {
    char line[160];
    std::snprintf(line, sizeof line, "plugin: SHFFL was built with Dear ImGui %s, the game has %s: not loaded",
                  MU_MEDIA_TEST_IMGUI, host->imgui_version ? host->imgui_version : "none");
    host->log(line);
    return 0;
  }
  H = host;
  void* a = nullptr; void* f = nullptr; void* u = nullptr;
  host->imgui_allocators(&a, &f, &u);
  if (a && f) ImGui::SetAllocatorFunctions((ImGuiMemAllocFunc)a, (ImGuiMemFreeFunc)f, u);
  (void)g_pollers;
  std::memset(out, 0, sizeof *out);
  out->api = MU_PLUGIN_API;
  out->size = sizeof *out;
  out->name = "SHFFL";
  out->menu_label = "SHFFL";
  out->menu_hint = "F3  SHFFL";
  out->tick = p_tick;
  out->panel_open = p_panel_open;
  out->panel_toggle = p_panel_toggle;
  out->panel_back = p_panel_back;
  out->panel_open_at = p_panel_open_at;
  out->draw_overlay = p_draw_overlay;
  out->draw_mini = p_draw_mini;
  out->take_settings_changed = p_take_settings_changed;
  out->settings_section = p_settings_section;
  out->media_key = p_media_key;
  out->room_message = p_room_message;
  out->shutdown = p_shutdown;
  return 1;
}
}
