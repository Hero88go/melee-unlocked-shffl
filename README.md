# SHFFL

A mod for Melee Unlocked: music, podcasts and videos while you play, from Spotify and YouTube, without leaving the
game.

- **The panel** (F3, or Start + D-pad Right + Z on a controller): what plays now with its cover, play / pause,
  previous / next, seek, shuffle and repeat; Up next (your queue); Find (search with the controller's keyboard, or
  paste a song, video, episode, playlist or album link); Together.
- **The mixer**: the game, the game's music and the media each have their own level, and the game's music can step
  aside (muted or lowered) while your media plays. Sound effects stay.
- **Picture in picture**: videos in a small window over the game (moved and sized with the mouse) or over the whole
  game, or sound only.
- **On screen**: the song's card when it changes, a mini player beside Settings, synced lyrics and captions if you
  turn them on.
- **Listen together**: in Direct, Friends and Arena rooms, share what you play; friends who also have SHFFL
  press Join and hear and see it in step with you. Only the item's id and position travel, never the media.
- **Your own players**: the installed Spotify app (through Windows' media controls) and other players on the PC can
  be controlled from the panel too.

YouTube needs no account. Spotify songs play in full once you sign in to Spotify from the panel (Find), and as
30 second previews otherwise; podcasts play in full.

## Install

In the Melee Unlocked launcher: **Mods**, find **SHFFL**, press **Get**. The launcher downloads the release,
checks it and puts it in `Mods/Plugins/SHFFL` beside the game. On / Off and Remove work as for other mods.

By hand: unzip `SHFFL.zip` into the game's folder (it holds `Mods/Plugins/SHFFL/`).

Remove the folder (or turn it Off) and the game is exactly as it ships: no menu rows, nothing announced to other
players.

Needs Windows 10 1809 or later and the Microsoft Edge WebView2 runtime (part of Windows 11; on Windows 10 it comes
with Microsoft Edge or as its own download from Microsoft). `yt-dlp` is optional: when it is beside the game or installed, YouTube plays
without the browser.

## Compatibility

The plugin talks to the game through its plugin interface, `MU_PLUGIN_API` 1 (`sdk/host/mu_plugin.h`), and draws
with the game's own Dear ImGui. Both must match: a game with another interface version or another Dear ImGui
refuses the plugin, writes one line in its log and runs as without it.

| This release | Melee Unlocked | MU_PLUGIN_API | Dear ImGui |
|---|---|---|---|
| 1.0.0 | 1.0.40 and later with plugin interface 1 | 1 | 1.92.8 |

`sdk/` holds copies of the game headers the plugin builds against, taken from Melee Unlocked 1.0.40 (plugin interface 1).

## Build

Windows, Visual Studio 2022 (x64), CMake 3.20 or later, Python 3:

    python build.py

It builds `build/Release/mu_media.dll`, `MeleeUnlockedMedia.exe`, `MeleeUnlockedStream.exe` (Library streaming) and
the Together and stream wire unit tests (and runs them), then
writes `dist/SHFFL.zip` and prints its SHA-256 (the value the launcher's catalog pins). The binaries carry no
time stamps (`/Brepro`) and the zip has fixed dates, so a rebuild of the same sources aims at the same SHA-256.

`python build.py --refusal-tests` also builds two plugins the game must refuse (another interface version, another
Dear ImGui), for testing the game's side.

## Layout

- `src/`: the feature (panel, media thread, Together, lyrics, Windows media controls, the media window and its
  native players) and `plugin_main.cpp`, the plugin's side of the interface.
- `sdk/`: the game's headers it builds against.
- `tests/`: the Together state machine's unit test.
- `third_party/`: Dear ImGui 1.92.8 (MIT), stb_image (public domain / MIT), nlohmann/json (MIT), the WebView2 SDK
  loader (BSD-3-Clause). Each with its license.

Lyrics come from LRCLIB (lrclib.net); only the song's title, artist and length are sent.

## License

GPL-2.0-or-later, as Melee Unlocked. See `LICENSE`.
