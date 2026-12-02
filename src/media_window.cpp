// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_window.h"

#if defined(_WIN32) && defined(_MSC_VER)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <wrl.h>
#include <nlohmann/json.hpp>
#include "media_json.h"

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <functional>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <urlmon.h>
#include "WebView2.h"
#include "media_native.h"
#include "WebView2EnvironmentOptions.h"
#include "media_sync.h"
#include "test_env.h"   // sdk/host: the game's test settings (here: the process environment)

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "urlmon.lib")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using json = nlohmann::json;
namespace fs = std::filesystem;
namespace msync = media::sync;

namespace launcher::media_window {
void start_browser();
void close_browser();
namespace {

// ---- the player page (served from a folder mapped to https://mu.media/, never fetched from anywhere) ----
// YouTube's IFrame Player API and Spotify's Embed iFrame API. Spotify's script finds video for an episode
// only when SpotifyIframeConfig.host is set (it asks `${host}/oembed`, which is "undefined/oembed" without
// it: the episode then showed only its cover art, 11-24 spike).
constexpr const char* kPlayerPage = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="referrer" content="strict-origin-when-cross-origin">
<style>
html,body{margin:0;height:100%;background:#000;overflow:hidden;font-family:Segoe UI,Arial,sans-serif}
.layer{position:absolute;left:0;top:0;width:100%;height:100%;visibility:hidden;overflow:hidden}
.box{position:absolute;left:0;top:0;transform-origin:0 0}
.layer.on{visibility:visible}
iframe{border:0;width:100%;height:100%}
#idle{color:#9a9aa8;display:flex;align-items:center;justify-content:center;font-size:14px}
</style></head><body>
<div id="idle" class="layer on">Nothing playing</div>
<div id="ytl" class="layer"><div class="box"><div id="yt"></div></div></div>
<div id="spl" class="layer"><div class="box"><div id="sp"></div></div></div>
<script>
window.SpotifyIframeConfig={host:'https://open.spotify.com'};
const post=o=>{try{window.chrome.webview.postMessage(JSON.stringify(o));}catch(e){}};
// The quality cap: the players are laid out no taller than `cap` CSS pixels (times the screen's scale, which YouTube
// also counts) and scaled to fill the window. 0: no cap.
let cap=720;
function fit(){const W=innerWidth,H=innerHeight,dpr=devicePixelRatio||1;let s=1;
  if(cap>0&&H*dpr>cap)s=H*dpr/cap;
  document.querySelectorAll('.box').forEach(b=>{b.style.width=(W/s)+'px';b.style.height=(H/s)+'px';b.style.transform='scale('+s+')';});}
addEventListener('resize',fit);
let cur={service:'',kind:'',id:'',title:'',artist:'',art:''},want={play:false,pos:0},err='';
let audioOnly=false,spVideo=true;
let yt=null,ytReady=false,spApi=null,sp=null,spState=null,pending=null,vol=100;
function show(which){for(const id of ['idle','ytl','spl'])document.getElementById(id).classList.toggle('on',id===which);}
window.onYouTubeIframeAPIReady=()=>{
  yt=new YT.Player('yt',{width:'100%',height:'100%',playerVars:{autoplay:1,playsinline:1,rel:0,origin:location.origin},
    events:{onReady:()=>{ytReady=true;yt.setVolume(vol);if(pending&&pending.service==='youtube'){const p=pending;pending=null;load(p);}},
            onError:e=>{err='youtube:'+e.data;post({t:'error',service:'youtube',code:e.data});},
            onApiChange:()=>ccTrack(),
            onStateChange:e=>{if(e.data===1&&cc&&ccFor!==cur.id){ccFor=cur.id;ccOn();}}}});
};
// Captions (owner 11-25, optional): YouTube's own, turned on in the player. The game reads their words and draws them
// itself, so YouTube's drawing of them is hidden (the frame's style, set by the window).
let cc=false,ccFor='';
function ccTrack(){if(!cc||!ytReady)return;try{
  const tl=yt.getOption('captions','tracklist')||[];if(!tl.length)return;
  const lang=(navigator.language||'en').slice(0,2);
  const t=tl.find(x=>x.languageCode&&x.languageCode.startsWith(lang)&&x.kind!=='asr')||tl.find(x=>x.languageCode&&x.languageCode.startsWith(lang))||
          tl.find(x=>x.languageCode&&x.languageCode.startsWith('en'))||tl[0];
  const now=yt.getOption('captions','track');if(!now||now.languageCode!==t.languageCode||now.kind!==t.kind)yt.setOption('captions','track',t);
}catch(e){}}
function ccOn(){if(!ytReady)return;try{yt.loadModule('captions');}catch(e){} ccTrack();}
window.onSpotifyIframeApiReady=API=>{spApi=API;if(pending&&pending.service==='spotify'){const p=pending;pending=null;load(p);}};
function spMeta(uri){
  fetch('https://open.spotify.com/oembed?url='+encodeURIComponent('https://open.spotify.com/'+uri.split(':')[1]+'/'+uri.split(':')[2]))
    .then(r=>r.ok?r.json():null).then(j=>{if(j&&cur.id&&uri.endsWith(cur.id)){cur.title=j.title||'';cur.art=j.thumbnail_url||'';}}).catch(()=>{});
}
function load(o){
  err='';
  cur={service:o.service,kind:o.kind,id:o.id,title:o.title||'',artist:'',art:''};
  want={play:!!o.play,pos:o.pos||0};
  if(o.service==='youtube'){
    if(sp){try{sp.pause();}catch(e){}}
    show('ytl');
    if(!ytReady){pending=o;return;}
    if(want.play)yt.loadVideoById({videoId:o.id,startSeconds:want.pos/1000});
    else yt.cueVideoById({videoId:o.id,startSeconds:want.pos/1000});
  }else if(o.service==='spotify'){
    if(ytReady){try{yt.pauseVideo();}catch(e){}}
    show('spl');
    if(!spApi){pending=o;return;}
    const uri='spotify:'+o.kind+':'+o.id;
    spMeta(uri);
    const start=Math.floor(want.pos/1000);
    if(!sp){
      spVideo=!audioOnly;
      spApi.createController(document.getElementById('sp'),{uri:uri,width:'100%',height:'100%',preferVideo:spVideo,startAt:start},c=>{
        sp=c;
        c.addListener('ready',()=>{if(want.play)c.play();});
        c.addListener('playback_update',e=>{spState=e.data;});
        c.addListener('error',e=>{err='spotify:'+((e&&e.data&&e.data.message)||'error');post({t:'error',service:'spotify',message:err});});
      });
    }else{spState=null;sp.loadUri(uri,true,start);}
  }
}
const mu={
  load,
  quality(px){cap=px|0;fit();},
  // Sound only: Spotify's player is made again without video (same spot, same play state); YouTube is already tiny.
  audio(on){on=!!on;if(on===audioOnly)return;audioOnly=on;
    if(sp&&cur.service==='spotify'&&spVideo===on){
      const pos=spState?spState.position:0,playing=spState?!spState.isPaused:want.play;
      try{sp.destroy();}catch(e){} sp=null;spState=null;
      const box=document.querySelector('#spl .box');box.innerHTML='<div id="sp"></div>';
      load({service:cur.service,kind:cur.kind,id:cur.id,title:cur.title,pos:pos,play:playing});}},
  captions(on){cc=!!on;ccFor='';if(!ytReady)return;if(cc)ccOn();else try{yt.unloadModule('captions');}catch(e){}},
  play(){if(cur.service==='youtube'&&ytReady)yt.playVideo();else if(sp){if(spState&&spState.isPaused)sp.resume();else sp.play();}},
  pause(){if(cur.service==='youtube'&&ytReady)yt.pauseVideo();else if(sp)sp.pause();},
  toggle(){if(state().playing)mu.pause();else mu.play();},
  seek(ms){if(cur.service==='youtube'&&ytReady)yt.seekTo(ms/1000,true);else if(sp)sp.seek(Math.floor(ms/1000));},
  volume(v){vol=v;if(ytReady)yt.setVolume(v);},
  stop(){if(ytReady)try{yt.stopVideo();}catch(e){} if(sp)try{sp.pause();}catch(e){} cur={service:'',kind:'',id:'',title:'',artist:'',art:''};show('idle');}
};
window.mu=mu;
function state(){
  const s={t:'state',service:cur.service,kind:cur.kind,id:cur.id,title:cur.title,artist:cur.artist,art:cur.art,pos:0,dur:0,playing:false,buffering:false,err:err};
  if(cur.service==='youtube'&&ytReady&&yt.getPlayerState){
    const st=yt.getPlayerState();s.playing=st===1;s.buffering=st===3;
    s.pos=Math.round((yt.getCurrentTime()||0)*1000);s.dur=Math.round((yt.getDuration()||0)*1000);
    const d=yt.getVideoData?yt.getVideoData():null;if(d){if(d.title)s.title=cur.title=d.title;if(d.author)s.artist=cur.artist=d.author;
      if(d.video_id&&d.video_id!==cur.id)s.id=cur.id=d.video_id;}
    s.art=cur.id?'https://i.ytimg.com/vi/'+cur.id+'/mqdefault.jpg':'';
    try{s.quality=yt.getPlaybackQuality();}catch(e){}
  }else if(cur.service==='spotify'&&spState){
    s.playing=!spState.isPaused&&!spState.isBuffering;s.buffering=!!spState.isBuffering;s.pos=spState.position|0;s.dur=spState.duration|0;
    const u=spState.playingURI||'';const parts=u.split(':');
    if(parts.length===3&&(parts[1]==='track'||parts[1]==='episode')&&parts[2]!==cur.id){cur.kind=parts[1];cur.id=parts[2];cur.title='';spMeta(u);s.kind=cur.kind;s.id=cur.id;}
  }
  return s;
}
fit();
setInterval(()=>post(state()),500);
post({t:'hello'});
</script>
<script src="https://www.youtube.com/iframe_api" async></script>
<script src="https://open.spotify.com/embed/iframe-api/v1" async></script>
</body></html>
)HTML";

// ---- Spotify's own page, for the app's remote (way 3) ----
// Runs in every document of the open.spotify.com view: remembers the session the page itself sends to
// Spotify's API (its own requests' Authorization header), and answers window.__mu_api calls with it.
// The session stays in that page; only the answers go to the game.
constexpr const char* kSpotifyHook = R"JS((()=>{
if(location.host!=='open.spotify.com'||window.__mu_api)return;
let auth='';
const keep=v=>{if(typeof v==='string'&&v.startsWith('Bearer '))auth=v;};
const of=window.fetch;
window.fetch=function(input,init){try{const h=init&&init.headers;if(h){if(h instanceof Headers)keep(h.get('authorization'));else if(Array.isArray(h)){for(const [k,v] of h)if(String(k).toLowerCase()==='authorization')keep(v);}else for(const k in h)if(k.toLowerCase()==='authorization')keep(h[k]);}
  if(input instanceof Request)keep(input.headers.get('authorization'));}catch(e){} return of.apply(this,arguments);};
const osh=XMLHttpRequest.prototype.setRequestHeader;
XMLHttpRequest.prototype.setRequestHeader=function(k,v){try{if(String(k).toLowerCase()==='authorization')keep(v);}catch(e){} return osh.apply(this,arguments);};
const post=o=>{try{window.chrome.webview.postMessage(JSON.stringify(o));}catch(e){}};
window.__mu_api=(op,method,path,body)=>{
  if(!auth){post({t:'api',op,status:0,error:'no session yet'});return;}
  fetch('https://api.spotify.com/v1'+path,{method,headers:Object.assign({Authorization:auth},body?{'Content-Type':'application/json'}:{}),body:body?JSON.stringify(body):undefined})
    .then(async r=>{let j=null;try{j=r.status===204?null:await r.json();}catch(e){} post({t:'api',op,status:r.status,body:j});})
    .catch(e=>post({t:'api',op,status:0,error:String(e)}));
};
window.__mu_has_session=()=>!!auth;
})();)JS";

