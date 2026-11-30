// YouTube with no browser: yt-dlp for the streams, Media Foundation for the picture (decoded on the graphics card,
// drawn straight into the media window's swap chain), kept on the sound player's clock (media_native.cpp).
// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_native.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "test_env.h"   // sdk/host: the game's test settings (here: the process environment)

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

using Microsoft::WRL::ComPtr;

namespace launcher::media_native {
namespace {

std::wstring wide(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

// ---- yt-dlp ----
// Beside the game first (a release can carry it), else wherever Windows finds it.
std::wstring ytdlp_path() {
  static std::wstring found = [] {
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring d = exe; d.resize(d.find_last_of(L"\\/"));
    // As a mod this exe is in the plugin's folder and runs in the game's: the game's folder is looked in too.
    wchar_t cwd[MAX_PATH] = {}; GetCurrentDirectoryW(MAX_PATH, cwd);
    const std::wstring g = cwd;
    for (const std::wstring& p : {d + L"\\yt-dlp.exe", d + L"\\tools\\yt-dlp.exe", g + L"\\yt-dlp.exe", g + L"\\tools\\yt-dlp.exe"})
      if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    return std::wstring();
  }();
  return found;
}

std::string run_cmd(const std::wstring& cmdline, DWORD timeout_ms);
// The command that runs yt-dlp: its exe (beside the game, or found by Windows), else Python's yt_dlp module when it is
// installed (py -3 -m yt_dlp), else nothing.
std::wstring ytdlp_command() {
  static std::wstring cmd = [] {
    if (host::test_env::getenv("MELEE_TEST_MEDIA_NO_YTDLP")) return std::wstring();   // tests: the browser player, as with no yt-dlp
    const std::wstring exe = ytdlp_path();
    if (!exe.empty()) return L"\"" + exe + L"\"";
    wchar_t py[MAX_PATH] = {};
    if (SearchPathW(nullptr, L"py.exe", nullptr, MAX_PATH, py, nullptr)) {
      const std::wstring c = L"\"" + std::wstring(py) + L"\" -3 -m yt_dlp";
      if (!run_cmd(c + L" --version", 20000).empty()) return c;
    }
    wchar_t buf[MAX_PATH] = {};   // last: one Windows finds (may be old)
    if (SearchPathW(nullptr, L"yt-dlp.exe", nullptr, MAX_PATH, buf, nullptr)) return L"\"" + std::wstring(buf) + L"\"";
    return std::wstring();
  }();
  return cmd;
}
// Runs yt-dlp hidden, its standard output ("" on failure or after `timeout_ms`).
std::string run(const std::wstring& args, DWORD timeout_ms) {
  const std::wstring c = ytdlp_command();
  return c.empty() ? std::string() : run_cmd(c + L" " + args, timeout_ms);
}
std::string run_cmd(const std::wstring& cmdline, DWORD timeout_ms) {
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{sizeof si};
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = wr;
  si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  si.hStdInput = nullptr;
  std::wstring cmd = cmdline;
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
  CloseHandle(wr);
  std::string out;
  if (!ok) { CloseHandle(rd); return out; }
  std::thread reader([&] { char buf[8192]; DWORD got = 0; while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got) out.append(buf, got); });
  if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
  WaitForSingleObject(pi.hProcess, 2000);
  reader.join();
  CloseHandle(rd);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return out;
}

std::mutex g_cache_mu;
struct Cached { Video v; uint64_t at; };
std::map<std::string, Cached> g_cache;
uint64_t now_ms() { return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---- the picture ----
class Notify : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFMediaEngineNotify> {
 public:
  STDMETHODIMP EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }
};

std::mutex g_mu;                        // the engine, the swap chain and the flags below
ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<IMFDXGIDeviceManager> g_dxgi;
UINT g_reset_token = 0;
ComPtr<IMFMediaEngine> g_video;
ComPtr<Notify> g_notify;
ComPtr<IDXGISwapChain1> g_swap;
HWND g_hwnd = nullptr;
UINT g_w = 0, g_h = 0;
std::atomic<bool> g_run{false};
std::thread g_thread;
uint32_t g_pending_seek = 0;
bool g_seek_pending = false;
bool g_want_play = false;

bool make_device() {
  if (g_dev) return true;
  static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               levels, 3, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx)))
    return false;
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(g_dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
  if (FAILED(MFCreateDXGIDeviceManager(&g_reset_token, &g_dxgi)) || FAILED(g_dxgi->ResetDevice(g_dev.Get(), g_reset_token))) { g_dev.Reset(); return false; }
  return true;
}

