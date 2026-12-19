/**
 * @file gr_keymon.h
 * @brief Keyboard capture for text entry while an object is in typing mode (macOS and Windows)
 *
 * PlugData gives an external no text field: 0.9.3 delivers the keyboard only to real [key]/[keyname]
 * objects, and 0.9.4+ sends #key / #keyname with key codes, not the typed characters (accents and
 * shifted symbols are lost). The external lives inside the PlugData process, so it can read the
 * keyboard itself, only while typing:
 *   macOS    local AppKit event monitor (gr_keymon_mac.mm)
 *   Windows  WH_GETMESSAGE hook on the interface thread of this process (gr_keymon_win.cpp), built
 *            only with GR_KEYMON_WIN
 * Elsewhere: no-ops, start() returns false and the caller falls back to #key / #keyname.
 *
 * Events are queued (they arrive on the interface thread) and drained from Pd's thread with pop().
 *
 *   start(text)  begin capturing; false when unavailable          stop()  release the keyboard
 *   pop(c)       next key; false when the queue is empty
 *
 * Plain mode (start()): ASCII character, 10 = Return/Enter, 27 = Escape, 8 = Backspace/Delete. Keys
 * with Command/Control pass through; every other key is consumed.
 *
 * Text mode (start(true)): Unicode code points (dead keys composed), 10, 27, 8 and the negative codes
 * of Special. Editing shortcuts (Command on macOS, Control on Windows with V, A, U, Backspace) arrive
 * as Special codes and, with Z, X and C, are consumed, so the application does not act on the patch;
 * other shortcuts pass through. A mouse press anywhere is reported as Click and not consumed.
 *
 * Input methods that compose in their own window (Chinese, Japanese, Korean) are not supported.
 */
#ifndef GR_KEYMON_H
#define GR_KEYMON_H

#include <string>

namespace gr_keymon {
enum Special : int {
    Left = -1, Right = -2, Up = -3, Down = -4, Home = -5, End = -6, ForwardDelete = -7,
    Paste = -8, SelectAll = -9, ClearLine = -10, Click = -11, Enter = -12,
    Copy = -13, Cut = -14, ShiftLeft = -15, ShiftRight = -16, ShiftHome = -17, ShiftEnd = -18
};
}

#if defined(__APPLE__) || (defined(_WIN32) && defined(GR_KEYMON_WIN))
namespace gr_keymon {
bool start(bool text = false);
void stop();
bool pop(int& code);
std::string clipboardGet();
void clipboardSet(const std::string& text);
}
#else
namespace gr_keymon {
inline bool start(bool = false) { return false; }
inline void stop() {}
inline bool pop(int&) { return false; }
inline std::string clipboardGet() { return {}; }
inline void clipboardSet(const std::string&) {}
}
#endif

#endif