constexpr UINT WM_MEDIA_PARENT_GONE = WM_APP + 40;
constexpr ULONG_PTR kCommand = 1, kReport = 2;

enum class Mode { Hidden, Audio, Mini, Big, Browse };

struct View {
  ComPtr<ICoreWebView2Controller> ctrl;
  ComPtr<ICoreWebView2> web;
};

HWND g_win = nullptr;
HWND g_owner = nullptr;
bool g_hidden_test = false;          // a hidden test run: never anywhere a person could see it
bool g_signin_only = false;          // the launcher's Connect: Spotify's sign-in page alone
std::wstring g_data;
ComPtr<ICoreWebView2Environment> g_env;
View g_player, g_browse, g_spotify;
bool g_player_ready = false;
std::vector<std::string> g_player_queue;   // scripts for the player before its page has loaded
Mode g_mode = Mode::Hidden, g_before_browse = Mode::Hidden;
RECT g_rect{};                       // mini / big: where the game asked for it (screen pixels)
std::string g_browse_site;           // "youtube" or "spotify"
std::wstring g_browse_home;          // the page browse started on (back there after a pick)
int g_volume = 100;
bool g_spotify_signed_in = false;
std::string g_last_api_op;
uint64_t g_last_signin_check = 0;
bool g_user_moved = false;           // the player dragged or sized the small window
constexpr UINT_PTR kResultsTimer = 2;
constexpr UINT_PTR kCaptionTimer = 3;
// The player page's frames (YouTube's, Spotify's): captions are read out of them. Only the window's thread uses these.
std::vector<ComPtr<ICoreWebView2Frame2>> g_frames;
bool g_captions = false;
std::string g_caption_text;
// In a frame: YouTube's caption drawing hidden (the game draws the words), and the words showing now, lines by "\n".
const char* kReadCaptions = R"JS((()=>{if(!document.querySelector('.html5-video-player'))return null;
let st=document.getElementById('__mu_cc');if(!st){st=document.createElement('style');st.id='__mu_cc';
st.textContent='.ytp-caption-window-container{opacity:0!important}';(document.head||document.documentElement).appendChild(st);}
const out=[];document.querySelectorAll('.caption-window').forEach(w=>{const ls=w.querySelectorAll('.caption-visual-line');
(ls.length?[...ls]:[w]).forEach(l=>{const t=(l.textContent||'').replace(/\s+/g,' ').trim();if(t)out.push(t);});});
return out.join('\n');})())JS";
void read_captions();
void player_script(const std::string& js, bool start = true);
bool g_browser_started = false;      // the browser starts only when something needs it (owner 11-27: no browser if possible)
bool g_signout_only = false;
bool g_native = false;               // the native player (media_native) has the sound
uint32_t g_web_pos = 0; bool g_web_playing = false; std::string g_web_id;   // the browser player's last state
std::vector<std::function<void()>> g_env_waiters;   // views asked for before the browser was up
// Owner 11-25 "make it run better": the test showed the game thread starved (0.3 GB of RAM free, the browser ~830 MB
// and half a core). Sound only: WebView2's low memory target and Spotify without its video. Always: every process
// of the browser at below-normal priority, and in Windows' efficiency mode (EcoQoS) except its audio and GPU
// processes (sound and picture stay smooth), so the game is never the one that waits.
void lighten(Mode m) {
  const bool sound_only = m == Mode::Audio || m == Mode::Hidden;
  ComPtr<ICoreWebView2_19> w19;
  if (g_player.web && SUCCEEDED(g_player.web.As(&w19)))
    w19->put_MemoryUsageTargetLevel(sound_only ? COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW : COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
  if (g_player.web) player_script(std::string("mu.audio(") + (sound_only ? "true" : "false") + ")", false);
}
std::wstring process_command_line(HANDLE h) {
  using Query = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
  static const Query query = (Query)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
  if (!query) return {};
  std::vector<uint8_t> buf(8192);
  ULONG got = 0;
  if (query(h, 60 /* ProcessCommandLineInformation */, buf.data(), (ULONG)buf.size(), &got) != 0) return {};
  struct US { USHORT len, max; PWSTR text; };
  const US* u = (const US*)buf.data();
  return u->text ? std::wstring(u->text, u->len / sizeof(wchar_t)) : std::wstring();
}
void yield_to_game() {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  std::vector<std::pair<DWORD, DWORD>> all;   // pid, parent
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) all.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
  CloseHandle(snap);
  std::vector<DWORD> ours{GetCurrentProcessId()};
  for (size_t i = 0; i < ours.size(); ++i)
    for (const auto& [pid, parent] : all) if (parent == ours[i] && pid != ours[i]) ours.push_back(pid);
  for (DWORD pid : ours) {
    HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!h) continue;
    if (GetPriorityClass(h) != BELOW_NORMAL_PRIORITY_CLASS) SetPriorityClass(h, BELOW_NORMAL_PRIORITY_CLASS);
    const std::wstring cl = process_command_line(h);
    const bool keep_fast = cl.find(L"audio.mojom") != std::wstring::npos || cl.find(L"--type=gpu-process") != std::wstring::npos;
    PROCESS_POWER_THROTTLING_STATE t{};
    t.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    t.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    t.StateMask = keep_fast ? 0 : PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(h, ProcessPowerThrottling, &t, sizeof t);
    CloseHandle(h);
  }
}
uint64_t g_results_until = 0;        // a YouTube search is being read until then
bool g_results_reading = false;
int g_read_mode = 0;                 // the page reader (read_page): 0 YouTube results, 1 YouTube playlist, 2 Spotify list
std::string g_read_list_id, g_read_list_kind;
void start_reading(int mode, const std::wstring& url);

uint64_t now_ms() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::wstring wide(const std::string& s) {
  if (s.empty()) return {};
  std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
  return w;
}
std::string narrow(const wchar_t* w) {
  if (!w || !*w) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
  return s;
}
void report(const json& j);
// The lines that say which player played and whether a picture was drawn also go to the game's own log (a "dark
// rectangle, the sound plays" report, 11-29, came with the game's log only, and it named neither).
bool to_game_log(const char* s) {
  static int pictures = 0;
  if (std::strncmp(s, "native: ", 8) == 0 && std::strstr(s, " pictures drawn")) return ++pictures <= 2 || std::strncmp(s, "native: 0 ", 10) == 0;
  for (const char* p : {"native: ", "browser: ", "WebView2", "player error", "player page ready", "view: ", "test: browser picture"})
    if (std::strncmp(s, p, std::strlen(p)) == 0) return true;
  return false;
}
void log(const char* fmt, ...) {
  static FILE* f = nullptr;
  if (!f) {
    std::error_code ec;
    fs::create_directories(g_data, ec);
    f = _wfopen((g_data + L"\\media_window.log").c_str(), L"w");
    if (!f) return;
  }
  char buf[1024];
  va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  std::fprintf(f, "%llu %s\n", (unsigned long long)now_ms(), buf);
  std::fflush(f);
  if (g_win && GetWindowThreadProcessId(g_win, nullptr) == GetCurrentThreadId() && to_game_log(buf)) report({{"t", "diag"}, {"line", std::string(buf)}});
}

