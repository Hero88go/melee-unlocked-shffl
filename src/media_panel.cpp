// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_panel.h"
#include "media_lyrics.h"
#include "media_art.h"

#include "../host/audio.h"
#include "media_control.h"
#include "stream_control.h"
#ifdef MELEE_NO_SLIPPI
#include "../host/netplay_state.h"   // the same jukebox names, answered from the neutral netplay state
#else
#include "../hle/jukebox.h"
#endif

#include <imgui.h>
#include "user_texture.h"
// Its own decoder (JPEG and PNG): the game's shared one is built for PNG only (texture packs), and covers are JPEG.
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "test_env.h"
#include "mu_plugin.h"   // MU_PAD_*: the controller actions
#include "host.h"

namespace host { void* window_native(); void log(const char* fmt, ...); uint32_t retrace_count(); }

namespace media_panel {
namespace {
namespace md = host::media;

const ImVec4 kText(1.0f, 0.97f, 0.99f, 1.0f);
const ImVec4 kSoft(0.74f, 0.73f, 0.82f, 1.0f);
ImVec4 kGold(0.90f, 0.08f, 0.48f, 1.0f);        // Settings' accent (set_style), the Esc menu's pink until it is known
ImU32 kGoldU = IM_COL32(229, 21, 122, 255);
ImFont* g_heading = nullptr;                     // Settings' heading font
const ImU32 kSpotify = IM_COL32(30, 215, 96, 255);
const ImU32 kYouTube = IM_COL32(255, 48, 64, 255);

std::atomic<bool> g_open{false};
bool g_keyboard = false;
int g_page = 0;                     // NOW, UP NEXT, FIND, TOGETHER, LIBRARY
bool g_focus_results = false;       // a search just came back: its first result takes the focus
std::string g_link_note;            // the on-screen keyboard (a YouTube or Spotify search with the controller)
std::string g_query, g_query_site = "youtube";
bool g_focus_first = false;
bool g_settings_changed = false;
// Saved in User\media.ini (its own file: nothing here touches the game's settings file but Volume).
struct Saved {
  int volume = 80, duck = 1, view = 0, source = 0, corner = 3, size = 1;
  int overlay = 1;                  // on screen while playing: 0 off, 1 mini, 2 big art
  int overlay_corner = 1;           // 0 top left, 1 top right, 2 bottom left, 3 bottom right
  bool settings_mini = true;        // the mini player beside Settings (its x hides it; Settings > Audio brings it back)
  bool animated = true;             // the art moves (slow drift, glow) or stands still
  int panel_size = 2;               // 0 small, 1 medium, 2 large (owner 11-25: the old Small is Large)
  int background = 2;               // behind the panel: 0 off, 1 the art (sharp), 2 fluid (the cover's colours, moving)
  int quality = 0;                  // video: 0 auto (up to 720p), 1 360p, 2 480p, 3 720p, 4 1080p
  bool captions = false;            // captions (owner 11-25: optional, readable)
  bool lyrics = false;              // synced lyrics in the same strip (owner 11-27)
  int caption_size = 1;             // 0 small, 1 medium, 2 large
  int caption_top = 0;              // 0 at the foot, 1 at the top (clear of the damage numbers in a match)
  bool toast = true;
  // The on-screen card (owner 12-01: "needs to be way more customizable"): its size and opacity in percent, and its place
  // as a share of the free room across and down (0-1000), -1 at its corner (overlay_corner).
  int overlay_scale = 100, overlay_alpha = 100, overlay_px = -1, overlay_py = -1;
  // How lyrics show (owner 12-01: "word by word, as words are spoken, animated, jumping like lyric videos"):
  // 0 lines (as before), 1 karaoke (each word lights as it is sung), 2 bounce (the word sung jumps and grows),
  // 3 big (one big line, the words appearing as they are sung).
  int lyrics_style = 1;
  // The controller in a match (MU_PAD_*): one button or a combo each, PAD bits. Previous and next default to D-pad
  // Left and Right; play / pause and the volume have none until picked (owner 11-29: "rebindable ... any combo").
  uint32_t pad[MU_PAD_ACTIONS] = {0x0001u, 0x0002u, 0u, 0u, 0u};
} g_saved;
const char* const kPadKeys[MU_PAD_ACTIONS] = {"pad_previous", "pad_next", "pad_play_pause", "pad_volume_up", "pad_volume_down"};
void push_pad() { for (int k = 0; k < MU_PAD_ACTIONS; ++k) host::set_pad_action(k, g_saved.pad[k]); }
// "D-pad Left", "L + R + A": the buttons of a binding by name, in a fixed order.
std::string pad_name(uint32_t m) {
  static const struct { uint32_t bit; const char* name; } kNames[] = {{0x1000u, "Start"}, {0x0040u, "L"}, {0x0020u, "R"}, {0x0010u, "Z"},
      {0x0100u, "A"}, {0x0200u, "B"}, {0x0400u, "X"}, {0x0800u, "Y"}, {0x0008u, "D-pad Up"}, {0x0004u, "D-pad Down"},
      {0x0001u, "D-pad Left"}, {0x0002u, "D-pad Right"}};
  std::string s;
  for (const auto& b : kNames) if (m & b.bit) { if (!s.empty()) s += " + "; s += b.name; }
  return s.empty() ? std::string("None") : s;
}
int g_bind = -1;              // the action being picked, or -1
int g_bind_phase = 0;         // 0 waiting for every button to be let go, 1 reading what is held
uint32_t g_bind_seen = 0;     // every button held since the first one
double g_bind_until = 0;
uint32_t all_pads() { uint32_t m = 0; for (int p = 0; p < 4; ++p) m |= host::pad_buttons(p); return m & 0x1F7Fu; }
void save();
// Picking: let go of everything, hold the button or combo, let go: that is the binding. 6 s with nothing: unchanged.
void bind_poll() {
  if (g_bind < 0) return;
  const uint32_t held = all_pads();
  if (ImGui::GetTime() > g_bind_until) { g_bind = -1; return; }
  if (g_bind_phase == 0) { if (!held) { g_bind_phase = 1; g_bind_seen = 0; } return; }
  g_bind_seen |= held;
  if (g_bind_seen && !held) {
    g_saved.pad[g_bind] = g_bind_seen;
    host::log("media: controller %s set to %s", kPadKeys[g_bind], pad_name(g_bind_seen).c_str());
    push_pad(); save(); g_bind = -1;
  }
}
bool g_loaded = false;
// The card shown after a change of song, closed.
std::string g_toast_key;
double g_toast_until = 0;

double now_s() { return ImGui::GetTime(); }

float font_size(float px) {
  const ImGuiStyle& s = ImGui::GetStyle();
  return std::max(8.0f, px / std::max(0.01f, s.FontScaleMain * s.FontScaleDpi));
}
void text(const std::string& t, float px, const ImVec4& c) {
  ImGui::PushFont(g_heading, font_size(px));
  ImGui::TextColored(c, "%s", t.c_str());
  ImGui::PopFont();
}
std::string clock(uint32_t ms) {
  const uint32_t s = ms / 1000;
  char b[24];
  if (s >= 3600) std::snprintf(b, sizeof b, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
  else std::snprintf(b, sizeof b, "%u:%02u", s / 60, s % 60);
  return b;
}
// Cut to fit `width` at the current font, with "..." (on a UTF-8 boundary).
std::string fit_measure(const std::string& s, float width);
// Cut to fit, remembered per text, width and font size: measuring every title every frame made the menus lag.
std::string fit(const std::string& s, float width) {
  static std::unordered_map<std::string, std::string> cache;
  std::string key = s;
  key += '\x01' + std::to_string((int)width) + '\x01' + std::to_string((int)(ImGui::GetFontSize() * 10));
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  if (cache.size() > 4000) cache.clear();
  return cache[key] = fit_measure(s, width);
}
std::string fit_measure(const std::string& s, float width) {
  if (ImGui::CalcTextSize(s.c_str()).x <= width) return s;
  std::string t = s;
  while (!t.empty() && ImGui::CalcTextSize((t + "...").c_str()).x > width) {
    t.pop_back();
    while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80) t.pop_back();
    if (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0xC0) t.pop_back();
  }
  return t + "...";
}

std::filesystem::path ini_path() {
#ifdef _WIN32
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  return std::filesystem::path(exe).parent_path() / "User" / "media.ini";
#else
  return std::filesystem::path("User") / "media.ini";
#endif
}
void load_saved() {
  g_loaded = true;
  std::ifstream f(ini_path());
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream ls(line);
    std::string k; int v = 0;
    if (!(ls >> k)) continue;
    if (k == "library") {   // the Library's folder (UTF-8, the rest of the line)
      std::string rest; std::getline(ls, rest);
      stream_ctl::set_folder(rest);
      continue;
    }
    if (!(ls >> v)) continue;
    if (k == "volume") g_saved.volume = std::clamp(v, 0, 100);
    else if (k == "duck") g_saved.duck = std::clamp(v, 0, 2);
    else if (k == "view") g_saved.view = std::clamp(v, 0, 2);
    else if (k == "source") g_saved.source = std::clamp(v, 0, 3);
    else if (k == "corner") g_saved.corner = std::clamp(v, 0, 3);
    else if (k == "size") g_saved.size = std::clamp(v, 0, 2);
    else if (k == "toast") g_saved.toast = v != 0;
    else if (k == "overlay") g_saved.overlay = std::clamp(v, 0, 2);
    else if (k == "overlay_corner") g_saved.overlay_corner = std::clamp(v, 0, 3);
    else if (k == "settings_mini") g_saved.settings_mini = v != 0;
    else if (k == "animated") g_saved.animated = v != 0;
    else if (k == "panel_size2") g_saved.panel_size = std::clamp(v, 0, 2);
    else if (k == "background") g_saved.background = std::clamp(v, 0, 2);
    else if (k == "quality") g_saved.quality = std::clamp(v, 0, 4);
    else if (k == "captions") g_saved.captions = v != 0;
    else if (k == "lyrics") g_saved.lyrics = v != 0;
    else if (k == "caption_size") g_saved.caption_size = std::clamp(v, 0, 2);
    else if (k == "caption_top") g_saved.caption_top = v != 0;
    else if (k == "overlay_scale") g_saved.overlay_scale = std::clamp(v, 50, 300);
    else if (k == "lyrics_style") g_saved.lyrics_style = std::clamp(v, 0, 3);
    else if (k == "overlay_alpha") g_saved.overlay_alpha = std::clamp(v, 20, 100);
    else if (k == "overlay_px") g_saved.overlay_px = std::clamp(v, -1, 1000);
    else if (k == "overlay_py") g_saved.overlay_py = std::clamp(v, -1, 1000);
    else for (int a = 0; a < MU_PAD_ACTIONS; ++a) if (k == kPadKeys[a]) g_saved.pad[a] = (uint32_t)v & 0x1F7Fu;
  }
  push_pad();
  md::set_media_volume(g_saved.volume);
  md::set_duck_mode(g_saved.duck);
  { static const int lines[5] = {720, 360, 480, 720, 0}; md::set_quality(lines[g_saved.quality]); }
  md::set_captions(g_saved.captions);
  host::media::lyrics::set_enabled(g_saved.lyrics);
}
void save() {
  std::error_code ec;
  std::filesystem::create_directories(ini_path().parent_path(), ec);
  std::ofstream f(ini_path(), std::ios::trunc);
  f << "volume " << g_saved.volume << "\nduck " << g_saved.duck << "\nview " << g_saved.view << "\nsource " << g_saved.source
    << "\ncorner " << g_saved.corner << "\nsize " << g_saved.size << "\ntoast " << (g_saved.toast ? 1 : 0) << "\noverlay " << g_saved.overlay << "\noverlay_corner " << g_saved.overlay_corner << "\nsettings_mini " << (g_saved.settings_mini ? 1 : 0) << "\nanimated " << (g_saved.animated ? 1 : 0) << "\npanel_size2 " << g_saved.panel_size << "\nbackground " << g_saved.background << "\nquality " << g_saved.quality << "\ncaptions " << (g_saved.captions ? 1 : 0) << "\nlyrics " << (g_saved.lyrics ? 1 : 0) << "\ncaption_size " << g_saved.caption_size << "\ncaption_top " << g_saved.caption_top
    << "\noverlay_scale " << g_saved.overlay_scale << "\noverlay_alpha " << g_saved.overlay_alpha
    << "\nlyrics_style " << g_saved.lyrics_style << "\noverlay_px " << g_saved.overlay_px << "\noverlay_py " << g_saved.overlay_py << "\n";
  for (int a = 0; a < MU_PAD_ACTIONS; ++a) f << kPadKeys[a] << " " << g_saved.pad[a] << "\n";
  // Last: an older SHFFL reads the numbers above and stops here.
  const std::string library = stream_ctl::folder();
  if (!library.empty()) f << "library " << library << "\n";
}

// The small window's place: a corner of the game window, a share of its width, 16:9, a margin from the edges.
// The big one fills the game's window. Screen pixels (the media window is its own top-level window).
void place_windows() {
#ifdef _WIN32
  static RECT last_game{};
  static int last_corner = -1, last_size = -1;
  static bool user_placed = false;
  static int user_rect[4] = {};
  HWND h = (HWND)host::window_native();
  // hidden test runs: the window is never shown, its place is worked out all the same (pictures of the small window)
  if (!h || (!IsWindowVisible(h) && !host::test_env::getenv("MELEE_TEST_MEDIA"))) return;
  RECT c; GetClientRect(h, &c);
  POINT tl{c.left, c.top}, br{c.right, c.bottom};
  ClientToScreen(h, &tl); ClientToScreen(h, &br);
  const int w = br.x - tl.x, hgt = br.y - tl.y;
  if (w < 64 || hgt < 64) return;
  const float share[] = {0.22f, 0.30f, 0.40f};
  const int sw = (int)(w * share[g_saved.size]), sh = sw * 9 / 16, m = std::max(12, w / 80);
  const bool right = g_saved.corner == 1 || g_saved.corner == 3, bottom = g_saved.corner >= 2;
  const int x = right ? br.x - m - sw : tl.x + m, y = bottom ? br.y - m - sh : tl.y + m;
  const RECT game{tl.x, tl.y, br.x, br.y};
  if (last_game.left != game.left || last_game.top != game.top || last_game.right != game.right ||
      last_game.bottom != game.bottom || last_corner != g_saved.corner || last_size != g_saved.size)
    user_placed = false;
  last_game = game; last_corner = g_saved.corner; last_size = g_saved.size;
  if (md::take_moved_rect(user_rect)) {
    user_placed = true;
    host::log("media: small window moved to %d,%d %dx%d", user_rect[0], user_rect[1],
              user_rect[2] - user_rect[0], user_rect[3] - user_rect[1]);
  }
  if (user_placed) md::set_small_rect(user_rect[0], user_rect[1], user_rect[2], user_rect[3]);
  else md::set_small_rect(x, y, x + sw, y + sh);
  md::set_big_rect(tl.x, tl.y, br.x, br.y);
#endif
}

void service_mark(ImDrawList* dl, ImVec2 at, float u, const std::string& service) {
  const ImU32 c = service == "youtube" ? kYouTube : (service == "spotify" || service == "spotify-app") ? kSpotify : IM_COL32(160, 160, 180, 255);
  dl->AddCircleFilled(ImVec2(at.x + 5 * u, at.y + 5 * u), 5 * u, c);
}
const char* service_name(const md::Now& n) {
  if (n.service == "youtube") return "YouTube";
  if (n.service == "spotify") return "Spotify";
  if (n.service == "spotify-app") return n.spotify_api ? "Spotify app (remote)" : "Spotify app";
  if (n.service == "other") return n.app.empty() ? "Playing on this PC" : n.app.c_str();
  return "";
}

bool radio(const char* label, bool on) {
  if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kGold.x, kGold.y, kGold.z, 0.90f));
  const bool pressed = ImGui::Button(label);
  if (on) ImGui::PopStyleColor();
  return pressed;
}
// A radio whose label looks as sharp as it says (owner 11-29: the quality buttons "degrade": 1080p crisp, 720p a
// little blurry, the rest blurrier). blur 0 is plain text; each step spreads faint copies of the label further.
bool radio_blur(const char* label, bool on, float blur) {
  if (blur <= 0) return radio(label, on);
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));   // the button's own label is drawn blurred below
  const bool pressed = radio(label, on);
  ImGui::PopStyleColor();
  const char* end = std::strstr(label, "##"); if (!end) end = label + std::strlen(label);
  const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax(), ts = ImGui::CalcTextSize(label, end);
  const ImVec2 at((lo.x + hi.x - ts.x) * 0.5f, (lo.y + hi.y - ts.y) * 0.5f);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec4 tc = ImGui::GetStyleColorVec4(ImGuiCol_Text);
  const int rings = 2; const float a = 0.045f;   // faint copies: soft, not bold
  for (int r = rings; r >= 1; --r)
    for (int k = 0; k < 8; ++k) {
      const float t = k * 0.785398f, d = blur * r / rings;
      dl->AddText(ImVec2(at.x + std::cos(t) * d, at.y + std::sin(t) * d), ImGui::GetColorU32(ImVec4(tc.x, tc.y, tc.z, a)), label, end);
    }
  dl->AddText(at, ImGui::GetColorU32(ImVec4(tc.x, tc.y, tc.z, 1.0f - (std::min)(0.6f, blur * 0.26f))), label, end);
  return pressed;
}

