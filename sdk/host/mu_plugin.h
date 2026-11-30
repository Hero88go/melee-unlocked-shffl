// Plugins (MU_PLUGIN_API 1): a DLL in Mods/Plugins/<name>/ beside the game, loaded at the first use when present.
// The game gives it a small table of its own services (MuPluginHost) and calls it back through MuPlugin: once a
// frame, while drawing the overlay, in the Esc menu, in Settings > Audio, for a hotkey and for its messages from the
// room. Without a plugin folder nothing here does anything and the game is exactly as it ships.
//
// The one plugin today is SHFFL (Mods/Plugins/SHFFL/mu_media.dll). Its Together messages travel as
// NP_MSG_MU_MEDIA (0xEB) on a Direct / Friends connection and as the arena room's kind 19, and the game announces
// MU_BUILD_CAPS4_MEDIA (0x10) only while the plugin is loaded.
//
// Plain C types only across the boundary: the plugin may be built by another compiler version. Dear ImGui is shared
// (the same version, the game's context and allocator), so the plugin draws with ImGui directly.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#define MU_PLUGIN_API 1
#define MU_MEDIA_KEY_PAD 0x10000u   // media_key: the press came from a controller, not a key
enum { MU_PAD_PREVIOUS = 0, MU_PAD_NEXT = 1, MU_PAD_PLAY_PAUSE = 2, MU_PAD_VOLUME_UP = 3, MU_PAD_VOLUME_DOWN = 4, MU_PAD_ACTIONS = 5 };

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MuPluginHost {
  uint32_t api;            // MU_PLUGIN_API
  uint32_t size;           // sizeof(MuPluginHost)
  const char* game_version;
  const char* imgui_version;   // IMGUI_VERSION the game was built with
  // ---- services ----
  void (*log)(const char* text);                           // one line into the game's log
  const char* (*test_getenv)(const char* name);            // test settings (never under a YouGame session)
  const wchar_t* (*game_dir)(void);                        // the folder of the game's exe
  const wchar_t* (*plugin_dir)(void);                      // this plugin's folder
  void* (*game_window)(void);                              // the game window (HWND), or null
  uint32_t (*retrace_count)(void);
  uint64_t (*now_ms)(void);                                // a steady clock
  int (*hidden_run)(void);                                 // 1: a hidden test run (--hidden): nothing may show or sound
  // ---- Dear ImGui (shared) ----
  void* (*imgui_context)(void);                            // the overlay's ImGuiContext* now (it is rebuilt at times)
  void (*imgui_allocators)(void** alloc_fn, void** free_fn, void** user_data);
  // ---- audio ----
  int (*game_volume)(void);                                // Settings > Audio > Volume, 0..100
  void (*set_game_volume)(int percent);
  int (*music_volume)(void);                               // Settings > Audio > Music (the jukebox), 0..100
  void (*set_music_volume)(int percent);
  void (*set_music_duck)(float gain);                      // the game's music is scaled by this (1 = as set)
  // ---- the room (Together): kind 1 Direct / Friends, 2 an arena room ----
  int (*link_up)(int kind, uint8_t* self);                 // 1 while that connection carries plugin messages; self: my id there
  void (*link_send)(int kind, const uint8_t* data, size_t size);   // to everyone there (at most 190 bytes)
  int (*link_name)(int kind, uint8_t id, char* out, size_t cap);   // a peer's name, 0 when unknown
  // ---- Settings widgets, in the game's own look (only inside settings_section) ----
  int (*ui_button)(const char* label);
  int (*ui_slider)(const char* label, int* value, int lo, int hi, const char* format);
  int (*ui_toggle)(const char* label, int* value);
  // ---- the controller (games from 1.0.47: check size before using these) ----
  uint32_t (*pad_buttons)(int port);                       // GameCube buttons held on port 0..3 now (PAD bits), 0 for none
  // The buttons for a media action in a match: one button or a combo (PAD bits, all held, the last one pressed now).
  // Actions: MU_PAD_PREVIOUS, MU_PAD_NEXT (default D-pad Left, D-pad Right; 0 brings the default back),
  // MU_PAD_PLAY_PAUSE, MU_PAD_VOLUME_UP, MU_PAD_VOLUME_DOWN (none by default; 0 is none). The press reaches
  // media_key as VK_MEDIA_PREV_TRACK, VK_MEDIA_NEXT_TRACK, VK_MEDIA_PLAY_PAUSE, VK_VOLUME_UP, VK_VOLUME_DOWN | MU_MEDIA_KEY_PAD.
  void (*set_pad_action)(int action, uint32_t buttons);
} MuPluginHost;