// To the game. A blocked or gone game never holds this window up: a quarter of a second at most.
void report(const json& j) {
  if (!g_owner || !IsWindow(g_owner)) return;
  const std::string s = j.dump(-1, ' ', false, json::error_handler_t::replace);
  COPYDATASTRUCT cds{kReport, (DWORD)s.size(), (void*)s.data()};
  DWORD_PTR result = 0;
  SendMessageTimeoutW(g_owner, WM_COPYDATA, (WPARAM)g_win, (LPARAM)&cds, SMTO_ABORTIFHUNG | SMTO_NORMAL, 1000, &result);   // NORMAL: commands still come in while it waits
}

void read_captions() {
  for (auto& f : g_frames) {
    f->ExecuteScript(wide(kReadCaptions).c_str(), Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
        [](HRESULT hr, LPCWSTR result) -> HRESULT {
          if (FAILED(hr) || !result) return S_OK;
          json j = json::parse(narrow(result), nullptr, false);
          if (!j.is_string()) return S_OK;   // null: not YouTube's frame
          std::string t = j.get<std::string>();
          if (t.size() > 400) t.resize(400);
          if (t != g_caption_text) { g_caption_text = t; report({{"t", "cc"}, {"text", t}}); }
          return S_OK;
        }).Get());
  }
}

// start: this needs the player page (a load). Settings and play/pause only wait for it, they never start the browser.
void player_script(const std::string& js, bool start) {
  if (!g_player.web || !g_player_ready) {
    if (!start && !g_browser_started) { if (js.rfind("mu.volume", 0) == 0 || js.rfind("mu.quality", 0) == 0 || js.rfind("mu.captions", 0) == 0) g_player_queue.push_back(js); return; }
    if (g_player_queue.size() < 48) g_player_queue.push_back(js);
    if (start) start_browser();
    return;
  }
  g_player.web->ExecuteScript(wide(js).c_str(), nullptr);
}

// ---- volume: the window's own sound, as Windows mixes it (the Spotify embed has no volume of its own) ----
std::set<DWORD> browser_tree() {
  std::set<DWORD> pids;
  UINT32 root = 0;
  if (!g_player.web || FAILED(g_player.web->get_BrowserProcessId(&root)) || !root) return pids;
  std::map<DWORD, DWORD> parent;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return pids;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) parent[pe.th32ProcessID] = pe.th32ParentProcessID;
  CloseHandle(snap);
  pids.insert(root);
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& [pid, pp] : parent)
      if (!pids.count(pid) && pids.count(pp)) { pids.insert(pid); grew = true; }
  }
  return pids;
}
void apply_volume() {
  const std::set<DWORD> pids = browser_tree();
  if (pids.empty()) return;
  ComPtr<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
  ComPtr<IMMDevice> dev;
  if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return;
  ComPtr<IAudioSessionManager2> mgr;
  if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf()))) return;
  ComPtr<IAudioSessionEnumerator> sessions;
  if (FAILED(mgr->GetSessionEnumerator(&sessions))) return;
  int n = 0;
  sessions->GetCount(&n);
  int set = 0;
  for (int i = 0; i < n; ++i) {
    ComPtr<IAudioSessionControl> c;
    if (FAILED(sessions->GetSession(i, &c))) continue;
    ComPtr<IAudioSessionControl2> c2;
    if (FAILED(c.As(&c2))) continue;
    DWORD pid = 0;
    if (FAILED(c2->GetProcessId(&pid)) || !pids.count(pid)) continue;
    ComPtr<ISimpleAudioVolume> v;
    if (SUCCEEDED(c.As(&v))) { v->SetMasterVolume(g_volume / 100.0f, nullptr); ++set; }
  }
  static int logged = -1;
  if (set != logged) { log("volume %d%% on %d audio session(s)", g_volume, set); logged = set; }
}

// ---- the window's place ----
RECT parked() {
  // Off every screen: shown (a hidden view stalls its video) yet nowhere to be seen.
  const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  return RECT{vx - 3000, vy - 2000, vx - 3000 + 256, vy - 2000 + 144};   // tiny: YouTube then sends its smallest video
}
constexpr int kGrip = 10;     // a visible edge wide enough to grab: drag to move, corners to size
void layout_views() {
  RECT c; GetClientRect(g_win, &c);
  const bool browse = g_mode == Mode::Browse;
  RECT inner = c;
  if (g_mode == Mode::Mini) InflateRect(&inner, -kGrip, -kGrip);
  if (g_player.ctrl) { g_player.ctrl->put_Bounds(inner); g_player.ctrl->put_IsVisible(browse ? FALSE : TRUE); }
  if (g_browse.ctrl) { g_browse.ctrl->put_Bounds(c); g_browse.ctrl->put_IsVisible(browse ? TRUE : FALSE); }
}
void lighten(Mode m);
void set_mode(Mode m) {
  if (m == Mode::Browse && g_mode != Mode::Browse) g_before_browse = g_mode;
  g_mode = m;
  lighten(m);
  const LONG_PTR visible = WS_VISIBLE;
  RECT r = g_rect;
  if (m == Mode::Browse) {
    SetWindowLongPtrW(g_win, GWL_STYLE, WS_OVERLAPPEDWINDOW | visible);
    SetWindowLongPtrW(g_win, GWL_EXSTYLE, WS_EX_APPWINDOW);
    if (g_hidden_test) r = parked();
    else {
      // Centred over the game, 70% of its height at 16:10.
      HMONITOR mon = MonitorFromWindow(g_owner ? GetAncestor(g_owner, GA_ROOT) : nullptr, MONITOR_DEFAULTTOPRIMARY);
      MONITORINFO mi{sizeof mi}; GetMonitorInfoW(mon, &mi);
      // Only Spotify's sign-in shows a page now (owner 11-24: no big browser window): a small one, like a dialog.
      const int h = (std::min)(680, (int)((mi.rcWork.bottom - mi.rcWork.top) * 0.85)), w = (std::min)(480, (int)(mi.rcWork.right - mi.rcWork.left));
      r.left = (mi.rcWork.left + mi.rcWork.right - w) / 2; r.top = (mi.rcWork.top + mi.rcWork.bottom - h) / 2;
      r.right = r.left + w; r.bottom = r.top + h;
    }
    SetWindowPos(g_win, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    if (!g_hidden_test) { SetForegroundWindow(g_win); if (g_browse.ctrl) g_browse.ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC); }
  } else {
    SetWindowLongPtrW(g_win, GWL_STYLE, WS_POPUP | visible);
    SetWindowLongPtrW(g_win, GWL_EXSTYLE, WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST);
    if (m == Mode::Hidden || m == Mode::Audio || r.right <= r.left) r = parked();
    else if (g_hidden_test) { const RECT pk = parked(); OffsetRect(&r, pk.left - r.left, pk.top - r.top); }   // tests: its real size, off screen
    SetWindowPos(g_win, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // Back to the game after browsing.
    if (g_owner && !g_hidden_test && GetForegroundWindow() == g_win) SetForegroundWindow(GetAncestor(g_owner, GA_ROOT));
  }
  layout_views();
  const char* names[] = {"hidden", "audio", "mini", "big", "browse"};
  log("mode %s at %ld,%ld %ldx%ld", names[(int)m], r.left, r.top, r.right - r.left, r.bottom - r.top);
  report({{"t", "mode"}, {"mode", names[(int)m]}});
}

// ---- Spotify sign-in, read from the profile's cookies ----
void write_status_file() {
  std::ofstream f(fs::path(g_data) / "spotify.txt", std::ios::trunc);
  f << (g_spotify_signed_in ? "signed_in" : "signed_out") << "\n";
}
void check_signed_in(const View& v) {
  if (!v.web) return;
  ComPtr<ICoreWebView2_2> w2;
  if (FAILED(v.web.As(&w2))) return;
  ComPtr<ICoreWebView2CookieManager> cm;
  if (FAILED(w2->get_CookieManager(&cm))) return;
  cm->GetCookies(L"https://open.spotify.com", Callback<ICoreWebView2GetCookiesCompletedHandler>(
      [](HRESULT hr, ICoreWebView2CookieList* list) -> HRESULT {
        bool found = false;
        UINT n = 0;
        if (SUCCEEDED(hr) && list) list->get_Count(&n);
        for (UINT i = 0; i < n && !found; ++i) {
          ComPtr<ICoreWebView2Cookie> c;
          LPWSTR name = nullptr;
          if (SUCCEEDED(list->GetValueAtIndex(i, &c)) && SUCCEEDED(c->get_Name(&name)) && name) {
            found = wcscmp(name, L"sp_dc") == 0;   // Spotify's signed-in cookie
            CoTaskMemFree(name);
          }
        }
        if (found != g_spotify_signed_in) log("spotify: %s", found ? "signed in" : "signed out");
        g_spotify_signed_in = found;
        write_status_file();
        report({{"t", "spotify"}, {"signed_in", found}});
        if (found && g_signin_only) PostMessageW(g_win, WM_CLOSE, 0, 0);   // Connect done
        return S_OK;
      }).Get());
}
void sign_out_spotify() {
  for (View* v : {&g_player, &g_browse, &g_spotify}) {
    if (!v->web) continue;
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2CookieManager> cm;
    if (FAILED(v->web.As(&w2)) || FAILED(w2->get_CookieManager(&cm))) continue;
    for (const wchar_t* d : {L".spotify.com", L"open.spotify.com", L"accounts.spotify.com", L"spotify.com"})
      cm->DeleteCookiesWithDomainAndPath(L"", d, L"/");
    // Every cookie by name on those sites too (the call above needs a name on some runtimes).
    for (const wchar_t* site : {L"https://open.spotify.com", L"https://accounts.spotify.com"}) {
      ComPtr<ICoreWebView2CookieManager> keep = cm;
      cm->GetCookies(site, Callback<ICoreWebView2GetCookiesCompletedHandler>([keep](HRESULT, ICoreWebView2CookieList* list) -> HRESULT {
        UINT n = 0; if (list) list->get_Count(&n);
        for (UINT i = 0; i < n; ++i) { ComPtr<ICoreWebView2Cookie> c; if (SUCCEEDED(list->GetValueAtIndex(i, &c))) keep->DeleteCookie(c.Get()); }
        return S_OK;
      }).Get());
    }
    break;   // one profile: one cookie store
  }
  g_spotify = View{};
  g_spotify_signed_in = false;
  write_status_file();
  report({{"t", "spotify"}, {"signed_in", false}});
  log("spotify: signed out");
}

// ---- views ----
void common_settings(ICoreWebView2* web) {
  ComPtr<ICoreWebView2Settings> s;
  if (SUCCEEDED(web->get_Settings(&s))) {
    s->put_AreDevToolsEnabled(FALSE);
    s->put_IsStatusBarEnabled(FALSE);
    s->put_AreDefaultContextMenusEnabled(FALSE);
    s->put_IsZoomControlEnabled(FALSE);
  }
  // Links that open new windows stay in this view (a site's "open in app" and the like are refused).
  web->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
      [](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* a) -> HRESULT {
        LPWSTR uri = nullptr;
        a->get_Uri(&uri);
        const std::string u = narrow(uri);
        CoTaskMemFree(uri);
        a->put_Handled(TRUE);
        if (u.rfind("https://", 0) == 0) sender->Navigate(wide(u).c_str());
        return S_OK;
      }).Get(), nullptr);
}
void mute(ICoreWebView2* web, bool on) {
  ComPtr<ICoreWebView2_8> w8;
  if (SUCCEEDED(ComPtr<ICoreWebView2>(web).As(&w8))) w8->put_IsMuted(on ? TRUE : FALSE);
}

