// gr_agent_host (Windows): helper process of [gr.agent]. Reads the object's messages on stdin, writes
// its own on stdout and shows the conversation in a window with WebView2 (ui.html). Needs the WebView2
// runtime (part of Windows 11) and WebView2Loader.dll next to the executable.
//
//   gr_agent_host --dir <folder with ui.html, rules.json and system_prompt.txt>
//
// GR_AGENT_NO_WINDOW=1 never opens the window (used by the tests).

#include "agent_win.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

#include "WebView2.h"
#include "agent_app.h"

namespace {

using gragent::json;
namespace win = gragent::win;

constexpr UINT WM_TO_UI = WM_APP + 1, WM_SHOW = WM_APP + 2, WM_OPEN_URL = WM_APP + 3;

gragent::App* gApp = nullptr;
HWND gDispatch = nullptr;    // receives what other threads ask for
HWND gWindow = nullptr;
ICoreWebView2Controller* gController = nullptr;
ICoreWebView2* gWeb = nullptr;
std::string gResources;
bool gReady = false;         // the page has said "ready"
bool gStarting = false;      // the browser is being created
bool gNoWindow = false;
std::mutex gOutMutex;

// what the window remembers between runs: where it was and whether it stays above the others
struct Placement {
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w = 0, h = 0;
    bool pinned = true;
} gPlace;

std::string placementFile() { return gragent::appHome() + "/window.json"; }

void loadPlacement() {
    std::string text;
    if (!gragent::readFile(placementFile(), text)) return;
    const json j = json::parse(text, nullptr, false);
    if (!j.is_object()) return;
    auto number = [&](const char* key, int& v) {
        if (j.contains(key) && j[key].is_number()) v = j[key].get<int>();
    };
    number("x", gPlace.x);
    number("y", gPlace.y);
    number("width", gPlace.w);
    number("height", gPlace.h);
    if (j.contains("pinned") && j["pinned"].is_boolean()) gPlace.pinned = j["pinned"].get<bool>();
}

void savePlacement() {
    if (gWindow && !IsIconic(gWindow) && !IsZoomed(gWindow)) {
        RECT r;
        if (GetWindowRect(gWindow, &r)) {
            gPlace.x = r.left;
            gPlace.y = r.top;
            gPlace.w = r.right - r.left;
            gPlace.h = r.bottom - r.top;
        }
    }
    json j = {{"pinned", gPlace.pinned}};
    if (gPlace.w > 0) j.update({{"x", gPlace.x}, {"y", gPlace.y}, {"width", gPlace.w}, {"height", gPlace.h}});
    gragent::writeFile(placementFile(), j.dump(1));
}

void writeToPd(const std::vector<std::string>& fields) {
    const std::string line = gragent::encodeLine(fields);
    std::lock_guard<std::mutex> lock(gOutMutex);
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    size_t done = 0;
    DWORD n = 0;
    while (done < line.size() && WriteFile(out, line.data() + done, static_cast<DWORD>(line.size() - done), &n, nullptr) && n > 0)
        done += n;
}

void toPage(const std::string& script) {
    if (gWeb && gReady) gWeb->ExecuteScript(win::widen(script).c_str(), nullptr);
}

void applyPin() {
    if (!gWindow) return;
    SetWindowPos(gWindow, gPlace.pinned ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    toPage(std::string("window.gragent && window.gragent.receive({type:'pin',pinned:") + (gPlace.pinned ? "true" : "false") + "})");
}

void fitBrowser() {
    if (!gController || !gWindow) return;
    RECT r;
    GetClientRect(gWindow, &r);
    gController->put_Bounds(r);
}

// a message of the page
void fromPage(const std::string& text) {
    const json m = json::parse(text, nullptr, false);
    if (!m.is_object() || !gApp) return;
    const std::string op = gragent::str(m, "op");
    if (op == "pin") {
        gPlace.pinned = !m.contains("value") || !m["value"].is_boolean() || m["value"].get<bool>();
        applyPin();
        savePlacement();
        return;
    }
    if (op == "ready") gReady = true;
    gApp->fromUi(m);
    if (op == "ready") applyPin();
}

// Generic COM callback: Invoke(args...) calls the std::function
template <class I, class... A>
struct Handler final : I {
    std::function<HRESULT(A...)> fn;
    std::atomic<ULONG> ref{1};
    IID iid;
    Handler(const wchar_t* guid, std::function<HRESULT(A...)> f) : fn(std::move(f)) { CLSIDFromString(guid, &iid); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** o) override {
        if (IsEqualIID(r, iid) || IsEqualIID(r, IID_IUnknown)) {
            *o = static_cast<I*>(this);
            AddRef();
            return S_OK;
        }
        *o = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --ref;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE Invoke(A... a) override { return fn(a...); }
};

void noBrowser(const std::string& why) {
    gStarting = false;
    writeToPd({"status", "error", why + ": install the Microsoft Edge WebView2 Runtime, or use the message mode python"});
    if (gWindow) ShowWindow(gWindow, SW_HIDE);
}

void onBrowser(ICoreWebView2Controller* controller) {
    gStarting = false;
    gController = controller;
    gController->AddRef();
    gController->get_CoreWebView2(&gWeb);
    ICoreWebView2Settings* settings = nullptr;
    if (SUCCEEDED(gWeb->get_Settings(&settings)) && settings) {
        settings->put_AreDevToolsEnabled(FALSE);
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_IsZoomControlEnabled(TRUE);
        settings->Release();
    }
    EventRegistrationToken token;
    // the page never leaves ui.html (loaded as a string: "about:" or "data:")
    auto* navigation = new Handler<ICoreWebView2NavigationStartingEventHandler, ICoreWebView2*,
                                   ICoreWebView2NavigationStartingEventArgs*>(
        L"{9adbe429-f36d-432b-9ddc-f8881fbd76e3}",
        [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            LPWSTR uri = nullptr;
            if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                const std::string u = win::narrow(uri);
                CoTaskMemFree(uri);
                if (u.rfind("about:", 0) != 0 && u.rfind("data:", 0) != 0) args->put_Cancel(TRUE);
            }
            return S_OK;
        });
    gWeb->add_NavigationStarting(navigation, &token);
    navigation->Release();
    // nor opens windows
    auto* popup = new Handler<ICoreWebView2NewWindowRequestedEventHandler, ICoreWebView2*,
                              ICoreWebView2NewWindowRequestedEventArgs*>(
        L"{d4c185fe-c81c-4989-97af-2d3fa7ab5651}",
        [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            args->put_Handled(TRUE);
            return S_OK;
        });
    gWeb->add_NewWindowRequested(popup, &token);
    popup->Release();
    auto* message = new Handler<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2*,
                                ICoreWebView2WebMessageReceivedEventArgs*>(
        L"{57213f19-00e6-49fa-8e07-898ea01ecbd2}",
        [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            LPWSTR s = nullptr;
            if (SUCCEEDED(args->TryGetWebMessageAsString(&s)) && s) {
                const std::string text = win::narrow(s);
                CoTaskMemFree(s);
                fromPage(text);
            }
            return S_OK;
        });
    gWeb->add_WebMessageReceived(message, &token);
    message->Release();
    fitBrowser();
    gController->put_IsVisible(TRUE);
    std::string html;
    if (!gragent::readFile(gResources + "/ui.html", html)) html = "<p>ui.html not found</p>";
    gWeb->NavigateToString(win::widen(html).c_str());
    gController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

std::wstring exeDir() {
    wchar_t p[32768];
    const DWORD n = GetModuleFileNameW(nullptr, p, 32768);
    const std::wstring s(p, n);
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

void createBrowser() {
    if (gController || gStarting) return;
    gStarting = true;
    using Create = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                            ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    const HMODULE loader = LoadLibraryW((exeDir() + L"\\WebView2Loader.dll").c_str());
    auto create = loader ? reinterpret_cast<Create>(reinterpret_cast<void*>(
                               GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions")))
                         : nullptr;
    if (!create) {
        noBrowser("WebView2Loader.dll was not found next to gr_agent_host.exe");
        return;
    }
    const std::wstring data = win::widen(win::getEnv("LOCALAPPDATA") + "\\gramsci\\agent-webview2");
    SHCreateDirectoryExW(nullptr, data.c_str(), nullptr);
    auto* environment = new Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT,
                                    ICoreWebView2Environment*>(
        L"{4e8a3389-c9d8-4bd2-b6b5-124fee6cc14d}", [](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(hr) || !env) {
                noBrowser("the WebView2 runtime is not available");
                return S_OK;
            }
            auto* controller = new Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT,
                                           ICoreWebView2Controller*>(
                L"{6c4819f3-c9b7-4260-8127-c9f5bde7f68c}", [](HRESULT hr2, ICoreWebView2Controller* c) -> HRESULT {
                    if (FAILED(hr2) || !c) noBrowser("the window of WebView2 could not be created");
                    else onBrowser(c);
                    return S_OK;
                });
            env->CreateCoreWebView2Controller(gWindow, controller);
            controller->Release();
            return S_OK;
        });
    const HRESULT hr = create(nullptr, data.c_str(), nullptr, environment);
    environment->Release();
    if (FAILED(hr)) noBrowser("the WebView2 runtime is not available");
}

UINT dpiOf() {
    using Fn = UINT(WINAPI*)();
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    auto fn = user ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(user, "GetDpiForSystem"))) : nullptr;
    return fn ? fn() : 96;
}

LRESULT CALLBACK windowProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SIZE:
        fitBrowser();
        return 0;
    case WM_MOVE:
        if (gController) gController->NotifyParentWindowPositionChanged();
        return 0;
    case WM_SETFOCUS:
        if (gController) gController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(l);
        info->ptMinTrackSize = {MulDiv(360, static_cast<int>(dpiOf()), 96), MulDiv(360, static_cast<int>(dpiOf()), 96)};
        return 0;
    }
    case 0x02E0: {   // WM_DPICHANGED
        const RECT* r = reinterpret_cast<const RECT*>(l);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_EXITSIZEMOVE:
        savePlacement();
        return 0;
    case WM_CLOSE:   // closing only hides: the conversation goes on
        savePlacement();
        ShowWindow(h, SW_HIDE);
        return 0;
    default:
        return DefWindowProcW(h, m, w, l);
    }
}

void show() {
    if (gNoWindow) return;
    if (!gWindow) {
        const int dpi = static_cast<int>(dpiOf());
        int width = gPlace.w > 0 ? gPlace.w : MulDiv(560, dpi, 96);
        int height = gPlace.h > 0 ? gPlace.h : MulDiv(680, dpi, 96);
        int x = gPlace.x, y = gPlace.y;
        // a remembered place on a monitor that is gone
        const RECT r{x, y, x + width, y + height};
        if (gPlace.w <= 0 || !MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) x = y = CW_USEDEFAULT;
        WNDCLASSW c{};
        c.lpfnWndProc = windowProc;
        c.hInstance = GetModuleHandleW(nullptr);
        c.lpszClassName = L"GramsciAgentWindow";
        c.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        c.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
        c.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassW(&c);
        gWindow = CreateWindowExW(0, c.lpszClassName, L"gr.agent", WS_OVERLAPPEDWINDOW, x, y, width, height, nullptr, nullptr,
                                  c.hInstance, nullptr);
        if (!gWindow) return;
    }
    ShowWindow(gWindow, IsIconic(gWindow) ? SW_RESTORE : SW_SHOW);
    applyPin();
    SetForegroundWindow(gWindow);
    createBrowser();
    if (gController) {
        gController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        toPage("window.gragent && window.gragent.focus()");
    }
}

LRESULT CALLBACK dispatchProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_SHOW) {
        show();
        return 0;
    }
    if (m == WM_TO_UI || m == WM_OPEN_URL) {
        std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(l));
        if (m == WM_OPEN_URL) {
            // only web pages: anything else could start a program
            if (text->rfind("https://", 0) == 0 || text->rfind("http://", 0) == 0)
                ShellExecuteW(nullptr, L"open", win::widen(*text).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (gReady) {   // a snapshot is sent when the page is ready
            const json message = json::parse(*text, nullptr, false);
            if (message.is_object() && gragent::str(message, "type") == "snapshot" && gWindow)
                SetWindowTextW(gWindow, win::widen("gr.agent - " + gragent::str(message, "patch")).c_str());
            toPage("window.gragent.receive(" + *text + ")");
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void post(UINT message, const std::string& text) {
    auto* copy = new std::string(text);
    if (!PostMessageW(gDispatch, message, 0, reinterpret_cast<LPARAM>(copy))) delete copy;
}

// the object's messages; the helper ends with its standard input (Pd closed or crashed)
void readPd() {
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    std::string pending;
    char buf[4096];
    DWORD n = 0;
    bool quit = false;
    while (!quit && ReadFile(in, buf, sizeof buf, &n, nullptr) && n > 0) {
        pending.append(buf, n);
        size_t nl;
        while (!quit && (nl = pending.find('\n')) != std::string::npos) {
            const auto fields = gragent::decodeLine(pending.substr(0, nl));
            pending.erase(0, nl + 1);
            if (fields[0] == "quit") quit = true;
            else gApp->fromPd(fields);
        }
    }
    gApp->shutdown();   // also stops a running AI process
    ExitProcess(0);
}

}  // namespace

int main() {
    std::string dir;
    int count = 0;
    if (wchar_t** args = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = 1; i + 1 < count; ++i)
            if (std::wstring(args[i]) == L"--dir") dir = win::forwardSlashes(win::narrow(args[i + 1]));
        LocalFree(args);
    }
    if (dir.empty()) {
        fprintf(stderr, "usage: gr_agent_host --dir <resources>\n");
        return 2;
    }
    const std::string quiet = win::getEnv("GR_AGENT_NO_WINDOW");
    gNoWindow = !quiet.empty() && quiet != "0";
    gResources = dir;

    if (const HMODULE user = GetModuleHandleW(L"user32.dll")) {
        using Fn = BOOL(WINAPI*)(HANDLE);
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(user, "SetProcessDpiAwarenessContext"))))
            fn(reinterpret_cast<HANDLE>(-4));   // per monitor, version 2
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSW c{};
    c.lpfnWndProc = dispatchProc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"GramsciAgentDispatch";
    RegisterClassW(&c);
    gDispatch = CreateWindowExW(0, c.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, c.hInstance, nullptr);
    if (!gDispatch) return 1;

    gragent::App::Hooks hooks;
    hooks.toPd = writeToPd;
    hooks.toUi = [](const json& m) { post(WM_TO_UI, m.dump(-1, ' ', false, json::error_handler_t::replace)); };
    hooks.openUrl = [](const std::string& url) { post(WM_OPEN_URL, url); };
    hooks.showWindow = [] { PostMessageW(gDispatch, WM_SHOW, 0, 0); };
    gApp = new gragent::App(dir, hooks);
    loadPlacement();

    std::thread(readPd).detach();

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}
