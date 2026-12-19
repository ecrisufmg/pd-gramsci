// macOS implementation of gr_keymon.h (see the header)
#import <Cocoa/Cocoa.h>
#include <Carbon/Carbon.h>
#include <deque>
#include <mutex>
#include "gr_keymon.h"

namespace {
std::mutex g_mutex;
std::deque<int> g_queue;
id g_monitor = nil;
bool g_active = false;
bool g_text = false;
UInt32 g_dead = 0;   // dead-key state of the translation (interface thread only)

void push(int code) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_active) g_queue.push_back(code);
}

int mapPlain(NSEvent* e) {
    switch (e.keyCode) {
        case 36: case 76: return 10;   // Return, keypad Enter
        case 53: return 27;            // Escape
        case 51: case 117: return 8;   // Delete (backspace), forward delete
        case 123: return gr_keymon::Left;
        case 124: return gr_keymon::Right;
        case 115: return gr_keymon::Home;
        case 119: return gr_keymon::End;
        case 126: return gr_keymon::Up;
        case 125: return gr_keymon::Down;
        default: break;
    }
    NSString* s = e.characters;
    if (s.length == 0) return 0;
    unichar c = [s characterAtIndex:0];
    return (c >= 32 && c < 127) ? static_cast<int>(c) : 0;
}

void pushText(const UniChar* u, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (u[++i] - 0xDC00);
        // control characters and AppKit's private codes for function keys are not text
        if (c < 32 || c == 127 || (c >= 0xD800 && c < 0xE000) || (c >= 0xF700 && c < 0xF900)) continue;
        push(static_cast<int>(c));
    }
}

// The characters of a key press with the current layout, composing dead keys (NSEvent.characters
// leaves that to the text input system, which an event monitor does not go through)
void typeKey(NSEvent* e) {
    TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
    CFDataRef data = source ? static_cast<CFDataRef>(TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData))
                            : nullptr;
    bool done = false;
    if (data) {
        const NSEventModifierFlags f = e.modifierFlags;
        const UInt32 mods = ((f & NSEventModifierFlagShift) ? shiftKey : 0) | ((f & NSEventModifierFlagOption) ? optionKey : 0) |
                            ((f & NSEventModifierFlagCapsLock) ? alphaLock : 0);
        UniChar out[8];
        UniCharCount n = 0;
        const auto* layout = reinterpret_cast<const UCKeyboardLayout*>(CFDataGetBytePtr(data));
        if (UCKeyTranslate(layout, e.keyCode, kUCKeyActionDown, mods >> 8, LMGetKbdType(), 0, &g_dead, 8, &n, out) == noErr) {
            pushText(out, n);
            done = true;
        }
    }
    if (source) CFRelease(source);
    if (!done) {
        NSString* s = e.characters;
        UniChar out[8];
        const NSUInteger n = MIN(s.length, static_cast<NSUInteger>(8));
        [s getCharacters:out range:NSMakeRange(0, n)];
        pushText(out, n);
    }
}

// returns nil when the event was consumed
NSEvent* handleText(NSEvent* e) {
    const NSEventModifierFlags f = e.modifierFlags;
    if (f & NSEventModifierFlagCommand) {
        if (e.keyCode == 51) { push(gr_keymon::ClearLine); return nil; }
        NSString* k = e.charactersIgnoringModifiers.lowercaseString;
        if ([k isEqualToString:@"v"]) { push(gr_keymon::Paste); return nil; }
        if ([k isEqualToString:@"a"]) { push(gr_keymon::SelectAll); return nil; }
        if ([k isEqualToString:@"c"]) { push(gr_keymon::Copy); return nil; }
        if ([k isEqualToString:@"x"]) { push(gr_keymon::Cut); return nil; }
        if ([k isEqualToString:@"u"]) { push(gr_keymon::ClearLine); return nil; }
        if ([k isEqualToString:@"z"]) return nil;
        return e;
    }
    if (f & NSEventModifierFlagControl) {
        NSString* k = e.charactersIgnoringModifiers.lowercaseString;
        if ([k isEqualToString:@"u"]) { push(gr_keymon::ClearLine); return nil; }
        if ([k isEqualToString:@"a"]) { push(gr_keymon::SelectAll); return nil; }
        if ([k isEqualToString:@"c"]) { push(gr_keymon::Copy); return nil; }
        if ([k isEqualToString:@"x"]) { push(gr_keymon::Cut); return nil; }
        if ([k isEqualToString:@"v"]) { push(gr_keymon::Paste); return nil; }
        return e;
    }
    const bool shift = (f & NSEventModifierFlagShift) != 0;
    int special = 0;
    switch (e.keyCode) {
        case 36: special = 10; break;
        case 76: special = gr_keymon::Enter; break;
        case 53: special = 27; break;
        case 51: special = 8; break;
        case 117: special = gr_keymon::ForwardDelete; break;
        case 123: special = shift ? gr_keymon::ShiftLeft : gr_keymon::Left; break;
        case 124: special = shift ? gr_keymon::ShiftRight : gr_keymon::Right; break;
        case 125: special = gr_keymon::Down; break;
        case 126: special = gr_keymon::Up; break;
        case 115: special = shift ? gr_keymon::ShiftHome : gr_keymon::Home; break;
        case 119: special = shift ? gr_keymon::ShiftEnd : gr_keymon::End; break;
        case 48: return nil;   // Tab: nothing to type, and not for the application
        default: break;
    }
    if (special) {
        g_dead = 0;
        push(special);
    } else {
        typeKey(e);
    }
    return nil;
}
}

namespace gr_keymon {

bool start(bool text) {
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_active = true;
        g_text = text;
        g_queue.clear();
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        g_dead = 0;
        if (g_monitor) return;
        g_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown | NSEventMaskLeftMouseDown
                                                          handler:^NSEvent*(NSEvent* e) {
            bool textMode;
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                if (!g_active) return e;
                textMode = g_text;
            }
            if (e.type == NSEventTypeLeftMouseDown) {
                if (textMode) push(Click);
                return e;
            }
            if (textMode) return handleText(e);
            if (e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) {
                if (e.keyCode != 123 && e.keyCode != 124) return e;
                push(e.keyCode == 123 ? gr_keymon::Home : gr_keymon::End);     // to the first / last digit
                return nil;
            }
            const int code = mapPlain(e);
            if (code != 0) push(code);
            return nil;   // consumed while typing
        }];
    });
    return true;
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_active = false;
        g_queue.clear();
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        // a start() issued after this stop() keeps the monitor
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            if (g_active) return;
        }
        if (g_monitor) {
            [NSEvent removeMonitor:g_monitor];
            g_monitor = nil;
        }
    });
}

bool pop(int& code) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_queue.empty()) return false;
    code = g_queue.front();
    g_queue.pop_front();
    return true;
}

std::string clipboardGet() {
    __block std::string out;
    void (^readBlock)(void) = ^{
        NSString* s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (s) out = [s UTF8String];
    };
    if ([NSThread isMainThread]) readBlock();
    else dispatch_sync(dispatch_get_main_queue(), readBlock);
    return out;
}

void clipboardSet(const std::string& text) {
    NSString* ns = [NSString stringWithUTF8String:text.c_str()];
    if (!ns) return;
    void (^writeBlock)(void) = ^{
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:ns forType:NSPasteboardTypeString];
    };
    if ([NSThread isMainThread]) writeBlock();
    else dispatch_sync(dispatch_get_main_queue(), writeBlock);
}

}