std::string base64(const std::vector<uint8_t>& in) {
  static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < in.size(); i += 3) {
    const uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < in.size() ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < in.size() ? in[i + 2] : 0);
    out += k[v >> 18 & 63]; out += k[v >> 12 & 63];
    out += i + 1 < in.size() ? k[v >> 6 & 63] : '=';
    out += i + 2 < in.size() ? k[v & 63] : '=';
  }
  return out;
}
// The cover of what the player plays, for the game's own drawing of it: fetched here from the two sites' image
// hosts only (https, under 2 MB), sent as base64.
std::string g_art_url;
void fetch_art(const std::string& url) {
  if (url == g_art_url) return;
  g_art_url = url;
  std::string host = url.rfind("https://", 0) == 0 ? url.substr(8, url.find('/', 8) - 8) : std::string();
  const bool ok = host == "i.ytimg.com" || host == "i.scdn.co" || host == "mosaic.scdn.co" ||
                  (host.size() > 15 && host.compare(host.size() - 15, 15, ".spotifycdn.com") == 0);
  if (!ok) { log("art: host not allowed: %s", host.c_str()); return; }
  std::thread([url] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IStream* st = nullptr;
    std::vector<uint8_t> bytes;
    if (SUCCEEDED(URLOpenBlockingStreamW(nullptr, wide(url).c_str(), &st, 0, nullptr)) && st) {
      uint8_t buf[16384]; ULONG got = 0;
      while (SUCCEEDED(st->Read(buf, sizeof buf, &got)) && got && bytes.size() < (2u << 20)) bytes.insert(bytes.end(), buf, buf + got);
      st->Release();
    }
    log("art: %zu bytes from %s", bytes.size(), url.c_str());
    if (!bytes.empty() && bytes.size() < (2u << 20)) report({{"t", "art"}, {"url", url}, {"b64", base64(bytes)}});
    CoUninitialize();
  }).detach();
}

void on_player_message(const std::string& s) {
  json j = json::parse(s, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return;
  const std::string t = jv(j, "t", "");
  if (t == "hello") {
    g_player_ready = true;
    for (const std::string& js : g_player_queue) g_player.web->ExecuteScript(wide(js).c_str(), nullptr);
    g_player_queue.clear();
    log("player page ready");
    report({{"t", "ready"}});
    return;
  }
  // Volume follows the browser's audio processes, which start with the first sound.
  static uint64_t next_volume = 0;
  if (t == "state" && jv(j, "playing", false) && now_ms() >= next_volume) { apply_volume(); next_volume = now_ms() + 3000; }
  if (t == "state" && !jv(j, "art", "").empty()) fetch_art(jv(j, "art", ""));
  if (t == "state") { g_web_id = jv(j, "id", ""); g_web_pos = jv(j, "pos", 0u); g_web_playing = jv(j, "playing", false); }
  // Spotify in the browser player: the artist (or show) from the embed page, once per item.
  if (t == "state" && jv(j, "service", "") == "spotify" && jv(j, "artist", "").empty() && !jv(j, "id", "").empty()) {
    static std::mutex mu; static std::map<std::string, std::string> names; static std::set<std::string> asked;
    const std::string key = jv(j, "kind", "") + ":" + jv(j, "id", "");
    std::lock_guard<std::mutex> lk(mu);
    if (auto it = names.find(key); it != names.end()) j["artist"] = it->second;
    else if (asked.insert(key).second)
      std::thread([kind = jv(j, "kind", ""), id = jv(j, "id", ""), key] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const auto n = launcher::media_native::spotify_names(kind, id);
        CoUninitialize();
        std::lock_guard<std::mutex> lk2(mu);
        names[key] = n.subtitle;
      }).detach();
  }
  if (t == "state" && g_native) return;   // the native player speaks for what plays
  if (t == "error") log("player error %s", s.c_str());
  report(j);
}

// ---- No browser (media_native): Spotify episodes from the show's open feed (sound only), YouTube through yt-dlp
// (sound, and the picture drawn by Windows when a picture is shown). The browser stays for what needs it: Spotify
// songs and Spotify-only shows (DRM), YouTube with captions on (YouTube's captions live in its player), live streams.
namespace mn = launcher::media_native;
constexpr UINT WM_NATIVE_FOUND = WM_APP + 60;
constexpr UINT WM_YT_FOUND = WM_APP + 61;
constexpr UINT_PTR kNativeTimer = 4;
json g_load;                         // the last load (to hand over between the browser and the native player)
std::string g_native_wait;           // the item being looked up
struct NativeMeta { std::string service, kind, id, title, artist, art, picture; uint32_t duration_ms = 0; };
NativeMeta g_meta;
int g_cap = 720;                     // the video quality cap the game asked for (0: none)
bool sound_only() { return g_mode == Mode::Audio || g_mode == Mode::Hidden; }
bool no_native() { return host::test_env::getenv("MELEE_TEST_MEDIA_NO_NATIVE") != nullptr; }
bool native_candidate(const json& o) {   // a Spotify episode, sound only
  return jv(o, "service", "") == "spotify" && jv(o, "kind", "") == "episode" && sound_only() && !no_native();
}
bool yt_candidate(const json& o) {
  return jv(o, "service", "") == "youtube" && !g_captions && !no_native() && mn::ytdlp_found();
}
void web_load(const json& o) { player_script("mu.load(" + o.dump() + ")"); }
void native_stop() {
  if (!g_native) return;
  mn::video_stop();
  mn::stop();
  g_native = false;
  KillTimer(g_win, kNativeTimer);
  log("native: stopped");
}
void native_try(const json& o) {
  g_native_wait = jv(o, "id", "");
  const bool yt = jv(o, "service", "") == "youtube";
  log("native: looking up %s %s", g_native_wait.c_str(), yt ? "with yt-dlp" : "in the show's open feed");
  if (yt)
    std::thread([id = g_native_wait, cap = g_cap] {
      auto* v = new mn::Video(mn::resolve_youtube(id, cap));
      if (!PostMessageW(g_win, WM_YT_FOUND, 0, (LPARAM)v)) delete v;
    }).detach();
  else
    std::thread([id = g_native_wait] {
      CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      auto* e = new mn::Episode(mn::resolve(id));
      CoUninitialize();
      if (!PostMessageW(g_win, WM_NATIVE_FOUND, 0, (LPARAM)e)) delete e;
    }).detach();
}
void native_report() {
  const mn::State st = mn::state();
  const uint32_t dur = st.duration_ms ? st.duration_ms : g_meta.duration_ms;
  json j = {{"t", "state"}, {"service", g_meta.service}, {"kind", g_meta.kind}, {"id", g_meta.id}, {"title", g_meta.title},
            {"artist", g_meta.artist}, {"art", g_meta.art}, {"pos", st.ended ? dur : st.position_ms}, {"dur", dur},
            {"playing", st.playing}, {"buffering", st.buffering && !st.ended}, {"err", st.error}, {"native", true}};
  if (!g_meta.art.empty()) fetch_art(g_meta.art);
  static uint64_t next_log = 0;
  if (mn::video_active() && now_ms() >= next_log) { next_log = now_ms() + 5000; log("native: %llu pictures drawn", (unsigned long long)mn::video_frames()); }
  report(j);
}
// Where to start: where the browser had it, if it was playing this one.
json start_from(const std::string& id) {
  json o = g_load;
  if (g_web_id == id && g_browser_started) { o["pos"] = g_web_pos; o["play"] = g_web_playing; }
  return o;
}
bool native_start(const NativeMeta& m, const std::string& audio, const json& o) {
  const uint32_t pos = jv(o, "pos", 0u);
  const bool play = jv(o, "play", true);
  if (!mn::open(audio, pos, play, g_hidden_test)) return false;
  g_native = true;
  g_meta = m;
  mn::volume(g_volume);
  if (!sound_only() && !m.picture.empty() && !mn::video_open(g_win, m.picture, pos, play)) log("native: the picture did not open (sound plays)");
  log("native: \"%s\" (%s) with no browser%s", m.title.c_str(), m.artist.c_str(), mn::video_active() ? ", picture by Windows" : "");
  if (g_player_ready) player_script("mu.stop()", false);
  report({{"t", "ready"}});
  SetTimer(g_win, kNativeTimer, 500, nullptr);
  native_report();
  close_browser();   // its memory back (it starts again if something needs it)
  return true;
}
void native_found(mn::Episode* raw) {
  std::unique_ptr<mn::Episode> e(raw);
  if (e->id != g_native_wait) return;
  g_native_wait.clear();
  if (jv(g_load, "id", "") != e->id) return;   // moved on meanwhile
  if (!sound_only()) { if (g_web_id != e->id) web_load(g_load); return; }   // a picture was asked meanwhile: the browser
  const json o = start_from(e->id);
  NativeMeta m{"spotify", "episode", e->id, e->title, e->show, e->art, "", e->duration_ms};
  if (e->audio.empty() || !native_start(m, e->audio, o)) {
    log("native: %s; the browser plays it", e->audio.empty() ? e->why.c_str() : "Windows could not open the feed's sound");
    if (!(g_web_id == e->id && g_browser_started)) web_load(o);
  }
}
void yt_found(mn::Video* raw) {
  std::unique_ptr<mn::Video> v(raw);
  if (v->id != g_native_wait) return;
  g_native_wait.clear();
  if (jv(g_load, "id", "") != v->id || g_captions) { if (g_captions && g_web_id != v->id) web_load(g_load); return; }
  const json o = start_from(v->id);
  NativeMeta m{"youtube", "video", v->id, v->title, v->uploader, v->thumbnail, v->picture, v->duration_ms};
  if (!v->why.empty() || !native_start(m, v->audio, o)) {
    log("native: %s; the browser plays it", !v->why.empty() ? v->why.c_str() : "Windows could not open the stream");
    if (!(g_web_id == v->id && g_browser_started)) web_load(o);
  }
}

