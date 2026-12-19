// Windows implementation of gr_keymon.h (see the header): a WH_GETMESSAGE hook on the interface
// thread of this process, installed only while typing. Consumed messages become WM_NULL.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <deque>
#include <mutex>
#ifndef GR_KEYMON_WIN
#define GR_KEYMON_WIN
#endif
#include "gr_keymon.h"

namespace {
std::mutex g_mutex;
std::deque<int> g_queue;
HHOOK g_hook = nullptr;
bool g_active = false;
bool g_text = false;
wchar_t g_high = 0;   // first half of a surrogate pair (interface thread only)

void push(int code) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_active) g_queue.push_back(code);
}

void pushUnit(wchar_t u) {
    if (u >= 0xD800 && u < 0xDC00) { g_high = u; return; }
    unsigned c = u;
    if (u >= 0xDC00 && u < 0xE000) {
        if (!g_high) return;
        c = 0x10000u + ((g_high - 0xD800u) << 10) + (u - 0xDC00u);
    }
    g_high = 0;
    if (c >= 32 && c != 127) push(static_cast<int>(c));
}

// true when the key press was taken
bool keyDown(const MSG& m, bool text) {
    const UINT vk = static_cast<UINT>(m.wParam);
    switch (vk) {
        case VK_SHIFT: case VK_CONTROL: case VK_MENU: case VK_CAPITAL: case VK_LWIN: case VK_RWIN:
        case VK_NUMLOCK: case VK_SCROLL: case VK_PROCESSKEY: case VK_PACKET:
            return false;
        default: break;
    }
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    if (ctrl && !alt) {   // Control+Alt is AltGr: it types characters
        if (!text) {          // Control + arrows: to the start / the end
            if (vk != VK_LEFT && vk != VK_RIGHT) return false;
            push(vk == VK_LEFT ? gr_keymon::Home : gr_keymon::End);
            return true;
        }
        if (vk == 'V') push(gr_keymon::Paste);
        else if (vk == 'A') push(gr_keymon::SelectAll);
        else if (vk == 'U' || vk == VK_BACK) push(gr_keymon::ClearLine);
        else return vk == 'Z' || vk == 'X' || vk == 'C';
        return true;
    }
    int special = 0;
    switch (vk) {
        case VK_RETURN: special = 10; break;
        case VK_ESCAPE: special = 27; break;
        case VK_BACK: special = 8; break;
        case VK_DELETE: special = text ? gr_keymon::ForwardDelete : 8; break;
        case VK_LEFT: special = gr_keymon::Left; break;
        case VK_RIGHT: special = gr_keymon::Right; break;
        case VK_UP: special = gr_keymon::Up; break;
        case VK_DOWN: special = gr_keymon::Down; break;
        case VK_HOME: special = gr_keymon::Home; break;
        case VK_END: special = gr_keymon::End; break;
        case VK_TAB: return true;
        default: break;
    }
    if (special) { push(special); return true; }
    BYTE state[256];
    if (!GetKeyboardState(state)) return false;
    wchar_t buf[8];
    const int n = ToUnicodeEx(vk, static_cast<UINT>((m.lParam >> 16) & 0xFF), state, buf, 8, 0, GetKeyboardLayout(0));
    if (n < 0) return true;   // dead key: composed with the next press
    if (n == 0) return false;
    for (int i = 0; i < n; ++i) {
        if (text) pushUnit(buf[i]);
        else if (buf[i] >= 32 && buf[i] < 127) push(static_cast<int>(buf[i]));
    }
    return true;
}

LRESULT CALLBACK hookProc(int code, WPARAM removal, LPARAM lp) {
    if (code == HC_ACTION && removal == PM_REMOVE) {
        bool active, text;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            active = g_active;
            text = g_text;
        }
        if (active) {
            MSG* m = reinterpret_cast<MSG*>(lp);
            bool taken = false;
            if (m->message == WM_KEYDOWN) {
                taken = keyDown(*m, text);
            } else if (m->message == WM_CHAR) {   // injected text and input methods
                if (text) pushUnit(static_cast<wchar_t>(m->wParam));
                taken = true;
            } else if (text && (m->message == WM_LBUTTONDOWN || m->message == WM_NCLBUTTONDOWN)) {
                push(gr_keymon::Click);
            }
            if (taken) m->message = WM_NULL;
        }
    }
    return CallNextHookEx(nullptr, code, removal, lp);
}

BOOL CALLBACK findWindow(HWND w, LPARAM out) {
    DWORD pid = 0;
    const DWORD thread = GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w)) return TRUE;
    *reinterpret_cast<DWORD*>(out) = thread;
    return FALSE;
}

// the thread that receives the keyboard: the owner of the foreground window, or of any visible one
DWORD interfaceThread() {
    DWORD pid = 0;
    const HWND front = GetForegroundWindow();
    DWORD thread = front ? GetWindowThreadProcessId(front, &pid) : 0;
    if (thread && pid == GetCurrentProcessId()) return thread;
    thread = 0;
    EnumWindows(findWindow, reinterpret_cast<LPARAM>(&thread));
    return thread;
}
}

namespace gr_keymon {

bool start(bool text) {
    stop();
    const DWORD thread = interfaceThread();
    if (!thread) return false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_active = true;
        g_text = text;
    }
    g_hook = SetWindowsHookExW(WH_GETMESSAGE, hookProc, nullptr, thread);
    if (!g_hook) stop();
    return g_hook != nullptr;
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_active = false;
        g_queue.clear();
    }
    if (g_hook) UnhookWindowsHookEx(g_hook);
    g_hook = nullptr;
}

bool pop(int& code) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_queue.empty()) return false;
    code = g_queue.front();
    g_queue.pop_front();
    return true;
}

}