// ---- the cover as a picture the overlay can draw (256 x 256, the middle square of the art) ----
struct Cover {
  std::unique_ptr<ImTextureData> tex;
  std::unique_ptr<ImTextureData> soft;   // 32 x 32, saturated: the fluid background's colours
  ImGuiContext* soft_registered = nullptr;
  uint64_t id = ~0ull;
  ImVec4 tint = ImVec4(0.5f, 0.42f, 0.2f, 1.0f);   // its average colour: the glow behind it
  ImGuiContext* registered = nullptr;
};
Cover g_cover;
std::vector<std::unique_ptr<ImTextureData>> g_old_covers;   // freed once the renderer has let go of them
ImTextureData* cover_texture() {
  uint64_t id = 0;
  // The sharp cover (media_art) once found for a song from Spotify or another app; YouTube's own pictures are sharp.
  const md::Now cn = md::now();
  uint64_t sharp_id = 0;
  std::vector<uint8_t> sharp = cn.source != md::Source::Window ? host::media::art::sharp(cn.title, cn.artist, &sharp_id) : std::vector<uint8_t>();
  const uint64_t want = sharp.empty() ? cn.cover_id : ((1ull << 62) | sharp_id);
  if (want != g_cover.id) {
    const std::vector<uint8_t> bytes = sharp.empty() ? md::cover(&id) : std::move(sharp);
    id = want;
    host::log("media: cover change %llu -> %llu (%zu bytes, old %s)", (unsigned long long)g_cover.id, (unsigned long long)id, bytes.size(), g_cover.tex ? "retired" : "none");
    if (g_cover.tex) { g_cover.tex->SetStatus(ImTextureStatus_WantDestroy); g_old_covers.push_back(std::move(g_cover.tex)); }
    g_cover.id = id;
    int w = 0, h = 0, ch = 0;
    unsigned char* px = bytes.empty() ? nullptr : stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &ch, 4);
    if (px && w > 0 && h > 0) {
      // Bands of near black at the edges (Spotify's cover for Windows has a black strip with its logo at the bottom,
      // some have bars at the sides): a row or column whose middle value is dark is band, not art.
      // Empty = transparent or near black (Spotify's cover for Windows: the art at the top, its logo below, on transparency).
      auto empty = [&](int x, int y) { const unsigned char* q = px + ((size_t)y * w + x) * 4; return q[3] < 128 || (q[0] * 3 + q[1] * 6 + q[2]) / 10 < 22; };
      auto dark_row = [&](int y) { int e = 0, n = 0; for (int x = 0; x < w; x += std::max(1, w / 64)) { e += empty(x, y); ++n; } return e * 2 > n; };
      auto dark_col = [&](int x, int y0, int y1) { int e = 0, n = 0; for (int y = y0; y < y1; y += std::max(1, (y1 - y0) / 64)) { e += empty(x, y); ++n; } return e * 2 > n; };
      int top = 0, bot = h, left = 0, right = w;
      while (bot - top > h / 3 && dark_row(bot - 1)) --bot;
      while (bot - top > h / 3 && dark_row(top)) ++top;
      while (right - left > w / 3 && dark_col(right - 1, top, bot)) --right;
      while (right - left > w / 3 && dark_col(left, top, bot)) ++left;
      if (bot - top < h / 2 || right - left < w / 2) { top = 0; bot = h; left = 0; right = w; }   // a dark picture: keep it whole
      const int aw = right - left, ah = bot - top;
      const int side = std::min(aw, ah), ox = left + (aw - side) / 2, oy = top + (ah - side) / 2, N = 256;
      auto t = std::make_unique<ImTextureData>();
      t->Create(ImTextureFormat_RGBA32, N, N);
      double r = 0, g = 0, b = 0;
      for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
          const int sx = ox + x * side / N, sy = oy + y * side / N;
          const unsigned char* s4 = px + ((size_t)sy * w + sx) * 4;
          unsigned char* d4 = t->Pixels + ((size_t)y * N + x) * 4;
          d4[0] = s4[0]; d4[1] = s4[1]; d4[2] = s4[2]; d4[3] = 255;
          r += s4[0]; g += s4[1]; b += s4[2];
        }
      const double n = (double)N * N * 255.0;
      g_cover.tint = ImVec4((float)(r / n), (float)(g / n), (float)(b / n), 1.0f);
      t->UseColors = true;
      // The soft copy: each of its 32 x 32 pixels the average of an 8 x 8 block, colours pushed 40% further from grey.
      if (g_cover.soft) { g_cover.soft->SetStatus(ImTextureStatus_WantDestroy); g_old_covers.push_back(std::move(g_cover.soft)); }
      auto soft = std::make_unique<ImTextureData>();
      soft->Create(ImTextureFormat_RGBA32, 32, 32);
      for (int by = 0; by < 32; ++by)
        for (int bx = 0; bx < 32; ++bx) {
          int sr = 0, sg = 0, sb = 0;
          for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) { const unsigned char* q = t->Pixels + ((size_t)(by * 8 + y) * N + bx * 8 + x) * 4; sr += q[0]; sg += q[1]; sb += q[2]; }
          float r = sr / 64.0f, g = sg / 64.0f, b = sb / 64.0f, grey = (r + g + b) / 3.0f;
          r = std::clamp(grey + (r - grey) * 1.4f, 0.0f, 255.0f); g = std::clamp(grey + (g - grey) * 1.4f, 0.0f, 255.0f); b = std::clamp(grey + (b - grey) * 1.4f, 0.0f, 255.0f);
          unsigned char* d = soft->Pixels + ((size_t)by * 32 + bx) * 4;
          // Round falloff: opaque in the middle, clear at the edges, so turned copies blend with no seams.
          const float dx = (bx + 0.5f) / 32.0f - 0.5f, dy = (by + 0.5f) / 32.0f - 0.5f, dist = std::sqrt(dx * dx + dy * dy) / 0.5f;
          const float alpha = std::clamp(1.0f - dist, 0.0f, 1.0f);
          d[0] = (unsigned char)r; d[1] = (unsigned char)g; d[2] = (unsigned char)b; d[3] = (unsigned char)(255.0f * alpha * alpha * (3 - 2 * alpha));
        }
      soft->UseColors = true;
      g_cover.soft = std::move(soft);
      g_cover.soft_registered = nullptr;
      g_cover.tex = std::move(t);
      host::log("media: cover %dx%d -> 256x256 (id %llu)", w, h, (unsigned long long)id);
      g_cover.registered = nullptr;
    }
    if (px) stbi_image_free(px);
  }
  // Retired covers: dropped once the renderer destroyed them.
  for (size_t i = 0; i < g_old_covers.size();) {
    if (g_old_covers[i]->Status == ImTextureStatus_Destroyed || g_old_covers[i]->Status == ImTextureStatus_OK && g_old_covers[i]->TexID == ImTextureID_Invalid) {
      ImGui::UnregisterUserTexture(g_old_covers[i].get());
      g_old_covers.erase(g_old_covers.begin() + i);
    } else ++i;
  }
  if (g_cover.tex) gx::keep_user_texture(g_cover.tex.get(), g_cover.registered);
  if (g_cover.soft) gx::keep_user_texture(g_cover.soft.get(), g_cover.soft_registered);
  return g_cover.tex.get();
}

ImU32 rgba(const ImVec4& c, float a) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, a)); }

// The cover, alive while it plays: a slow drift and breath (as music players' moving covers), and a
// glow in its own colour behind it. No cover: a note on the service's colour.
void draw_cover(ImDrawList* dl, ImVec2 a, float side, float u, bool playing, const std::string& service) {
  const double t = ImGui::GetTime();
  const float r = side * 0.12f;
  ImTextureData* tex = cover_texture();
  const ImVec4 tint = tex ? g_cover.tint : ImVec4(0.35f, 0.3f, 0.5f, 1.0f);
  // glow
  const bool moving = playing && g_saved.animated;
  const float pulse = moving ? 0.5f + 0.5f * (float)std::sin(t * 2.1) : 0.0f;
  for (int i = 3; i >= 1 && side > 60 * u; --i) {   // no glow on a small cover (it spilled out of the mini card)
    const float g = side * (0.03f + 0.035f * i) * (0.8f + 0.35f * pulse);
    dl->AddRectFilled(ImVec2(a.x - g, a.y - g * 0.6f), ImVec2(a.x + side + g, a.y + side + g * 1.3f), rgba(tint, 0.07f + 0.04f * pulse), r + g);
  }
  if (tex) {
    // drift: the picture slowly pans and zooms inside its square while playing
    // Animated: the art slowly drifts and breathes inside its own edges (never past them). Static: all of it, still.
    const float zoom = 1.0f, cx = 0.5f, cy = 0.5f;   // the cover stands still: all of it, nothing past its edges
    const ImVec2 uv0(cx - zoom / 2, cy - zoom / 2), uv1(cx + zoom / 2, cy + zoom / 2);
    dl->AddImageRounded(tex->GetTexRef(), a, ImVec2(a.x + side, a.y + side), uv0, uv1, IM_COL32_WHITE, r);
  } else {
    const ImU32 c = service == "youtube" ? kYouTube : (service == "spotify" || service == "spotify-app") ? kSpotify : IM_COL32(110, 100, 160, 255);
    dl->AddRectFilledMultiColor(a, ImVec2(a.x + side, a.y + side), c, IM_COL32(30, 28, 48, 255), IM_COL32(20, 18, 34, 255), c);
    // a note
    const ImVec2 m(a.x + side * 0.42f, a.y + side * 0.66f);
    dl->AddCircleFilled(m, side * 0.11f, IM_COL32(255, 255, 255, 220));
    dl->AddRectFilled(ImVec2(m.x + side * 0.08f, a.y + side * 0.24f), ImVec2(m.x + side * 0.11f, m.y), IM_COL32(255, 255, 255, 220));
    dl->AddRectFilled(ImVec2(m.x + side * 0.08f, a.y + side * 0.24f), ImVec2(m.x + side * 0.26f, a.y + side * 0.31f), IM_COL32(255, 255, 255, 220));
  }
  dl->AddRect(a, ImVec2(a.x + side, a.y + side), IM_COL32(255, 255, 255, 28), r, 0, 1.0f);
}