// A pick in browse: a video, track or episode page. Played in the player instead (the game decides
// how: it gets "picked" and answers with a load), and browse goes back to where the search was.
void on_browse_source(ICoreWebView2* web) {
  LPWSTR src = nullptr;
  if (FAILED(web->get_Source(&src)) || !src) return;
  const std::string u = narrow(src);
  CoTaskMemFree(src);
  msync::Service service; msync::Kind kind; std::string id;
  if (g_mode != Mode::Browse || !msync::parse_link(u, &service, &kind, &id)) return;
  if (kind == msync::Kind::JamLink || kind == msync::Kind::Session) return;   // a Jam opens in Spotify, not here
  log("browse: picked %s", u.c_str());
  // The site's own player must not keep the item going under ours.
  web->ExecuteScript(L"document.querySelectorAll('video,audio').forEach(v=>{try{v.pause()}catch(e){}})", nullptr);
  if (g_browse_site == "spotify")
    web->ExecuteScript(L"try{document.querySelector('[data-testid=control-button-playpause][aria-label=Pause]')?.click()}catch(e){}", nullptr);
  report({{"t", "picked"}, {"service", service == msync::Service::YouTube ? "youtube" : "spotify"},
          {"kind", kind == msync::Kind::Video ? "video" : kind == msync::Kind::Track ? "track" : "episode"}, {"id", id}});
  if (!g_browse_home.empty()) web->Navigate(g_browse_home.c_str());
}

void on_spotify_message(const std::string& s) {
  json j = json::parse(s, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return;
  if (jv(j, "t", "") == "api") {
    const int status = jv(j, "status", 0);
    static int last_status = -1;
    if (status != last_status) { log("spotify api %s: status %d", jv(j, "op", "").c_str(), status); last_status = status; }
    report(j);
  }
}

template <class Done>
void make_view(View& v, Done done) {
  if (!g_env) { View* pv = &v; g_env_waiters.push_back([pv, done] { make_view(*pv, done); }); start_browser(); return; }
  g_env->CreateCoreWebView2Controller(g_win, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
      [&v, done](HRESULT hr, ICoreWebView2Controller* c) -> HRESULT {
        if (FAILED(hr) || !c) { log("view: controller failed 0x%08X", (unsigned)hr); return S_OK; }
        v.ctrl = c;
        c->get_CoreWebView2(&v.web);
        ComPtr<ICoreWebView2Controller2> c2;
        if (SUCCEEDED(v.ctrl.As(&c2))) c2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, 0, 0, 0});
        common_settings(v.web.Get());
        done();
        layout_views();
        return S_OK;
      }).Get());
}

void ensure_browse(std::function<void()> then) {
  if (g_browse.web) { then(); return; }
  make_view(g_browse, [then] {
    mute(g_browse.web.Get(), true);   // browse never plays: picks play in the player
    g_browse.web->AddScriptToExecuteOnDocumentCreated(wide(kSpotifyHook).c_str(), nullptr);
    g_browse.web->add_SourceChanged(Callback<ICoreWebView2SourceChangedEventHandler>(
        [](ICoreWebView2* s, ICoreWebView2SourceChangedEventArgs*) -> HRESULT { on_browse_source(s); return S_OK; }).Get(), nullptr);
    g_browse.web->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT { check_signed_in(g_browse); return S_OK; }).Get(), nullptr);
    then();
  });
}

void ensure_spotify(std::function<void()> then) {
  if (g_spotify.web) { then(); return; }
  make_view(g_spotify, [then] {
    mute(g_spotify.web.Get(), true);
    g_spotify.ctrl->put_IsVisible(FALSE);
    g_spotify.web->AddScriptToExecuteOnDocumentCreated(wide(kSpotifyHook).c_str(), nullptr);
    g_spotify.web->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
          LPWSTR m = nullptr;
          if (SUCCEEDED(a->TryGetWebMessageAsString(&m)) && m) { on_spotify_message(narrow(m)); CoTaskMemFree(m); }
          return S_OK;
        }).Get(), nullptr);
    g_spotify.web->Navigate(L"https://open.spotify.com/");
    log("spotify: app remote page opened");
    then();
  });
}

// Spotify's Web API through the signed-in page (way 3). op names the answer.
void spotify_api(const std::string& op, const std::string& method, const std::string& path, const json& body) {
  if (!g_spotify_signed_in) { report({{"t", "api"}, {"op", op}, {"status", 0}, {"error", "not signed in"}}); return; }
  ensure_spotify([op, method, path, body] {
    const std::string js = "window.__mu_api&&window.__mu_api(" + json(op).dump() + "," + json(method).dump() + "," + json(path).dump() +
                           "," + (body.is_null() ? std::string("null") : body.dump()) + ")";
    g_spotify.web->ExecuteScript(wide(js).c_str(), nullptr);
  });
}

