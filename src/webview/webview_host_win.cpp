/**
 * @file webview_host_win.cpp
 * @brief Helper process of [gr.webview] on Windows: WebView2 (Edge) with frame capture
 *
 * Same protocol as webview_host.mm (macOS): commands as lines on stdin (URL, FILE, HTML, JS, BACK, FORWARD,
 * RELOAD, SIZE, FPS, OUT, MOUSE, POPOUT, SYNC_POPOUT, FULLSCREEN, QUIT), replies on stdout (URL, TITLE, OUTLET) and
 * BGRA frames in shared memory (webview_shm.h). Capture through CapturePreview (PNG) decoded with WIC.
 * The audio of @in/@out goes through the rings in shared memory (gr_audio_tap.h). POPOUT moves the view into a
 * normal top-level window (F11 or the system menu toggle fullscreen, Esc leaves it, Ctrl+W closes it).
 *
 * Usage: webview_host <width> <height> <memory_name> <fps> [<audio in> <audio out>]
 * WebView2Loader.dll sits next to this executable. Requires the WebView2 runtime (Windows 11 already has it).
 */
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "WebView2.h"
#include "gr_params.h"
#include "webview_shm.h"
#include "gr_audio_tap.h"

namespace {

constexpr UINT WM_GR_COMMAND = WM_APP + 1;
constexpr UINT_PTR kTimerId = 1;

WebViewShmHeader* gShm = nullptr;
int gAudioIn = 0, gAudioOut = 0;                   // @in, @out
WebViewAudioRing* gRingOut = nullptr;              // page to Pure Data
WebViewAudioRing* gRingIn = nullptr;               // Pure Data to page
constexpr UINT_PTR kAudioTimerId = 2;
uint64_t gLastHash = 0;
uint32_t gLastW = 0, gLastH = 0;
int gOutW = 0, gOutH = 0;                  // output size of the pixels (0 = same as the page)
bool gHaveFrame = false;
std::chrono::steady_clock::time_point gLastPublish;

HWND gWnd = nullptr;
HWND gExtWnd = nullptr;                    // external window (POPOUT), created on first use
bool gPopout = false;                      // the view lives in gExtWnd
bool gSyncPopout = false;                  // while popped out, keep publishing frames to the patch
bool gFullscreen = false;
std::wstring gHtmlFile;                    // the page of the last HTML command (a temporary file)
LONG_PTR gSavedStyle = 0;
WINDOWPLACEMENT gSavedPlace{};
int gViewW = 320, gViewH = 180;
double gFps = 24.0;
bool gReady = false;
bool gSnapshotInFlight = false;
std::deque<std::string> gPending;          // commands received before WebView2 is ready

IWICImagingFactory* gWic = nullptr;
ICoreWebView2Environment* gEnv = nullptr;
ICoreWebView2Controller* gController = nullptr;
ICoreWebView2* gWeb = nullptr;

int clampDim(int v, int hi) { return std::min(std::max(32, v), hi); }

std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string narrow(const wchar_t* w) {
    if (!w || !*w) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.resize(static_cast<size_t>(std::max(n, 1)) - 1);
    return s;
}

void writeOut(const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

// Generic COM callback: Invoke(args...) calls the std::function
template <class I, class... A>
struct Handler final : I {
    std::function<HRESULT(A...)> fn;
    std::atomic<ULONG> ref{1};
    IID iid;
    Handler(const wchar_t* guid, std::function<HRESULT(A...)> f) : fn(std::move(f)) { CLSIDFromString(guid, &iid); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** o) override {
        if (IsEqualIID(r, iid) || IsEqualIID(r, IID_IUnknown)) { *o = static_cast<I*>(this); AddRef(); return S_OK; }
        *o = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG n = --ref; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE Invoke(A... a) override { return fn(a...); }
};

// window.pd / window.max bridge (same API as the macOS host); the message to Pd is already formatted ("OUTLET F:1 S:x")
const char* const kBridgeJS = R"JS(
window.pd = {
  _handlers: [],
  _post: function(args) {
    var t = [];
    for (var i = 0; i < args.length; i++) {
      var a = args[i];
      if (typeof a === 'number' || typeof a === 'boolean') { var n = Number(a); if (isFinite(n)) t.push('F:' + n); }
      else if (typeof a === 'string') t.push('S:' + a.replace(/\n/g, ' ').replace(/ /g, '_'));
    }
    window.chrome.webview.postMessage('OUTLET ' + t.join(' '));
  },
  send: function() { this._post(Array.prototype.slice.call(arguments)); },
  outlet: function() { this._post(Array.prototype.slice.call(arguments)); },
  onMessage: function(fn) { this._handlers.push(fn); },
  _dispatch: function(sel, args) {
    for (var i = 0; i < this._handlers.length; i++) {
      try { this._handlers[i].apply(null, [sel].concat(args)); } catch(e) {}
    }
    if (window.max && window.max._inlets && window.max._inlets[sel]) {
      try { window.max._inlets[sel].apply(null, args); } catch(e) {}
    }
  },
  _synthMouse: function(type, x, y, buttons) {
    var el = document.elementFromPoint(x, y) || document.body || document.documentElement;
    if (!el) return;
    var opts = {bubbles: true, cancelable: true, clientX: x, clientY: y, screenX: x, screenY: y, button: 0, buttons: buttons};
    try { el.dispatchEvent(new PointerEvent(type.replace('mouse', 'pointer'), opts)); } catch(e) {}
    try { el.dispatchEvent(new MouseEvent(type, opts)); } catch(e) {}
    if (type === 'mousedown') {
      if (el.focus) el.focus();
    } else if (type === 'mouseup') {
      try { el.dispatchEvent(new MouseEvent('click', opts)); } catch(e) {}
    }
  }
};
window.max = {
  _inlets: {},
  outlet: function() { window.pd._post(Array.prototype.slice.call(arguments)); },
  bindInlet: function(name, fn) { this._inlets[name] = fn; }
};
)JS";

// ----------------------------------------------------------------------------- captura
void publishFrame(IStream* png) {
    if (!gShm || !gWic) return;
    const int snapW = gOutW > 0 ? gOutW : gViewW;
    const int snapH = gOutH > 0 ? gOutH : gViewH;
    LARGE_INTEGER zero{};
    png->Seek(zero, STREAM_SEEK_SET, nullptr);
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    if (SUCCEEDED(gWic->CreateDecoderFromStream(png, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame))) {
        UINT fw = 0, fh = 0;
        frame->GetSize(&fw, &fh);
        IWICBitmapSource* src = frame;
        if (static_cast<int>(fw) != snapW || static_cast<int>(fh) != snapH) {
            if (SUCCEEDED(gWic->CreateBitmapScaler(&scaler)) &&
                SUCCEEDED(scaler->Initialize(frame, static_cast<UINT>(snapW), static_cast<UINT>(snapH), WICBitmapInterpolationModeFant)))
                src = scaler;
        }
        if (SUCCEEDED(gWic->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            const uint32_t slot = 1 - (gShm->active_slot & 1);
            uint8_t* px = webviewShmPixels(gShm, slot);
            const size_t bytes = static_cast<size_t>(snapW) * snapH * 4;
            if (SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(snapW) * 4, static_cast<UINT>(bytes), px))) {
                ok = true;
                const uint64_t h64 = webviewHashPixels(px, bytes);
                if (!(gHaveFrame && h64 == gLastHash && static_cast<uint32_t>(snapW) == gLastW && static_cast<uint32_t>(snapH) == gLastH)) {
                    gHaveFrame = true;
                    gLastHash = h64;
                    gLastW = static_cast<uint32_t>(snapW);
                    gLastH = static_cast<uint32_t>(snapH);
                    gShm->width = gLastW;
                    gShm->height = gLastH;
                    gShm->stride = gLastW * 4;
                    gShm->active_slot = slot;
                    gShm->frame_hash = h64;
                    gLastPublish = std::chrono::steady_clock::now();
                    gShm->seq.store(gShm->seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
                }
            }
        }
    }
    (void)ok;
    if (conv) conv->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
}

void captureFrame() {
    if (gSnapshotInFlight || !gWeb || !gShm || !gReady) return;
    if (gPopout && !gSyncPopout) return;          // the patch keeps the last frame
    const uint32_t curSeq = gShm->seq.load(std::memory_order_relaxed);
    const uint32_t ackSeq = gShm->ack_seq.load(std::memory_order_acquire);
    if (curSeq != ackSeq) {                       // the external has not consumed the last frame yet
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - gLastPublish).count();
        if (ms < 250) return;
    }
    IStream* stream = SHCreateMemStream(nullptr, 0);
    if (!stream) return;
    gSnapshotInFlight = true;
    auto* done = new Handler<ICoreWebView2CapturePreviewCompletedHandler, HRESULT>(
        L"{697e05e9-3d8f-45fa-96f4-8ffe1ededaf5}", [stream](HRESULT hr) -> HRESULT {
            if (SUCCEEDED(hr)) publishFrame(stream);
            stream->Release();
            gSnapshotInFlight = false;
            return S_OK;
        });
    if (FAILED(gWeb->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream, done))) {
        stream->Release();
        gSnapshotInFlight = false;
    }
    done->Release();
}