// A square picture turned by `angle` around `c`, `side` wide.
void image_turned(ImDrawList* dl, ImTextureData* tex, ImVec2 c, float side, float angle, ImU32 col) {
  const float h = side * 0.5f, cs = std::cos(angle), sn = std::sin(angle);
  auto at = [&](float x, float y) { return ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs); };
  dl->AddImageQuad(tex->GetTexRef(), at(-h, -h), at(h, -h), at(h, h), at(-h, h), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), col);
}

// Behind the panel (owner 11-25). Art: the album art itself, sharp, the box's width, fading into the panel. Fluid: Apple
// Music's moving background as it is made: four soft, saturated copies of the art at 25, 50, 80 and 125% of the width,
// each turning slowly its own way around its own point, under a dark veil. Static holds them still.
void draw_backdrop(ImDrawList* dl, ImVec2 a, ImVec2 b, float fade_from, ImU32 ground, float rounding) {
  if (g_saved.background == 0) return;
  ImTextureData* tex = cover_texture();
  if (!tex) return;
  const double t = g_saved.animated ? ImGui::GetTime() : 12.0;
  const float wdt = b.x - a.x, hgt = b.y - a.y;
  dl->PushClipRect(a, b, true);
  if (g_saved.background == 2 && g_cover.soft) {
    // a ground in the cover's own colour, then the layers over it
    const ImVec4 tint = g_cover.tint;
    dl->AddRectFilled(a, b, ImGui::ColorConvertFloat4ToU32(ImVec4(tint.x * 0.7f, tint.y * 0.7f, tint.z * 0.7f, 1.0f)));
    static const float sizes[4] = {1.25f, 0.8f, 0.5f, 0.25f};
    static const float speeds[4] = {0.05f, -0.07f, 0.09f, -0.12f};
    static const float orbit[4][2] = {{0.50f, 0.45f}, {0.30f, 0.65f}, {0.72f, 0.30f}, {0.40f, 0.20f}};
    for (int i = 0; i < 4; ++i) {
      const float ang = (float)(t * speeds[i]) + i * 1.3f;
      const ImVec2 c(a.x + wdt * (orbit[i][0] + 0.12f * (float)std::sin(t * 0.05 * (i + 1) + i)),
                     a.y + hgt * (orbit[i][1] + 0.10f * (float)std::cos(t * 0.04 * (i + 1) + i * 2)));
      image_turned(dl, g_cover.soft.get(), c, wdt * sizes[i] * 2.0f, ang, IM_COL32(255, 255, 255, 255));
    }
    dl->AddRectFilled(a, b, (ground & 0x00FFFFFFu) | 0x8C000000u);   // the veil: words stay readable
  } else {
    // the art, sharp: as wide as the box, the middle of it in view
    const float aspect = wdt / std::max(1.0f, hgt), uh = std::min(1.0f, 1.0f / aspect);
    dl->AddImage(tex->GetTexRef(), a, b, ImVec2(0, 0.5f - uh / 2), ImVec2(1, 0.5f + uh / 2), IM_COL32(255, 255, 255, 150));
    dl->AddRectFilled(a, b, (ground & 0x00FFFFFFu) | 0x60000000u);
  }
  const ImU32 clear = ground & 0x00FFFFFFu;
  dl->AddRectFilledMultiColor(ImVec2(a.x, a.y + hgt * fade_from), b, clear, clear, ground, ground);
  dl->PopClipRect();
  (void)rounding;
}

// Three little bars that dance while it plays.
void draw_eq(ImDrawList* dl, ImVec2 a, float h, bool playing, ImU32 c) {
  const double t = ImGui::GetTime();
  const float bw = h * 0.22f, gap = h * 0.16f;
  for (int i = 0; i < 3; ++i) {
    const float f = playing ? 0.3f + 0.7f * (0.5f + 0.5f * (float)std::sin(t * (5.3 + i * 1.7) + i * 1.9)) : 0.25f;
    const float x = a.x + i * (bw + gap);
    dl->AddRectFilled(ImVec2(x, a.y + h * (1 - f)), ImVec2(x + bw, a.y + h), c, bw * 0.4f);
  }
}

enum class Glyph { Prev, Play, Pause, Next, Back10, Fwd10, Shuffle, Repeat, RepeatOne };
void draw_glyph(ImDrawList* dl, ImVec2 c, float s, Glyph g, ImU32 col) {
  switch (g) {
    case Glyph::Play:
      dl->AddTriangleFilled(ImVec2(c.x - s * 0.32f, c.y - s * 0.42f), ImVec2(c.x - s * 0.32f, c.y + s * 0.42f), ImVec2(c.x + s * 0.42f, c.y), col);
      break;
    case Glyph::Pause:
      dl->AddRectFilled(ImVec2(c.x - s * 0.34f, c.y - s * 0.4f), ImVec2(c.x - s * 0.1f, c.y + s * 0.4f), col, s * 0.06f);
      dl->AddRectFilled(ImVec2(c.x + s * 0.1f, c.y - s * 0.4f), ImVec2(c.x + s * 0.34f, c.y + s * 0.4f), col, s * 0.06f);
      break;
    case Glyph::Next: case Glyph::Prev: {
      const float d = g == Glyph::Next ? 1.0f : -1.0f;
      dl->AddTriangleFilled(ImVec2(c.x - d * s * 0.34f, c.y - s * 0.36f), ImVec2(c.x - d * s * 0.34f, c.y + s * 0.36f), ImVec2(c.x + d * s * 0.22f, c.y), col);
      const float bx = c.x + d * s * 0.26f;
      dl->AddRectFilled(ImVec2(std::min(bx, bx + d * s * 0.12f), c.y - s * 0.36f), ImVec2(std::max(bx, bx + d * s * 0.12f), c.y + s * 0.36f), col, s * 0.04f);
      break;
    }
    case Glyph::Shuffle: {
      // two paths that cross, each ending in an arrow to the right
      const float t = s * 0.085f, L = c.x - s * 0.44f, R = c.x + s * 0.30f, hy = s * 0.28f;
      for (int k = 0; k < 2; ++k) {
        const float d = k ? 1.0f : -1.0f;
        dl->PathLineTo(ImVec2(L, c.y + d * hy)); dl->PathLineTo(ImVec2(c.x - s * 0.16f, c.y + d * hy));
        dl->PathLineTo(ImVec2(c.x + s * 0.12f, c.y - d * hy)); dl->PathLineTo(ImVec2(R, c.y - d * hy));
        dl->PathStroke(col, 0, t);
        dl->AddTriangleFilled(ImVec2(R - s * 0.02f, c.y - d * hy - s * 0.15f), ImVec2(R - s * 0.02f, c.y - d * hy + s * 0.15f), ImVec2(R + s * 0.17f, c.y - d * hy), col);
      }
      break;
    }
    case Glyph::Repeat: case Glyph::RepeatOne: {
      // a loop with an arrow on its top going right and on its foot going left
      const float t = s * 0.085f, w = s * 0.40f, h = s * 0.26f;
      dl->AddRect(ImVec2(c.x - w, c.y - h), ImVec2(c.x + w, c.y + h), col, h * 0.9f, 0, t);
      dl->AddTriangleFilled(ImVec2(c.x + s * 0.02f, c.y - h - s * 0.14f), ImVec2(c.x + s * 0.02f, c.y - h + s * 0.14f), ImVec2(c.x + s * 0.2f, c.y - h), col);
      dl->AddTriangleFilled(ImVec2(c.x - s * 0.02f, c.y + h - s * 0.14f), ImVec2(c.x - s * 0.02f, c.y + h + s * 0.14f), ImVec2(c.x - s * 0.2f, c.y + h), col);
      if (g == Glyph::RepeatOne) {
        ImFont* f = ImGui::GetFont();
        const float fs = s * 0.42f;
        const ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0, "1");
        dl->AddText(f, fs, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), col, "1");
      }
      break;
    }
    case Glyph::Back10: case Glyph::Fwd10: {
      const float d = g == Glyph::Fwd10 ? 1.0f : -1.0f;
      dl->PathArcTo(c, s * 0.36f, d > 0 ? -2.6f : -0.55f, d > 0 ? 0.9f : 2.05f, 16);
      dl->PathStroke(col, 0, s * 0.09f);
      const char* t = "10";
      ImFont* f = ImGui::GetFont();
      const float fs = s * 0.42f;
      const ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0, t);
      dl->AddText(f, fs, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), col, t);
      break;
    }
  }
}

// A round button with a drawn icon; navigable with the controller and the keyboard like any other.
bool icon_button(const char* id, Glyph g, float size, bool primary, float u, ImU32 tint = 0) {
  const ImVec2 a = ImGui::GetCursorScreenPos();
  ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));   // its own round ring instead of the square
  const bool pressed = ImGui::InvisibleButton(id, ImVec2(size, size), ImGuiButtonFlags_EnableNav);
  ImGui::PopStyleColor();
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused(), held = ImGui::IsItemActive();
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 c(a.x + size / 2, a.y + size / 2);
  if (hot) dl->AddCircleFilled(c, size / 2, IM_COL32(255, 255, 255, held ? 46 : 30), 32);
  draw_glyph(dl, c, size * (primary ? 0.52f : 0.46f), g, tint ? tint : IM_COL32(255, 255, 255, 255));
  if (ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible)
    dl->AddCircle(c, size / 2 + 3 * u, kGoldU, 40, 2.0f * u);
  return pressed;
}

// A thin bar with a knob: seek (click or drag) or volume. Returns true while it changes; *value is 0..1.
bool thin_bar(const char* id, float width, float* value, float u, ImU32 fill, bool knob_always = false) {
  const ImVec2 a = ImGui::GetCursorScreenPos();
  const float h = 14 * u;
  ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
  ImGui::InvisibleButton(id, ImVec2(width, h), ImGuiButtonFlags_EnableNav);
  ImGui::PopStyleColor();
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive() || ImGui::IsItemFocused();
  bool changed = false;
  if (ImGui::IsItemActive()) { *value = std::clamp((ImGui::GetMousePos().x - a.x) / width, 0.0f, 1.0f); changed = true; }
  if (ImGui::IsItemFocused()) {   // the controller and the arrow keys: left and right step it
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) { *value = std::max(0.0f, *value - 0.05f); changed = true; }
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) { *value = std::min(1.0f, *value + 0.05f); changed = true; }
  }
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float y = a.y + h / 2, th = (knob_always ? 3.5f : hot ? 5.0f : 3.5f) * u;
  dl->AddRectFilled(ImVec2(a.x, y - th / 2), ImVec2(a.x + width, y + th / 2), IM_COL32(70, 70, 76, 255), th);
  dl->AddRectFilled(ImVec2(a.x, y - th / 2), ImVec2(a.x + width * *value, y + th / 2), fill, th);
  if (hot || knob_always) dl->AddCircleFilled(ImVec2(a.x + width * *value, y), (hot ? 6.5f : 5.5f) * u, IM_COL32_WHITE, 20);
  return changed;
}