typedef struct MuPlugin {
  uint32_t api;            // MU_PLUGIN_API
  uint32_t size;           // sizeof(MuPlugin)
  const char* name;        // shown in the log
  const char* menu_label;  // the Esc menu's row ("SHFFL"), null for none
  const char* menu_hint;   // its key in the Esc menu's hint ("F3  SHFFL"), null for none
  // Game thread, once a frame (outside resimulation and replays).
  void (*tick)(void);
  // The panel: open, toggled (F3 / Start + D-pad Right + Z), Esc or B (back), opened on a page from a menu.
  int (*panel_open)(void);
  void (*panel_toggle)(void);
  void (*panel_back)(void);
  void (*panel_open_at)(int page);
  // Drawing, inside the overlay's frame (the shared ImGui context current). The game picture is x0,y0..x1,y1.
  // overlay: the panel or its closed cards; mini: the mini player beside Settings. accent and heading: Settings'.
  void (*draw_overlay)(float x0, float y0, float x1, float y1, uint32_t accent, void* heading_font);
  void (*draw_mini)(float x0, float y0, float x1, float y1);
  int (*take_settings_changed)(void);                      // a game setting (Volume) changed in the panel
  void (*settings_section)(void);                          // Settings > Audio, under Volume
  void (*media_key)(unsigned vk);                          // a media key pressed in the game window
  // vk | MU_MEDIA_KEY_PAD: D-pad Left / Right in a match (Windows never saw it, so the plugin acts for every player)
  // A message from the room (any thread). kind as above, from: the sender's id there.
  void (*room_message)(int kind, uint8_t from, const uint8_t* data, size_t size);
  void (*shutdown)(void);
} MuPlugin;

// Exported by the plugin DLL.
typedef int (*MuPluginInitFn)(const MuPluginHost* host, MuPlugin* out);   // 1: loaded
#define MU_PLUGIN_INIT_NAME "mu_plugin_init"
#define MU_PLUGIN_API_NAME "mu_plugin_api"                  // an exported uint32_t: MU_PLUGIN_API

#ifdef __cplusplus
}

namespace mu_plugin {
// The loaded plugin (SHFFL), or null. The first call looks for Mods/Plugins/SHFFL/mu_media.dll.
const MuPlugin* media();
inline bool media_loaded() { return media() != nullptr; }
// The game side of the room links and widgets: set by the files that own them.
using LinkUp = int (*)(uint8_t* self);
using LinkSend = void (*)(const uint8_t* data, size_t size);
using LinkName = int (*)(uint8_t id, char* out, size_t cap);
void set_link(int kind, LinkUp up, LinkSend send, LinkName name);
struct Widgets {
  int (*button)(const char* label) = nullptr;
  int (*slider)(const char* label, int* value, int lo, int hi, const char* format) = nullptr;
  int (*toggle)(const char* label, int* value) = nullptr;
  void* (*context)() = nullptr;
};
void set_widgets(const Widgets& w);
// The controller for the plugin: the buttons each port holds (set by the window), and the track buttons it picked.
void set_pad_source(uint32_t (*buttons)(int port));
uint32_t pad_action(int action);   // MU_PAD_*: its PAD bits, 0 for none
// A message for the plugin from the room (any thread): nothing without a plugin.
void room_message(int kind, uint8_t from, const uint8_t* data, size_t size);
// Once a frame from the game thread: the plugin's tick (nothing without a plugin).
void tick();
}  // namespace mu_plugin
#endif