void startTimer() {
    SetTimer(gWnd, kTimerId, static_cast<UINT>(std::max(1.0, 1000.0 / std::max(2.0, gFps))), nullptr);
}

void applyBounds() {
    if (gWnd) SetWindowPos(gWnd, nullptr, 0, 0, gViewW, gViewH, SWP_NOZORDER | SWP_NOACTIVATE);
    if (gController && !gPopout) {
        RECT r{0, 0, gViewW, gViewH};
        gController->put_Bounds(r);
    }
}


// ----------------------------------------------------------------------------- external window (POPOUT)
constexpr UINT WM_GR_EXT = WM_APP + 2;             // wParam: 1 toggle fullscreen, 2 leave fullscreen, 3 close
constexpr UINT kMenuFullscreen = 0x0F10;           // system menu item (multiple of 16)

void setRasterScale(double scale) {
    if (!gController) return;
    IUnknown* unk = nullptr;
    static const IID kController3 = {0xf9614724, 0x5d2b, 0x41dc, {0xae, 0xf7, 0x73, 0xd6, 0x2b, 0x51, 0x54, 0x3b}};
    if (SUCCEEDED(gController->QueryInterface(kController3, reinterpret_cast<void**>(&unk))) && unk) {
        static_cast<ICoreWebView2Controller3*>(unk)->put_RasterizationScale(scale);
        unk->Release();
    }
}