// The player, a compact card (owner 11-25 picture, the launcher's card matches): a small cover with the
// title, artist and album beside it; the seek bar the whole width, its knob always on; the times under its ends;
// shuffle, previous, play / pause, next, repeat across. White on black. compact: the Settings one.
void draw_player(const md::Now& n, float inner, float u, bool compact, const std::string& extra) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 a = ImGui::GetCursorScreenPos();
  const float side = (compact ? 36 : 58) * u, gapx = (compact ? 9 : 12) * u;
  draw_cover(dl, a, side, u, n.playing, n.service);
  const float tx = a.x + side + gapx, tw = inner - side - gapx - (compact ? 16 : 4) * u;   // compact: room for its x
  const std::string title = n.title.empty() ? (n.service.empty() ? std::string("Nothing playing") : std::string(service_name(n))) : n.title;
  float y = a.y + (compact ? 0 : 3) * u;
  ImGui::PushFont(g_heading, font_size((compact ? 12.5f : 17.0f) * u));
  dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, y), IM_COL32(255, 255, 255, 255), fit(title, tw).c_str());
  y += ImGui::GetFontSize() + 1 * u;
  ImGui::PopFont();
  ImGui::PushFont(nullptr, font_size((compact ? 10.5f : 13.0f) * u));
  const std::string artist = !n.error.empty() ? std::string("Can't play this one here") : n.artist;
  std::string third = n.album;
  if (third.empty()) {
    third = n.source == md::Source::Window ? std::string(service_name(n)) : n.app;
    if (!extra.empty()) third = third.empty() ? extra : third + "  \xC2\xB7  " + extra;
  }
  if (!artist.empty()) { dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, y), IM_COL32(220, 220, 226, 255), fit(artist, tw).c_str()); y += ImGui::GetFontSize() + 1 * u; }
  if (!third.empty()) dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, y), IM_COL32(220, 220, 226, 255), fit(third, tw).c_str());
  ImGui::PopFont();
  // the seek bar and its times
  float yy = a.y + side + (compact ? 8 : 14) * u;
  static float dragging = -1;
  const float frac = n.duration_ms ? std::clamp(n.position_ms / (float)n.duration_ms, 0.0f, 1.0f) : 0.0f;
  float shown = dragging >= 0 ? dragging : frac;
  const float inset = 5 * u;
  ImGui::SetCursorScreenPos(ImVec2(a.x + inset, yy));
  if (thin_bar(compact ? "##seek_m" : "##seek", inner - 2 * inset, &shown, u, IM_COL32_WHITE, true) && n.duration_ms) dragging = shown;
  if (dragging >= 0 && !ImGui::IsItemActive()) { if (n.duration_ms) md::seek_to((uint32_t)(dragging * n.duration_ms)); dragging = -1; }
  auto mmss = [](uint32_t ms) { const uint32_t t = ms / 1000; char b[24];
    if (t >= 3600) std::snprintf(b, sizeof b, "%u:%02u:%02u", t / 3600, t / 60 % 60, t % 60); else std::snprintf(b, sizeof b, "%02u:%02u", t / 60, t % 60); return std::string(b); };
  ImGui::PushFont(g_heading, font_size((compact ? 9.5f : 11.5f) * u));
  const std::string at = mmss((uint32_t)(shown * n.duration_ms)), end = n.duration_ms ? mmss(n.duration_ms) : std::string();
  dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x, yy + 15 * u), IM_COL32(235, 235, 240, 255), at.c_str());
  if (!end.empty()) dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + inner - ImGui::CalcTextSize(end.c_str()).x, yy + 15 * u), IM_COL32(235, 235, 240, 255), end.c_str());
  const float times_h = ImGui::GetFontSize();
  ImGui::PopFont();
  // shuffle, previous, play / pause, next, repeat
  const float row = yy + 15 * u + times_h + (compact ? 2 : 4) * u;
  const float big = (compact ? 26 : 36) * u, sm = (compact ? 22 : 30) * u, step = std::min(inner / 5.0f, (compact ? 36.0f : 50.0f) * u);
  const float mid = a.x + inner / 2;
  auto place = [&](int i, float sz) { ImGui::SetCursorScreenPos(ImVec2(mid + (i - 2) * step - sz / 2, row + (big - sz) / 2)); };
  const ImU32 off = n.can_shuffle ? IM_COL32(235, 235, 240, 255) : IM_COL32(110, 110, 116, 255);
  place(0, sm); if (icon_button(compact ? "##shufm" : "##shuf", Glyph::Shuffle, sm, false, u, n.shuffle ? kGoldU : off)) md::toggle_shuffle();
  place(1, sm); if (icon_button(compact ? "##prevm" : "##prev", Glyph::Prev, sm, false, u)) md::previous();
  if (g_focus_first && g_page == 0 && !compact) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_first = false; }
  place(2, big); if (icon_button(compact ? "##playm" : "##play", n.playing ? Glyph::Pause : Glyph::Play, big, true, u)) md::play_pause();
  place(3, sm); if (icon_button(compact ? "##nextm" : "##next", Glyph::Next, sm, false, u)) md::next();
  const ImU32 roff = n.can_repeat ? IM_COL32(235, 235, 240, 255) : IM_COL32(110, 110, 116, 255);
  place(4, sm); if (icon_button(compact ? "##repm" : "##rep", n.repeat == 1 ? Glyph::RepeatOne : Glyph::Repeat, sm, false, u, n.repeat ? kGoldU : roff)) md::cycle_repeat();
  // The volume, on every card (owner 12-01: "need volume control here"): the media volume, as the mixer's.
  {
    static bool vol_dirty = false;
    const float vy = row + big + (compact ? 6 : 12) * u, lw = 30 * u;
    ImGui::PushFont(g_heading, font_size((compact ? 9.5f : 11.0f) * u));
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x, vy - 2 * u), IM_COL32(190, 186, 208, 255), "VOL");
    ImGui::PopFont();
    float vol = g_saved.volume / 100.0f;
    ImGui::SetCursorScreenPos(ImVec2(a.x + lw, vy));
    if (thin_bar(compact ? "##vol_m" : "##vol", inner - lw - inset, &vol, u, kGoldU, true)) {
      const int v = std::clamp((int)std::lround(vol * 100.0f), 0, 100);
      if (v != g_saved.volume) { g_saved.volume = v; md::set_media_volume(v); vol_dirty = true; }
    }
    if (vol_dirty && !ImGui::IsItemActive()) { vol_dirty = false; save(); }
    ImGui::SetCursorScreenPos(ImVec2(a.x, vy + 12 * u + (compact ? 2 : 6) * u));
  }
  ImGui::Dummy(ImVec2(inner, 0));
}

// ---- the on-screen player while it plays (owner 11-24: an optional overlay, and a "picture in picture" for
// music: the animated cover). Drawn on the game, never takes input.
// editable: the panel is open, so the card takes the mouse and is dragged to its place (overlay_px, overlay_py).
void draw_overlay(float x0, float y0, float x1, float y1, bool editable = false) {
  if (g_saved.overlay == 0) return;
  const md::Now n = md::now();
  if (n.title.empty() || n.view != md::View::Audio && n.source == md::Source::Window && n.service == "youtube") return;   // a video shows itself
  static double last_playing = -100;
  if (n.playing) last_playing = ImGui::GetTime();
  float fade = n.playing ? 1.0f : std::max(0.0f, 1.0f - (float)(ImGui::GetTime() - last_playing - 4.0) / 1.5f);   // gone 4 s after a pause
  if (editable) fade = 1.0f;   // while it is being placed it stays
  if (fade <= 0.0f) return;
  const float u = std::max(1.0f, y1 - y0) / 480.0f * (g_saved.overlay_scale / 100.0f), m = 10 * std::max(1.0f, y1 - y0) / 480.0f;
  fade *= g_saved.overlay_alpha / 100.0f;
  ImDrawList* dl = nullptr;
  const bool big = g_saved.overlay == 2;
  const float w = big ? 128 * u : 210 * u, h = big ? 128 * u : 54 * u;
  const bool right = g_saved.overlay_corner == 1 || g_saved.overlay_corner == 3, bottom = g_saved.overlay_corner >= 2;
  ImVec2 a(right ? x1 - m - w : x0 + m, bottom ? y1 - m - h : y0 + m);
  if (g_saved.overlay_px >= 0 && g_saved.overlay_py >= 0)   // placed by dragging: a share of the room it can move in
    a = ImVec2(x0 + (x1 - x0 - w) * g_saved.overlay_px / 1000.0f, y0 + (y1 - y0 - h) * g_saved.overlay_py / 1000.0f);
  // Its own see-through window that takes no input (pictures in ImGui's foreground layer crashed the D3D11 overlay).
  ImGui::SetNextWindowPos(a, ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove |
                                 (editable ? 0 : ImGuiWindowFlags_NoInputs);
  const bool shown = ImGui::Begin("##media_onscreen", nullptr, flags);
  ImGui::PopStyleVar(2);
  if (!shown) { ImGui::End(); return; }
  dl = ImGui::GetWindowDrawList();
  if (editable) {   // drag it anywhere; its place is kept as a share of the room, so a window resize keeps it in view
    static bool moved = false;
    ImGui::SetCursorScreenPos(a);
    ImGui::InvisibleButton("##card_drag", ImVec2(w, h));
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
      const ImVec2 d = ImGui::GetIO().MouseDelta;
      const float fx = std::clamp((a.x + d.x - x0) / std::max(1.0f, x1 - x0 - w), 0.0f, 1.0f), fy = std::clamp((a.y + d.y - y0) / std::max(1.0f, y1 - y0 - h), 0.0f, 1.0f);
      g_saved.overlay_px = (int)std::lround(fx * 1000); g_saved.overlay_py = (int)std::lround(fy * 1000);
      moved = true;
    }
    if (moved && !ImGui::IsItemActive()) { moved = false; save(); }
    dl->AddRect(ImVec2(a.x - 2, a.y - 2), ImVec2(a.x + w + 2, a.y + h + 2), kGoldU, 12 * u, 0, 2.0f);
  }
  const ImU32 bg = IM_COL32(10, 10, 18, (int)(205 * fade));
  if (!big) dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), bg, 12 * u);
  const float pad = 7 * u;
  if (big) {
    // The art is the card, edge to edge; the words sit on a fade at its foot.
    ImTextureData* tex = cover_texture();
    const float r = 12 * u;
    if (tex) {
      const double t = ImGui::GetTime();
      (void)t;
      const float zoom = 1.0f, cx = 0.5f, cy = 0.5f;   // the whole art, still
      dl->AddImageRounded(tex->GetTexRef(), a, ImVec2(a.x + w, a.y + h), ImVec2(cx - zoom / 2, cy - zoom / 2), ImVec2(cx + zoom / 2, cy + zoom / 2),
                          IM_COL32(255, 255, 255, (int)(255 * fade)), r);
    } else {
      draw_cover(dl, a, w, u, n.playing, n.service);
    }
    dl->AddRectFilledMultiColor(ImVec2(a.x, a.y + h * 0.55f), ImVec2(a.x + w, a.y + h), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0),
                                IM_COL32(0, 0, 0, (int)(210 * fade)), IM_COL32(0, 0, 0, (int)(210 * fade)));
    ImGui::PushFont(g_heading, font_size(13.5f * u));
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + 10 * u, a.y + h - 40 * u), IM_COL32(255, 250, 252, (int)(255 * fade)), fit(n.title, w - 20 * u).c_str());
    ImGui::PopFont();
    ImGui::PushFont(nullptr, font_size(11 * u));
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + 10 * u, a.y + h - 22 * u), IM_COL32(225, 220, 235, (int)(255 * fade)), fit(n.artist.empty() ? n.app : n.artist, w - 20 * u).c_str());
    ImGui::PopFont();
  } else {
    const float side = h - 2 * pad;
    draw_cover(dl, ImVec2(a.x + pad, a.y + pad), side, u, n.playing, n.service);
    const float tx = a.x + pad + side + 10 * u, tw = w - (tx - a.x) - 28 * u;
    // title and artist as one block, centred on the cover's middle
    const float t_px = font_size(12.5f * u), s_px = font_size(10.5f * u), gap = 3 * u;
    ImGui::PushFont(nullptr, t_px); const float th = ImGui::GetFontSize(); ImGui::PopFont();
    ImGui::PushFont(nullptr, s_px); const float sh = ImGui::GetFontSize(); ImGui::PopFont();
    const float block = th + gap + sh, ty = a.y + (h - block) / 2 - 2 * u;
    ImGui::PushFont(nullptr, t_px);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, ty), IM_COL32(255, 250, 252, (int)(255 * fade)), fit(n.title, tw).c_str());
    ImGui::PopFont();
    ImGui::PushFont(nullptr, s_px);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, ty + th + gap), IM_COL32(190, 186, 208, (int)(255 * fade)), fit(n.artist.empty() ? n.app : n.artist, tw).c_str());
    ImGui::PopFont();
    draw_eq(dl, ImVec2(a.x + w - 20 * u, a.y + (h - 11 * u) / 2), 11 * u, n.playing, kGoldU);
    if (n.duration_ms) {   // a hairline of progress under the words
      const float f = std::clamp(n.position_ms / (float)n.duration_ms, 0.0f, 1.0f), x2 = a.x + w - 12 * u, yb = a.y + h - pad - 1.5f * u;
      dl->AddRectFilled(ImVec2(tx, yb), ImVec2(x2, yb + 2 * u), IM_COL32(255, 255, 255, (int)(40 * fade)), 2);
      dl->AddRectFilled(ImVec2(tx, yb), ImVec2(tx + (x2 - tx) * f, yb + 2 * u), rgba(kGold, fade), 2);
    }
  }
  if (big && n.duration_ms) {   // a hairline of progress along the foot of the big card
    const float f = std::clamp(n.position_ms / (float)n.duration_ms, 0.0f, 1.0f);
    dl->AddRectFilled(ImVec2(a.x + 10 * u, a.y + h - 4 * u), ImVec2(a.x + w - 10 * u, a.y + h - 2.5f * u), IM_COL32(255, 255, 255, (int)(40 * fade)), 2);
    dl->AddRectFilled(ImVec2(a.x + 10 * u, a.y + h - 4 * u), ImVec2(a.x + 10 * u + (w - 20 * u) * f, a.y + h - 2.5f * u), rgba(kGold, fade), 2);
  }  ImGui::End();
}

// ---- the on-screen keyboard ----
void draw_keyboard(float u, float inner) {
  text(g_query_site == "spotify" ? "SEARCH SPOTIFY" : "SEARCH YOUTUBE", 15 * u, kGold);
  ImGui::PushFont(nullptr, font_size(16 * u));
  char buf[128];
  std::snprintf(buf, sizeof buf, "%s", g_query.c_str());
  ImGui::SetNextItemWidth(-1);
  if (ImGui::InputText("##q", buf, sizeof buf, ImGuiInputTextFlags_EnterReturnsTrue)) {
    g_query = buf;
    md::search(g_query_site, g_query);
    g_keyboard = false;
    g_page = 2;
    g_focus_results = true;
  } else {
    g_query = buf;
  }
  ImGui::PopFont();
  static const char* rows[] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL'", "ZXCVBNM-.?"};
  ImGui::PushFont(nullptr, font_size(14 * u));
  const float gap = 3 * u, key = std::floor((inner - 9 * gap) / 10.0f);   // ten keys fill the card's width
  bool first = true;
  for (const char* row : rows) {
    for (const char* p = row; *p; ++p) {
      if (p != row) ImGui::SameLine(0, gap);
      char lbl[8]; std::snprintf(lbl, sizeof lbl, "%c##k", *p);
      if (first && g_focus_first) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_first = false; }
      first = false;
      if (ImGui::Button(lbl, ImVec2(key, key)) && g_query.size() < 100) g_query.push_back((char)std::tolower((unsigned char)*p));
    }
  }
  const float half = std::floor((inner - gap) / 2.0f);
  if (ImGui::Button("Space", ImVec2(half, key))) g_query.push_back(' ');
  ImGui::SameLine(0, gap);
  if (ImGui::Button("Delete", ImVec2(half, key)) && !g_query.empty()) g_query.pop_back();
  if (ImGui::Button(g_query_site == "spotify" ? "YouTube instead" : "Spotify instead", ImVec2(half, key)))
    g_query_site = g_query_site == "spotify" ? "youtube" : "spotify";
  ImGui::SameLine(0, gap);
  if (ImGui::Button("Search", ImVec2(half, key)) && !g_query.empty()) {
    md::search(g_query_site, g_query);
    g_keyboard = false;
    g_page = 2;
    g_focus_results = true;
  }
  ImGui::PopFont();
  // Start on the controller searches too; X deletes, Y adds a space.
  if (ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false) && !g_query.empty()) { md::search(g_query_site, g_query); g_keyboard = false; g_page = 2; g_focus_results = true; }
  if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false) && !g_query.empty()) g_query.pop_back();
  if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) g_query.push_back(' ');
}