// The swap chain the size of the window (made again when the window is resized).
bool fit_swap() {
  RECT r{}; GetClientRect(g_hwnd, &r);
  const UINT w = (UINT)std::max<LONG>(16, r.right - r.left), h = (UINT)std::max<LONG>(16, r.bottom - r.top);
  if (g_swap && w == g_w && h == g_h) return true;
  if (g_swap) {
    if (FAILED(g_swap->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) g_swap.Reset();
  }
  if (!g_swap) {
    ComPtr<IDXGIDevice> dd; ComPtr<IDXGIAdapter> ad; ComPtr<IDXGIFactory2> f;
    if (FAILED(g_dev.As(&dd)) || FAILED(dd->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&f)))) return false;
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = w; d.Height = h; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (FAILED(f->CreateSwapChainForHwnd(g_dev.Get(), g_hwnd, &d, nullptr, nullptr, &g_swap))) return false;
  }
  g_w = w; g_h = h;
  return true;
}

std::atomic<uint64_t> g_frames{0};
ComPtr<ID3D11Texture2D> back_for_snap() { ComPtr<ID3D11Texture2D> b; if (g_swap) g_swap->GetBuffer(0, IID_PPV_ARGS(&b)); return b; }
// A texture to a 32-bit BMP (test pictures only).
void save_bmp(ComPtr<ID3D11Texture2D> tex, const char* path) {
  if (!tex) return;
  D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st;
  if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
  g_ctx->CopyResource(st.Get(), tex.Get());
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(g_ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  if (FILE* f = std::fopen(path, "wb")) {
    BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{};
    ih.biSize = sizeof ih; ih.biWidth = (LONG)d.Width; ih.biHeight = -(LONG)d.Height; ih.biPlanes = 1; ih.biBitCount = 32;
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + d.Width * d.Height * 4;
    std::fwrite(&fh, sizeof fh, 1, f); std::fwrite(&ih, sizeof ih, 1, f);
    for (UINT y = 0; y < d.Height; ++y) std::fwrite((const uint8_t*)m.pData + (size_t)y * m.RowPitch, 4, d.Width, f);
    std::fclose(f);
  }
  g_ctx->Unmap(st.Get(), 0);
}

// Draws each new picture (letterboxed, black around it) and keeps the picture on the sound's clock: a little
// faster or slower while within a second of it, a jump when further.
void render_loop() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  uint64_t next_sync = 0;
  double rate = 1.0;
  while (g_run.load()) {
    bool drew = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (!g_video) break;
      LONGLONG pts = 0;
      if (g_video->OnVideoStreamTick(&pts) == S_OK && fit_swap()) {
        DWORD vw = 0, vh = 0;
        g_video->GetNativeVideoSize(&vw, &vh);
        ComPtr<ID3D11Texture2D> back;
        if (vw && vh && SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
          const double s = (std::min)(g_w / (double)vw, g_h / (double)vh);
          const LONG dw = (LONG)(vw * s), dh = (LONG)(vh * s);
          RECT dst{(LONG)(g_w - dw) / 2, (LONG)(g_h - dh) / 2, 0, 0};
          dst.right = dst.left + dw; dst.bottom = dst.top + dh;
          const MFVideoNormalizedRect src{0, 0, 1, 1};
          const MFARGB black{0, 0, 0, 255};
          if (SUCCEEDED(g_video->TransferVideoFrame(back.Get(), &src, &dst, &black))) drew = true;
        }
        if (drew) {
          ++g_frames;
          // test runs: one picture saved (MELEE_TEST_MEDIA_FRAME=<file.bmp>, the 600th frame) to prove what is drawn
          static const char* snap = host::test_env::getenv("MELEE_TEST_MEDIA_FRAME");
          if (snap && g_frames == 600) save_bmp(back_for_snap(), snap);
          g_swap->Present(1, 0);
        }
      }
      // the clock: the sound leads
      const uint64_t t = now_ms();
      if (t >= next_sync) {
        next_sync = t + 250;
        const State a = state();
        if (g_seek_pending && a.duration_ms) { g_video->SetCurrentTime(g_pending_seek / 1000.0); g_seek_pending = false; }
        if (a.playing && !g_video->IsPaused() && !g_video->IsSeeking()) {
          const double d = g_video->GetCurrentTime() - a.position_ms / 1000.0;   // + picture ahead
          double want = 1.0;
          if (std::fabs(d) > 1.0) g_video->SetCurrentTime(a.position_ms / 1000.0 + 0.15);
          else if (d > 0.05) want = 0.96;
          else if (d < -0.05) want = 1.04;
          if (want != rate) { g_video->SetPlaybackRate(want); rate = want; }
        }
        // play / pause follow the sound
        if (a.playing && g_video->IsPaused()) g_video->Play();
        else if (!a.playing && !a.buffering && !g_video->IsPaused()) g_video->Pause();
      }
    }
    if (!drew) std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
}

}  // namespace

bool ytdlp_found() { return !ytdlp_command().empty(); }