void handle_command(const std::string& s) {
  json j = json::parse(s, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return;
  const std::string cmd = jv(j, "cmd", "");
  if (cmd != "ping" && cmd != "app_state") log("command %s", cmd.c_str());
  if (cmd == "load") {
    // Only an id this window can check: the address is built here, for the two sites alone.
    const std::string sv = jv(j, "service", ""), kd = jv(j, "kind", ""), id = jv(j, "id", "");
    const msync::Service service = sv == "youtube" ? msync::Service::YouTube : sv == "spotify" ? msync::Service::Spotify : msync::Service::None;
    const msync::Kind kind = kd == "track" ? msync::Kind::Track : kd == "episode" ? msync::Kind::Episode : msync::Kind::Video;
    if (!msync::valid_id(service, kind, id)) { log("load refused: %s %s %s", sv.c_str(), kd.c_str(), id.c_str()); return; }
    json o = {{"service", sv}, {"kind", kd}, {"id", id}, {"pos", jv(j, "pos", 0)}, {"play", jv(j, "play", true)}, {"title", jv(j, "title", "")}};
    g_load = o;
    native_stop();
    if (native_candidate(o) || yt_candidate(o)) native_try(o);
    else web_load(o);
  } else if (g_native && (cmd == "play" || cmd == "pause" || cmd == "toggle" || cmd == "stop" || cmd == "seek")) {
    if (cmd == "play") mn::play();
    else if (cmd == "pause") mn::pause();
    else if (cmd == "toggle") { if (mn::state().playing) mn::pause(); else mn::play(); }
    else if (cmd == "stop") { native_stop(); g_load = json(); report({{"t", "state"}, {"service", ""}, {"playing", false}}); }
    else { const uint32_t at = (uint32_t)std::max<int64_t>(0, jv(j, "pos", (int64_t)0)); mn::seek(at); mn::video_seek(at); }
    native_report();
  } else if (cmd == "play" || cmd == "pause" || cmd == "toggle" || cmd == "stop") {
    player_script("mu." + cmd + "()", false);
  } else if (cmd == "seek") {
    player_script("mu.seek(" + std::to_string(std::max<int64_t>(0, jv(j, "pos", (int64_t)0))) + ")", false);
  } else if (cmd == "volume") {
    g_volume = std::clamp(jv(j, "v", 100), 0, 100);
    player_script("mu.volume(" + std::to_string(g_volume) + ")", false);
    if (g_native) mn::volume(g_volume);
    apply_volume();
  } else if (cmd == "mode") {
    const std::string m = jv(j, "mode", "hidden");
    if (j.count("rect") && j["rect"].is_array() && j["rect"].size() == 4) {
      g_rect = RECT{j["rect"][0].get<LONG>(), j["rect"][1].get<LONG>(), j["rect"][2].get<LONG>(), j["rect"][3].get<LONG>()};
      g_user_moved = false;
    }
    if (m == "browse") {
      g_browse_site = jv(j, "site", "youtube");
      const std::string q = jv(j, "q", "");
      std::wstring url = g_browse_site == "spotify" ? L"https://open.spotify.com/" : L"https://www.youtube.com/";
      if (!q.empty()) {
        std::string enc;
        for (unsigned char c : q) {
          if (std::isalnum(c) || c == '-' || c == '_' || c == '.') enc.push_back((char)c);
          else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); enc += b; }
        }
        url = g_browse_site == "spotify" ? wide("https://open.spotify.com/search/" + enc) : wide("https://www.youtube.com/results?search_query=" + enc);
      }
      g_browse_home = url;
      ensure_browse([url] { g_browse.web->Navigate(url.c_str()); set_mode(Mode::Browse); });
    } else {
      set_mode(m == "mini" ? Mode::Mini : m == "big" ? Mode::Big : m == "audio" ? Mode::Audio : Mode::Hidden);
      // Native <-> browser: a picture needs the browser; sound only of a Spotify episode needs none.
      if (!g_native_wait.empty() && !sound_only() && jv(g_load, "service", "") == "spotify") {   // looking it up, now a picture
        g_native_wait.clear();
        web_load(g_load);
      } else if (g_native && !sound_only() && g_meta.service == "youtube") {
        if (!mn::video_active() && !g_meta.picture.empty()) { const mn::State st = mn::state(); mn::video_open(g_win, g_meta.picture, st.position_ms, st.playing); }
      } else if (g_native && sound_only() && mn::video_active()) {
        mn::video_stop();   // sound only: no picture decoded at all
      } else if (g_native && !sound_only()) {
        const mn::State st = mn::state();
        json o = g_load; o["pos"] = st.position_ms; o["play"] = st.playing;
        native_stop();
        web_load(o);
        log("native: picture asked, the browser takes over at %u ms", st.position_ms);
      } else if (!g_native && g_native_wait.empty() && !g_load.is_null() && native_candidate(g_load) && g_web_id == jv(g_load, "id", "")) {
        native_try(g_load);   // the browser plays on until the native player has it
      }
    }
  } else if (cmd == "captions") {
    g_captions = jv(j, "on", false);
    // YouTube's captions live in its own player: captions on moves a native YouTube video there, off brings it back
    if (g_captions && g_native && g_meta.service == "youtube") {
      const mn::State st = mn::state();
      json o = g_load; o["pos"] = st.position_ms; o["play"] = st.playing;
      native_stop();
      web_load(o);
    } else if (!g_captions && !g_native && g_native_wait.empty() && !g_load.is_null() && yt_candidate(g_load)) {
      native_try(g_load);
    }
    player_script(std::string("mu.captions(") + (g_captions ? "true" : "false") + ")", false);
    if (g_captions) SetTimer(g_win, kCaptionTimer, 200, nullptr);
    else { KillTimer(g_win, kCaptionTimer); g_caption_text.clear(); report({{"t", "cc"}, {"text", ""}}); }
  } else if (cmd == "quality") {
    g_cap = std::clamp(jv(j, "px", 720), 0, 2160);
    player_script("mu.quality(" + std::to_string(std::clamp(jv(j, "px", 720), 0, 2160)) + ")", false);
  } else if (cmd == "spotify_signin") {
    g_browse_site = "spotify";
    g_browse_home.clear();
    ensure_browse([] { g_browse.web->Navigate(L"https://accounts.spotify.com/login?continue=https%3A%2F%2Fopen.spotify.com%2F"); set_mode(Mode::Browse); });
  } else if (cmd == "spotify_signout") {
    sign_out_spotify();
  } else if (cmd == "app") {
    // The Spotify app's remote (way 3). Ids are checked as everywhere else.
    const std::string op = jv(j, "op", "");
    if (op == "state") spotify_api("state", "GET", "/me/player", nullptr);
    else if (op == "play") spotify_api("play", "PUT", "/me/player/play", nullptr);
    else if (op == "pause") spotify_api("pause", "PUT", "/me/player/pause", nullptr);
    else if (op == "next") spotify_api("next", "POST", "/me/player/next", nullptr);
    else if (op == "previous") spotify_api("previous", "POST", "/me/player/previous", nullptr);
    else if (op == "seek") spotify_api("seek", "PUT", "/me/player/seek?position_ms=" + std::to_string(std::max<int64_t>(0, jv(j, "pos", (int64_t)0))), nullptr);
    else if (op == "shuffle") spotify_api("shuffle", "PUT", std::string("/me/player/shuffle?state=") + (jv(j, "on", false) ? "true" : "false"), nullptr);
    else if (op == "repeat") { const int r = jv(j, "r", 0); spotify_api("repeat", "PUT", std::string("/me/player/repeat?state=") + (r == 1 ? "track" : r == 2 ? "context" : "off"), nullptr); }
    else if (op == "volume") spotify_api("volume", "PUT", "/me/player/volume?volume_percent=" + std::to_string(std::clamp(jv(j, "v", 100), 0, 100)), nullptr);
    else if (op == "play_item") {
      const std::string kd = jv(j, "kind", ""), id = jv(j, "id", "");
      const msync::Kind kind = kd == "episode" ? msync::Kind::Episode : msync::Kind::Track;
      if (!msync::valid_id(msync::Service::Spotify, kind, id)) return;
      spotify_api("play_item", "PUT", "/me/player/play", json{{"uris", {"spotify:" + kd + ":" + id}}, {"position_ms", std::max<int64_t>(0, jv(j, "pos", (int64_t)0))}});
    } else if (op == "search") {
      std::string q = jv(j, "q", ""), enc;
      for (unsigned char c : q) {
        if (std::isalnum(c)) enc.push_back((char)c);
        else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); enc += b; }
      }
      if (!enc.empty()) spotify_api("search", "GET", "/search?type=track,episode&limit=10&q=" + enc, nullptr);
    }
  } else if (cmd == "results") {
    // A YouTube search for the controller's list (the game's on-screen keyboard).
    std::string enc;
    for (unsigned char c : jv(j, "q", std::string())) {
      if (std::isalnum(c)) enc.push_back((char)c);
      else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); enc += b; }
    }
    if (enc.empty()) return;
    // Spotify's own search page answers signed out too (songs, episodes, playlists, albums).
    if (jv(j, "site", "youtube") == "spotify") start_reading(3, wide("https://open.spotify.com/search/" + enc));
    else start_reading(0, wide("https://www.youtube.com/results?search_query=" + enc));
  } else if (cmd == "list") {
    // A playlist or album's songs, for the queue: ids checked, the address built here for the two sites alone.
    const std::string sv = jv(j, "service", ""), kd = jv(j, "kind", ""), id = jv(j, "id", "");
    const msync::Service service = sv == "youtube" ? msync::Service::YouTube : sv == "spotify" ? msync::Service::Spotify : msync::Service::None;
    if (!msync::valid_list_id(service, id) || (service == msync::Service::Spotify && kd != "playlist" && kd != "album")) {
      log("list refused: %s %s %s", sv.c_str(), kd.c_str(), id.c_str());
      return;
    }
    g_read_list_id = id;
    g_read_list_kind = kd;
    if (service == msync::Service::YouTube) start_reading(1, wide("https://www.youtube.com/playlist?list=" + id));
    else start_reading(2, wide("https://open.spotify.com/embed/" + kd + "/" + id));
  } else if (cmd == "quit") {
    PostMessageW(g_win, WM_CLOSE, 0, 0);
  }
}

// A page's own data, read in the muted browse view: YouTube search results and playlists (ytInitialData, old and
// new layouts), Spotify playlists and albums (their embed page's __NEXT_DATA__, readable signed out).
// g_read_mode: 0 YouTube results, 1 YouTube playlist, 2 Spotify list.
constexpr const wchar_t* kReadScript = LR"JS((()=>{
const mode=window.__mu_read_mode;
const txt=r=>r?(r.simpleText||r.content||(r.runs&&r.runs[0]&&r.runs[0].text)||''):'';
if(mode===3){const out=[],seen=new Set();
  document.querySelectorAll('a[href]').forEach(a=>{const m=(a.getAttribute('href')||'').match(/^\/(track|episode|playlist|album)\/([A-Za-z0-9]{22})/);
    if(!m||seen.has(m[2])||out.length>=16)return;const title=(a.textContent||'').trim();if(!title)return;seen.add(m[2]);
    let sub='';const row=a.closest('[data-testid=tracklist-row],[data-encore-id=card],[role=row],[role=group]');
    if(row){const ar=row.querySelector('a[href^="/artist/"]');if(ar)sub=ar.textContent.trim();}
    out.push({kind:m[1],id:m[2],title,sub});});
  if(!out.length)return JSON.stringify({wait:1});return JSON.stringify({items:out});}
if(mode===2){const n=document.getElementById('__NEXT_DATA__');if(!n)return JSON.stringify({wait:1});
  let e=null;try{e=JSON.parse(n.textContent).props.pageProps.state.data.entity;}catch(x){}
  if(!e)return JSON.stringify({wait:1});
  return JSON.stringify({name:e.name||e.title||'',items:(e.trackList||[]).slice(0,300).map(t=>({uri:t.uri||'',title:t.title||'',sub:t.subtitle||'',ms:t.duration||0}))});}