// LIBRARY: songs from a folder on this PC (MP3, FLAC, WAV), streamed peer to peer to the people on the link
// (stream_control.h). A asks to play one; the first offer from someone else asks "Listen?".
void draw_library(const stream_ctl::View& v, float u, float inner) {
  ImGui::PushFont(nullptr, font_size(12 * u));
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
  bool focus_done = false;
  auto focus_here = [&] {
    if (g_focus_first && !focus_done) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_first = false; focus_done = true; }
  };
  // Someone offers their music.
  if (v.offer) {
    ImGui::TextColored(kText, "%s", fit((v.offer_from.empty() ? std::string("Someone") : v.offer_from) + " wants to play music: Listen?", inner).c_str());
    if (!v.offer_title.empty()) ImGui::TextColored(kSoft, "%s", fit(v.offer_title, inner).c_str());
    focus_here();
    if (ImGui::Button("Listen")) stream_ctl::listen(true);
    ImGui::SameLine();
    if (ImGui::Button("No")) stream_ctl::listen(false);
    ImGui::Dummy(ImVec2(0, 2 * u));
  }
  // Listening to someone.
  if (v.listening) {
    if (v.listen_linked) ImGui::TextColored(kGold, "%s", fit("Listening to " + (v.listen_title.empty() ? std::string("music") : v.listen_title), inner).c_str());
    else ImGui::TextColored(kSoft, "%s", fit("Connecting to " + (v.listen_from.empty() ? std::string("the other player") : v.listen_from) + "...", inner).c_str());
    focus_here();
    if (ImGui::Button("Stop listening")) stream_ctl::stop_listening();
    ImGui::Dummy(ImVec2(0, 2 * u));
  }
  // Streaming my own.
  if (!v.title.empty() || v.listeners || v.joining) {
    std::string who = "Streaming to " + std::to_string(v.listeners);
    if (v.joining) who += " (" + std::to_string(v.joining) + " connecting)";
    ImGui::TextColored(kGold, "%s", fit(who, inner).c_str());
    if (!v.title.empty()) ImGui::TextColored(kText, "%s", fit((v.paused ? "Paused: " : "Now: ") + v.title, inner).c_str());
    focus_here();
    if (!v.title.empty()) {
      if (ImGui::Button(v.paused ? "Resume" : "Pause")) stream_ctl::pause_resume();
      ImGui::SameLine();
    }
    if (ImGui::Button("Stop")) stream_ctl::stop();
    ImGui::Dummy(ImVec2(0, 2 * u));
  } else if (!v.link_up) {
    ImGui::TextColored(kSoft, "Songs play here. To play them for friends, get into a game with them first (Direct, Friends or an Arena room).");
  } else {
    ImGui::TextColored(kSoft, "Pick a song: everyone in the game is asked to listen.");
  }
  if (!v.note.empty()) ImGui::TextColored(kGold, "%s", v.note.c_str());

  // The folder.
  const std::string folder = stream_ctl::folder();
  const std::string shown = folder.empty() ? stream_ctl::default_folder() : folder;
  ImGui::TextColored(kSoft, "%s", fit("Folder: " + (shown.empty() ? std::string("none") : shown), inner).c_str());
  focus_here();
  if (ImGui::Button("Choose folder")) stream_ctl::browse();
  ImGui::SameLine();
  if (ImGui::Button("Refresh")) stream_ctl::rescan();
  {
    static char path[520] = {};
    static bool editing = false;
    if (!editing) std::snprintf(path, sizeof path, "%s", shown.c_str());
    ImGui::SetNextItemWidth(inner);
    if (ImGui::InputText("##library_folder", path, sizeof path, ImGuiInputTextFlags_EnterReturnsTrue)) stream_ctl::set_folder(path);
    editing = ImGui::IsItemActive();
  }
  // Quality: the file's own frames, as they are (MP3 at its own bitrate, FLAC as is; WAV goes as plain PCM).
  // TODO(owner 11-29): 256 / 192 / 128 kbps choices for slow connections (the only re-encode), and packing WAV
  // losslessly as FLAC before it goes out. Raw PCM peer to peer works today, so WAV ships raw for now.
  ImGui::TextColored(kSoft, "Quality: Original");

  // The songs.
  static std::vector<std::string> names;
  static uint64_t version = 0;
  stream_ctl::songs(&names, &version);
  if (v.scanning && names.empty()) ImGui::TextColored(kSoft, "Looking for songs...");
  else if (names.empty()) ImGui::TextColored(kSoft, "No MP3, FLAC or WAV files in this folder.");
  else {
    const float row_h = ImGui::GetTextLineHeight() + 4 * u;
    const float list_h = std::min((float)names.size(), 8.0f) * (row_h + ImGui::GetStyle().ItemSpacing.y) + 4 * u;
    if (ImGui::BeginChild("##library", ImVec2(inner, list_h), ImGuiChildFlags_NavFlattened)) {
      ImGuiListClipper clip;
      clip.Begin((int)names.size(), row_h + ImGui::GetStyle().ItemSpacing.y);
      while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
          ImGui::PushID(i);
          const bool now_item = i == v.current;
          if (now_item) ImGui::PushStyleColor(ImGuiCol_Text, kGold);
          if (ImGui::Selectable(fit((now_item ? "> " : "") + names[i], inner - 16 * u).c_str(), now_item, 0, ImVec2(inner - 12 * u, row_h)))
            stream_ctl::play(i);
          if (now_item) ImGui::PopStyleColor();
          ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::TextColored(kSoft, "%s", (std::to_string(names.size()) + " songs   A: Play").c_str());
  }
  ImGui::PopTextWrapPos();
  ImGui::PopFont();
}