void fitToExtWindow() {
    if (!gController || !gExtWnd || !gPopout) return;
    RECT r;
    GetClientRect(gExtWnd, &r);
    gController->put_Bounds(r);
}

void setFullscreen(bool on) {
    if (!gExtWnd || on == gFullscreen) return;
    if (on) {
        gSavedStyle = GetWindowLongPtrW(gExtWnd, GWL_STYLE);
        gSavedPlace.length = sizeof gSavedPlace;
        GetWindowPlacement(gExtWnd, &gSavedPlace);
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(gExtWnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(gExtWnd, GWL_STYLE, gSavedStyle & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW));
        SetWindowPos(gExtWnd, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(gExtWnd, GWL_STYLE, gSavedStyle);
        SetWindowPlacement(gExtWnd, &gSavedPlace);
        SetWindowPos(gExtWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    gFullscreen = on;
    if (on) SetForegroundWindow(gExtWnd);
    fitToExtWindow();
}

void closePopout() {
    if (!gPopout) return;
    setFullscreen(false);
    if (gExtWnd) ShowWindow(gExtWnd, SW_HIDE);
    gPopout = false;
    if (gController) {
        gController->put_ParentWindow(gWnd);
        setRasterScale(1.0);
    }
    applyBounds();
}

LRESULT CALLBACK extWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SIZE:
        fitToExtWindow();
        return 0;
    case WM_SETFOCUS:
        if (gController) gController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_SYSCOMMAND:
        if ((w & 0xFFF0) == kMenuFullscreen) { setFullscreen(!gFullscreen); return 0; }
        break;
    case WM_GR_EXT:
        if (w == 1) setFullscreen(!gFullscreen);
        else if (w == 2) setFullscreen(false);
        else if (w == 3) closePopout();
        return 0;
    case WM_CLOSE:                       // closing only hides it: the view goes back to the patch
        closePopout();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(h, m, w, l);
}

void ensureExtWindow() {
    if (gExtWnd) return;
    WNDCLASSW wc{};
    wc.lpfnWndProc = extWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GramsciWebViewExt";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    RegisterClassW(&wc);
    gExtWnd = CreateWindowExW(0, wc.lpszClassName, L"gr.webview", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 960, 640,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!gExtWnd) return;
    if (HMENU sys = GetSystemMenu(gExtWnd, FALSE)) {
        AppendMenuW(sys, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(sys, MF_STRING, kMenuFullscreen, L"Fullscreen\tF11");
    }
}

void openPopout() {
    if (!gController) return;
    ensureExtWindow();
    if (!gExtWnd) return;
    if (!gPopout) {
        gPopout = true;
        gController->put_ParentWindow(gExtWnd);
        const UINT dpi = GetDpiForWindow(gExtWnd);
        setRasterScale(dpi ? dpi / 96.0 : 1.0);
        fitToExtWindow();
    }
    ShowWindow(gExtWnd, SW_SHOW);
    // a helper process may not take the foreground directly: the topmost toggle brings the window up
    SetWindowPos(gExtWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetWindowPos(gExtWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetForegroundWindow(gExtWnd);
    gController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

// ----------------------------------------------------------------------------- comandos
std::string fileUrl(const std::string& path) {
    std::string p = path;
    for (char& c : p) if (c == '\\') c = '/';
    std::string out = "file:///";
    if (!p.empty() && p[0] == '/') p.erase(0, 1);
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : p) {
        if (std::isalnum(c) || std::strchr("-_.~/:", c)) out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

void handleCommand(const std::string& line) {
    if (!gReady || !gWeb) { gPending.push_back(line); return; }
    auto starts = [&](const char* p) { return line.rfind(p, 0) == 0; };
    if (starts("URL ")) {
        gWeb->Navigate(widen(line.substr(4)).c_str());
    } else if (starts("FILE ")) {
        gWeb->Navigate(widen(fileUrl(line.substr(5))).c_str());
    } else if (starts("HTML ")) {
        // through a file: a page loaded as a string has no secure context, and AudioWorklet needs one
        wchar_t tmp[MAX_PATH] = L"";
        const DWORD n = GetTempPathW(MAX_PATH, tmp);
        std::wstring path = std::wstring(tmp, n) + L"gramsci-webview-" + std::to_wstring(GetCurrentProcessId()) + L".html";
        const std::string html = line.substr(5);
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        DWORD wrote = 0;
        const bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, html.data(), static_cast<DWORD>(html.size()), &wrote, nullptr) && wrote == html.size();
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        if (ok) { gHtmlFile = path; gWeb->Navigate(widen(fileUrl(narrow(path.c_str()))).c_str()); }
        else gWeb->NavigateToString(widen(html).c_str());
    } else if (line == "BACK") {
        BOOL can = FALSE; gWeb->get_CanGoBack(&can); if (can) gWeb->GoBack();
    } else if (line == "FORWARD") {
        BOOL can = FALSE; gWeb->get_CanGoForward(&can); if (can) gWeb->GoForward();
    } else if (line == "RELOAD") {
        gWeb->Reload();
    } else if (starts("JS ")) {
        gWeb->ExecuteScript(widen(line.substr(3)).c_str(), nullptr);
    } else if (starts("SIZE ")) {
        int w = 0, h = 0;
        if (std::sscanf(line.c_str() + 5, "%d %d", &w, &h) == 2) {
            gViewW = clampDim(w, static_cast<int>(GRAMSCI_WEBVIEW_MAX_W));
            gViewH = clampDim(h, static_cast<int>(GRAMSCI_WEBVIEW_MAX_H));
            applyBounds();
        }
    } else if (starts("FPS ")) {
        gFps = std::max(2.0, std::atof(line.c_str() + 4));
        startTimer();
    } else if (starts("OUT ")) {
        int w = 0, h = 0;
        if (std::sscanf(line.c_str() + 4, "%d %d", &w, &h) == 2) {
            gOutW = w > 0 ? clampDim(w, static_cast<int>(GRAMSCI_WEBVIEW_MAX_W)) : 0;
            gOutH = h > 0 ? clampDim(h, static_cast<int>(GRAMSCI_WEBVIEW_MAX_H)) : 0;
        }
    } else if (starts("MOUSE ")) {
        char type[32]{};
        float x = 0.0f, y = 0.0f;
        int buttons = 0;
        if (std::sscanf(line.c_str() + 6, "%31s %f %f %d", type, &x, &y, &buttons) == 4) {
            char js[256];
            std::snprintf(js, sizeof js, "if(window.pd && window.pd._synthMouse) window.pd._synthMouse('%s', %f, %f, %d);", type, x, y, buttons);
            gWeb->ExecuteScript(widen(js).c_str(), nullptr);
        }
    } else if (starts("POPOUT ")) {
        if (std::atoi(line.c_str() + 7)) openPopout();
        else closePopout();
    } else if (starts("SYNC_POPOUT ")) {
        gSyncPopout = std::atoi(line.c_str() + 12) != 0;
    } else if (starts("FULLSCREEN ")) {
        const bool want = std::atoi(line.c_str() + 11) != 0;
        if (want && !gPopout) openPopout();
        if (gPopout) setFullscreen(want);
    } else if (line == "QUIT") {
        PostQuitMessage(0);
    }
}

// ----------------------------------------------------------------------------- page audio (@out N, @in N)
const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const uint8_t* d, size_t n) {
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t(d[i]) << 16) | (i + 1 < n ? uint32_t(d[i + 1]) << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += kB64[(v >> 18) & 63];
        o += kB64[(v >> 12) & 63];
        o += i + 1 < n ? kB64[(v >> 6) & 63] : '=';
        o += i + 2 < n ? kB64[v & 63] : '=';
    }
    return o;
}

std::vector<uint8_t> base64Decode(const char* s, size_t n) {
    static int8_t map[256];
    static bool init = false;
    if (!init) {
        std::memset(map, -1, sizeof map);
        for (int i = 0; i < 64; ++i) map[static_cast<uint8_t>(kB64[i])] = static_cast<int8_t>(i);
        init = true;
    }
    std::vector<uint8_t> out;
    out.reserve(n / 4 * 3);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; ++i) {
        const int v = map[static_cast<uint8_t>(s[i])];
        if (v < 0) continue;                           // padding and anything else
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

// "AUDIO <id> <rate> <base64>": one block of interleaved floats from a page. Only one source at a time is
// written: the first to play, until it has been quiet for half a second.
void writeAudio(const std::string& line) {
    static std::string source;
    static std::chrono::steady_clock::time_point last;
    if (!gRingOut || gAudioOut <= 0) return;
    const size_t a = line.find(' '), b = line.find(' ', a + 1), c = line.find(' ', b + 1);
    if (a == std::string::npos || b == std::string::npos || c == std::string::npos) return;
    const std::string id = line.substr(a + 1, b - a - 1);
    const double rate = std::atof(line.c_str() + b + 1);
    const auto now = std::chrono::steady_clock::now();
    if (!source.empty() && source != id && now - last < std::chrono::milliseconds(500)) return;
    source = id;
    last = now;
    const std::vector<uint8_t> data = base64Decode(line.c_str() + c + 1, line.size() - c - 1);
    const size_t ch = static_cast<size_t>(gAudioOut);
    const size_t frames = data.size() / (ch * sizeof(float));
    if (frames == 0 || frames > GRAMSCI_WEBVIEW_AUDIO_FRAMES || rate < 1000.0) return;
    const uint64_t w = gRingOut->written.load(std::memory_order_relaxed);
    for (size_t i = 0; i < frames; ++i) {
        const size_t at = ((w + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * ch;
        std::memcpy(&gRingOut->data[at], data.data() + i * ch * sizeof(float), ch * sizeof(float));
    }
    gRingOut->channels.store(static_cast<uint32_t>(ch), std::memory_order_relaxed);
    gRingOut->rate.store(static_cast<uint32_t>(rate), std::memory_order_relaxed);
    gRingOut->written.store(w + frames, std::memory_order_release);
}

// Hands the frames Pure Data wrote since the last call to the page.
void pumpAudioIn() {
    static uint64_t readPos = 0;
    if (!gRingIn || gAudioIn <= 0 || !gWeb || !gReady) return;
    const size_t ch = static_cast<size_t>(gAudioIn);
    const uint64_t written = gRingIn->written.load(std::memory_order_acquire);
    const uint32_t rate = gRingIn->rate.load(std::memory_order_relaxed);
    if (!rate || gRingIn->channels.load(std::memory_order_relaxed) != ch) return;
    if (written < readPos || written - readPos > GRAMSCI_WEBVIEW_AUDIO_FRAMES / 2) readPos = written;
    const size_t frames = static_cast<size_t>(written - readPos);
    if (!frames) return;
    std::vector<float> block(frames * ch);
    for (size_t i = 0; i < frames; ++i) {
        const size_t at = ((readPos + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * ch;
        std::memcpy(&block[i * ch], &gRingIn->data[at], ch * sizeof(float));
    }
    readPos = written;
    const std::string js = "window.__grAudioIn && window.__grAudioIn('" +
                           base64Encode(reinterpret_cast<const uint8_t*>(block.data()), block.size() * sizeof(float)) + "', " +
                           std::to_string(rate) + ")";
    gWeb->ExecuteScript(widen(js).c_str(), nullptr);
}

// ----------------------------------------------------------------------------- WebView2
void onControllerReady(ICoreWebView2Controller* ctrl) {
    gController = ctrl;
    gController->AddRef();
    gController->get_CoreWebView2(&gWeb);
    // 1:1 pixels (no monitor scaling) and visible
    gController->put_IsVisible(TRUE);
    {
        IUnknown* unk = nullptr;
        static const IID kController3 = {0xf9614724, 0x5d2b, 0x41dc, {0xae, 0xf7, 0x73, 0xd6, 0x2b, 0x51, 0x54, 0x3b}};
        if (SUCCEEDED(gController->QueryInterface(kController3, reinterpret_cast<void**>(&unk))) && unk) {
            auto* c3 = static_cast<ICoreWebView2Controller3*>(unk);
            c3->put_ShouldDetectMonitorScaleChanges(FALSE);
            c3->put_RasterizationScale(1.0);
            c3->Release();
        }
    }
    applyBounds();
    ICoreWebView2Settings* settings = nullptr;
    if (SUCCEEDED(gWeb->get_Settings(&settings)) && settings) {
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        settings->put_IsBuiltInErrorPageEnabled(TRUE);
        settings->Release();
    }

    std::string js = kBridgeJS;
    js += GR_PARAMS_JS;
    gWeb->AddScriptToExecuteOnDocumentCreated(widen(js).c_str(), nullptr);
    if (gAudioIn > 0 || gAudioOut > 0) {
        const std::string conf = "window.__grAudio = {in: " + std::to_string(gAudioIn) + ", out: " + std::to_string(gAudioOut) + "};";
        gWeb->AddScriptToExecuteOnDocumentCreated(widen(conf).c_str(), nullptr);
        gWeb->AddScriptToExecuteOnDocumentCreated(widen(GR_AUDIO_TAP_JS).c_str(), nullptr);
    }

    EventRegistrationToken tok;
    auto* nav = new Handler<ICoreWebView2NavigationCompletedEventHandler, ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*>(
        L"{d33a35bf-1c49-4f98-93ab-006e0533fe1c}", [](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
            LPWSTR src = nullptr;
            if (SUCCEEDED(sender->get_Source(&src)) && src) {
                writeOut("URL " + narrow(src));
                CoTaskMemFree(src);
            }
            LPWSTR title = nullptr;
            std::string t;
            if (SUCCEEDED(sender->get_DocumentTitle(&title)) && title) {
                t = narrow(title);
                CoTaskMemFree(title);
            }
            for (char& c : t) if (c == '\n' || c == '\r') c = ' ';
            writeOut("TITLE " + t);
            return S_OK;
        });
    gWeb->add_NavigationCompleted(nav, &tok);
    nav->Release();

    // keys of the external window: F11 fullscreen, Esc leaves it, Ctrl+W closes (the page gets everything else)
    auto* keys = new Handler<ICoreWebView2AcceleratorKeyPressedEventHandler, ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs*>(
        L"{b29c7e28-fa79-41a8-8e44-65811c76dcb2}", [](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* a) -> HRESULT {
            if (!gPopout || !gExtWnd) return S_OK;
            COREWEBVIEW2_KEY_EVENT_KIND kind{};
            UINT vk = 0;
            a->get_KeyEventKind(&kind);
            a->get_VirtualKey(&vk);
            if (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN) return S_OK;
            WPARAM op = 0;
            if (vk == VK_F11) op = 1;
            else if (vk == VK_ESCAPE && gFullscreen) op = 2;
            else if ((vk == 'W') && (GetKeyState(VK_CONTROL) & 0x8000)) op = 3;
            if (op) {
                a->put_Handled(TRUE);
                PostMessageW(gExtWnd, WM_GR_EXT, op, 0);
            }
            return S_OK;
        });
    gController->add_AcceleratorKeyPressed(keys, &tok);
    keys->Release();

    auto* msg = new Handler<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*>(
        L"{57213f19-00e6-49fa-8e07-898ea01ecbd2}", [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            LPWSTR s = nullptr;
            if (SUCCEEDED(args->TryGetWebMessageAsString(&s)) && s) {
                const std::string line = narrow(s);
                CoTaskMemFree(s);
                if (line.rfind("OUTLET", 0) == 0) writeOut(line);
                else if (line.rfind("AUDIO ", 0) == 0) writeAudio(line);
            }
            return S_OK;
        });
    gWeb->add_WebMessageReceived(msg, &tok);
    msg->Release();

    gReady = true;
    if (gAudioIn > 0) SetTimer(gWnd, kAudioTimerId, 20, nullptr);
    while (!gPending.empty()) {
        const std::string c = gPending.front();
        gPending.pop_front();
        handleCommand(c);
    }
    startTimer();
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER:
        if (w == kTimerId) captureFrame();
        else if (w == kAudioTimerId) pumpAudioIn();
        return 0;
    case WM_GR_COMMAND: {
        std::string* s = reinterpret_cast<std::string*>(l);
        handleCommand(*s);
        delete s;
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(h, m, w, l);
    }
}

void stdinReader() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    std::string buf;
    char tmp[4096];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(in, tmp, sizeof tmp, &got, nullptr) || got == 0) break;
        buf.append(tmp, got);
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            while (!line.empty() && line.back() == '\r') line.pop_back();
            PostMessageW(gWnd, WM_GR_COMMAND, 0, reinterpret_cast<LPARAM>(new std::string(line)));
            if (line == "QUIT") return;
        }
    }
    PostMessageW(gWnd, WM_GR_COMMAND, 0, reinterpret_cast<LPARAM>(new std::string("QUIT")));
}

std::wstring exeDir() {
    wchar_t p[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p, n);
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: webview_host <width> <height> <memory_name> <fps>\n");
        return 1;
    }
    _setmode(_fileno(stdout), _O_BINARY);
    gViewW = clampDim(std::atoi(argv[1]), static_cast<int>(GRAMSCI_WEBVIEW_MAX_W));
    gViewH = clampDim(std::atoi(argv[2]), static_cast<int>(GRAMSCI_WEBVIEW_MAX_H));
    gFps = std::max(2.0, std::atof(argv[4]));

    HANDLE map = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, argv[3]);
    if (!map) { std::fprintf(stderr, "OpenFileMapping falhou (%lu)\n", GetLastError()); return 1; }
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, GRAMSCI_WEBVIEW_SHM_BYTES);
    if (!base) { std::fprintf(stderr, "MapViewOfFile falhou (%lu)\n", GetLastError()); return 1; }
    gShm = static_cast<WebViewShmHeader*>(base);
    if (argc > 6) {
        gAudioIn = std::clamp(std::atoi(argv[5]), 0, static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS));
        gAudioOut = std::clamp(std::atoi(argv[6]), 0, static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS));
    }
    gRingOut = webviewShmAudio(base, 0);
    gRingIn = webviewShmAudio(base, 1);
    if (gShm->magic != GRAMSCI_WEBVIEW_SHM_MAGIC) {
        gShm->width = gShm->height = gShm->stride = gShm->active_slot = 0;
        gShm->frame_hash = 0;
        gShm->seq.store(0, std::memory_order_relaxed);
        gShm->ack_seq.store(0, std::memory_order_relaxed);
        gShm->magic = GRAMSCI_WEBVIEW_SHM_MAGIC;
    }
    gLastPublish = std::chrono::steady_clock::now();

    // monitor pixels without system scaling: window and capture stay at the requested size
    if (HMODULE u = GetModuleHandleW(L"user32.dll")) {
        using Fn = BOOL(WINAPI*)(HANDLE);
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(u, "SetProcessDpiAwarenessContext"))))
            fn(reinterpret_cast<HANDLE>(-4));   // PER_MONITOR_AWARE_V2
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&gWic)))) {
        std::fprintf(stderr, "WIC indisponivel\n");
        return 1;
    }

    // The window must be on screen (almost transparent): hidden or offscreen, requestAnimationFrame pauses
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GramsciWebViewHost";
    RegisterClassW(&wc);
    gWnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, wc.lpszClassName, L"gr.webview",
                           WS_POPUP, 0, 0, gViewW, gViewH, nullptr, nullptr, wc.hInstance, nullptr);
    if (!gWnd) { std::fprintf(stderr, "CreateWindow falhou\n"); return 1; }
    SetLayeredWindowAttributes(gWnd, 0, 3, LWA_ALPHA);
    ShowWindow(gWnd, SW_SHOWNOACTIVATE);

    // Keeps the page running even when covered by other windows; allows local files and autoplay
    SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS",
                            L"--disable-features=CalculateNativeWinOcclusion --disable-backgrounding-occluded-windows "
                            L"--disable-renderer-backgrounding --disable-background-timer-throttling "
                            L"--autoplay-policy=no-user-gesture-required --allow-file-access-from-files");

    using CreateEnvFn = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                                 ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    HMODULE loader = LoadLibraryW((exeDir() + L"\\WebView2Loader.dll").c_str());
    if (!loader) loader = LoadLibraryW(L"WebView2Loader.dll");
    auto createEnv = loader ? reinterpret_cast<CreateEnvFn>(reinterpret_cast<void*>(GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions"))) : nullptr;
    if (!createEnv) {
        writeOut("ERR WebView2Loader.dll not found next to webview_host.exe");
        return 2;
    }
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    const std::wstring userData = std::wstring(local) + L"\\gramsci\\webview2";
    SHCreateDirectoryExW(nullptr, userData.c_str(), nullptr);

    auto* envDone = new Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>(
        L"{4e8a3389-c9d8-4bd2-b6b5-124fee6cc14d}", [](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(hr) || !env) {
                { char m[200]; std::snprintf(m, sizeof m, "ERR WebView2 runtime not available (0x%08lx): install the Microsoft Edge WebView2 Runtime", static_cast<unsigned long>(hr)); writeOut(m); }
                PostQuitMessage(3);
                return S_OK;
            }
            gEnv = env;
            gEnv->AddRef();
            auto* ctrlDone = new Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>(
                L"{6c4819f3-c9b7-4260-8127-c9f5bde7f68c}", [](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT {
                    if (FAILED(hr2) || !ctrl) {
                        { char m[120]; std::snprintf(m, sizeof m, "ERR could not create the WebView2 (0x%08lx)", static_cast<unsigned long>(hr2)); writeOut(m); }
                        PostQuitMessage(3);
                        return S_OK;
                    }
                    onControllerReady(ctrl);
                    return S_OK;
                });
            gEnv->CreateCoreWebView2Controller(gWnd, ctrlDone);
            ctrlDone->Release();
            return S_OK;
        });
    const HRESULT hr = createEnv(nullptr, userData.c_str(), nullptr, envDone);
    envDone->Release();
    if (FAILED(hr)) {
        std::fprintf(stderr, "CreateCoreWebView2Environment falhou (0x%08lx)\n", static_cast<unsigned long>(hr));
        return 3;
    }

    std::thread(stdinReader).detach();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(gWnd, kTimerId);
    if (gController) gController->Close();
    if (!gHtmlFile.empty()) DeleteFileW(gHtmlFile.c_str());
    return 0;
}