const d=window.ytInitialData;if(!d)return JSON.stringify({wait:1});
if(mode===0&&!/\/results/.test(location.pathname))return JSON.stringify({wait:1});
if(mode===1&&!/\/playlist/.test(location.pathname))return JSON.stringify({wait:1});
const out=[],seen=new Set(),max=mode===1?300:12;
const add=(id,title,sub,len)=>{if(!id||seen.has(id)||out.length>=max)return;seen.add(id);out.push({id,title,sub,len});};
const walk=(o,dep)=>{if(!o||typeof o!=='object'||dep>60||out.length>=max)return;
  const v=o.videoRenderer||o.playlistVideoRenderer;
  if(v&&v.videoId){add(v.videoId,txt(v.title),txt(v.ownerText||v.shortBylineText),txt(v.lengthText));return;}
  const l=o.lockupViewModel;
  if(l&&l.contentType==='LOCKUP_CONTENT_TYPE_VIDEO'&&l.contentId){let title='',sub='',len='';
    try{const m=l.metadata.lockupMetadataViewModel;title=m.title.content;
      const rows=m.metadata.contentMetadataViewModel.metadataRows;sub=rows[0].metadataParts[0].text.content;}catch(x){}
    try{JSON.stringify(l.contentImage).replace(/"text":"(\d+:\d\d(?::\d\d)?)"/,(_,t)=>{len=t;return _;});}catch(x){}
    add(l.contentId,title,sub,len);return;}
  for(const k in o)walk(o[k],dep+1);};
walk(d,0);
return JSON.stringify({name:mode===1?document.title.replace(/ - YouTube$/,''):'',items:out});})())JS";

void read_page() {
  if (!g_browse.web || g_results_reading) return;
  g_results_reading = true;
  g_browse.web->ExecuteScript((L"window.__mu_read_mode=" + std::to_wstring(g_read_mode) + L";").c_str(), nullptr);
  g_browse.web->ExecuteScript(kReadScript, Callback<ICoreWebView2ExecuteScriptCompletedHandler>([](HRESULT, LPCWSTR r) -> HRESULT {
    g_results_reading = false;
    json outer = json::parse(narrow(r), nullptr, false);
    json got = outer.is_string() ? json::parse(outer.get<std::string>(), nullptr, false) : json();
    const bool timed_out = now_ms() >= g_results_until;
    json items = json::array();
    if (got.is_object() && got.count("items") && got["items"].is_array()) {
      for (auto& it : got["items"]) {
        if (!it.is_object()) continue;
        if (g_read_mode == 3) {
          const std::string kd = jv(it, "kind", ""), id = jv(it, "id", "");
          const bool list = kd == "playlist" || kd == "album";
          if (list ? !msync::valid_list_id(msync::Service::Spotify, id)
                   : !msync::valid_id(msync::Service::Spotify, kd == "episode" ? msync::Kind::Episode : msync::Kind::Track, id)) continue;
          if (!list && kd != "track" && kd != "episode") continue;
          items.push_back({{"service", "spotify"}, {"kind", kd}, {"id", id}, {"title", jv(it, "title", "")},
                           {"sub", jv(it, "sub", "").empty() ? (kd == "track" ? "Song" : kd == "episode" ? "Episode" : kd == "album" ? "Album" : "Playlist") : jv(it, "sub", "")},
                           {"len", ""}});
        } else if (g_read_mode == 2) {
          // spotify:track:<id> / spotify:episode:<id>, checked like every id here.
          const std::string uri = jv(it, "uri", "");
          const size_t c1 = uri.find(':'), c2 = uri.rfind(':');
          if (c1 == std::string::npos || c2 == c1) continue;
          const std::string kd = uri.substr(c1 + 1, c2 - c1 - 1), id = uri.substr(c2 + 1);
          const msync::Kind k = kd == "episode" ? msync::Kind::Episode : msync::Kind::Track;
          if ((kd != "track" && kd != "episode") || !msync::valid_id(msync::Service::Spotify, k, id)) continue;
          const int64_t ms = jv(it, "ms", (int64_t)0);
          char len[16]; std::snprintf(len, sizeof len, "%d:%02d", (int)(ms / 60000), (int)(ms / 1000 % 60));
          items.push_back({{"service", "spotify"}, {"kind", kd}, {"id", id}, {"title", jv(it, "title", "")}, {"sub", jv(it, "sub", "")}, {"len", ms ? len : ""}});
        } else if (msync::valid_id(msync::Service::YouTube, msync::Kind::Video, jv(it, "id", ""))) {
          items.push_back({{"service", "youtube"}, {"kind", "video"}, {"id", jv(it, "id", "")}, {"title", jv(it, "title", "")},
                           {"sub", jv(it, "sub", "")}, {"len", jv(it, "len", "")}});
        }
      }
    }
    if (items.empty() && !timed_out) return S_OK;   // not there yet: the timer asks again
    KillTimer(g_win, kResultsTimer);
    g_results_until = 0;
    const std::string name = got.is_object() ? jv(got, "name", "") : std::string();
    log("%s: %zu item(s)%s", g_read_mode == 0 ? "youtube results" : "list", items.size(), items.empty() ? " (none in 10 s)" : "");
    if (g_read_mode == 0 || g_read_mode == 3) report({{"t", "results"}, {"items", items}});
    else report({{"t", "list"}, {"name", name}, {"kind", g_read_list_kind}, {"id", g_read_list_id}, {"items", items}});
    return S_OK;
  }).Get());
}
void start_reading(int mode, const std::wstring& url) {
  ensure_browse([mode, url] {
    g_read_mode = mode;
    g_browse_home.clear();
    g_browse.web->Navigate(url.c_str());
    // Read every 0.4 s until the page has its data (navigation end can come before it is filled in).
    g_results_until = now_ms() + 10000;
    SetTimer(g_win, kResultsTimer, 400, nullptr);
  });
}

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_COPYDATA: {
      const auto* cds = (const COPYDATASTRUCT*)l;
      if (cds && cds->dwData == kCommand && cds->cbData < 65536)
        handle_command(std::string((const char*)cds->lpData, cds->cbData));
      return TRUE;
    }
    case WM_SIZE: layout_views(); return 0;
    case WM_NCCALCSIZE: if (g_mode != Mode::Browse && w) return 0; break;   // no frame outside browse
    case WM_NCHITTEST: {
      if (g_mode != Mode::Mini) break;
      // The edge strip: corners size, the rest moves the window.
      POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
      RECT r; GetWindowRect(h, &r);
      const int g = kGrip * 3;
      const bool left = p.x < r.left + g, right = p.x >= r.right - g, top = p.y < r.top + g, bottom = p.y >= r.bottom - g;
      if (top && left) return HTTOPLEFT;
      if (top && right) return HTTOPRIGHT;
      if (bottom && left) return HTBOTTOMLEFT;
      if (bottom && right) return HTBOTTOMRIGHT;
      return HTCAPTION;
    }
    case WM_MOUSEACTIVATE: if (g_mode != Mode::Browse) return MA_NOACTIVATE; break;
    case WM_EXITSIZEMOVE:
      if (g_mode == Mode::Mini) {
        RECT r; GetWindowRect(h, &r);
        g_rect = r; g_user_moved = true;
        report({{"t", "rect"}, {"rect", {r.left, r.top, r.right, r.bottom}}});
      }
      return 0;
    case WM_ERASEBKGND: {
      RECT r; GetClientRect(h, &r);
      HBRUSH b = CreateSolidBrush(RGB(20, 20, 26)); FillRect((HDC)w, &r, b); DeleteObject(b);
      return 1;
    }
    case WM_CLOSE:
      if (g_mode == Mode::Browse && !g_signin_only && g_owner) {   // closing browse goes back, the window stays
        set_mode(g_before_browse);
        check_signed_in(g_browse);
        return 0;
      }
      DestroyWindow(h);
      return 0;
    case WM_MEDIA_PARENT_GONE: DestroyWindow(h); return 0;
    case WM_NATIVE_FOUND: native_found((mn::Episode*)l); return 0;
    case WM_YT_FOUND: yt_found((mn::Video*)l); return 0;
    case WM_TIMER:
      if (w == kResultsTimer) { if (g_results_until) read_page(); else KillTimer(h, kResultsTimer); return 0; }
      if (w == kCaptionTimer) { read_captions(); return 0; }
      if (w == kNativeTimer) { native_report(); return 0; }
      { static uint64_t next_yield = 0; if (now_ms() >= next_yield) { next_yield = now_ms() + 5000; yield_to_game(); } }
      if (now_ms() - g_last_signin_check > 4000 && (g_mode == Mode::Browse || g_signin_only)) {
        g_last_signin_check = now_ms();
        check_signed_in(g_browse.web ? g_browse : g_player);
      }
      // Test runs (MELEE_TEST_MEDIA_FRAME=<file>): the browser player's picture saved once, 12 s after it started
      // playing (the native player saves its own). For pictures of what a player sees; never in normal play.
      if (static const char* snap = host::test_env::getenv("MELEE_TEST_MEDIA_FRAME"); snap && g_player.web && g_player_ready && !g_native) {
        static uint64_t playing_since = 0; static bool saved = false;
        if (!g_web_playing) playing_since = 0; else if (!playing_since) playing_since = now_ms();
        if (!saved && playing_since && now_ms() - playing_since > 12000) {
          saved = true;
          IStream* st = nullptr;
          if (SUCCEEDED(SHCreateStreamOnFileEx(wide(std::string(snap) + ".web.png").c_str(), STGM_CREATE | STGM_WRITE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &st)) && st)
            g_player.web->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, st, Callback<ICoreWebView2CapturePreviewCompletedHandler>(
                [st](HRESULT hr) -> HRESULT { st->Release(); log("test: browser picture saved (0x%08X)", (unsigned)hr); return S_OK; }).Get());
        }
      }
      if (g_owner && !IsWindow(g_owner)) DestroyWindow(h);
      return 0;
    case WM_DESTROY: native_stop(); PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