void draw_panel(float x0, float y0, float x1, float y1) {
  static const float kScale[3] = {0.56f, 0.66f, 0.78f};
  const float gh = std::max(1.0f, y1 - y0), gw = std::max(1.0f, x1 - x0), u = gh / 480.0f * kScale[std::clamp(g_saved.panel_size, 0, 2)];
  const md::Now n = md::now();
  const md::Together tg = md::together();
  const float card_w = std::min(gw * 0.46f, 300.0f * u);
  ImGui::SetNextWindowPos(ImVec2(x1 - 12 * u, (y0 + y1) * 0.5f), ImGuiCond_Always, ImVec2(1.0f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(card_w, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowFocus();
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16.0f * u);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * u, 14.0f * u));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * u, 4.0f * u));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * u);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * u, 5.0f * u));
  ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 10.0f * u);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(14 / 255.0f, 14 / 255.0f, 16 / 255.0f, 0.97f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.0f));
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(31 / 255.0f, 20 / 255.0f, 42 / 255.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(kGold.x, kGold.y, kGold.z, 0.70f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(kGold.x, kGold.y, kGold.z, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.16f, 0.16f, 0.24f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_SliderGrab, kGold);
  ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(std::min(1.0f, kGold.x + 0.15f), std::min(1.0f, kGold.y + 0.15f), std::min(1.0f, kGold.z + 0.15f), 1.0f));
  ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
  bool close = false;
  if (ImGui::Begin("##media_panel", nullptr, flags)) {
    const ImVec2 at = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // the cover's own colour, faintly, across the top of the panel
    draw_backdrop(dl, ImVec2(at.x + 1, at.y + 1), ImVec2(at.x + size.x - 1, at.y + std::min(size.y, size.x * 0.9f)), 0.45f, IM_COL32(8, 10, 20, 242), 16.0f * u);
    const float inner = card_w - 32 * u;
    if (g_keyboard) {
      draw_keyboard(u, inner);
    } else {
      const md::Queue q = md::queue();
      // Pages: L and R on the controller, or a click. Together only while in a room.
      const int pages = 5;   // Together always shows: before a connection it says how (owner 11-25: "I don't see a way")
      const stream_ctl::View lib = stream_ctl::view();
      if (g_page >= pages) g_page = 0;
      { static int logged = -1; if (g_page != logged) { if (logged >= 0) host::log("media: panel page %d", g_page); logged = g_page; } }
      // While a controller binding is being picked, the buttons belong to it (MicrowavedFurby 12-10: R + D-pad Down
      // turned the page and B closed the panel instead of being recorded).
      const bool picking = g_bind >= 0;
      if (!picking && (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadL2, false))) { g_page = (g_page + pages - 1) % pages; g_focus_first = true; }
      if (!picking && (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadR2, false))) { g_page = (g_page + 1) % pages; g_focus_first = true; }
      {
        ImGui::PushFont(nullptr, font_size(12 * u));
        static const char* names[] = {"NOW", "UP NEXT", "FIND", "TOGETHER", "LIBRARY"};
        const float row_x = ImGui::GetCursorScreenPos().x;
        for (int i = 0; i < pages; ++i) {
          std::string label = names[i];
          if (i == 1 && !q.items.empty()) label += " (" + std::to_string(q.items.size()) + ")";
          if (i == 3 && tg.role == 1) label += " !";
          if (i == 4 && lib.offer) label += " !";
          // A tab that would run past the panel's edge starts the next row.
          if (i) {
            const float w = ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().FramePadding.x * 2;
            ImGui::SameLine(0, 4 * u);
            if (ImGui::GetCursorScreenPos().x + w > row_x + inner) ImGui::NewLine();
          }
          if (radio((label + "##page" + std::to_string(i)).c_str(), g_page == i)) { g_page = i; g_focus_first = true; }
        }
        ImGui::PopFont();
      }
      ImGui::Dummy(ImVec2(0, 2 * u));
      // The player (every page: it is what the panel is about).
      draw_player(n, inner, u, false, n.source == md::Source::Window ? q.name : std::string());
      if (n.spotify_silent) {
        ImGui::PushFont(nullptr, font_size(11.5f * u));
        ImGui::PushStyleColor(ImGuiCol_Text, kSoft);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
        ImGui::TextUnformatted("Spotify isn't telling Windows what it plays. In Spotify: Settings > Display > turn on "
                               "\"Show desktop overlay when using media keys\". Or Connect Spotify in FIND.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
      }

      if (g_page == 0) {
        // The picture (the media window: YouTube and Spotify podcasts).
        ImGui::PushFont(nullptr, font_size(12 * u));
        // On screen while playing: the animated cover, small or big (music's picture in picture).
        // Every row's buttons start in one column, each label centred on its buttons (owner 11-29: "align the
        // buttons better"): the column is the widest label's width past the labels' edge.
        const float label_x = ImGui::GetCursorPosX(), gap_x = ImGui::GetStyle().ItemSpacing.x;
        float row_label_w = 0;
        for (const char* l : {"On screen", "Panel size", "Card size", "Opacity", "Place", "Lyrics style", "Background", "Motion", "Lyrics", "Video", "Quality", "Captions", "Play / pause", "Volume down"}) row_label_w = (std::max)(row_label_w, ImGui::CalcTextSize(l).x);
        const float button_x = label_x + row_label_w + 10 * u;
        auto row_label = [&](const char* l) {
          ImGui::AlignTextToFramePadding();
          ImGui::TextColored(kSoft, "%s", l);
          ImGui::SameLine(button_x - gap_x);   // the buttons' own SameLine() then starts them at button_x
          ImGui::Dummy(ImVec2(0, 0));
        };
        static const char* overlays[] = {"Off", "Mini", "Big art"};
        row_label("On screen");
        for (int i = 0; i < 3; ++i) {
          ImGui::SameLine();
          if (radio((std::string(overlays[i]) + "##ov").c_str(), g_saved.overlay == i)) { g_saved.overlay = i; save(); }
        }
        if (g_saved.overlay) {   // the card's own look (owner 12-01): its size, its opacity, its place (or drag it)
          static bool look_dirty = false;
          row_label("Card size");
          ImGui::SameLine();
          ImGui::SetNextItemWidth(200 * u);
          if (ImGui::SliderInt("##card_size", &g_saved.overlay_scale, 50, 300, "%d%%")) look_dirty = true;
          if (look_dirty && !ImGui::IsItemActive()) { look_dirty = false; save(); }
          row_label("Opacity");
          ImGui::SameLine();
          ImGui::SetNextItemWidth(200 * u);
          if (ImGui::SliderInt("##card_alpha", &g_saved.overlay_alpha, 20, 100, "%d%%")) look_dirty = true;
          if (look_dirty && !ImGui::IsItemActive()) { look_dirty = false; save(); }
          row_label("Place");
          static const char* corners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
          for (int i = 0; i < 4; ++i) {
            ImGui::SameLine();
            const bool at = g_saved.overlay_px < 0 && g_saved.overlay_corner == i;
            if (radio((std::string(corners[i]) + "##place").c_str(), at)) { g_saved.overlay_corner = i; g_saved.overlay_px = g_saved.overlay_py = -1; save(); }
          }
          ImGui::TextColored(kSoft, g_saved.overlay_px >= 0 ? "Placed by hand. Drag the card (gold outline) to move it, or pick a corner."
                                                            : "Or drag the card (gold outline) anywhere while this panel is open.");
        }
        row_label("Panel size");
        static const char* sizes[] = {"Small", "Medium", "Large"};
        for (int i = 0; i < 3; ++i) {
          ImGui::SameLine();
          if (radio((std::string(sizes[i]) + "##size").c_str(), g_saved.panel_size == i)) { g_saved.panel_size = i; save(); }
        }
        row_label("Background");
        static const char* backs[] = {"Off", "Art", "Fluid"};
        for (int i = 0; i < 3; ++i) {
          ImGui::SameLine();
          if (radio((std::string(backs[i]) + "##bg").c_str(), g_saved.background == i)) { g_saved.background = i; save(); }
        }
        row_label("Motion");
        ImGui::SameLine();
        if (radio("Static##art", !g_saved.animated)) { g_saved.animated = false; save(); }
        ImGui::SameLine();
        if (radio("Animated##art", g_saved.animated)) { g_saved.animated = true; save(); }
        row_label("Lyrics");
        ImGui::SameLine();
        if (radio("Off##ly", !g_saved.lyrics)) { g_saved.lyrics = false; host::media::lyrics::set_enabled(false); save(); }
        ImGui::SameLine();
        if (radio("On##ly", g_saved.lyrics)) { g_saved.lyrics = true; host::media::lyrics::set_enabled(true); save(); }
        if (g_saved.lyrics) {
          row_label("Lyrics style");
          static const char* styles[] = {"Lines", "Karaoke", "Bounce", "Big"};
          for (int i = 0; i < 4; ++i) {
            ImGui::SameLine();
            if (radio((std::string(styles[i]) + "##lys").c_str(), g_saved.lyrics_style == i)) { g_saved.lyrics_style = i; save(); }
          }
          ImGui::TextColored(kSoft, "Synced from LRCLIB; the word-by-word styles time each word within its line.");
        }
        // Videos (YouTube, Spotify video podcasts) in their own small window, or as sound only.
        if (n.source == md::Source::Window && (n.service == "youtube" || n.kind == "episode")) {
          static const char* views[] = {"Sound only", "Small video", "Big video"};
          row_label("Video");
          for (int i = 0; i < 3; ++i) {
            ImGui::SameLine();
            if (radio(views[i], (int)n.view == i)) { md::set_view((md::View)i); g_saved.view = i; save(); }
          }
          // Quality: the window's size decides up to the cap (YouTube picks by the player's size).
          static const char* qualities[] = {"Auto", "360p", "480p", "720p", "1080p"};
          static const int lines[5] = {720, 360, 480, 720, 0};
          static const float blurs[5] = {0, 2.2f, 1.5f, 0.75f, 0};   // Auto and 1080p crisp, 720p a little soft, lower blurrier
          row_label("Quality");
          for (int i = 0; i < 5; ++i) {
            ImGui::SameLine();
            if (radio_blur((std::string(qualities[i]) + "##q").c_str(), g_saved.quality == i, blurs[i] * u)) { g_saved.quality = i; md::set_quality(lines[i]); save(); }
          }
          if (ImGui::IsItemHovered() || g_saved.quality == 0)
            ImGui::TextColored(kSoft, "%s", g_saved.quality == 0 ? "Auto: up to 720p, as the window needs." : "");
          // Captions: YouTube's, drawn by the game at the foot of the screen.
          row_label("Captions");
          ImGui::SameLine();
          if (radio("Off##cc", !md::captions())) { g_saved.captions = false; md::set_captions(false); save(); }
          ImGui::SameLine();
          if (radio("On##cc", md::captions())) { g_saved.captions = true; md::set_captions(true); save(); }
          if (md::captions()) {
            static const char* sizes[] = {"Small", "Medium", "Large"};
            for (int i = 0; i < 3; ++i) {
              ImGui::SameLine();
              if (radio((std::string(sizes[i]) + "##ccs").c_str(), g_saved.caption_size == i)) { g_saved.caption_size = i; save(); }
            }
            ImGui::SameLine();
            if (radio("Bottom##ccp", g_saved.caption_top == 0)) { g_saved.caption_top = 0; save(); }
            ImGui::SameLine();
            if (radio("Top##ccp", g_saved.caption_top == 1)) { g_saved.caption_top = 1; save(); }
          }
        }
        // The controller in a match: each action's button or combo, picked by holding it (owner 11-29).
        bind_poll();
        ImGui::Dummy(ImVec2(0, 2 * u));
        ImGui::TextColored(kGold, "CONTROLLER IN A MATCH");
        if (!host::pad_api()) ImGui::TextColored(kSoft, "Needs Melee Unlocked 1.0.47 or later.");
        else {
          static const char* names[MU_PAD_ACTIONS] = {"Previous", "Next", "Play / pause", "Volume up", "Volume down"};
          for (int k = 0; k < MU_PAD_ACTIONS; ++k) {
            row_label(names[k]);
            ImGui::SameLine();
            const std::string label = (g_bind == k ? std::string(g_bind_phase ? "Hold your buttons, then let go" : "Let go of every button") : pad_name(g_saved.pad[k])) + "##pad" + std::to_string(k);
            if (radio(label.c_str(), g_bind == k) && (g_bind < 0 || !ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false))) { g_bind = k; g_bind_phase = 0; g_bind_until = ImGui::GetTime() + 6.0; }
            const bool is_default = k <= MU_PAD_NEXT ? g_saved.pad[k] == (k ? 0x0002u : 0x0001u) : g_saved.pad[k] == 0;
            if (!is_default && g_bind != k) {
              ImGui::SameLine();
              if (ImGui::Button((std::string(k <= MU_PAD_NEXT ? "Default" : "None") + "##padclr" + std::to_string(k)).c_str())) {
                g_saved.pad[k] = k <= MU_PAD_NEXT ? (k ? 0x0002u : 0x0001u) : 0u; push_pad(); save();
              }
            }
          }
          ImGui::TextColored(kSoft, "Start or Z held turns these off unless they are part of the combo.");
        }
        if (n.source == md::Source::Other && !n.title.empty()) {
          // Playing in a browser: the game cannot show that window's picture. It finds the video and plays it here.
          if (ImGui::Button("Watch in game (picture in picture)")) md::watch_here();
          ImGui::SameLine();
          ImGui::TextColored(kSoft, "from %s", n.app.c_str());
        } else if (n.source != md::Source::Window && n.view != md::View::Audio) {
          ImGui::TextColored(kSoft, "The picture shows what plays here: search or paste a link in FIND.");
        }
        ImGui::PopFont();
        // The mixer.
        ImGui::Dummy(ImVec2(0, 2 * u));
        text("MIXER", 12 * u, kGold);
        ImGui::PushFont(nullptr, font_size(12 * u));
        const float label_w = button_x;   // the sliders start in the rows' button column too
        auto slider = [&](const char* label, const char* id, int* v) {
          ImGui::TextColored(kSoft, "%s", label);
          ImGui::SameLine(label_w);
          float f = *v / 100.0f;
          const bool changed = thin_bar(id, inner - label_w - 40 * u, &f, u, kGoldU);
          ImGui::SameLine(0, 8 * u);
          ImGui::TextColored(kText, "%d%%", (int)std::lround(f * 100));
          if (changed) *v = (int)std::lround(f * 100);
          return changed;
        };
        int game = host::audio_volume();
        if (slider("Game", "##game", &game)) { host::audio_set_volume(game); g_settings_changed = true; }
        int music = slippi::jukebox::user_volume();
        if (slider("Game music", "##music", &music)) { slippi::jukebox::set_user_volume(music); g_settings_changed = true; }
        int media = md::media_volume();
        if (slider(n.service == "youtube" ? "YouTube" : n.service.rfind("spotify", 0) == 0 ? "Spotify" : "Spotify / YT", "##media", &media)) {
          md::set_media_volume(media);
          g_saved.volume = media; save();
        }
        ImGui::TextColored(kSoft, "Game music while media plays");
        static const char* ducks[] = {"Unchanged", "Muted", "Lowered"};
        for (int i : {1, 2, 0}) {
          if (i != 1) ImGui::SameLine();
          if (radio(ducks[i], g_saved.duck == i)) { g_saved.duck = i; md::set_duck_mode(i); save(); }
        }
        ImGui::PopFont();
      } else if (g_page == 1) {
        // Up next: the queue. A plays one, X (or the x) takes it out.
        ImGui::PushFont(nullptr, font_size(12 * u));
        if (q.loading) ImGui::TextColored(kSoft, "Reading the playlist...");
        if (q.items.empty() && !q.loading) {
          ImGui::TextColored(kSoft, "Nothing queued. FIND: search, or paste a song, video,");
          ImGui::TextColored(kSoft, "YouTube playlist, Spotify playlist or album link.");
        } else if (!q.items.empty()) {
          if (!q.name.empty()) ImGui::TextColored(kGold, "%s", fit(q.name + "  (" + std::to_string(q.items.size()) + ")", inner).c_str());
          const float row_h = ImGui::GetTextLineHeight() * 2.0f;
          const float list_h = std::min((float)q.items.size(), 7.0f) * (row_h + ImGui::GetStyle().ItemSpacing.y) + 4 * u;
          if (ImGui::BeginChild("##queue", ImVec2(inner, list_h), ImGuiChildFlags_NavFlattened)) {
            static int scrolled_to = -2;
            ImGuiListClipper clip;
            clip.Begin((int)q.items.size(), row_h + ImGui::GetStyle().ItemSpacing.y);
            if (scrolled_to != q.current && q.current >= 0) clip.IncludeItemByIndex(q.current);
            if (g_focus_first && q.current >= 0) clip.IncludeItemByIndex(q.current);
            while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
              const md::Result& r = q.items[i];
              ImGui::PushID(i);
              const bool now_item = i == q.current;
              // A prefix this title shares with the song before or after it (an OST: "Super Smash Bros. Melee Complete
              // Original SoundTrack - Opening") is left out, so what tells the songs apart shows.
              size_t common = 0;
              for (int nb : {i - 1, i + 1}) {
                if (nb < 0 || nb >= (int)q.items.size()) continue;
                const std::string& o = q.items[nb].title;
                size_t k = 0;
                while (k < r.title.size() && k < o.size() && r.title[k] == o[k]) ++k;
                while (k > 0 && r.title[k - 1] != ' ' && r.title[k - 1] != '-' && r.title[k - 1] != ':') --k;   // whole words
                common = std::max(common, k);
              }
              if (common < 12 || common >= r.title.size()) common = 0;
              std::string shown = r.title.empty() ? r.id : r.title.substr(common);
              while (!shown.empty() && (shown[0] == ' ' || shown[0] == '-' || shown[0] == ':')) shown.erase(0, 1);
              const std::string head = (now_item ? "> " : std::to_string(i + 1) + ". ") + shown;
              const std::string line = fit(head, inner - 40 * u) + "\n" + fit(r.sub + (r.length.empty() ? "" : "  " + r.length), inner - 40 * u);
              if (now_item) ImGui::PushStyleColor(ImGuiCol_Text, kGold);
              if (g_focus_first && (now_item || (q.current < 0 && i == 0))) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_first = false; }
              if (ImGui::Selectable(line.c_str(), now_item, 0, ImVec2(inner - 34 * u, row_h))) md::queue_play(i);
              const bool focused = ImGui::IsItemFocused();
              if (now_item) ImGui::PopStyleColor();
              if (now_item && scrolled_to != q.current) { ImGui::SetScrollHereY(0.3f); scrolled_to = q.current; }
              ImGui::SameLine();
              if (ImGui::SmallButton("x") || (focused && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))) md::queue_remove(i);
              ImGui::PopID();
            }
          }
          ImGui::EndChild();
          if (ImGui::Button("Clear queue")) md::queue_clear();
          ImGui::SameLine();
          ImGui::TextColored(kSoft, "A: Play   X: Remove");
        }
        ImGui::PopFont();
      } else if (g_page == 2) {
        // Find: search, links, browse, where it comes from.
        ImGui::PushFont(nullptr, font_size(12 * u));
        if (g_focus_first) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_first = false; }
        if (ImGui::Button("Search YouTube")) { g_keyboard = true; g_focus_first = true; g_query_site = "youtube"; }
        ImGui::SameLine();
        if (ImGui::Button("Search Spotify")) { g_keyboard = true; g_focus_first = true; g_query_site = "spotify"; }
        // A copied link: a video, song, episode, or a whole YouTube / Spotify playlist or album.
        if (ImGui::Button("Paste link: play")) {
          const char* clip = ImGui::GetClipboardText();
          if (!clip || !md::load_link(clip)) g_link_note = "The clipboard has no YouTube or Spotify link.";
          else { g_link_note.clear(); g_page = 1; g_focus_first = true; }
        }
        ImGui::SameLine();
        if (ImGui::Button("Paste link: add to queue")) {
          const char* clip = ImGui::GetClipboardText();
          g_link_note = clip && md::add_link(clip) ? "Added to the queue." : "The clipboard has no YouTube or Spotify link.";
        }
        if (!g_link_note.empty()) ImGui::TextColored(kSoft, "%s", g_link_note.c_str());
        if (n.spotify_connected) { if (ImGui::Button("Spotify: sign out")) md::spotify_sign_out(); }
        else if (ImGui::Button("Connect Spotify")) md::spotify_sign_in();
        ImGui::TextColored(kSoft, "Play from");
        {
          const md::Source chosen = md::chosen_source();
          static const char* names[] = {"Auto", "YouTube / Spotify", "Spotify app", "Other"};
          for (int i = 0; i < 4; ++i) {
            if (i) ImGui::SameLine();   // the buttons on their own row, under the words
            if (radio(names[i], (int)chosen == i)) { md::set_source((md::Source)i); g_saved.source = i; save(); }
          }
        }
        if (ImGui::Button("Open Spotify app")) md::open_spotify_app();
        if (n.window_failed) ImGui::TextColored(kSoft, "%s", "The media window can't start on this PC (Microsoft Edge WebView2 missing).");
        // The last search: A plays now, Y (or +) adds it to the queue.
        const std::vector<md::Result> res = md::results();
        if (md::searching()) ImGui::TextColored(kSoft, "Searching...");
        if (!res.empty()) {
          const float row_h = ImGui::GetTextLineHeight() * 2.0f;
          const float list_h = std::min((float)res.size(), 4.0f) * (row_h + ImGui::GetStyle().ItemSpacing.y) + 4 * u;
          if (ImGui::BeginChild("##results", ImVec2(inner, list_h), ImGuiChildFlags_NavFlattened)) {
            for (size_t i = 0; i < res.size(); ++i) {
              const md::Result& r = res[i];
              ImGui::PushID((int)i);
              const std::string line = fit(r.title, inner - 50 * u) + "\n" + fit(r.sub + (r.length.empty() ? "" : "  " + r.length), inner - 50 * u);
              if (g_focus_results && i == 0) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_results = false; }
              const bool list = r.kind == "playlist" || r.kind == "album";
              const std::string link = list ? "https://open.spotify.com/" + r.kind + "/" + r.id : std::string();
              if (ImGui::Selectable(line.c_str(), false, 0, ImVec2(inner - 44 * u, row_h))) {
                if (list) { md::load_link(link); g_page = 1; g_focus_first = true; }
                else md::play_now(r);
              }
              const bool focused = ImGui::IsItemFocused();
              ImGui::SameLine();
              if (ImGui::SmallButton("+") || (focused && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false))) {
                if (list) md::add_link(link); else md::queue_add(r);
                g_link_note = "Added: " + r.title;
              }
              ImGui::PopID();
            }
          }
          ImGui::EndChild();
          ImGui::TextColored(kSoft, "A: Play now   Y or +: Add to queue");
        }
        ImGui::PopFont();
      } else if (g_page == 3 && !tg.linked) {
        ImGui::PushFont(nullptr, font_size(12.5f * u));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
        ImGui::TextColored(kText, "Listen and watch together with friends.");
        ImGui::Dummy(ImVec2(0, 2 * u));
        ImGui::TextColored(kSoft, "1. Get into a game with them: Online > Direct (their code), Friends, or the same Arena room.");
        ImGui::TextColored(kSoft, "2. From the character select on, this page shows Share with the room.");
        ImGui::TextColored(kSoft, "3. They press Join. They hear and see what you play, in step, song after song. No playlist needed.");
        ImGui::Dummy(ImVec2(0, 2 * u));
        ImGui::TextColored(kSoft, "YouTube needs no account for anyone. Spotify songs play in full for people signed in to Spotify "
                                  "(others hear 30 s previews; podcasts play in full).");
        if (n.source == md::Source::SpotifyApp && !n.spotify_api)
          ImGui::TextColored(kGold, "What plays in your Spotify app can be shared once you Connect Spotify (FIND): the game needs the song's id.");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
      } else if (g_page == 3 && tg.linked) {
        ImGui::PushFont(nullptr, font_size(12 * u));
        if (g_focus_first) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); g_focus_first = false; }
        switch (tg.role) {
          case 1:   // offered
            ImGui::TextColored(kText, "%s", fit((tg.leader_name.empty() ? std::string("Someone") : tg.leader_name) + " is playing " + tg.title, inner).c_str());
            if (ImGui::Button("Join")) md::together_accept();
            ImGui::SameLine();
            if (ImGui::Button("Not now")) md::together_decline();
            break;
          case 2:   // following
            ImGui::TextColored(kSoft, "%s", fit("With " + (tg.leader_name.empty() ? std::string("the room") : tg.leader_name) + ": " + tg.title, inner).c_str());
            if (ImGui::Button("Leave")) md::together_stop();
            break;
          case 3:   // leading
            ImGui::TextColored(kSoft, "%s", fit("The room follows you: " + tg.title, inner).c_str());
            ImGui::TextColored(kSoft, "Your queue plays for everyone who joined.");
            if (ImGui::Button("Stop sharing")) md::together_stop();
            break;
          case 4: case 5:   // declined, on my own
            if (!tg.title.empty()) {
              ImGui::TextColored(kSoft, "%s", fit("The room plays " + tg.title, inner).c_str());
              if (ImGui::Button("Catch up")) md::together_catch_up();
              ImGui::SameLine();
            }
            if (!n.id.empty() && ImGui::Button("Share mine")) md::together_share();
            break;
          default:
            if (!n.id.empty()) { if (ImGui::Button("Share with the room")) md::together_share(); }
            else if (n.source == md::Source::SpotifyApp) ImGui::TextColored(kSoft, "Connect Spotify (FIND) to share what your Spotify app plays.");
            else ImGui::TextColored(kSoft, "Play something to share it with the room.");
            break;
        }
        if (tg.jam_ready && tg.role != 3) { ImGui::SameLine(); if (ImGui::Button("Share Jam")) md::together_share(); }
        ImGui::PopFont();
      } else if (g_page == 4) {
        draw_library(lib, u, inner);
      }
      ImGui::Dummy(ImVec2(0, 2 * u));
      text("L / R: Page   B: Close   F3: SHFFL", 10 * u, kSoft);
    }
    if (g_bind < 0 && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
      if (g_keyboard) { g_keyboard = false; g_focus_first = true; }
      else close = true;
    }
  }
  ImGui::End();
  ImGui::PopStyleColor(9);
  ImGui::PopStyleVar(7);
  if (close) g_open.store(false);
}