Video resolve_youtube(const std::string& id, int max_lines) {
  const std::string key = id + "|" + std::to_string(max_lines);
  {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    auto it = g_cache.find(key);
    if (it != g_cache.end() && now_ms() - it->second.at < 60 * 60 * 1000) return it->second.v;   // addresses last hours
  }
  Video v;
  v.id = id;
  if (ytdlp_command().empty()) { v.why = "yt-dlp not found"; return v; }
  for (char c : id) if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_')) { v.why = "bad id"; return v; }
  const int h = max_lines > 0 ? max_lines : 1080;
  // H.264 picture (every graphics card decodes it), AAC sound (Windows plays it); others only if those are missing.
  const std::wstring fmt = L"bv*[vcodec^=avc1][height<=" + std::to_wstring(h) + L"]+ba[ext=m4a]/bv*[height<=" + std::to_wstring(h) +
                           L"][vcodec!^=av01]+ba[ext=m4a]/b[height<=" + std::to_wstring(h) + L"]";
  const std::wstring args = L"--no-warnings --no-playlist --no-progress -f \"" + fmt +
      L"\" --print \"%(title)s\" --print \"%(uploader)s\" --print \"%(duration)s\" --print \"%(thumbnail)s\" --print \"%(is_live)s\" "
      L"--print \"%(urls)s\" -- https://www.youtube.com/watch?v=" + wide(id);
  const std::string out = run(args, 30000);
  std::vector<std::string> lines;
  for (size_t p = 0; p < out.size();) { size_t e = out.find('\n', p); if (e == std::string::npos) e = out.size(); std::string l = out.substr(p, e - p); if (!l.empty() && l.back() == '\r') l.pop_back(); lines.push_back(l); p = e + 1; }
  if (lines.size() < 6) { v.why = "yt-dlp gave no streams"; return v; }
  v.title = lines[0]; v.uploader = lines[1];
  v.duration_ms = (uint32_t)(std::atof(lines[2].c_str()) * 1000);
  v.thumbnail = lines[3];
  v.live = lines[4] == "True";
  // the streams: picture first then sound when they come apart, one address when it is one file
  std::vector<std::string> urls;
  for (size_t i = 5; i < lines.size(); ++i) if (lines[i].rfind("https://", 0) == 0) urls.push_back(lines[i]);
  if (urls.size() >= 2) { v.picture = urls[0]; v.audio = urls[1]; }
  else if (urls.size() == 1) { v.audio = urls[0]; }
  if (v.live) v.why = "a live stream";
  else if (v.audio.empty()) v.why = "no stream addresses";
  std::lock_guard<std::mutex> lk(g_cache_mu);
  if (v.why.empty()) g_cache[key] = Cached{v, now_ms()};
  return v;
}

bool video_open(void* window, const std::string& url, uint32_t position_ms, bool play) {
  video_stop();
  std::lock_guard<std::mutex> lk(g_mu);
  if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;   // counted: one per open, one MFShutdown per stop
  if (!make_device()) return false;
  ComPtr<IMFMediaEngineClassFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return false;
  ComPtr<IMFAttributes> attrs;
  if (FAILED(MFCreateAttributes(&attrs, 3))) return false;
  g_notify = Microsoft::WRL::Make<Notify>();
  attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, g_notify.Get());
  attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, g_dxgi.Get());
  attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
  if (FAILED(factory->CreateInstance(0, attrs.Get(), &g_video))) return false;
  g_video->SetMuted(TRUE);   // the picture's stream has no sound; the sound player has it
  BSTR src = SysAllocString(wide(url).c_str());
  const HRESULT hr = g_video->SetSource(src);
  SysFreeString(src);
  if (FAILED(hr)) { g_video->Shutdown(); g_video.Reset(); return false; }
  g_hwnd = (HWND)window;
  g_swap.Reset(); g_w = g_h = 0;
  g_pending_seek = position_ms; g_seek_pending = position_ms > 0;
  if (g_seek_pending) g_video->SetCurrentTime(position_ms / 1000.0);
  if (play) g_video->Play();
  g_run = true;
  g_thread = std::thread(render_loop);
  return true;
}
bool video_active() { std::lock_guard<std::mutex> lk(g_mu); return (bool)g_video; }
void video_play() { std::lock_guard<std::mutex> lk(g_mu); if (g_video) g_video->Play(); }
void video_pause() { std::lock_guard<std::mutex> lk(g_mu); if (g_video) g_video->Pause(); }
void video_seek(uint32_t ms) { std::lock_guard<std::mutex> lk(g_mu); if (g_video) g_video->SetCurrentTime(ms / 1000.0); }
uint64_t video_frames() { return g_frames.load(); }
void video_stop() {
  g_run = false;
  if (g_thread.joinable()) g_thread.join();
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_video) { g_video->Shutdown(); g_video.Reset(); MFShutdown(); }
  g_swap.Reset(); g_notify.Reset();
  g_w = g_h = 0;
}
}  // namespace launcher::media_native

#else
namespace launcher::media_native {
bool ytdlp_found() { return false; }
Video resolve_youtube(const std::string& id, int) { Video v; v.id = id; v.why = "not on this system"; return v; }
bool video_open(void*, const std::string&, uint32_t, bool) { return false; }
bool video_active() { return false; }
void video_play() {}
void video_pause() {}
void video_seek(uint32_t) {}
uint64_t video_frames() { return 0; }
void video_stop() {}
}  // namespace launcher::media_native
#endif