std::wstring arg_after(const std::wstring& cmd, const wchar_t* key) {
  const size_t at = cmd.find(key);
  if (at == std::wstring::npos) return {};
  size_t p = at + wcslen(key);
  while (p < cmd.size() && cmd[p] == L' ') ++p;
  if (p < cmd.size() && cmd[p] == L'"') { const size_t e = cmd.find(L'"', p + 1); return cmd.substr(p + 1, e == std::wstring::npos ? std::wstring::npos : e - p - 1); }
  const size_t e = cmd.find(L' ', p);
  return cmd.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
}

std::wstring exe_dir() {
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring d = exe; d.resize(d.find_last_of(L"\\/"));
  return d;
}

}  // namespace

void start_browser() {
  if (g_browser_started) return;
  g_browser_started = true;
  log("browser: starting");
  // A window off screen must still play: the browser would otherwise treat it as covered and stall it.
  auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
  std::wstring args = L"--autoplay-policy=no-user-gesture-required --disable-features=CalculateNativeWinOcclusion "
                      L"--disable-backgrounding-occluded-windows --disable-renderer-backgrounding";
  // Measurement runs only: extra browser switches to compare (MELEE_TEST_MEDIA_BROWSER_ARGS).
  if (const char* extra = host::test_env::getenv("MELEE_TEST_MEDIA_BROWSER_ARGS")) args += L" " + wide(extra);
  options->put_AdditionalBrowserArguments(args.c_str());
  const std::wstring profile = g_data + L"\\profile";
  const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, profile.c_str(), options.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(hr) || !env) {
          log("WebView2 not available (0x%08X)", (unsigned)hr);
          report({{"t", "fatal"}, {"error", "webview2"}});
          PostMessageW(g_win, WM_MEDIA_PARENT_GONE, 0, 0);
          return S_OK;
        }
        g_env = env;
        make_view(g_player, [] {
          const bool signout_only = g_signout_only;
          ComPtr<ICoreWebView2_3> w3;
          if (SUCCEEDED(g_player.web.As(&w3)))
            w3->SetVirtualHostNameToFolderMapping(L"mu.media", (g_data + L"\\pages").c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
          // The player page only: every other address it is sent to is refused.
          g_player.web->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
              [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) -> HRESULT {
                LPWSTR u = nullptr; a->get_Uri(&u);
                const std::string s = narrow(u); CoTaskMemFree(u);
                if (s.rfind("https://mu.media/", 0) != 0) { a->put_Cancel(TRUE); log("player: refused %s", s.c_str()); }
                return S_OK;
              }).Get(), nullptr);
          g_player.web->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
              [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                LPWSTR m = nullptr;
                if (SUCCEEDED(a->TryGetWebMessageAsString(&m)) && m) { on_player_message(narrow(m)); CoTaskMemFree(m); }
                return S_OK;
              }).Get(), nullptr);
          // Its frames, for the captions.
          ComPtr<ICoreWebView2_4> w4;
          if (SUCCEEDED(g_player.web.As(&w4)))
            w4->add_FrameCreated(Callback<ICoreWebView2FrameCreatedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* a) -> HRESULT {
                  ComPtr<ICoreWebView2Frame> f;
                  ComPtr<ICoreWebView2Frame2> f2;
                  if (SUCCEEDED(a->get_Frame(&f)) && f && SUCCEEDED(f.As(&f2))) {
                    g_frames.push_back(f2);
                    f->add_Destroyed(Callback<ICoreWebView2FrameDestroyedEventHandler>(
                        [](ICoreWebView2Frame* gone, IUnknown*) -> HRESULT {
                          g_frames.erase(std::remove_if(g_frames.begin(), g_frames.end(), [&](const ComPtr<ICoreWebView2Frame2>& x) {
                            ComPtr<ICoreWebView2Frame> b; x.As(&b); return b.Get() == gone; }), g_frames.end());
                          return S_OK;
                        }).Get(), nullptr);
                  }
                  return S_OK;
                }).Get(), nullptr);
          g_player.web->Navigate(L"https://mu.media/player.html");
          check_signed_in(g_player);
          if (signout_only) { sign_out_spotify(); PostMessageW(g_win, WM_TIMER, 0, 0); PostMessageW(g_win, WM_MEDIA_PARENT_GONE, 0, 0); return; }
          if (g_signin_only) handle_command(R"({"cmd":"spotify_signin"})");
          if (g_hidden_test) mute(g_player.web.Get(), true);   // test runs never make a sound
          lighten(g_mode);
        });
        auto waiters = std::move(g_env_waiters);
        g_env_waiters.clear();
        for (auto& w : waiters) w();
        return S_OK;
      }).Get());
  if (FAILED(hr)) {
    log("WebView2 environment failed 0x%08X", (unsigned)hr);
    report({{"t", "fatal"}, {"error", "webview2"}});
    PostMessageW(g_win, WM_MEDIA_PARENT_GONE, 0, 0);
  }
}

// The browser closed (the native player has the sound): its processes and memory go. Not while browsing.
void close_browser() {
  if (!g_browser_started || g_mode == Mode::Browse) return;
  for (View* v : {&g_player, &g_browse, &g_spotify}) { if (v->ctrl) v->ctrl->Close(); *v = View{}; }
  g_frames.clear();
  g_env.Reset();
  g_player_ready = false;
  g_player_queue.clear();
  g_browser_started = false;
  g_web_id.clear();
  log("browser: closed (not needed)");
}

bool main(const wchar_t* cmdline, int* code) {
  const std::wstring cmd = cmdline ? cmdline : L"";
  if (cmd.find(L"--media-window") == std::wstring::npos) return false;
  *code = 0;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) { *code = 2; return true; }
  // Never above the game: below normal, like the game's own helpers.
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  g_owner = (HWND)(intptr_t)_wtoi64(arg_after(cmd, L"--owner").c_str());
  g_hidden_test = cmd.find(L"--hidden-test") != std::wstring::npos;
  g_signin_only = cmd.find(L"--spotify-signin") != std::wstring::npos;
  const bool signout_only = cmd.find(L"--spotify-signout") != std::wstring::npos;
  g_data = arg_after(cmd, L"--data");
  if (g_data.empty()) g_data = exe_dir() + L"\\User\\MediaWeb";
  std::error_code ec;
  fs::create_directories(fs::path(g_data) / "pages", ec);
  {
    std::ofstream f(fs::path(g_data) / "pages" / "player.html", std::ios::binary | std::ios::trunc);
    f << kPlayerPage;
  }
  log("media window: owner %p%s%s", (void*)g_owner, g_hidden_test ? ", hidden test" : "", g_signin_only ? ", Spotify sign-in" : "");
  // The game that started it: when it goes, this goes (never outlives the game).
  if (const DWORD parent = (DWORD)_wtoi(arg_after(cmd, L"--parent").c_str())) {
    if (HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, parent)) {
      std::thread([ph] { WaitForSingleObject(ph, INFINITE); CloseHandle(ph); if (g_win) PostMessageW(g_win, WM_MEDIA_PARENT_GONE, 0, 0); }).detach();
    }
  }
  WNDCLASSW wc{}; wc.lpfnWndProc = wnd_proc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"MeleeUnlockedMedia";
  wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
  RegisterClassW(&wc);
  const RECT p = parked();
  g_win = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName, L"Melee Unlocked: YouTube and Spotify",
                          WS_POPUP, p.left, p.top, p.right - p.left, p.bottom - p.top, nullptr, nullptr, wc.hInstance, nullptr);
  if (!g_win) { *code = 3; return true; }
  ShowWindow(g_win, SW_SHOWNOACTIVATE);   // shown (off screen): a never-shown view stalls its media
  SetTimer(g_win, 1, 1000, nullptr);

  g_signout_only = signout_only;
  if (signout_only || g_signin_only) start_browser();
  report({{"t", "up"}});   // the game sends its commands from now (the browser starts only if one needs it)
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
  g_player = View{}; g_browse = View{}; g_spotify = View{}; g_env.Reset();
  log("media window closed");
  CoUninitialize();
  return true;
}

bool spotify_connected(const std::string& dir) {
  std::ifstream f(fs::path(dir) / "User" / "MediaWeb" / "spotify.txt");
  std::string s;
  return f && std::getline(f, s) && s == "signed_in";
}

static void start_self(const std::string& dir, const wchar_t* extra) {
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --media-window " + extra + L" --data \"" + wide(dir) + L"\\User\\MediaWeb\"";
  STARTUPINFOW si{sizeof si}; PROCESS_INFORMATION pi{};
  if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
  }
}
void spotify_connect(const std::string& dir) { start_self(dir, L"--spotify-signin"); }
void spotify_sign_out(const std::string& dir) { start_self(dir, L"--spotify-signout"); }

}  // namespace launcher::media_window

#else   // not Windows: the WebKitGTK view is not built yet

namespace launcher::media_window {
bool main(const wchar_t*, int*) { return false; }
bool spotify_connected(const std::string&) { return false; }
void spotify_connect(const std::string&) {}
void spotify_sign_out(const std::string&) {}
}  // namespace launcher::media_window

#endif