// Closed: the now-playing card for 4 s after the song changes, and a room's invite while it stands.
void draw_closed(float x0, float y0, float x1, float y1) {
  const md::Now n = md::now();
  const md::Together tg = md::together();
  const float u = std::max(1.0f, y1 - y0) / 480.0f;
  const std::string key = n.service + "|" + n.title;
  if (!n.title.empty() && key != g_toast_key) {
    if (!g_toast_key.empty() || n.playing) g_toast_until = now_s() + 4.0;
    g_toast_key = key;
  }
  std::string line1, line2;
  ImU32 mark = kGoldU;
  const stream_ctl::View lib = stream_ctl::view();
  if (lib.offer) {
    line1 = (lib.offer_from.empty() ? std::string("Someone") : lib.offer_from) + " wants to play music: Listen?";
    line2 = lib.offer_title + "   F3: Answer";
  } else if (tg.linked && tg.role == 1) {
    line1 = (tg.leader_name.empty() ? std::string("Someone") : tg.leader_name) + " is playing";
    line2 = tg.title + "   F3: Join";
  } else if (g_saved.toast && g_saved.overlay == 0 && now_s() < g_toast_until && !n.title.empty()) {   // the card says it already (owner 12-01: it showed twice)
    line1 = n.title;
    line2 = n.artist.empty() ? service_name(n) : n.artist;
    mark = n.service == "youtube" ? kYouTube : kSpotify;
  } else {
    return;
  }
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  ImGui::PushFont(nullptr, font_size(13 * u));
  const float w = std::min((x1 - x0) * 0.42f, std::max(ImGui::CalcTextSize(line1.c_str()).x, ImGui::CalcTextSize(line2.c_str()).x) + 34 * u);
  const ImVec2 a(x0 + 12 * u, y1 - 12 * u - 40 * u), b(a.x + w, y1 - 12 * u);
  dl->AddRectFilled(a, b, IM_COL32(12, 12, 20, 225), 8 * u);
  dl->AddRectFilled(ImVec2(a.x, a.y + 6 * u), ImVec2(a.x + 3 * u, b.y - 6 * u), mark, 2.0f);
  dl->AddText(nullptr, font_size(13 * u), ImVec2(a.x + 12 * u, a.y + 5 * u), IM_COL32(255, 248, 252, 255), fit(line1, w - 20 * u).c_str());
  dl->AddText(nullptr, font_size(11 * u), ImVec2(a.x + 12 * u, a.y + 22 * u), IM_COL32(190, 186, 210, 255), fit(line2, w - 20 * u).c_str());
  ImGui::PopFont();
  // A click on the card opens the panel.
  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseHoveringRect(a, b, false)) { g_open.store(true); g_focus_first = true; }
}

}  // namespace

void draw_mini(float x0, float y0, float x1, float y1) {
  if (!g_loaded) load_saved();
  if (!g_saved.settings_mini) return;
  const md::Now n = md::now();
  const float u = std::max(1.0f, y1 - y0) / 480.0f, w = 196 * u;
  ImGui::SetNextWindowPos(ImVec2(x0 + 10 * u, y1 - 10 * u), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
  ImGui::SetNextWindowSize(ImVec2(w, 0.0f), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 11.0f * u);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9.0f * u, 9.0f * u));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 20.0f * u);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(8 / 255.0f, 10 / 255.0f, 20 / 255.0f, 0.95f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.08f));
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 1.0f, 1.0f, 0.08f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(kGold.x, kGold.y, kGold.z, 0.75f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, kGold);
  if (ImGui::Begin("##media_mini", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing)) {
    const float inner = w - 18 * u;
    const ImVec2 at = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    draw_player(n, inner, u, true, std::string());
    // the wheel over the card: its volume, 5 a notch (as the launcher's card)
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f) {
      const int v = std::clamp(md::media_volume() + (ImGui::GetIO().MouseWheel > 0 ? 5 : -5), 0, 100);
      md::set_media_volume(v); g_saved.volume = v; save();
    }
    if (n.spotify_silent) {
      ImGui::PushFont(nullptr, font_size(10 * u));
      ImGui::PushStyleColor(ImGuiCol_Text, kSoft);
      ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
      ImGui::TextUnformatted("Spotify isn't sharing: Spotify > Settings > Display > \"Show desktop overlay when using media keys\".");
      ImGui::PopTextWrapPos(); ImGui::PopStyleColor(); ImGui::PopFont();
    }
    // x: hide it (brought back in Settings > Audio > SHFFL)
    {
      const float s2 = 14 * u;
      const ImVec2 xa(at.x + size.x - s2 - 6 * u, at.y + 6 * u);
      const ImVec2 back = ImGui::GetCursorScreenPos();
      ImGui::SetCursorScreenPos(xa);
      ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
      if (ImGui::InvisibleButton("##mini_hide", ImVec2(s2, s2), ImGuiButtonFlags_EnableNav)) { g_saved.settings_mini = false; save(); }
      ImGui::PopStyleColor();
      const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
      if (hot) ImGui::SetTooltip("Hide (Settings > Audio brings it back)");
      const ImVec2 c(xa.x + s2 / 2, xa.y + s2 / 2);
      const float k = s2 * 0.22f;
      const ImU32 col = hot ? IM_COL32(255, 255, 255, 255) : IM_COL32(167, 162, 178, 200);
      dl->AddLine(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), col, 1.6f * u);
      dl->AddLine(ImVec2(c.x - k, c.y + k), ImVec2(c.x + k, c.y - k), col, 1.6f * u);
      ImGui::SetCursorScreenPos(back);
    }
    // the cover and the words: open the whole panel
    {
      const ImVec2 back = ImGui::GetCursorScreenPos();
      ImGui::SetCursorScreenPos(start);
      ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
      if (ImGui::InvisibleButton("##mini_open", ImVec2(inner - 20 * u, 36 * u), ImGuiButtonFlags_EnableNav)) open_at(0);
      ImGui::PopStyleColor();
      if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) {
        dl->AddRect(ImVec2(start.x - 3 * u, start.y - 3 * u), ImVec2(start.x + inner - 17 * u, start.y + 39 * u), kGoldU, 6 * u, 0, 1.5f * u);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open SHFFL");
      }
      ImGui::SetCursorScreenPos(back);
      ImGui::Dummy(ImVec2(0, 0));
    }
  }
  ImGui::End();
  ImGui::PopStyleColor(5);
  ImGui::PopStyleVar(5);
}

bool settings_mini() { if (!g_loaded) load_saved(); return g_saved.settings_mini; }
void set_settings_mini(bool on) { if (!g_loaded) load_saved(); g_saved.settings_mini = on; save(); }

void set_style(unsigned accent, ImFont* heading) {
  kGoldU = accent;
  kGold = ImGui::ColorConvertU32ToFloat4(accent);
  g_heading = heading;
}

bool open() { return g_open.load(); }
void toggle() {
  const bool now_open = !g_open.load();
  g_open.store(now_open);
  if (now_open) {
    g_focus_first = true;
    g_keyboard = false;
    if (stream_ctl::view().offer) g_page = 4;   // a music offer stands: open on it
    else if (md::together().role == 1) g_page = 3;   // a room's invite stands: open on it
  }
}
void open_at(int page) {
  if (!g_loaded) load_saved();
  g_open.store(true);
  g_page = std::clamp(page, 0, 4);
  g_focus_first = true;
  g_keyboard = false;
}
int duck_mode() { if (!g_loaded) load_saved(); return g_saved.duck; }
void set_duck_mode(int mode) { if (!g_loaded) load_saved(); g_saved.duck = std::clamp(mode, 0, 2); md::set_duck_mode(g_saved.duck); save(); }
bool captions() { if (!g_loaded) load_saved(); return md::captions(); }
bool lyrics() { if (!g_loaded) load_saved(); return g_saved.lyrics; }
void set_lyrics(bool on) { if (!g_loaded) load_saved(); g_saved.lyrics = on; host::media::lyrics::set_enabled(on); save(); }
void set_captions(bool on) { if (!g_loaded) load_saved(); g_saved.captions = on; md::set_captions(on); save(); }
bool toast() { if (!g_loaded) load_saved(); return g_saved.toast; }
void set_toast(bool on) { if (!g_loaded) load_saved(); g_saved.toast = on; save(); }
void back() {
  if (g_keyboard) { g_keyboard = false; g_focus_first = true; return; }
  g_open.store(false);
}
bool take_settings_changed() { const bool c = g_settings_changed; g_settings_changed = false; return c; }

// Captions, as subtitles: centred near the foot of the game, each line white on its own dark, rounded band (the
// look people read most easily), at most 70% of the screen wide, a soft shadow under the words. Sizes from TV
// subtitle practice: about 4.2% of the picture's height for Medium. They fade in and out quickly.
// Lyrics word by word (owner 12-01): the line's words timed across it by their length (LRCLIB times lines, not
// words), each lit, jumped or revealed as it is sung. Returns false when there is nothing to draw this way.
bool draw_lyrics_words(float x0, float y0, float x1, float y1) {
  if (!host::media::lyrics::enabled() || g_saved.lyrics_style == 0 || (md::captions() && !md::caption_text().empty())) return false;
  const md::Now n = md::now();
  if (!n.playing && !n.position_ms) return false;
  const auto l = host::media::lyrics::at(n.title, n.artist, n.kind.empty() ? std::string("track") : n.kind, n.duration_ms, n.position_ms);
  if (l.now.empty() || l.end_ms <= l.start_ms) return false;
  std::vector<std::string> words;
  for (size_t q = 0; q < l.now.size();) {
    size_t sp = l.now.find(' ', q); if (sp == std::string::npos) sp = l.now.size();
    if (sp > q) words.push_back(l.now.substr(q, sp - q));
    q = sp + 1;
  }
  if (words.empty()) return false;
  // Each word's start: the line's first 90% shared by length (a word's letters, plus 2 for the breath between words).
  const float span = (l.end_ms - l.start_ms) * 0.9f;
  float total = 0; for (const auto& w : words) total += (float)w.size() + 2.0f;
  std::vector<float> at(words.size() + 1);
  at[0] = (float)l.start_ms;
  for (size_t i = 0; i < words.size(); ++i) at[i + 1] = at[i] + span * ((float)words[i].size() + 2.0f) / total;
  const float now = (float)l.at_ms;
  const float gh = std::max(1.0f, y1 - y0), gw = std::max(1.0f, x1 - x0);
  static const float kSize[3] = {0.034f, 0.042f, 0.052f};
  const bool big = g_saved.lyrics_style == 3;
  const float px = std::max(12.0f, std::round(gh * kSize[std::clamp(g_saved.caption_size, 0, 2)] * (big ? 1.7f : 1.15f)));
  ImGui::PushFont(nullptr, px);
  ImFont* f = ImGui::GetFont();
  const float space = f->CalcTextSizeA(px, FLT_MAX, 0, " ").x, maxw = gw * 0.80f;
  // lay the words out in rows no wider than maxw
  struct Word { float x, w; int row; };
  std::vector<Word> lay(words.size());
  std::vector<float> row_w(1, 0.0f);
  for (size_t i = 0; i < words.size(); ++i) {
    const float w = f->CalcTextSizeA(px, FLT_MAX, 0, words[i].c_str()).x;
    if (row_w.back() > 0 && row_w.back() + space + w > maxw) row_w.push_back(0.0f);
    lay[i] = {row_w.back() + (row_w.back() > 0 ? space : 0.0f), w, (int)row_w.size() - 1};
    row_w.back() = lay[i].x + w;
  }
  const float lh = px * 1.25f, block = lh * row_w.size();
  const float top = big ? y0 + (gh - block) / 2 : g_saved.caption_top ? y0 + gh * 0.06f : y1 - gh * 0.08f - block;
  ImGui::SetNextWindowPos(ImVec2(x0, y0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(gw, gh), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  if (ImGui::Begin("##media_lyrics_words", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove)) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!big) {   // a soft band behind the rows, as the lines' own
      float widest = 0; for (float w : row_w) widest = std::max(widest, w);
      dl->AddRectFilled(ImVec2(x0 + (gw - widest) / 2 - px * 0.5f, top - px * 0.15f), ImVec2(x0 + (gw + widest) / 2 + px * 0.5f, top + block + px * 0.1f),
                        IM_COL32(8, 8, 10, 170), px * 0.2f);
    }
    for (size_t i = 0; i < words.size(); ++i) {
      const float rx = x0 + (gw - row_w[lay[i].row]) / 2 + lay[i].x, ry = top + lay[i].row * lh;
      const float k = std::clamp((now - at[i]) / std::max(1.0f, at[i + 1] - at[i]), 0.0f, 1.0f);   // 0 not yet, 1 sung
      const bool sung = now >= at[i];
      ImU32 col = sung ? kGoldU : IM_COL32(255, 255, 255, 235);
      float dy = 0, scale = 1.0f;
      if (g_saved.lyrics_style == 2 && sung && k < 1.0f) {   // bounce: up and back down over the word, a little bigger
        const float b = std::sin(k * 3.14159f);
        dy = -b * px * 0.35f; scale = 1.0f + 0.18f * b;
      }
      if (g_saved.lyrics_style == 3) {   // big: a word appears as it is sung, rising into place
        if (!sung) continue;
        const float in = std::clamp((now - at[i]) / 180.0f, 0.0f, 1.0f);
        dy = (1.0f - in) * px * 0.4f;
        col = IM_COL32(255, 255, 255, (int)(255 * in));
        if (k < 1.0f) col = IM_COL32(255, 220, 120, (int)(255 * in));
      }
      const float sz = px * scale, wx = rx - (lay[i].w * (scale - 1.0f)) / 2;
      dl->AddText(f, sz, ImVec2(std::round(wx + px * 0.05f), std::round(ry + dy + px * 0.06f)), IM_COL32(0, 0, 0, 200), words[i].c_str());
      if (g_saved.lyrics_style == 1 && sung && k < 1.0f) {   // karaoke: the word fills from the left as it is sung
        dl->AddText(f, sz, ImVec2(std::round(wx), std::round(ry + dy)), IM_COL32(255, 255, 255, 235), words[i].c_str());
        dl->PushClipRect(ImVec2(wx, ry - px), ImVec2(wx + lay[i].w * k, ry + px * 2), true);
        dl->AddText(f, sz, ImVec2(std::round(wx), std::round(ry + dy)), kGoldU, words[i].c_str());
        dl->PopClipRect();
      } else {
        dl->AddText(f, sz, ImVec2(std::round(wx), std::round(ry + dy)), col, words[i].c_str());
      }
    }
    if (!big && !l.next.empty()) {   // the next line, small and dim under the block
      const float npx = std::round(px * 0.7f);
      const ImVec2 ts = f->CalcTextSizeA(npx, FLT_MAX, 0, l.next.c_str());
      dl->AddText(f, npx, ImVec2(std::round(x0 + (gw - ts.x) / 2), std::round(top + block + px * 0.15f)), IM_COL32(200, 200, 210, 170), l.next.c_str());
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopFont();
  return true;
}

void draw_captions(float x0, float y0, float x1, float y1) {
  if (!md::captions() && !host::media::lyrics::enabled()) return;
  if (draw_lyrics_words(x0, y0, x1, y1)) return;
  static std::string shown, shown_next;
  static double changed = 0, alpha = 0;
  std::string now = md::captions() ? md::caption_text() : std::string(), next;
  if (now.empty() && host::media::lyrics::enabled()) {
    const md::Now n = md::now();
    const auto l = host::media::lyrics::at(n.title, n.artist, n.kind.empty() ? std::string("track") : n.kind, n.duration_ms, n.position_ms);
    if (n.playing || n.position_ms) { now = l.now; next = l.next; }
  }
  if (!now.empty()) shown_next = next;
  const double t = ImGui::GetTime();
  if (!now.empty() && now != shown) { shown = now; changed = t; }
  const bool on = !now.empty();
  alpha = std::clamp(alpha + (on ? 1 : -1) * ImGui::GetIO().DeltaTime / 0.15, 0.0, 1.0);
  if (alpha <= 0.0 || shown.empty()) return;
  const float gh = std::max(1.0f, y1 - y0), gw = std::max(1.0f, x1 - x0);
  static const float kSize[3] = {0.034f, 0.042f, 0.052f};
  const float px = std::max(12.0f, std::round(gh * kSize[std::clamp(g_saved.caption_size, 0, 2)]));
  const float maxw = gw * 0.70f, padx = px * 0.40f, pady = px * 0.06f;
  ImGui::PushFont(nullptr, px);
  ImFont* f = ImGui::GetFont();
  // wrap each line to the width, words kept whole
  std::vector<std::string> lines;
  size_t p = 0;
  while (p <= shown.size()) {
    const size_t e = std::min(shown.find('\n', p), shown.size());
    std::string line = shown.substr(p, e - p), cur;
    size_t q = 0;
    while (q < line.size()) {
      size_t sp = line.find(' ', q); if (sp == std::string::npos) sp = line.size();
      const std::string word = line.substr(q, sp - q);
      const std::string tryl = cur.empty() ? word : cur + " " + word;
      if (!cur.empty() && f->CalcTextSizeA(px, FLT_MAX, 0, tryl.c_str()).x > maxw - 2 * padx) { lines.push_back(cur); cur = word; }
      else cur = tryl;
      q = sp + 1;
    }
    if (!cur.empty()) lines.push_back(cur);
    p = e + 1;
  }
  if (lines.size() > 3) lines.erase(lines.begin(), lines.end() - 3);   // the newest three
  const float lh = f->CalcTextSizeA(px, FLT_MAX, 0, "Ag").y + 2 * pady, gap = 0.0f;
  // the lyrics' next line sits under the block: at the foot, the whole block rises by its height
  const bool with_next = !shown_next.empty() && md::caption_text().empty();
  const float next_h = with_next ? f->CalcTextSizeA(std::round(px * 0.78f), FLT_MAX, 0, "Ag").y + 2 * pady + px * 0.12f : 0.0f;
  float y = g_saved.caption_top ? y0 + gh * 0.06f : y1 - gh * 0.07f - lines.size() * lh - (lines.size() - 1) * gap - next_h;
  ImGui::SetNextWindowPos(ImVec2(x0, y0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(gw, gh), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  if (ImGui::Begin("##media_captions", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove)) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const int a8 = (int)(255 * alpha);
    for (const std::string& l : lines) {
      const ImVec2 ts = f->CalcTextSizeA(px, FLT_MAX, 0, l.c_str());
      const float lx = x0 + (gw - ts.x) / 2;
      dl->AddRectFilled(ImVec2(lx - padx, y), ImVec2(lx + ts.x + padx, y + lh), IM_COL32(8, 8, 10, (int)(205 * alpha)), px * 0.14f);
      const float ty = y + (lh - ts.y) / 2;
      dl->AddText(f, px, ImVec2(std::round(lx + px * 0.05f), std::round(ty + px * 0.06f)), IM_COL32(0, 0, 0, a8), l.c_str());
      dl->AddText(f, px, ImVec2(std::round(lx), std::round(ty)), IM_COL32(255, 255, 255, a8), l.c_str());
      y += lh + gap;
    }
    // lyrics: the next line, smaller and dimmer, under the one sung now
    if (with_next) {
      const float px2 = std::round(px * 0.78f);
      std::string nl = shown_next;
      while (nl.size() > 4 && f->CalcTextSizeA(px2, FLT_MAX, 0, nl.c_str()).x > maxw) nl.resize(nl.size() - 4), nl += "...";
      const ImVec2 ts = f->CalcTextSizeA(px2, FLT_MAX, 0, nl.c_str());
      const float lx = x0 + (gw - ts.x) / 2, lh2 = ts.y + 2 * pady;
      y += px * 0.12f;
      dl->AddRectFilled(ImVec2(lx - padx * 0.8f, y), ImVec2(lx + ts.x + padx * 0.8f, y + lh2), IM_COL32(8, 8, 10, (int)(150 * alpha)), px2 * 0.14f);
      dl->AddText(f, px2, ImVec2(std::round(lx), std::round(y + pady)), IM_COL32(205, 205, 212, (int)(200 * alpha)), nl.c_str());
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopFont();
  (void)changed;
}

void draw(float x0, float y0, float x1, float y1) {
  if (!g_loaded) {
    load_saved();
    md::set_source((md::Source)g_saved.source);   // starts the media thread: auto mute works without opening the panel
    if (g_saved.view) md::set_view((md::View)g_saved.view);
  }
  place_windows();
  if (stream_ctl::take_folder_changed()) save();   // the Library's folder is kept with the rest
  // Pictures in hidden test runs (MELEE_TEST_MEDIA_PANEL=<frame>[,keyboard]): the panel opens at that retrace.
  {
    static int test_frame = -2;
    static bool test_keyboard = false;
    static int test_page = 0;
    if (test_frame == -2) {
      test_frame = -1;
      if (const char* v = host::test_env::getenv("MELEE_TEST_MEDIA_PANEL")) {
        test_frame = std::atoi(v);
        test_keyboard = std::strstr(v, "keyboard") != nullptr;
        if (const char* pg = std::strstr(v, "page=")) test_page = std::atoi(pg + 5);
      }
    }
    if (test_frame >= 0 && host::retrace_count() >= (uint32_t)test_frame) {
      test_frame = -1;
      g_open.store(true);
      g_focus_first = true;
      g_keyboard = test_keyboard;
      g_page = test_page;
      if (test_keyboard) g_query = "melee fox";
      host::log("media test: panel opened%s", test_keyboard ? " on the keyboard" : "");
    }
  }
  draw_captions(x0, y0, x1, y1);
  if (g_open.load()) { draw_panel(x0, y0, x1, y1); if (g_saved.overlay) draw_overlay(x0, y0, x1, y1, true); }
  else { draw_overlay(x0, y0, x1, y1); draw_closed(x0, y0, x1, y1); }
}

}  // namespace media_panel
