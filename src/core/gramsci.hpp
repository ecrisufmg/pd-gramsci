/**
 * @file gramsci.hpp
 * @brief Self-contained C++17 header-only GUI framework for Pure Data (Vanilla 0.55+) & PlugData
 *
 * GRAMSCI - General Resources and Apparatuses for Modeling, Sketching and Composing Interactions
 *
 * Features:
 *  - p5.js / openFrameworks style lifecycle: setup(), update(), drawBackground(g), draw(g),
 *    mousePressed(), mouseDragged(), mouseReleased(), mouseMoved(), keyPressed()
 *  - Dual-Backend Architecture:
 *      1. Pd Vanilla (Audio-Safe Off-Thread Rasterizer):
 *         Renders anti-aliased 32-bit RGBA graphics (with true alpha blending, SDF shapes,
 *         cached background/foreground layers, and bitmap text) on a dedicated background
 *         std::thread. Uses Pd's backpressure-aware sys_queuegui() + ping throttling to send
 *         a tiny ~60-byte image reload command to Tcl/Tk only when the GUI socket is idle.
 *         Zero rasterization or heavy string formatting ever happens on the Pd audio thread.
 *      2. PlugData (Native In-Patch NanoVG / JUCE Backend):
 *         Binary-compatible t_pdlua header layout + automatic runtime detection of PlugData's
 *         exported plugdata_register_class and LuaObject::drawCallback symbols.
 *  - Built-in ArgParser (@flags & positional args), HSB/RGB Color utilities, and 30+ Easing functions.
 */

#ifndef GRAMSCI_HPP
#define GRAMSCI_HPP

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <cctype>
#include <map>
#include <set>
#include <cstdarg>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#ifdef __APPLE__
// Vanilla text on macOS: antialiased system font via CoreText
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#define GR_CORETEXT 1
#else
// Vanilla text elsewhere: antialiased system font via stb_truetype (the 5x7 bitmap font is the fallback)
#include "gr_uifont.h"
#endif

#ifndef _WIN32
#include <dlfcn.h>
#include <unistd.h>
#else
#include <process.h>
#include <windows.h>
#endif

extern "C" {
#include "m_pd.h"
#include "g_canvas.h"
#include "s_stuff.h"
#include "m_imp.h"
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif

#include "gr_host.hpp"
#include "gr_filedrop.h"

#if defined(__APPLE__) && defined(GR_PROPS_NATIVE)
#include "gr_props.h"
#endif

namespace gramsci {

// Object state lock. Recursive: outlets are sent while it is held, and a patch may feed an
// object's output back into the same object on the same thread.
using StateMutex = std::recursive_mutex;
using StateLock = std::lock_guard<StateMutex>;

#ifdef GR_CORETEXT
// ---- CoreText helpers (macOS) ---------------------------------------------------------------
namespace ct {

inline CTFontRef font(float size) {
    static std::mutex m;
    static auto& cache = *new std::map<int, CTFontRef>();     // never destroyed: see the drawing threads at exit
    const int key = static_cast<int>(std::round(size * 4.0f));
    std::lock_guard<std::mutex> lk(m);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, nullptr);
    if (!f) f = CTFontCreateWithName(CFSTR("Helvetica"), size, nullptr);
    cache[key] = f;
    return f;
}

struct Line {
    CTLineRef line = nullptr;
    CTFontRef font = nullptr;
    float width = 0.0f, asc = 0.0f, desc = 0.0f;
    ~Line() { if (line) CFRelease(line); }
};

inline bool makeLine(const std::string& text, float size, Line& L) {
    CFStringRef str = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(text.data()),
                                              static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, false);
    if (!str) return false;
    L.font = font(size);
    CFStringRef keys[] = {kCTFontAttributeName};
    CFTypeRef vals[] = {L.font};
    CFDictionaryRef attrs = CFDictionaryCreate(nullptr, reinterpret_cast<const void**>(keys),
                                               reinterpret_cast<const void**>(vals), 1,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(nullptr, str, attrs);
    L.line = CTLineCreateWithAttributedString(as);
    CFRelease(as);
    CFRelease(attrs);
    CFRelease(str);
    if (!L.line) return false;
    CGFloat a = 0, d = 0, l = 0;
    L.width = static_cast<float>(CTLineGetTypographicBounds(L.line, &a, &d, &l));
    L.asc = static_cast<float>(a);
    L.desc = static_cast<float>(d);
    return true;
}

inline float textWidth(const std::string& text, float size) {
    Line L;
    return makeLine(text, size, L) ? L.width : 0.0f;
}

}  // namespace ct
#endif

// Interface text is drawn a little larger than the size the object asks for: small sizes get kUiTextBoost points
// more, up to kUiTextLimit. Sizes from the limit up, and objects that call exactTextSizes(), are left as they are.
constexpr float kUiTextBoost = 1.0f;
constexpr float kUiTextLimit = 11.5f;
// the user's choice for this binary (setting `textsize`, kept up to date by the objects)
inline float& uiTextBoost() {
    static float boost = kUiTextBoost;
    return boost;
}
inline float uiFontSize(float size) {
    // a larger setting also raises the limit and the sizes above it
    const float boost = uiTextBoost(), more = std::max(0.0f, boost - kUiTextBoost);
    if (size >= kUiTextLimit) return size + more;
    return std::max(5.0f, std::min(size + boost, kUiTextLimit + more));
}

// true when our raster (Pd Vanilla) draws text with a scalable, antialiased font
inline bool rasterFontAvailable() {
#ifdef GR_CORETEXT
    return true;
#else
    return uifont::Font::get() != nullptr;
#endif
}

// ============================================================================
// 1. COLOR UTILITIES (RGB / RGBA / HSB)
// ============================================================================

struct Color {
    uint8_t r = 0, g = 0, b = 0, a = 255;
    float h = 0.0f, s = 0.0f, v = 0.0f;

    Color() = default;
    Color(uint8_t r_, uint8_t g_, uint8_t b_, uint8_t a_ = 255)
        : r(r_), g(g_), b(b_), a(a_) {
        rgbToHsb(r / 255.0f, g / 255.0f, b / 255.0f, h, s, v);
    }

    Color withAlpha(float alpha01) const {
        Color c = *this;
        c.a = static_cast<uint8_t>(std::clamp(alpha01, 0.0f, 1.0f) * 255.0f + 0.5f);
        return c;
    }

    static Color fromRGBFloat(float r01, float g01, float b01, float a01 = 1.0f) {
        return Color(
            static_cast<uint8_t>(std::clamp(r01, 0.0f, 1.0f) * 255.0f + 0.5f),
            static_cast<uint8_t>(std::clamp(g01, 0.0f, 1.0f) * 255.0f + 0.5f),
            static_cast<uint8_t>(std::clamp(b01, 0.0f, 1.0f) * 255.0f + 0.5f),
            static_cast<uint8_t>(std::clamp(a01, 0.0f, 1.0f) * 255.0f + 0.5f));
    }

    static Color fromHSB(float h01, float s01, float b01, float a01 = 1.0f) {
        float hf = (h01 - std::floor(h01)) * 360.0f;
        if (hf < 0.0f) hf += 360.0f;
        s01 = std::clamp(s01, 0.0f, 1.0f);
        b01 = std::clamp(b01, 0.0f, 1.0f);

        float c = b01 * s01;
        float x = c * (1.0f - std::fabs(std::fmod(hf / 60.0f, 2.0f) - 1.0f));
        float m = b01 - c;
        float rf = 0, gf = 0, bf = 0;

        if (hf < 60.0f)       { rf = c; gf = x; bf = 0; }
        else if (hf < 120.0f) { rf = x; gf = c; bf = 0; }
        else if (hf < 180.0f) { rf = 0; gf = c; bf = x; }
        else if (hf < 240.0f) { rf = 0; gf = x; bf = c; }
        else if (hf < 300.0f) { rf = x; gf = 0; bf = c; }
        else                  { rf = c; gf = 0; bf = x; }

        Color col = fromRGBFloat(rf + m, gf + m, bf + m, a01);
        col.h = h01;
        col.s = s01;
        col.v = b01;
        return col;
    }

    static void rgbToHsb(float r01, float g01, float b01, float& h, float& s, float& v) {
        float maxC = std::max({r01, g01, b01});
        float minC = std::min({r01, g01, b01});
        float delta = maxC - minC;
        h = 0.0f;
        s = (maxC > 0.0f) ? (delta / maxC) : 0.0f;
        v = maxC;
        if (delta > 0.0f) {
            if (r01 == maxC)      h = (g01 - b01) / delta;
            else if (g01 == maxC) h = 2.0f + (b01 - r01) / delta;
            else                  h = 4.0f + (r01 - g01) / delta;
            h *= 60.0f;
            if (h < 0.0f) h += 360.0f;
            h /= 360.0f;
        }
    }

    static Color lerp(const Color& a, const Color& b, float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        return Color(
            static_cast<uint8_t>(a.r + (b.r - a.r) * t),
            static_cast<uint8_t>(a.g + (b.g - a.g) * t),
            static_cast<uint8_t>(a.b + (b.b - a.b) * t),
            static_cast<uint8_t>(a.a + (b.a - a.a) * t));
    }

    void toHex(char out[8]) const {
        std::snprintf(out, 8, "#%02X%02X%02X", r, g, b);
    }

    std::string toHex() const {
        char buf[8];
        std::snprintf(buf, 8, "#%02X%02X%02X", r, g, b);
        return std::string(buf);
    }

    static Color fromHex(const std::string& hexStr, float a01 = 1.0f) {
        std::string s = hexStr;
        if (!s.empty() && s[0] == '#') s = s.substr(1);
        if (s.size() >= 6) {
            unsigned int rv = 0, gv = 0, bv = 0;
            if (std::sscanf(s.c_str(), "%02x%02x%02x", &rv, &gv, &bv) == 3) {
                return Color(static_cast<uint8_t>(rv), static_cast<uint8_t>(gv), static_cast<uint8_t>(bv),
                             static_cast<uint8_t>(std::clamp(a01, 0.0f, 1.0f) * 255.0f + 0.5f));
            }
        }
        return Color(0, 0, 0, 255);
    }

    // Color in a message or property: three bare numbers are h s b (as in the creation attributes);
    // also #RRGGBB, rgb r g b and hsb h s b
    static Color fromParam(int argc, const t_atom* argv, const Color& fallback) {
        if (argc >= 3 && argv && argv[0].a_type == A_FLOAT)
            return fromHSB(atom_getfloat(const_cast<t_atom*>(&argv[0])), atom_getfloat(const_cast<t_atom*>(&argv[1])),
                           atom_getfloat(const_cast<t_atom*>(&argv[2])));
        return fromAtoms(argc, argv, fallback);
    }

    static Color fromAtoms(int argc, const t_atom* argv, const Color& fallback = Color(0, 0, 0, 255)) {
        if (argc <= 0 || !argv) return fallback;
        if (argv[0].a_type == A_SYMBOL) {
            std::string s = atom_getsymbol(const_cast<t_atom*>(&argv[0]))->s_name;
            if (!s.empty() && s[0] == '#') return fromHex(s);
            if ((s == "rgb" || s == "RGB") && argc >= 4) {
                float r = atom_getfloat(const_cast<t_atom*>(&argv[1]));
                float g = atom_getfloat(const_cast<t_atom*>(&argv[2]));
                float b = atom_getfloat(const_cast<t_atom*>(&argv[3]));
                if (r > 1.0f || g > 1.0f || b > 1.0f)
                    return Color(static_cast<uint8_t>(std::clamp(r, 0.0f, 255.0f)),
                                 static_cast<uint8_t>(std::clamp(g, 0.0f, 255.0f)),
                                 static_cast<uint8_t>(std::clamp(b, 0.0f, 255.0f)));
                return fromRGBFloat(r, g, b);
            }
            if ((s == "hsb" || s == "HSB" || s == "hsl" || s == "HSL") && argc >= 4) {
                return fromHSB(atom_getfloat(const_cast<t_atom*>(&argv[1])),
                               atom_getfloat(const_cast<t_atom*>(&argv[2])),
                               atom_getfloat(const_cast<t_atom*>(&argv[3])));
            }
        } else if (argc >= 3) {
            float c1 = atom_getfloat(const_cast<t_atom*>(&argv[0]));
            float c2 = atom_getfloat(const_cast<t_atom*>(&argv[1]));
            float c3 = atom_getfloat(const_cast<t_atom*>(&argv[2]));
            float a = (argc >= 4) ? atom_getfloat(const_cast<t_atom*>(&argv[3])) : 1.0f;
            if (c1 > 1.0f || c2 > 1.0f || c3 > 1.0f) {
                return Color(static_cast<uint8_t>(std::clamp(c1, 0.0f, 255.0f)),
                             static_cast<uint8_t>(std::clamp(c2, 0.0f, 255.0f)),
                             static_cast<uint8_t>(std::clamp(c3, 0.0f, 255.0f)),
                             static_cast<uint8_t>(std::clamp(a > 1.0f ? a / 255.0f : a, 0.0f, 1.0f) * 255.0f));
            }
            return fromRGBFloat(c1, c2, c3, a);
        }
        return fallback;
    }
};

// ============================================================================
// 2. ARGUMENT PARSER (@flags & positional args, ported from pd_arg_parser.lua)
// ============================================================================

struct AtomValue {
    bool is_symbol = false;
    float f = 0.0f;
    std::string s;   // as printed by atom_string (spaces/specials escaped)
    std::string raw; // exact symbol name, or the number formatted with %g

    static AtomValue fromAtom(const t_atom& a) {
        AtomValue v;
        if (a.a_type == A_FLOAT) {
            v.is_symbol = false;
            v.f = atom_getfloat(const_cast<t_atom*>(&a));
            char nb[48];
            std::snprintf(nb, sizeof(nb), "%g", static_cast<double>(v.f));
            v.raw = nb;
        } else {
            v.is_symbol = true;
            char buf[MAXPDSTRING];
            atom_string(const_cast<t_atom*>(&a), buf, MAXPDSTRING);
            v.s = buf;
            t_symbol* sym = atom_getsymbol(const_cast<t_atom*>(&a));
            v.raw = (sym && sym->s_name) ? sym->s_name : buf;
        }
        return v;
    }
};

// Words typed in an object box, message or property field, joined back with spaces; one pair of
// surrounding double quotes is dropped (Pd keeps them as part of the words)
inline std::string joinWords(const std::vector<std::string>& words) {
    // commas and the like are atoms of their own in Pd: no space before them, none right after "("
    auto joining = [](const std::string& w) {
        return w == "," || w == ";" || w == ":" || w == "." || w == "?" || w == "!" || w == ")" || w == "]";
    };
    std::string out;
    for (size_t i = 0; i < words.size(); ++i) {
        if (i) {
            const bool tight = joining(words[i]) || (!out.empty() && (out.back() == '(' || out.back() == '['));
            if (!tight) out += ' ';
        }
        out += words[i];
    }
    if (out.size() >= 2 && out.front() == '"' && out.back() == '"') out = out.substr(1, out.size() - 2);
    return out;
}

inline std::string atomsToText(int argc, const t_atom* argv) {
    std::vector<std::string> words;
    for (int i = 0; i < argc; ++i) words.push_back(AtomValue::fromAtom(argv[i]).raw);
    return joinWords(words);
}

// Index of a choice given by name or by number (combo properties send the index)
inline int choiceIndex(int argc, const t_atom* argv, std::initializer_list<const char*> names, int fallback) {
    if (argc < 1) return fallback;
    if (argv[0].a_type == A_SYMBOL) {
        const std::string name = atom_getsymbol(const_cast<t_atom*>(&argv[0]))->s_name;
        int i = 0;
        for (const char* n : names) {
            if (name == n) return i;
            ++i;
        }
        return fallback;
    }
    const int i = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
    return (i >= 0 && i < static_cast<int>(names.size())) ? i : fallback;
}

class ArgParser {
public:
    ArgParser() = default;
    ArgParser(int argc, const t_atom* argv) { parse(argc, argv); }

    void parse(int argc, const t_atom* argv) {
        positional_.clear();
        named_.clear();
        bool_flags_.clear();

        int i = 0;
        while (i < argc) {
            AtomValue cur = AtomValue::fromAtom(argv[i]);
            if (isFlag(cur)) break;
            positional_.push_back(cur);
            i++;
        }

        while (i < argc) {
            AtomValue cur = AtomValue::fromAtom(argv[i]);
            if (isFlag(cur)) {
                std::string name = normalizeFlag(cur.s);
                if (i + 1 < argc) {
                    AtomValue nxt = AtomValue::fromAtom(argv[i + 1]);
                    if (isFlag(nxt)) {
                        bool_flags_[name] = true;
                        i++;
                    } else {
                        std::vector<AtomValue> vals;
                        i++;
                        while (i < argc) {
                            AtomValue v = AtomValue::fromAtom(argv[i]);
                            if (isFlag(v)) break;
                            vals.push_back(v);
                            i++;
                        }
                        named_[name] = std::move(vals);
                    }
                } else {
                    bool_flags_[name] = true;
                    i++;
                }
            } else {
                i++;
            }
        }
    }

    bool hasFlag(const std::string& spaceSeparatedNames) const {
        return !findFirstMatching(spaceSeparatedNames).empty();
    }

    bool has(const std::string& names) const { return hasFlag(names); }

    bool getBool(const std::string& names, bool defaultVal = false) const {
        std::string key = findFirstMatching(names);
        if (key.empty()) return defaultVal;
        auto itB = bool_flags_.find(key);
        if (itB != bool_flags_.end()) return itB->second;
        auto itN = named_.find(key);
        if (itN != named_.end() && !itN->second.empty()) {
            if (!itN->second[0].is_symbol) return itN->second[0].f != 0.0f;
            return itN->second[0].s != "0" && itN->second[0].s != "false";
        }
        return true;
    }

    float getFloat(const std::string& names, float defaultVal = 0.0f) const {
        std::string key = findFirstMatching(names);
        if (key.empty()) return defaultVal;
        auto it = named_.find(key);
        if (it != named_.end() && !it->second.empty() && !it->second[0].is_symbol) {
            return it->second[0].f;
        }
        return defaultVal;
    }

    std::string getString(const std::string& names, const std::string& defaultVal = "") const {
        std::string key = findFirstMatching(names);
        if (key.empty()) return defaultVal;
        auto it = named_.find(key);
        if (it != named_.end() && !it->second.empty() && it->second[0].is_symbol) {
            return it->second[0].s;
        }
        return defaultVal;
    }

    std::vector<float> getFloatList(const std::string& names) const {
        std::vector<float> res;
        std::string key = findFirstMatching(names);
        if (key.empty()) return res;
        auto it = named_.find(key);
        if (it != named_.end()) {
            for (const auto& v : it->second) {
                if (!v.is_symbol) res.push_back(v.f);
            }
        }
        return res;
    }

    std::vector<AtomValue> getValues(const std::string& names) const {
        std::string key = findFirstMatching(names);
        if (key.empty()) return {};
        auto it = named_.find(key);
        if (it != named_.end()) return it->second;
        return {};
    }

    // All the words of an attribute (e.g. @label Main volume)
    std::string getText(const std::string& names, const std::string& defaultVal = "") const {
        const auto vals = getValues(names);
        if (vals.empty()) return defaultVal;
        std::vector<std::string> words;
        for (const auto& v : vals) words.push_back(v.raw);
        return joinWords(words);
    }

    Color getColor(const std::string& names, const Color& defaultCol) const {
        auto vals = getValues(names);
        if (vals.empty()) return defaultCol;

        if (vals[0].is_symbol && vals[0].s.size() >= 7 && vals[0].s[0] == '#') {
            return Color::fromHex(vals[0].s);
        }

        if (vals[0].is_symbol && vals.size() >= 4) {
            std::string mode = vals[0].s;
            float c1 = vals[1].f, c2 = vals[2].f, c3 = vals[3].f;
            if (mode == "rgb" || mode == "RGB") {
                if (c1 > 1.0f || c2 > 1.0f || c3 > 1.0f)
                    return Color(static_cast<uint8_t>(c1), static_cast<uint8_t>(c2), static_cast<uint8_t>(c3));
                return Color::fromRGBFloat(c1, c2, c3);
            } else if (mode == "hsb" || mode == "HSB" || mode == "hsl" || mode == "HSL") {
                return Color::fromHSB(c1, c2, c3);
            }
        } else if (!vals[0].is_symbol && vals.size() >= 3) {
            float c1 = vals[0].f, c2 = vals[1].f, c3 = vals[2].f;
            return Color::fromHSB(c1, c2, c3);
        }
        return defaultCol;
    }

    size_t positionalCount() const { return positional_.size(); }
    const std::vector<AtomValue>& positional() const { return positional_; }

    float getPositionalFloat(size_t idx0, float defaultVal = 0.0f) const {
        if (idx0 >= positional_.size() || positional_[idx0].is_symbol) return defaultVal;
        return positional_[idx0].f;
    }

    std::string getPositionalString(size_t idx0, const std::string& defaultVal = "") const {
        if (idx0 >= positional_.size()) return defaultVal;
        if (positional_[idx0].is_symbol) return positional_[idx0].s;
        return std::to_string(positional_[idx0].f);
    }

private:
    std::vector<AtomValue> positional_;
    std::map<std::string, std::vector<AtomValue>> named_;
    std::map<std::string, bool> bool_flags_;

    static bool isFlag(const AtomValue& v) {
        return v.is_symbol && !v.s.empty() && (v.s[0] == '@' || (v.s[0] == '-' && v.s.size() > 1 && std::isalpha(static_cast<unsigned char>(v.s[1]))));
    }

    static std::string normalizeFlag(const std::string& s) {
        if (!s.empty() && (s[0] == '@' || s[0] == '-')) return s.substr(1);
        return s;
    }

    std::string findFirstMatching(const std::string& names) const {
        std::istringstream iss(names);
        std::string token;
        while (iss >> token) {
            if (bool_flags_.count(token) || named_.count(token)) return token;
        }
        return "";
    }
};

// Selectors that name a color in some object. Used only to remember that a color was set by hand, so that a
// later theme change leaves the object's colors alone. Prefixes that are also other kinds of message (curve,
// node, text...) are checked together with the value: a color value (hex or three numbers) is required.
inline bool isColorSelector(const std::string& name) {
    static const char* const exact[] = {
        "bg", "fg", "accent", "border", "well", "body", "slot", "mark", "track", "thumb", "thumbborder", "handle",
        "wave", "lobe", "padon", "padoff", "blackkey", "whitekey", "blackactive", "meterbg", "beat", "empty",
        "stored", "divider", "active", "cursor", "link", "grid", "fill"
    };
    for (const char* n : exact)
        if (name == n) return true;
    return name.size() > 5 && name.compare(name.size() - 5, 5, "color") == 0;
}

inline bool isColorValue(int argc, const t_atom* argv) {
    if (argc == 1 && argv[0].a_type == A_SYMBOL) {
        const char* s = argv[0].a_w.w_symbol->s_name;
        if (!s || s[0] != '#' || std::strlen(s) != 7) return false;
        for (int i = 1; i < 7; ++i)
            if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        return true;
    }
    if (argc >= 4 && argv[0].a_type == A_SYMBOL) {
        const std::string mode = argv[0].a_w.w_symbol->s_name;
        return mode == "rgb" || mode == "RGB" || mode == "hsb" || mode == "HSB" || mode == "hsl" || mode == "HSL";
    }
    return argc >= 3 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT;
}

} // namespace gramsci

#include "gr_connections.h"
#include "gr_theme.h"
#include "gr_inter_widths.h"
#include "gr_easing.h"

namespace gramsci {

// ============================================================================
// 4. VECTOR PATH & 2D AFFINE TRANSFORM
// ============================================================================

struct Point2D {
    float x = 0.0f, y = 0.0f;
};

class Path {
public:
    Path() = default;
    Path(float startX, float startY) : start_x_(startX), start_y_(startY) {
        points_.push_back({startX, startY});
    }

    void moveTo(float x, float y) {
        start_x_ = x;
        start_y_ = y;
        points_.clear();
        points_.push_back({x, y});
    }

    void lineTo(float x, float y) {
        points_.push_back({x, y});
    }

    void quadTo(float cx, float cy, float x3, float y3) {
        Point2D p1 = points_.empty() ? Point2D{cx, cy} : points_.back();
        float dist = std::hypot(x3 - p1.x, y3 - p1.y);
        int steps = std::max(10, static_cast<int>(dist));
        for (int i = 1; i <= steps; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(steps);
            float u = 1.0f - t;
            float x = u * u * p1.x + 2.0f * u * t * cx + t * t * x3;
            float y = u * u * p1.y + 2.0f * u * t * cy + t * t * y3;
            points_.push_back({x, y});
        }
    }

    void cubicTo(float c1x, float c1y, float c2x, float c2y, float x4, float y4) {
        Point2D p1 = points_.empty() ? Point2D{c1x, c1y} : points_.back();
        float dist = std::hypot(x4 - p1.x, y4 - p1.y);
        int steps = std::max(12, static_cast<int>(dist));
        for (int i = 1; i <= steps; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(steps);
            float u = 1.0f - t;
            float x = u * u * u * p1.x + 3.0f * u * u * t * c1x + 3.0f * u * t * t * c2x + t * t * t * x4;
            float y = u * u * u * p1.y + 3.0f * u * u * t * c1y + 3.0f * u * t * t * c2y + t * t * t * y4;
            points_.push_back({x, y});
        }
    }

    void close() {
        if (!points_.empty()) {
            points_.push_back({start_x_, start_y_});
        }
    }

    // SVG Elliptical / Circular Arc (W3C SVG 1.1 F.6.5 conversion from endpoint to center parameterization)
    void arcToSvg(float rx, float ry, float xAxisRotDeg, bool largeArcFlag, bool sweepFlag, float x2, float y2) {
        if (points_.empty()) {
            moveTo(x2, y2);
            return;
        }
        float x1 = points_.back().x;
        float y1 = points_.back().y;
        if ((std::fabs(x1 - x2) < 1e-5f && std::fabs(y1 - y2) < 1e-5f) || rx <= 1e-5f || ry <= 1e-5f) {
            lineTo(x2, y2);
            return;
        }
        rx = std::fabs(rx);
        ry = std::fabs(ry);
        float phi = xAxisRotDeg * 3.14159265358979323846f / 180.0f;
        float cosPhi = std::cos(phi);
        float sinPhi = std::sin(phi);

        float dx2 = (x1 - x2) * 0.5f;
        float dy2 = (y1 - y2) * 0.5f;
        float x1p =  cosPhi * dx2 + sinPhi * dy2;
        float y1p = -sinPhi * dx2 + cosPhi * dy2;

        float rx2 = rx * rx;
        float ry2 = ry * ry;
        float x1p2 = x1p * x1p;
        float y1p2 = y1p * y1p;

        float lambda = x1p2 / rx2 + y1p2 / ry2;
        if (lambda > 1.0f) {
            float s = std::sqrt(lambda);
            rx *= s;
            ry *= s;
            rx2 = rx * rx;
            ry2 = ry * ry;
        }

        float num = std::max(0.0f, rx2 * ry2 - rx2 * y1p2 - ry2 * x1p2);
        float den = rx2 * y1p2 + ry2 * x1p2;
        float coef = (den > 1e-7f) ? std::sqrt(num / den) : 0.0f;
        if (largeArcFlag == sweepFlag) coef = -coef;

        float cxp =  coef * (rx * y1p / ry);
        float cyp = -coef * (ry * x1p / rx);

        float cx = cosPhi * cxp - sinPhi * cyp + (x1 + x2) * 0.5f;
        float cy = sinPhi * cxp + cosPhi * cyp + (y1 + y2) * 0.5f;

        auto vecAngle = [](float ux, float uy, float vx, float vy) {
            float dot = ux * vx + uy * vy;
            float len = std::sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy));
            float ang = (len > 1e-7f) ? std::acos(std::clamp(dot / len, -1.0f, 1.0f)) : 0.0f;
            return (ux * vy - uy * vx < 0.0f) ? -ang : ang;
        };

        float ux = (x1p - cxp) / rx;
        float uy = (y1p - cyp) / ry;
        float vx = (-x1p - cxp) / rx;
        float vy = (-y1p - cyp) / ry;

        float theta1 = vecAngle(1.0f, 0.0f, ux, uy);
        float dTheta = vecAngle(ux, uy, vx, vy);
        const float twoPi = 6.28318530717958647692f;
        if (!sweepFlag && dTheta > 0.0f) dTheta -= twoPi;
        else if (sweepFlag && dTheta < 0.0f) dTheta += twoPi;

        int steps = std::max(8, static_cast<int>(std::ceil(std::fabs(dTheta) * std::max(rx, ry) * 1.5f)));
        for (int i = 1; i <= steps; ++i) {
            float t = theta1 + dTheta * (static_cast<float>(i) / static_cast<float>(steps));
            float ct = std::cos(t);
            float st = std::sin(t);
            float px = cosPhi * rx * ct - sinPhi * ry * st + cx;
            float py = sinPhi * rx * ct + cosPhi * ry * st + cy;
            points_.push_back({px, py});
        }
    }

    // Parse an SVG path 'd' attribute (supports M,m,L,l,H,h,V,v,C,c,Q,q,A,a,Z,z - Lucide compatible)
    static std::vector<Path> fromSvgPath(const std::string& d, float offsetX = 0.0f, float offsetY = 0.0f,
                                         float scaleX = 1.0f, float scaleY = 1.0f) {
        std::vector<Path> subpaths;
        Path cur;
        bool hasCur = false;
        float cx = 0.0f, cy = 0.0f;
        float subStartX = 0.0f, subStartY = 0.0f;

        size_t i = 0;
        const size_t n = d.size();
        auto skipSep = [&]() {
            while (i < n && (d[i] == ' ' || d[i] == '\t' || d[i] == '\n' || d[i] == '\r' || d[i] == ',')) ++i;
        };
        auto parseNum = [&]() -> float {
            skipSep();
            size_t start = i;
            if (i < n && (d[i] == '+' || d[i] == '-')) ++i;
            while (i < n && std::isdigit(static_cast<unsigned char>(d[i]))) ++i;
            if (i < n && d[i] == '.') {
                ++i;
                while (i < n && std::isdigit(static_cast<unsigned char>(d[i]))) ++i;
            }
            if (i < n && (d[i] == 'e' || d[i] == 'E')) {
                ++i;
                if (i < n && (d[i] == '+' || d[i] == '-')) ++i;
                while (i < n && std::isdigit(static_cast<unsigned char>(d[i]))) ++i;
            }
            if (i == start) return 0.0f;
            return std::strtof(d.substr(start, i - start).c_str(), nullptr);
        };
        auto parseFlag = [&]() -> bool {
            skipSep();
            if (i < n && (d[i] == '0' || d[i] == '1')) {
                bool val = (d[i] == '1');
                ++i;
                return val;
            }
            return parseNum() != 0.0f;
        };
        auto hasMoreNums = [&]() -> bool {
            skipSep();
            return i < n && (std::isdigit(static_cast<unsigned char>(d[i])) || d[i] == '-' || d[i] == '+' || d[i] == '.');
        };
        auto tx = [&](float x) { return offsetX + x * scaleX; };
        auto ty = [&](float y) { return offsetY + y * scaleY; };

        char cmd = 0;
        while (i < n) {
            skipSep();
            if (i >= n) break;
            if (std::isalpha(static_cast<unsigned char>(d[i]))) {
                cmd = d[i++];
            } else if (cmd == 0) {
                break;
            }

            switch (cmd) {
                case 'M':
                case 'm': {
                    bool first = true;
                    do {
                        float x = parseNum();
                        float y = parseNum();
                        if (cmd == 'm') { x += cx; y += cy; }
                        cx = x; cy = y;
                        if (first) {
                            if (hasCur && cur.points().size() > 1) subpaths.push_back(cur);
                            cur.moveTo(tx(cx), ty(cy));
                            hasCur = true;
                            subStartX = cx; subStartY = cy;
                            first = false;
                        } else {
                            cur.lineTo(tx(cx), ty(cy));
                        }
                    } while (hasMoreNums());
                    break;
                }
                case 'L':
                case 'l': {
                    do {
                        float x = parseNum();
                        float y = parseNum();
                        if (cmd == 'l') { x += cx; y += cy; }
                        cx = x; cy = y;
                        cur.lineTo(tx(cx), ty(cy));
                    } while (hasMoreNums());
                    break;
                }
                case 'H':
                case 'h': {
                    do {
                        float x = parseNum();
                        if (cmd == 'h') x += cx;
                        cx = x;
                        cur.lineTo(tx(cx), ty(cy));
                    } while (hasMoreNums());
                    break;
                }
                case 'V':
                case 'v': {
                    do {
                        float y = parseNum();
                        if (cmd == 'v') y += cy;
                        cy = y;
                        cur.lineTo(tx(cx), ty(cy));
                    } while (hasMoreNums());
                    break;
                }
                case 'Q':
                case 'q': {
                    do {
                        float x1 = parseNum(), y1 = parseNum();
                        float x = parseNum(), y = parseNum();
                        if (cmd == 'q') { x1 += cx; y1 += cy; x += cx; y += cy; }
                        cx = x; cy = y;
                        cur.quadTo(tx(x1), ty(y1), tx(cx), ty(cy));
                    } while (hasMoreNums());
                    break;
                }
                case 'C':
                case 'c': {
                    do {
                        float x1 = parseNum(), y1 = parseNum();
                        float x2 = parseNum(), y2 = parseNum();
                        float x = parseNum(), y = parseNum();
                        if (cmd == 'c') {
                            x1 += cx; y1 += cy;
                            x2 += cx; y2 += cy;
                            x += cx;  y += cy;
                        }
                        cx = x; cy = y;
                        cur.cubicTo(tx(x1), ty(y1), tx(x2), ty(y2), tx(cx), ty(cy));
                    } while (hasMoreNums());
                    break;
                }
                case 'A':
                case 'a': {
                    do {
                        float rx = parseNum();
                        float ry = parseNum();
                        float rot = parseNum();
                        bool largeArc = parseFlag();
                        bool sweep = parseFlag();
                        float x = parseNum();
                        float y = parseNum();
                        if (cmd == 'a') { x += cx; y += cy; }
                        cx = x; cy = y;
                        cur.arcToSvg(rx * scaleX, ry * scaleY, rot, largeArc, sweep, tx(cx), ty(cy));
                    } while (hasMoreNums());
                    break;
                }
                case 'Z':
                case 'z': {
                    cur.close();
                    cx = subStartX;
                    cy = subStartY;
                    break;
                }
                default:
                    ++i;
                    break;
            }
        }
        if (hasCur && cur.points().size() > 1) {
            subpaths.push_back(cur);
        }
        return subpaths;
    }

    const std::vector<Point2D>& points() const { return points_; }

private:
    float start_x_ = 0.0f, start_y_ = 0.0f;
    std::vector<Point2D> points_;
};

// ============================================================================
// 5. SOFTWARE 2D ANTI-ALIASED RASTERIZER & FAST PNG ENCODER (Off-Thread Safe)
// ============================================================================

// Folder for temporary files (frames for Tk, PlugData bridge). On POSIX it is /tmp. On Windows
// "/tmp" would be the root of the current drive of the process (and might not exist): it uses the user's
// temporary folder, in short (8.3) form when possible, so that Tk and fopen accept spaces and accents, with forward slashes.
inline const std::string& tempDir() {
    static const std::string dir = [] {
#ifdef _WIN32
        char buf[MAX_PATH + 1] = {0};
        DWORD n = GetTempPathA(MAX_PATH, buf);
        if (n == 0 || n > MAX_PATH) return std::string("C:/tmp");
        char shortBuf[MAX_PATH + 1] = {0};
        const DWORD sn = GetShortPathNameA(buf, shortBuf, MAX_PATH);
        std::string d = (sn > 0 && sn <= MAX_PATH) ? shortBuf : buf;
        for (char& c : d) if (c == '\\') c = '/';
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        return d;
#else
        return std::string("/tmp");
#endif
    }();
    return dir;
}

// Optional diagnostics: if GRAMSCI_DEBUG_LOG points to a file, the objects append lines to it.
inline void debugLog(const char* fmt, ...) {
    static const char* path = std::getenv("GRAMSCI_DEBUG_LOG");
    if (!path || !*path) return;
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    FILE* fp = std::fopen(path, "a");
    if (!fp) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(fp, fmt, ap);
    va_end(ap);
    std::fputc('\n', fp);
    std::fclose(fp);
}

// Destination of an object's image in PlugData: a [pic -receive <name>] placed behind it. [pic] reloads the
// file on every `open` and replaces the texture; so it works on any system, without depending on internal
// PlugData symbols. `attr` keeps the value of @pic even outside PlugData; `name` only counts inside it.
struct PicSink {
    std::string attr;
    std::string name;
    int slot = 0;
    bool warned = false;
    void set(const std::string& v) {
        attr = v; name = isRunningInPlugData() ? v : std::string(); warned = false;
        debugLog("pic.set attr='%s' plugdata=%d active=%d", v.c_str(), isRunningInPlugData() ? 1 : 0, active() ? 1 : 0);
    }
    bool active() const { return !name.empty(); }
};

// Replaces `finalPath` with `tmpPath`. On Windows, rename() fails if the destination exists; MoveFileEx
// replaces it, and retries for a moment if Tk happens to be reading the file.
inline bool replaceFile(const char* tmpPath, const char* finalPath) {
#ifdef _WIN32
    for (int tries = 0; tries < 20; ++tries) {
        if (MoveFileExA(tmpPath, finalPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED) break;
        Sleep(1);
    }
    return false;
#else
    return std::rename(tmpPath, finalPath) == 0;
#endif
}

class RasterSurface {
public:
    RasterSurface() = default;
    RasterSurface(int w, int h) { resize(w, h); }

    void resize(int w, int h) {
        w = std::max(1, w);
        h = std::max(1, h);
        if (w != width_ || h != height_) {
            width_ = w;
            height_ = h;
            pixels_.assign(static_cast<size_t>(w * h * 4), 0);
        }
    }

    int width() const { return width_; }
    int height() const { return height_; }
    const std::vector<uint8_t>& pixels() const { return pixels_; }
    std::vector<uint8_t>& pixels() { return pixels_; }

    void clearTransparent() {
        std::fill(pixels_.begin(), pixels_.end(), 0);
    }

    void copyFrom(const RasterSurface& other) {
        if (other.width_ == width_ && other.height_ == height_) {
            pixels_ = other.pixels_;
        }
    }

    // Composite another RGBA surface on top of this surface
    void compositeOver(const RasterSurface& top) {
        if (top.width_ != width_ || top.height_ != height_) return;
        const size_t n = static_cast<size_t>(width_ * height_);
        const uint8_t* src = top.pixels_.data();
        uint8_t* dst = pixels_.data();
        for (size_t i = 0; i < n; ++i) {
            uint8_t sa = src[3];
            if (sa == 255) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = 255;
            } else if (sa > 0) {
                over(dst, src[0], src[1], src[2], sa);
            }
            src += 4;
            dst += 4;
        }
    }

    // "Over" for straight (not premultiplied) alpha, also correct on a transparent destination
    static void over(uint8_t* p, uint32_t r, uint32_t g, uint32_t b, uint32_t sa) {
        const uint32_t da = p[3] * (255 - sa) / 255, oa = sa + da;
        if (!oa) return;
        p[0] = static_cast<uint8_t>((r * sa + p[0] * da) / oa);
        p[1] = static_cast<uint8_t>((g * sa + p[1] * da) / oa);
        p[2] = static_cast<uint8_t>((b * sa + p[2] * da) / oa);
        p[3] = static_cast<uint8_t>(oa);
    }

    inline void blendPixel(int x, int y, const Color& c, float coverage = 1.0f) {
        if (x < 0 || x >= width_ || y < 0 || y >= height_) return;
        float alpha = (c.a / 255.0f) * std::clamp(coverage, 0.0f, 1.0f);
        if (alpha <= 0.001f) return;
        uint8_t* p = &pixels_[static_cast<size_t>((y * width_ + x) * 4)];
        if (alpha >= 0.999f) {
            p[0] = c.r;
            p[1] = c.g;
            p[2] = c.b;
            p[3] = 255;
        } else {
            over(p, c.r, c.g, c.b, static_cast<uint32_t>(alpha * 255.0f + 0.5f));
        }
    }

    void fillAll(const Color& c) {
        const size_t n = static_cast<size_t>(width_ * height_);
        uint8_t* p = pixels_.data();
        for (size_t i = 0; i < n; ++i) {
            p[0] = c.r;
            p[1] = c.g;
            p[2] = c.b;
            p[3] = c.a;
            p += 4;
        }
    }

    // SDF Rounded Rectangle (Fill) with 1px smooth anti-aliasing
    void fillRoundedRect(float x, float y, float w, float h, float radius, const Color& c) {
        if (w <= 0.0f || h <= 0.0f) return;
        radius = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
        float cx = x + w * 0.5f;
        float cy = y + h * 0.5f;
        float hx = w * 0.5f - radius;
        float hy = h * 0.5f - radius;

        int x0 = std::max(0, static_cast<int>(std::floor(x - 1.0f)));
        int y0 = std::max(0, static_cast<int>(std::floor(y - 1.0f)));
        int x1 = std::min(width_ - 1, static_cast<int>(std::ceil(x + w + 1.0f)));
        int y1 = std::min(height_ - 1, static_cast<int>(std::ceil(y + h + 1.0f)));

        for (int py = y0; py <= y1; ++py) {
            float dy = std::fabs((py + 0.5f) - cy) - hy;
            for (int px = x0; px <= x1; ++px) {
                float dx = std::fabs((px + 0.5f) - cx) - hx;
                float outDist = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f));
                float inDist = std::min(std::max(dx, dy), 0.0f);
                float sdf = outDist + inDist - radius;
                float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                if (cov > 0.0f) blendPixel(px, py, c, cov);
            }
        }
    }

    // SDF Rounded Rectangle (Stroke) with smooth anti-aliasing
    void strokeRoundedRect(float x, float y, float w, float h, float radius, float lineWidth, const Color& c) {
        if (w <= 0.0f || h <= 0.0f || lineWidth <= 0.0f) return;
        radius = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
        float cx = x + w * 0.5f;
        float cy = y + h * 0.5f;
        float hx = w * 0.5f - radius;
        float hy = h * 0.5f - radius;
        float halfW = lineWidth * 0.5f;

        int x0 = std::max(0, static_cast<int>(std::floor(x - halfW - 1.0f)));
        int y0 = std::max(0, static_cast<int>(std::floor(y - halfW - 1.0f)));
        int x1 = std::min(width_ - 1, static_cast<int>(std::ceil(x + w + halfW + 1.0f)));
        int y1 = std::min(height_ - 1, static_cast<int>(std::ceil(y + h + halfW + 1.0f)));

        for (int py = y0; py <= y1; ++py) {
            float dy = std::fabs((py + 0.5f) - cy) - hy;
            for (int px = x0; px <= x1; ++px) {
                float dx = std::fabs((px + 0.5f) - cx) - hx;
                float outDist = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f));
                float inDist = std::min(std::max(dx, dy), 0.0f);
                float sdf = std::fabs(outDist + inDist - radius) - halfW;
                float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                if (cov > 0.0f) blendPixel(px, py, c, cov);
            }
        }
    }

    // SDF Ellipse (Fill)
    void fillEllipse(float x, float y, float w, float h, const Color& c) {
        if (w <= 0.0f || h <= 0.0f) return;
        float rx = w * 0.5f;
        float ry = h * 0.5f;
        float cx = x + rx;
        float cy = y + ry;

        int x0 = std::max(0, static_cast<int>(std::floor(x - 1.0f)));
        int y0 = std::max(0, static_cast<int>(std::floor(y - 1.0f)));
        int x1 = std::min(width_ - 1, static_cast<int>(std::ceil(x + w + 1.0f)));
        int y1 = std::min(height_ - 1, static_cast<int>(std::ceil(y + h + 1.0f)));

        float avgR = (rx + ry) * 0.5f;
        for (int py = y0; py <= y1; ++py) {
            float ny = ((py + 0.5f) - cy) / ry;
            for (int px = x0; px <= x1; ++px) {
                float nx = ((px + 0.5f) - cx) / rx;
                float normDist = std::hypot(nx, ny);
                float sdf = (normDist - 1.0f) * avgR;
                float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                if (cov > 0.0f) blendPixel(px, py, c, cov);
            }
        }
    }

    // SDF Ellipse (Stroke)
    void strokeEllipse(float x, float y, float w, float h, float lineWidth, const Color& c) {
        if (w <= 0.0f || h <= 0.0f || lineWidth <= 0.0f) return;
        float rx = w * 0.5f;
        float ry = h * 0.5f;
        float cx = x + rx;
        float cy = y + ry;
        float halfW = lineWidth * 0.5f;

        int x0 = std::max(0, static_cast<int>(std::floor(x - halfW - 1.0f)));
        int y0 = std::max(0, static_cast<int>(std::floor(y - halfW - 1.0f)));
        int x1 = std::min(width_ - 1, static_cast<int>(std::ceil(x + w + halfW + 1.0f)));
        int y1 = std::min(height_ - 1, static_cast<int>(std::ceil(y + h + halfW + 1.0f)));

        float avgR = (rx + ry) * 0.5f;
        for (int py = y0; py <= y1; ++py) {
            float ny = ((py + 0.5f) - cy) / ry;
            for (int px = x0; px <= x1; ++px) {
                float nx = ((px + 0.5f) - cx) / rx;
                float normDist = std::hypot(nx, ny);
                float sdf = std::fabs((normDist - 1.0f) * avgR) - halfW;
                float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                if (cov > 0.0f) blendPixel(px, py, c, cov);
            }
        }
    }

    // SDF Capsule Line Segment (Anti-aliased with arbitrary width)
    void drawLine(float x1, float y1, float x2, float y2, float lineWidth, const Color& c) {
        if (lineWidth <= 0.0f) return;
        float halfW = lineWidth * 0.5f;
        float minX = std::min(x1, x2) - halfW - 1.0f;
        float minY = std::min(y1, y2) - halfW - 1.0f;
        float maxX = std::max(x1, x2) + halfW + 1.0f;
        float maxY = std::max(y1, y2) + halfW + 1.0f;

        int ix0 = std::max(0, static_cast<int>(std::floor(minX)));
        int iy0 = std::max(0, static_cast<int>(std::floor(minY)));
        int ix1 = std::min(width_ - 1, static_cast<int>(std::ceil(maxX)));
        int iy1 = std::min(height_ - 1, static_cast<int>(std::ceil(maxY)));

        float vx = x2 - x1;
        float vy = y2 - y1;
        float lenSq = vx * vx + vy * vy;

        for (int py = iy0; py <= iy1; ++py) {
            float fy = py + 0.5f;
            for (int px = ix0; px <= ix1; ++px) {
                float fx = px + 0.5f;
                float t = 0.0f;
                if (lenSq > 1e-6f) {
                    t = std::clamp(((fx - x1) * vx + (fy - y1) * vy) / lenSq, 0.0f, 1.0f);
                }
                float projX = x1 + t * vx;
                float projY = y1 + t * vy;
                float dist = std::hypot(fx - projX, fy - projY);
                float sdf = dist - halfW;
                float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                if (cov > 0.0f) blendPixel(px, py, c, cov);
            }
        }
    }

    // Scanline Polygon Fill + Anti-Aliased Edge Stroke
    void fillPolygon(const std::vector<Point2D>& pts, const Color& c) {
        if (pts.size() < 3) return;
        float minY = pts[0].y, maxY = pts[0].y;
        for (const auto& p : pts) {
            minY = std::min(minY, p.y);
            maxY = std::max(maxY, p.y);
        }
        int iy0 = std::max(0, static_cast<int>(std::floor(minY)));
        int iy1 = std::min(height_ - 1, static_cast<int>(std::ceil(maxY)));

        std::vector<float> nodes;
        nodes.reserve(pts.size());
        for (int py = iy0; py <= iy1; ++py) {
            float fy = py + 0.5f;
            nodes.clear();
            size_t j = pts.size() - 1;
            for (size_t i = 0; i < pts.size(); ++i) {
                if ((pts[i].y < fy && pts[j].y >= fy) || (pts[j].y < fy && pts[i].y >= fy)) {
                    nodes.push_back(pts[i].x + (fy - pts[i].y) / (pts[j].y - pts[i].y) * (pts[j].x - pts[i].x));
                }
                j = i;
            }
            std::sort(nodes.begin(), nodes.end());
            for (size_t i = 0; i + 1 < nodes.size(); i += 2) {
                int xStart = std::max(0, static_cast<int>(std::floor(nodes[i])));
                int xEnd = std::min(width_ - 1, static_cast<int>(std::ceil(nodes[i + 1])));
                for (int px = xStart; px <= xEnd; ++px) {
                    float fx = px + 0.5f;
                    if (fx >= nodes[i] && fx <= nodes[i + 1]) {
                        blendPixel(px, py, c, 1.0f);
                    }
                }
            }
        }
    }

    // fillPolygon with antialiased edges, for thin slanted shapes: four scan lines per pixel row, each
    // with the exact horizontal overlap of its spans.
    void fillPolygonSmooth(const std::vector<Point2D>& pts, const Color& c) {
        if (pts.size() < 3 || width_ <= 0) return;
        float minY = pts[0].y, maxY = pts[0].y;
        for (const auto& p : pts) {
            minY = std::min(minY, p.y);
            maxY = std::max(maxY, p.y);
        }
        const int iy0 = std::max(0, static_cast<int>(std::floor(minY)));
        const int iy1 = std::min(height_ - 1, static_cast<int>(std::ceil(maxY)));
        constexpr int kSub = 4;
        std::vector<float> nodes, cover(static_cast<size_t>(width_));
        nodes.reserve(pts.size());
        for (int py = iy0; py <= iy1; ++py) {
            std::fill(cover.begin(), cover.end(), 0.0f);
            for (int s = 0; s < kSub; ++s) {
                const float fy = py + (s + 0.5f) / kSub;
                nodes.clear();
                for (size_t i = 0, j = pts.size() - 1; i < pts.size(); j = i++) {
                    if ((pts[i].y < fy && pts[j].y >= fy) || (pts[j].y < fy && pts[i].y >= fy))
                        nodes.push_back(pts[i].x + (fy - pts[i].y) / (pts[j].y - pts[i].y) * (pts[j].x - pts[i].x));
                }
                std::sort(nodes.begin(), nodes.end());
                for (size_t i = 0; i + 1 < nodes.size(); i += 2) {
                    const float a = std::max(0.0f, nodes[i]), b = std::min(static_cast<float>(width_), nodes[i + 1]);
                    for (int px = static_cast<int>(a); px < width_ && px < b; ++px)
                        cover[static_cast<size_t>(px)] += (std::min(b, px + 1.0f) - std::max(a, static_cast<float>(px))) / kSub;
                }
            }
            for (int px = 0; px < width_; ++px)
                if (cover[static_cast<size_t>(px)] > 0.0f) blendPixel(px, py, c, cover[static_cast<size_t>(px)]);
        }
    }

    // Text. (x, y) is the top-left of the legacy 5x7 glyph box (7 * scale pixels tall, scale = fontSize / 8),
    // so layouts written for the bitmap font keep working. With a system font (CoreText, or stb_truetype
    // outside macOS) the glyphs are antialiased and vertically centred on the same line.
    void drawText(const std::string& text, float x, float y, float fontSize, const Color& c) {
        if (drawTextVector(text, x, y, fontSize, c)) return;
        drawTextBitmap(text, x, y, fontSize, c);
    }

#ifdef GR_CORETEXT
    bool drawTextVector(const std::string& text, float x, float y, float fontSize, const Color& c) {
        if (text.empty()) return true;
        ct::Line L;
        if (!ct::makeLine(text, fontSize, L)) return false;
        const int pad = 2;
        const int w = static_cast<int>(std::ceil(L.width)) + 2 * pad;
        const int h = static_cast<int>(std::ceil(L.asc + L.desc)) + 2 * pad;
        if (w <= 0 || h <= 0 || w > 4096 || h > 1024) return false;
        std::vector<uint8_t> mask(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
        CGContextRef ctx = CGBitmapContextCreate(mask.data(), static_cast<size_t>(w), static_cast<size_t>(h), 8,
                                                 static_cast<size_t>(w), nullptr, kCGImageAlphaOnly);
        if (!ctx) return false;
        CGContextSetTextPosition(ctx, pad, pad + L.desc);
        CTLineDraw(L.line, ctx);
        CGContextRelease(ctx);

        const float scale = std::max(1.0f, fontSize / 8.0f);
        const float cap = static_cast<float>(CTFontGetCapHeight(L.font));
        const float baseline = y + 3.5f * scale + cap * 0.5f;   // digits centred on the legacy glyph box
        const int x0 = static_cast<int>(std::round(x)) - pad;
        const int y0 = static_cast<int>(std::round(baseline - (static_cast<float>(h) - pad - L.desc)));
        for (int r = 0; r < h; ++r) {
            for (int col = 0; col < w; ++col) {
                const uint8_t a = mask[static_cast<size_t>(r) * static_cast<size_t>(w) + static_cast<size_t>(col)];
                if (a) blendPixel(x0 + col, y0 + r, c, a / 255.0f);
            }
        }
        return true;
    }
#else
    bool drawTextVector(const std::string& text, float x, float y, float fontSize, const Color& c) {
        uifont::Font* font = uifont::Font::get();
        if (!font) return false;
        if (!(fontSize > 0.0f && fontSize <= 512.0f)) return true;
        const float scale = std::max(1.0f, fontSize / 8.0f);
        // capitals centred on the legacy glyph box
        const int baseline = static_cast<int>(std::lround(y + 3.5f * scale + font->capHeight(fontSize) * 0.5f));
        font->render(text, fontSize, x, baseline, [&](const uifont::Glyph& g, int gx, int gy) {
            for (int r = 0; r < g.h; ++r)
                for (int col = 0; col < g.w; ++col) {
                    const uint8_t a = g.mask[static_cast<size_t>(r) * static_cast<size_t>(g.w) + static_cast<size_t>(col)];
                    if (a) blendPixel(gx + col, gy + r, c, a / 255.0f);
                }
        });
        return true;
    }
#endif

    // Crisp Embedded 5x7 Bitmap Font Renderer (fallback)
    void drawTextBitmap(const std::string& text, float x, float y, float fontSize, const Color& c) {
        float scale = std::max(1.0f, fontSize / 8.0f);
        float cursorX = x;
        for (char ch : text) {
            const uint8_t* glyph = getGlyph5x7(ch);
            for (int col = 0; col < 5; ++col) {
                uint8_t bits = glyph[col];
                for (int row = 0; row < 7; ++row) {
                    if (bits & (1 << row)) {
                        int px0 = static_cast<int>(std::round(cursorX + col * scale));
                        int py0 = static_cast<int>(std::round(y + row * scale));
                        int px1 = static_cast<int>(std::round(cursorX + (col + 1) * scale));
                        int py1 = static_cast<int>(std::round(y + (row + 1) * scale));
                        for (int py = py0; py < std::max(py0 + 1, py1); ++py) {
                            for (int px = px0; px < std::max(px0 + 1, px1); ++px) {
                                blendPixel(px, py, c, 1.0f);
                            }
                        }
                    }
                }
            }
            cursorX += 6.0f * scale;
        }
    }

    // Zero-dependency 32-bit RGBA PNG Encoder (Uncompressed DEFLATE + CRC32/Adler32)
    // Runs on the background worker thread in < 0.1 ms for typical widget sizes
    bool writePNGFile(const std::string& tmpPath, const std::string& finalPath) const {
        if (width_ <= 0 || height_ <= 0) return false;
        std::vector<uint8_t> out;
        const size_t rowBytes = static_cast<size_t>(width_ * 4 + 1);
        const size_t rawSize = rowBytes * static_cast<size_t>(height_);
        out.reserve(rawSize + 256);

        // PNG Signature
        static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
        out.insert(out.end(), sig, sig + 8);

        // IHDR Chunk
        uint8_t ihdr[13];
        putU32BE(&ihdr[0], static_cast<uint32_t>(width_));
        putU32BE(&ihdr[4], static_cast<uint32_t>(height_));
        ihdr[8] = 8;  // 8-bit depth
        ihdr[9] = 6;  // Color type 6: Truecolor with Alpha (RGBA)
        ihdr[10] = 0; // Compression
        ihdr[11] = 0; // Filter
        ihdr[12] = 0; // Interlace
        writeChunk(out, "IHDR", ihdr, 13);

        // IDAT payload: zlib header (0x78, 0x01) + stored blocks + Adler32
        std::vector<uint8_t> idat;
        idat.reserve(rawSize + (rawSize / 65535 + 2) * 5 + 6);
        idat.push_back(0x78);
        idat.push_back(0x01);

        // Build scanlines with filter byte 0
        std::vector<uint8_t> raw(rawSize);
        uint32_t s1 = 1, s2 = 0;
        for (int y = 0; y < height_; ++y) {
            size_t dstOff = static_cast<size_t>(y) * rowBytes;
            raw[dstOff] = 0; // Filter type 0 (None)
            std::memcpy(&raw[dstOff + 1], &pixels_[static_cast<size_t>(y * width_ * 4)], static_cast<size_t>(width_ * 4));
        }

        // Compute Adler32 & emit stored DEFLATE blocks (max 65535 bytes each)
        size_t pos = 0;
        while (pos < rawSize) {
            size_t chunk = std::min<size_t>(65535, rawSize - pos);
            bool last = (pos + chunk == rawSize);
            idat.push_back(last ? 0x01 : 0x00);
            uint16_t len = static_cast<uint16_t>(chunk);
            uint16_t nlen = ~len;
            idat.push_back(static_cast<uint8_t>(len & 0xFF));
            idat.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
            idat.push_back(static_cast<uint8_t>(nlen & 0xFF));
            idat.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFF));
            idat.insert(idat.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                        raw.begin() + static_cast<std::ptrdiff_t>(pos + chunk));

            // Adler32 in chunks of 5552 bytes to avoid modulo inside inner loop
            size_t rem = chunk;
            const uint8_t* p = &raw[pos];
            while (rem > 0) {
                size_t k = std::min<size_t>(5552, rem);
                for (size_t i = 0; i < k; ++i) {
                    s1 += p[i];
                    s2 += s1;
                }
                s1 %= 65521;
                s2 %= 65521;
                p += k;
                rem -= k;
            }
            pos += chunk;
        }
        uint32_t adler = (s2 << 16) | s1;
        uint8_t adlerBytes[4];
        putU32BE(adlerBytes, adler);
        idat.insert(idat.end(), adlerBytes, adlerBytes + 4);
        writeChunk(out, "IDAT", idat.data(), idat.size());

        // IEND Chunk
        writeChunk(out, "IEND", nullptr, 0);

        FILE* fp = std::fopen(tmpPath.c_str(), "wb");
        if (!fp) return false;
        size_t written = std::fwrite(out.data(), 1, out.size(), fp);
        std::fclose(fp);
        if (written != out.size()) return false;
        replaceFile(tmpPath.c_str(), finalPath.c_str());
        return true;
    }

private:
    int width_ = 0;
    int height_ = 0;
    std::vector<uint8_t> pixels_;

    static void putU32BE(uint8_t* b, uint32_t v) {
        b[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
        b[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
        b[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
        b[3] = static_cast<uint8_t>(v & 0xFF);
    }

    static uint32_t crc32Update(uint32_t crc, const uint8_t* buf, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            crc ^= buf[i];
            for (int k = 0; k < 8; ++k) {
                crc = (crc & 1) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            }
        }
        return crc;
    }

    static void writeChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
        uint8_t lenBytes[4];
        putU32BE(lenBytes, static_cast<uint32_t>(len));
        out.insert(out.end(), lenBytes, lenBytes + 4);
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(type), reinterpret_cast<const uint8_t*>(type) + 4);
        if (len > 0 && data) {
            out.insert(out.end(), data, data + len);
        }
        uint32_t crc = 0xFFFFFFFFu;
        crc = crc32Update(crc, reinterpret_cast<const uint8_t*>(type), 4);
        if (len > 0 && data) crc = crc32Update(crc, data, len);
        crc ^= 0xFFFFFFFFu;
        uint8_t crcBytes[4];
        putU32BE(crcBytes, crc);
        out.insert(out.end(), crcBytes, crcBytes + 4);
    }

    static const uint8_t* getGlyph5x7(char c) {
        static const uint8_t digits[10][5] = {
            {0x3E, 0x51, 0x49, 0x45, 0x3E}, // 0
            {0x00, 0x42, 0x7F, 0x40, 0x00}, // 1
            {0x42, 0x61, 0x51, 0x49, 0x46}, // 2
            {0x21, 0x41, 0x45, 0x4B, 0x31}, // 3
            {0x18, 0x14, 0x12, 0x7F, 0x10}, // 4
            {0x27, 0x45, 0x45, 0x45, 0x39}, // 5
            {0x3C, 0x4A, 0x49, 0x49, 0x30}, // 6
            {0x01, 0x71, 0x09, 0x05, 0x03}, // 7
            {0x36, 0x49, 0x49, 0x49, 0x36}, // 8
            {0x06, 0x49, 0x49, 0x29, 0x1E}  // 9
        };
        static const uint8_t upper[26][5] = {
            {0x7E, 0x11, 0x11, 0x11, 0x7E}, // A
            {0x7F, 0x49, 0x49, 0x49, 0x36}, // B
            {0x3E, 0x41, 0x41, 0x41, 0x22}, // C
            {0x7F, 0x41, 0x41, 0x22, 0x1C}, // D
            {0x7F, 0x49, 0x49, 0x49, 0x41}, // E
            {0x7F, 0x09, 0x09, 0x09, 0x01}, // F
            {0x3E, 0x41, 0x49, 0x49, 0x7A}, // G
            {0x7F, 0x08, 0x08, 0x08, 0x7F}, // H
            {0x00, 0x41, 0x7F, 0x41, 0x00}, // I
            {0x20, 0x40, 0x41, 0x3F, 0x01}, // J
            {0x7F, 0x08, 0x14, 0x22, 0x41}, // K
            {0x7F, 0x40, 0x40, 0x40, 0x40}, // L
            {0x7F, 0x02, 0x0C, 0x02, 0x7F}, // M
            {0x7F, 0x04, 0x08, 0x10, 0x7F}, // N
            {0x3E, 0x41, 0x41, 0x41, 0x3E}, // O
            {0x7F, 0x09, 0x09, 0x09, 0x06}, // P
            {0x3E, 0x41, 0x51, 0x21, 0x5E}, // Q
            {0x7F, 0x09, 0x19, 0x29, 0x46}, // R
            {0x46, 0x49, 0x49, 0x49, 0x31}, // S
            {0x01, 0x01, 0x7F, 0x01, 0x01}, // T
            {0x3F, 0x40, 0x40, 0x40, 0x3F}, // U
            {0x1F, 0x20, 0x40, 0x20, 0x1F}, // V
            {0x3F, 0x40, 0x38, 0x40, 0x3F}, // W
            {0x63, 0x14, 0x08, 0x14, 0x63}, // X
            {0x07, 0x08, 0x70, 0x08, 0x07}, // Y
            {0x61, 0x51, 0x49, 0x45, 0x43}  // Z
        };
        static const uint8_t lower[26][5] = {
            {0x20, 0x54, 0x54, 0x54, 0x78}, // a
            {0x7F, 0x48, 0x44, 0x44, 0x38}, // b
            {0x38, 0x44, 0x44, 0x44, 0x20}, // c
            {0x38, 0x44, 0x44, 0x48, 0x7F}, // d
            {0x38, 0x54, 0x54, 0x54, 0x18}, // e
            {0x08, 0x7E, 0x09, 0x01, 0x02}, // f
            {0x0C, 0x52, 0x52, 0x52, 0x3E}, // g
            {0x7F, 0x08, 0x04, 0x04, 0x78}, // h
            {0x00, 0x44, 0x7D, 0x40, 0x00}, // i
            {0x20, 0x40, 0x44, 0x3D, 0x00}, // j
            {0x7F, 0x10, 0x28, 0x44, 0x00}, // k
            {0x00, 0x41, 0x7F, 0x40, 0x00}, // l
            {0x7C, 0x04, 0x18, 0x04, 0x78}, // m
            {0x7C, 0x08, 0x04, 0x04, 0x78}, // n
            {0x38, 0x44, 0x44, 0x44, 0x38}, // o
            {0x7C, 0x14, 0x14, 0x14, 0x08}, // p
            {0x08, 0x14, 0x14, 0x18, 0x7C}, // q
            {0x7C, 0x08, 0x04, 0x04, 0x08}, // r
            {0x48, 0x54, 0x54, 0x54, 0x20}, // s
            {0x04, 0x3F, 0x44, 0x40, 0x20}, // t
            {0x3C, 0x40, 0x40, 0x20, 0x7C}, // u
            {0x1C, 0x20, 0x40, 0x20, 0x1C}, // v
            {0x3C, 0x40, 0x30, 0x40, 0x3C}, // w
            {0x44, 0x28, 0x10, 0x28, 0x44}, // x
            {0x0C, 0x50, 0x50, 0x50, 0x3C}, // y
            {0x44, 0x64, 0x54, 0x4C, 0x44}  // z
        };
        static const uint8_t minus[5] = {0x08, 0x08, 0x08, 0x08, 0x08};
        static const uint8_t under[5] = {0x40, 0x40, 0x40, 0x40, 0x40};
        static const uint8_t plus[5]  = {0x08, 0x08, 0x3E, 0x08, 0x08};
        static const uint8_t dot[5]   = {0x00, 0x60, 0x60, 0x00, 0x00};
        static const uint8_t colon[5] = {0x00, 0x36, 0x36, 0x00, 0x00};
        static const uint8_t slash[5] = {0x20, 0x10, 0x08, 0x04, 0x02};
        static const uint8_t tilde[5] = {0x08, 0x04, 0x08, 0x10, 0x08};
        static const uint8_t lparen[5]= {0x00, 0x1C, 0x22, 0x41, 0x00};
        static const uint8_t rparen[5]= {0x00, 0x41, 0x22, 0x1C, 0x00};
        static const uint8_t space[5] = {0x00, 0x00, 0x00, 0x00, 0x00};
        static const uint8_t comma[5] = {0x00, 0x50, 0x30, 0x00, 0x00};
        static const uint8_t excl[5]  = {0x00, 0x00, 0x5F, 0x00, 0x00};
        static const uint8_t quest[5] = {0x02, 0x01, 0x51, 0x09, 0x06};
        static const uint8_t equal[5] = {0x14, 0x14, 0x14, 0x14, 0x14};
        static const uint8_t lt[5]    = {0x08, 0x14, 0x22, 0x41, 0x00};
        static const uint8_t gt[5]    = {0x00, 0x41, 0x22, 0x14, 0x08};
        static const uint8_t lbrk[5]  = {0x00, 0x7F, 0x41, 0x41, 0x00};
        static const uint8_t rbrk[5]  = {0x00, 0x41, 0x41, 0x7F, 0x00};
        static const uint8_t hash[5]  = {0x14, 0x7F, 0x14, 0x7F, 0x14};
        static const uint8_t pct[5]   = {0x23, 0x13, 0x08, 0x64, 0x62};
        static const uint8_t star[5]  = {0x14, 0x08, 0x3E, 0x08, 0x14};
        static const uint8_t apos[5]  = {0x00, 0x05, 0x03, 0x00, 0x00};
        static const uint8_t amp[5]   = {0x36, 0x49, 0x55, 0x22, 0x50};

        if (c >= '0' && c <= '9') return digits[c - '0'];
        if (c >= 'A' && c <= 'Z') return upper[c - 'A'];
        if (c >= 'a' && c <= 'z') return lower[c - 'a'];
        if (c == '-') return minus;
        if (c == '_') return under;
        if (c == '+') return plus;
        if (c == '.') return dot;
        if (c == ':') return colon;
        if (c == '/') return slash;
        if (c == '~') return tilde;
        if (c == '(') return lparen;
        if (c == ')') return rparen;
        if (c == ',') return comma;
        if (c == '!') return excl;
        if (c == '?') return quest;
        if (c == '=') return equal;
        if (c == '<') return lt;
        if (c == '>') return gt;
        if (c == '[') return lbrk;
        if (c == ']') return rbrk;
        if (c == '#') return hash;
        if (c == '%') return pct;
        if (c == '*') return star;
        if (c == '\'') return apos;
        if (c == '&') return amp;
        return space;
    }
};

// ============================================================================
// 6. PLUGDATA ABI HEADER & RUNTIME DETECTION
// ============================================================================

using PlugDataDrawCallback = void (*)(void* obj, int layer, t_symbol* sym, int argc, t_atom* argv);
using PlugDataPropertiesCallback = void (*)(void* obj, t_symbol* sym, int argc, t_atom* argv);

using PdluaMouseFn = void (*)(void* o, int x, int y);

// The end of t_pdlua (pdlua.h) differs between PlugData versions; everything after t_pdlua_gfx.current_layer
// lives in one of two layouts, chosen at run time (pdluaLayoutV2(), see detectPdluaLayout()):
//   v1: PlugData up to 0.9.3 (which only uses the draw callback) and 0.9.4-test1
//   v2: PlugData 0.9.4-test2 and later (pd-lua 387944d): repaint_clock, is_selected and pdlua_gfx_select come
//       before the draw callback
// Offsets are relative to the object (64-bit, t_object of 48 bytes; +8 on Windows).
struct PdluaTailV1 {
    PlugDataDrawCallback plugdata_draw_callback;             // +0x98
    PdluaMouseFn pdlua_gfx_mouse_down;                       // +0xA0
    PdluaMouseFn pdlua_gfx_mouse_up;                         // +0xA8
    PdluaMouseFn pdlua_gfx_mouse_move;                       // +0xB0
    PdluaMouseFn pdlua_gfx_mouse_drag;                       // +0xB8
    PdluaMouseFn pdlua_gfx_mouse_enter;                      // +0xC0
    PdluaMouseFn pdlua_gfx_mouse_exit;                       // +0xC8
    void (*pdlua_gfx_repaint)(void* o, int firsttime);       // +0xD0
    PlugDataPropertiesCallback plugdata_properties_callback; // +0xD8 (t_pdlua_properties)
    t_class* pdlua_class;                                    // +0xE0
    t_class* pdlua_class_gfx;                                // +0xE8
    t_signal** sp;                                           // +0xF0
};
struct PdluaTailV2 {
    void* repaint_clock;                                     // +0x98 (pdlua's own t_clock*)
    int is_selected;                                         // +0xA0
    void (*pdlua_gfx_select)(void* o, int state);            // +0xA8
    PlugDataDrawCallback plugdata_draw_callback;             // +0xB0
    PdluaMouseFn pdlua_gfx_mouse_down;                       // +0xB8
    PdluaMouseFn pdlua_gfx_mouse_up;                         // +0xC0
    PdluaMouseFn pdlua_gfx_mouse_move;                       // +0xC8
    PdluaMouseFn pdlua_gfx_mouse_drag;                       // +0xD0
    PdluaMouseFn pdlua_gfx_mouse_enter;                      // +0xD8
    PdluaMouseFn pdlua_gfx_mouse_exit;                       // +0xE0
    void (*pdlua_gfx_repaint)(void* o, int firsttime);       // +0xE8
    PlugDataPropertiesCallback plugdata_properties_callback; // +0xF0 (t_pdlua_properties)
    t_class* pdlua_class;                                    // +0xF8
    t_class* pdlua_class_gfx;                                // +0x100
    t_signal** sp;                                           // +0x108
};

// 0: not known yet (Pd Vanilla, or before the first object), 1: v1, 2: v2. Set once by detectPdluaLayout(),
// on Pd's thread, before any object fills its function pointers.
inline std::atomic<int>& pdluaLayoutState() {
    static std::atomic<int> s{0};
    return s;
}
inline bool pdluaLayoutV2() { return pdluaLayoutState().load(std::memory_order_relaxed) == 2; }

// The part of t_pdlua_gfx (compiled with -DPLUGDATA) shared by all versions, then the rest of t_pdlua
struct PlugDataGfxLayout {
    int width;                                     // +0x00 (Object +0x80)
    int height;                                    // +0x04 (Object +0x84)
    void* object;                                  // +0x08 (Object +0x88)
    int current_layer;                             // +0x10 (Object +0x90)
    union {                                        // v2 first: it is the larger, so hdr{} zeroes all of it
        PdluaTailV2 v2;
        PdluaTailV1 v1;
    };                                             // +0x18 (Object +0x98)
};

// Matches the exact binary layout of struct pdlua in PlugData (pdlua.h)
struct PdLuaCompatibleHeader {
    t_object pd;                   // +0x00 (48 bytes on 64-bit)
    int inlets;                    // +0x30
    void* proxy_in;                // +0x38
    t_inlet** in;                  // +0x40
    int outlets;                   // +0x48
    t_outlet** out;                // +0x50
    int siginlets;                 // +0x58
    int sigoutlets;                // +0x5C
    int sig_warned;                // +0x60
    int sig_count;                 // +0x64
    t_int* sig_nchans;             // +0x68
    t_canvas* canvas;              // +0x70
    int has_gui;                   // +0x78
    PlugDataGfxLayout gfx;         // +0x80, with the rest of t_pdlua (v1 or v2)

    // Written by PlugData when it builds the object's view; null elsewhere
    PlugDataDrawCallback& drawCallback() {
        return pdluaLayoutV2() ? gfx.v2.plugdata_draw_callback : gfx.v1.plugdata_draw_callback;
    }
    PlugDataDrawCallback drawCallback() const {
        return pdluaLayoutV2() ? gfx.v2.plugdata_draw_callback : gfx.v1.plugdata_draw_callback;
    }
    PlugDataPropertiesCallback propertiesCallback() const {
        return pdluaLayoutV2() ? gfx.v2.plugdata_properties_callback : gfx.v1.plugdata_properties_callback;
    }
};

#if INTPTR_MAX == INT64_MAX
// On Windows the MS bit field layout makes t_object 56 bytes (48 elsewhere): everything moves up by 8
#if defined(_WIN32)
constexpr size_t kPdluaShift = 8;
#else
constexpr size_t kPdluaShift = 0;
#endif
constexpr size_t kPdluaTail = 0x98;   // offset of the v1/v2 union in the object (without kPdluaShift)
static_assert(offsetof(PdLuaCompatibleHeader, has_gui) == 0x78 + kPdluaShift, "has_gui offset for PlugData ABI");
static_assert(offsetof(PdLuaCompatibleHeader, gfx.width) == 0x80 + kPdluaShift, "gfx.width offset for PlugData ABI");
static_assert(offsetof(PdLuaCompatibleHeader, gfx.current_layer) == 0x90 + kPdluaShift, "current_layer offset for PlugData ABI");
static_assert(offsetof(PdLuaCompatibleHeader, gfx.v1) == kPdluaTail + kPdluaShift, "t_pdlua tail offset for PlugData ABI");
static_assert(offsetof(PdluaTailV1, plugdata_draw_callback) == 0x98 - kPdluaTail, "v1 draw callback");
static_assert(offsetof(PdluaTailV1, pdlua_gfx_repaint) == 0xD0 - kPdluaTail, "v1 repaint");
static_assert(offsetof(PdluaTailV1, plugdata_properties_callback) == 0xD8 - kPdluaTail, "v1 properties callback");
static_assert(offsetof(PdluaTailV1, pdlua_class) == 0xE0 - kPdluaTail, "v1 pdlua_class");
static_assert(sizeof(PdluaTailV1) == 0xF8 - kPdluaTail, "v1 size");
static_assert(offsetof(PdluaTailV2, pdlua_gfx_select) == 0xA8 - kPdluaTail, "v2 select");
static_assert(offsetof(PdluaTailV2, plugdata_draw_callback) == 0xB0 - kPdluaTail, "v2 draw callback");
static_assert(offsetof(PdluaTailV2, pdlua_gfx_repaint) == 0xE8 - kPdluaTail, "v2 repaint");
static_assert(offsetof(PdluaTailV2, plugdata_properties_callback) == 0xF0 - kPdluaTail, "v2 properties callback");
static_assert(offsetof(PdluaTailV2, pdlua_class) == 0xF8 - kPdluaTail, "v2 pdlua_class");
static_assert(sizeof(PdluaTailV2) == 0x110 - kPdluaTail, "v2 size");
static_assert(sizeof(PdLuaCompatibleHeader) == 0x110 + kPdluaShift, "PdLuaCompatibleHeader size (the larger layout)");
#endif

// Which t_pdlua layout this PlugData uses. Up to 0.9.3 (plugdata_register_class): v1. On 0.9.4+ a throwaway
// [pdlua] object tells: pdlua_object_new() stores the object's own class in pdlua_class, which is at +0xE0 in v1
// and at +0xF8 in v2 (in v2, +0xE0 holds a function pointer or null, never the class). Unknown: v2, the newest.
// Must run on Pd's thread with a current canvas (from an object's constructor).
inline void detectPdluaLayout() {
    auto& state = pdluaLayoutState();
    if (state.load(std::memory_order_relaxed) != 0) return;
    if (getPlugDataRegisterClass()) {
        state.store(1);
        return;
    }
    if (!isPlugDataLuaHost()) return;   // Pd Vanilla: nothing to detect (and a later object may not retry)
    int layout = 2;
#if INTPTR_MAX == INT64_MAX
    t_pd* prev = pd_newest();
    typedmess(&pd_objectmaker, gensym("pdlua"), 0, nullptr);
    t_pd* probe = pd_newest();
    if (probe && probe != prev) {
        const auto* base = reinterpret_cast<const unsigned char*>(probe);
        const t_class* own = *probe;
        const t_class* atV1 = nullptr;
        const t_class* atV2 = nullptr;
        std::memcpy(&atV1, base + 0xE0 + kPdluaShift, sizeof atV1);
        if (atV1 == own) {
            layout = 1;
        } else {
            std::memcpy(&atV2, base + 0xF8 + kPdluaShift, sizeof atV2);
            if (atV2 != own) post("gramsci: unknown PlugData pdlua layout, assuming the newest");
        }
        pd_free(probe);
    } else {
        post("gramsci: could not create [pdlua] to check PlugData's layout, assuming the newest");
    }
#endif
    state.store(layout);
}

inline void ensurePlugDataBridgeLoaded(t_canvas* cnv) {
    static bool loaded = false;
    if (loaded || !getPlugDataRegisterClass()) return;   // PlugData <= 0.9.3
    loaded = true;

    // Write a tiny bridge script that forwards PlugData's LuaObject
    // repaint & mouse callbacks to our native C++ Pd objects via pd.send()
    const std::string bridgeFile = tempDir() + "/gramsci_plugdata_bridge.lua";
    const char* bridgePath = bridgeFile.c_str();
    FILE* fp = std::fopen(bridgePath, "w");
    if (!fp) return;
    std::fprintf(fp,
        "if not pd._gramsci_hooked then\n"
        "  pd._gramsci_hooked = true\n"
        "  local orig_repaint = pd._repaint\n"
        "  local orig_mouse = pd._mouseevent\n"
        "  pd._repaint = function(obj)\n"
        "    if pd._objects[obj] then orig_repaint(obj)\n"
        "    else pd.send(string.lower(string.format('__gramsci_%%p', obj)), '_gramsci_repaint', {}) end\n"
        "  end\n"
        "  pd._mouseevent = function(obj, x, y, etype)\n"
        "    if pd._objects[obj] then orig_mouse(obj, x, y, etype)\n"
        "    else pd.send(string.lower(string.format('__gramsci_%%p', obj)), '_gramsci_mouse', {x, y, etype}) end\n"
        "  end\n"
        "end\n");
    std::fclose(fp);

    // Instantiate a temporary [pdlua] controller object and send "load" to its proxy inlet 0
    // (Note: pdlua uses CLASS_NOINLET so messages must go to proxy_in, not the object header!)
    t_pd* prevNewest = pd_newest();
    if (cnv) canvas_setcurrent(cnv);
    typedmess(&pd_objectmaker, gensym("pdlua"), 0, nullptr);
    t_pd* luaObj = pd_newest();
    if (cnv) canvas_unsetcurrent(cnv);

    if (luaObj && luaObj != prevNewest) {
        auto* luaHdr = reinterpret_cast<PdLuaCompatibleHeader*>(luaObj);
        if (luaHdr->proxy_in) {
            t_atom arg;
            SETSYMBOL(&arg, gensym(bridgePath));
            typedmess(reinterpret_cast<t_pd*>(luaHdr->proxy_in), gensym("load"), 1, &arg);
        }
    }
}

// ============================================================================
// 7. UNIFIED GRAPHICS CONTEXT (p5.js / openFrameworks style API)
// ============================================================================

class Graphics {
public:
    // baseScale: pixels of the surface per unit of the object (a zoomed patch window)
    Graphics(RasterSurface* surface, void* pdObj, int layer, PlugDataDrawCallback pdCallback, float baseScale = 1.0f)
        : surface_(surface), pd_obj_(pdObj), layer_(layer), pd_cb_(pdCallback), base_scale_(baseScale) {
        resetTransform();
    }

    void setColor(uint8_t r, uint8_t g, uint8_t b, float a01 = 1.0f) {
        current_color_ = Color(r, g, b, static_cast<uint8_t>(std::clamp(a01, 0.0f, 1.0f) * 255.0f + 0.5f));
        if (pd_cb_) {
            t_atom args[4];
            SETFLOAT(&args[0], static_cast<t_float>(r));
            SETFLOAT(&args[1], static_cast<t_float>(g));
            SETFLOAT(&args[2], static_cast<t_float>(b));
            SETFLOAT(&args[3], static_cast<t_float>(std::clamp(a01, 0.0f, 1.0f)));
            pd_cb_(pd_obj_, layer_, gensym("lua_set_color"), 4, args);
        }
    }

    void setColor(const Color& c) {
        setColor(c.r, c.g, c.b, c.a / 255.0f);
    }

    // The ink of the canvas itself, for what is drawn straight on it: PlugData up to 0.9.4-test1 gives the text
    // color of its canvas theme (color id 1), whatever it is; elsewhere `fallback` (Pd Vanilla has a light canvas,
    // and 0.9.4-test2+ dropped the color ids)
    void setCanvasColor(const Color& fallback) {
        if (pdluaLayoutV2()) {
            setColor(fallback);
            return;
        }
        current_color_ = fallback;
        if (!pd_cb_) return;
        t_atom a;
        SETFLOAT(&a, 1.0f);
        pd_cb_(pd_obj_, layer_, gensym("lua_set_color"), 1, &a);
    }

    void setColorHSB(float h01, float s01, float b01, float a01 = 1.0f) {
        setColor(Color::fromHSB(h01, s01, b01, a01));
    }

    void fillAll() {
        if (pd_cb_) {
            pd_cb_(pd_obj_, layer_, gensym("lua_fill_all"), 0, nullptr);
        } else if (surface_) {
            surface_->fillAll(current_color_);
        }
    }

    void fillRect(float x, float y, float w, float h) {
        if (pd_cb_) {
            t_atom args[4];
            SETFLOAT(&args[0], x); SETFLOAT(&args[1], y);
            SETFLOAT(&args[2], w); SETFLOAT(&args[3], h);
            pd_cb_(pd_obj_, layer_, gensym("lua_fill_rect"), 4, args);
        } else if (surface_) {
            transformRect(x, y, w, h);
            surface_->fillRoundedRect(x, y, w, h, 0.0f, current_color_);
        }
    }

    void strokeRect(float x, float y, float w, float h, float lineWidth = 1.0f) {
        if (pd_cb_) {
            t_atom args[5];
            SETFLOAT(&args[0], x); SETFLOAT(&args[1], y);
            SETFLOAT(&args[2], w); SETFLOAT(&args[3], h);
            SETFLOAT(&args[4], lineWidth);
            pd_cb_(pd_obj_, layer_, gensym("lua_stroke_rect"), 5, args);
        } else if (surface_) {
            transformRect(x, y, w, h);
            surface_->strokeRoundedRect(x, y, w, h, 0.0f, lineWidth * sx_, current_color_);
        }
    }

    void fillRoundedRect(float x, float y, float w, float h, float radius) {
        if (pd_cb_) {
            t_atom args[5];
            SETFLOAT(&args[0], x); SETFLOAT(&args[1], y);
            SETFLOAT(&args[2], w); SETFLOAT(&args[3], h);
            SETFLOAT(&args[4], radius);
            pd_cb_(pd_obj_, layer_, gensym("lua_fill_rounded_rect"), 5, args);
        } else if (surface_) {
            transformRect(x, y, w, h);
            surface_->fillRoundedRect(x, y, w, h, radius * sx_, current_color_);
        }
    }

    void strokeRoundedRect(float x, float y, float w, float h, float radius, float lineWidth = 1.0f) {
        if (pd_cb_) {
            t_atom args[6];
            SETFLOAT(&args[0], x); SETFLOAT(&args[1], y);
            SETFLOAT(&args[2], w); SETFLOAT(&args[3], h);
            SETFLOAT(&args[4], radius);
            SETFLOAT(&args[5], lineWidth);
            pd_cb_(pd_obj_, layer_, gensym("lua_stroke_rounded_rect"), 6, args);
        } else if (surface_) {
            transformRect(x, y, w, h);
            surface_->strokeRoundedRect(x, y, w, h, radius * sx_, lineWidth * sx_, current_color_);
        }
    }

    void fillEllipse(float x, float y, float w, float h) {
        if (pd_cb_) {
            t_atom args[4];
            SETFLOAT(&args[0], x); SETFLOAT(&args[1], y);
            SETFLOAT(&args[2], w); SETFLOAT(&args[3], h);
            pd_cb_(pd_obj_, layer_, gensym("lua_fill_ellipse"), 4, args);
        } else if (surface_) {
            transformRect(x, y, w, h);
            surface_->fillEllipse(x, y, w, h, current_color_);
        }
    }

    void strokeEllipse(float x, float y, float w, float h, float lineWidth = 1.0f) {
        if (pd_cb_) {
            t_atom args[5];
            SETFLOAT(&args[0], x); SETFLOAT(&args[1], y);
            SETFLOAT(&args[2], w); SETFLOAT(&args[3], h);
            SETFLOAT(&args[4], lineWidth);
            pd_cb_(pd_obj_, layer_, gensym("lua_stroke_ellipse"), 5, args);
        } else if (surface_) {
            transformRect(x, y, w, h);
            surface_->strokeEllipse(x, y, w, h, lineWidth * sx_, current_color_);
        }
    }

    void drawLine(float x1, float y1, float x2, float y2, float lineWidth = 1.0f) {
        if (pd_cb_) {
            t_atom args[5];
            SETFLOAT(&args[0], x1); SETFLOAT(&args[1], y1);
            SETFLOAT(&args[2], x2); SETFLOAT(&args[3], y2);
            SETFLOAT(&args[4], lineWidth);
            pd_cb_(pd_obj_, layer_, gensym("lua_draw_line"), 5, args);
        } else if (surface_) {
            transformPoint(x1, y1);
            transformPoint(x2, y2);
            surface_->drawLine(x1, y1, x2, y2, lineWidth * sx_, current_color_);
        }
    }

    // text drawn at exactly the size asked for (see uiFontSize)
    void exactText() { exact_text_ = true; }

    void drawText(const std::string& text, float x, float y, float w, float fontSize = 10.0f) {
        if (!exact_text_) fontSize = uiFontSize(fontSize);
        if (pd_cb_) {
            t_atom args[6];
            SETSYMBOL(&args[0], gensym(text.c_str()));
            SETFLOAT(&args[1], x); SETFLOAT(&args[2], y);
            // PlugData wraps the text at this width: leave slack so a tight box never breaks the line
            SETFLOAT(&args[3], w * 1.05f + fontSize); SETFLOAT(&args[4], fontSize);
            SETFLOAT(&args[5], 0.0f);   // alignment: top left (read by PlugData 0.9.4+)
            pd_cb_(pd_obj_, layer_, gensym("lua_draw_text"), 6, args);
        } else if (surface_) {
            transformPoint(x, y);
            surface_->drawText(text, x, y, fontSize * sy_, current_color_);
        }
    }

    void strokePath(const Path& path, float lineWidth = 1.0f) {
        const auto& pts = path.points();
        if (pts.size() < 2) return;
        if (pd_cb_) {
            std::vector<t_atom> coords(pts.size() * 2 + 1);
            SETFLOAT(&coords[0], lineWidth);
            for (size_t i = 0; i < pts.size(); ++i) {
                SETFLOAT(&coords[i * 2 + 1], pts[i].x);
                SETFLOAT(&coords[i * 2 + 2], pts[i].y);
            }
            pd_cb_(pd_obj_, layer_, gensym("lua_stroke_path"), static_cast<int>(coords.size()), coords.data());
        } else if (surface_) {
            for (size_t i = 1; i < pts.size(); ++i) {
                drawLine(pts[i - 1].x, pts[i - 1].y, pts[i].x, pts[i].y, lineWidth);
            }
        }
    }

    void fillPath(const Path& path) {
        const auto& pts = path.points();
        if (pts.size() < 3) return;
        if (pd_cb_) {
            std::vector<t_atom> coords(pts.size() * 2);
            for (size_t i = 0; i < pts.size(); ++i) {
                SETFLOAT(&coords[i * 2], pts[i].x);
                SETFLOAT(&coords[i * 2 + 1], pts[i].y);
            }
            pd_cb_(pd_obj_, layer_, gensym("lua_fill_path"), static_cast<int>(coords.size()), coords.data());
        } else if (surface_) {
            std::vector<Point2D> tpts = pts;
            for (auto& p : tpts) transformPoint(p.x, p.y);
            surface_->fillPolygon(tpts, current_color_);
        }
    }

    // fillPath with antialiased edges (PlugData paths are already smooth)
    void fillPathSmooth(const Path& path) {
        if (pd_cb_ || !surface_) {
            fillPath(path);
            return;
        }
        std::vector<Point2D> pts = path.points();
        for (auto& p : pts) transformPoint(p.x, p.y);
        surface_->fillPolygonSmooth(pts, current_color_);
    }

    // Render any SVG path 'd' attribute (24x24 default viewBox, matching https://lucide.dev/)
    void strokeSvgPath(const std::string& d, float x, float y, float size,
                       float strokeWidth = 1.5f, float viewBox = 24.0f) {
        float s = size / std::max(1.0f, viewBox);
        auto paths = Path::fromSvgPath(d, x, y, s, s);
        for (const auto& p : paths) {
            strokePath(p, strokeWidth);
        }
    }

    void fillSvgPath(const std::string& d, float x, float y, float size, float viewBox = 24.0f) {
        float s = size / std::max(1.0f, viewBox);
        auto paths = Path::fromSvgPath(d, x, y, s, s);
        for (const auto& p : paths) {
            fillPath(p);
        }
    }

    // Official Lucide Icons (https://lucide.dev/, 24x24 viewBox)
    void drawLucideIcon(const std::string& name, float x, float y, float size,
                        float strokeWidth = 1.5f, bool filled = false) {
        float s = size / 24.0f;
        if (name == "power") {
            strokeSvgPath("M12 2v10", x, y, size, strokeWidth);
            strokeSvgPath("M18.4 6.6a9 9 0 1 1-12.77.04", x, y, size, strokeWidth);
            return;
        }
        if (name == "check") {
            strokeSvgPath("M20 6 9 17l-5-5", x, y, size, strokeWidth);
            return;
        }
        if (name == "x") {
            strokeSvgPath("M18 6 6 18", x, y, size, strokeWidth);
            strokeSvgPath("m6 6 12 12", x, y, size, strokeWidth);
            return;
        }
        if (name == "volume-x") {
            strokeSvgPath("M11 5 6 9H2v6h4l5 4V5z", x, y, size, strokeWidth);
            strokeSvgPath("m22 9-6 6", x, y, size, strokeWidth);
            strokeSvgPath("m16 9 6 6", x, y, size, strokeWidth);
            return;
        }
        if (name == "mic") {
            strokeSvgPath("M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3Z", x, y, size, strokeWidth);
            strokeSvgPath("M19 10v2a7 7 0 0 1-14 0v-2", x, y, size, strokeWidth);
            strokeSvgPath("M12 19v3", x, y, size, strokeWidth);
            return;
        }
        if (name == "mic-off") {
            strokeSvgPath("m2 2 20 20", x, y, size, strokeWidth);
            strokeSvgPath("M18.89 13.23A7.12 7.12 0 0 0 19 12v-2", x, y, size, strokeWidth);
            strokeSvgPath("M5 10v2a7 7 0 0 0 12 5", x, y, size, strokeWidth);
            strokeSvgPath("M15 9.34V5a3 3 0 0 0-5.68-1.33", x, y, size, strokeWidth);
            strokeSvgPath("M9 9v3a3 3 0 0 0 5.12 2.12", x, y, size, strokeWidth);
            strokeSvgPath("M12 19v3", x, y, size, strokeWidth);
            return;
        }
        if (name == "lock") {
            strokeSvgPath("M5 11h14v10H5z", x, y, size, strokeWidth);
            strokeSvgPath("M7 11V7a5 5 0 0 1 10 0v4", x, y, size, strokeWidth);
            return;
        }
        if (name == "lock-open") {
            strokeSvgPath("M5 11h14v10H5z", x, y, size, strokeWidth);
            strokeSvgPath("M7 11V7a5 5 0 0 1 9.9-1", x, y, size, strokeWidth);
            return;
        }
        if (name == "pencil") {
            strokeSvgPath("M21.174 6.812a1 1 0 0 0-3.986-3.987L3.842 16.174a2 2 0 0 0-.5.83l-1.321 4.352a.5.5 0 0 0 .623.622l4.353-1.32a2 2 0 0 0 .83-.497z", x, y, size, strokeWidth);
            strokeSvgPath("m15 5 4 4", x, y, size, strokeWidth);
            return;
        }
        if (name == "pencil-off") {
            strokeSvgPath("m10 10-6.157 6.162a2 2 0 0 0-.5.833l-1.322 4.36a.5.5 0 0 0 .622.624l4.358-1.323a2 2 0 0 0 .83-.5L14 13.982", x, y, size, strokeWidth);
            strokeSvgPath("m12.829 7.172 4.359-4.346a1 1 0 1 1 3.986 3.986l-4.353 4.353", x, y, size, strokeWidth);
            strokeSvgPath("m15 5 4 4", x, y, size, strokeWidth);
            strokeSvgPath("m2 2 20 20", x, y, size, strokeWidth);
            return;
        }
        if (name == "eye") {
            strokeSvgPath("M2 12c0 0 3-7 10-7c7 0 10 7 10 7c0 0-3 7-10 7c-7 0-10-7-10-7Z", x, y, size, strokeWidth);
            strokeSvgPath("M12 9a3 3 0 1 0 0 6a3 3 0 1 0 0-6", x, y, size, strokeWidth);
            return;
        }
        if (name == "eye-off") {
            strokeSvgPath("M9.88 9.88a3 3 0 1 0 4.24 4.24", x, y, size, strokeWidth);
            strokeSvgPath("M10.73 5.08A10.43 10.43 0 0 1 12 5c7 0 10 7 10 7a13.16 13.16 0 0 1-1.67 2.68", x, y, size, strokeWidth);
            strokeSvgPath("M6.61 6.61A13.526 13.526 0 0 0 2 12c0 0 3 7 10 7a9.74 9.74 0 0 0 5.39-1.61", x, y, size, strokeWidth);
            strokeSvgPath("m2 2 20 20", x, y, size, strokeWidth);
            return;
        }
        if (name == "sun") {
            strokeSvgPath("M12 8a4 4 0 1 0 0 8a4 4 0 1 0 0-8", x, y, size, strokeWidth);
            strokeSvgPath("M12 2v2", x, y, size, strokeWidth);
            strokeSvgPath("M12 20v2", x, y, size, strokeWidth);
            strokeSvgPath("m4.93 4.93 1.41 1.41", x, y, size, strokeWidth);
            strokeSvgPath("m17.66 17.66 1.41 1.41", x, y, size, strokeWidth);
            strokeSvgPath("M2 12h2", x, y, size, strokeWidth);
            strokeSvgPath("M20 12h2", x, y, size, strokeWidth);
            strokeSvgPath("m6.34 17.66-1.41 1.41", x, y, size, strokeWidth);
            strokeSvgPath("m19.07 4.93-1.41 1.41", x, y, size, strokeWidth);
            return;
        }
        if (name == "moon") {
            strokeSvgPath("M12 3a6 6 0 0 0 9 9 9 9 0 1 1-9-9Z", x, y, size, strokeWidth);
            return;
        }
        if (name == "play") {
            // Lucide 'play': <polygon points="6 3 20 12 6 21 6 3"/>
            const char* d = "M6 3 L20 12 L6 21 Z";
            if (filled) fillSvgPath(d, x, y, size, 24.0f);
            strokeSvgPath(d, x, y, size, filled ? 1.0f : strokeWidth, 24.0f);
        } else if (name == "stop" || name == "square") {
            // Lucide 'square' (stop): <rect width="14" height="14" x="5" y="5" rx="2"/>
            float rx = x + 5.0f * s;
            float ry = y + 5.0f * s;
            float rw = 14.0f * s;
            float rad = 2.0f * s;
            if (filled) {
                fillRoundedRect(rx, ry, rw, rw, rad);
            } else {
                strokeRoundedRect(rx, ry, rw, rw, rad, strokeWidth);
            }
        } else if (name == "pause") {
            // Lucide 'pause': two vertical bars
            float r = 1.0f * s;
            if (filled) {
                fillRoundedRect(x + 6.0f * s, y + 4.0f * s, 4.0f * s, 16.0f * s, r);
                fillRoundedRect(x + 14.0f * s, y + 4.0f * s, 4.0f * s, 16.0f * s, r);
            } else {
                strokeRoundedRect(x + 6.0f * s, y + 4.0f * s, 4.0f * s, 16.0f * s, r, strokeWidth);
                strokeRoundedRect(x + 14.0f * s, y + 4.0f * s, 4.0f * s, 16.0f * s, r, strokeWidth);
            }
        } else if (name == "repeat-2" || name == "loop") {
            // Official Lucide 'repeat-2' (https://lucide.dev/icons/repeat-2):
            //   <path d="m2 9 3-3 3 3"/>
            //   <path d="M13 18H7a2 2 0 0 1-2-2V6"/>
            //   <path d="m22 15-3 3-3-3"/>
            //   <path d="M11 6h6a2 2 0 0 1 2 2v10"/>
            strokeSvgPath("m2 9 3-3 3 3", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M13 18H7a2 2 0 0 1-2-2V6", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("m22 15-3 3-3-3", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M11 6h6a2 2 0 0 1 2 2v10", x, y, size, strokeWidth, 24.0f);
        } else if (name == "repeat") {
            // Official Lucide 'repeat' (https://lucide.dev/icons/repeat):
            //   <path d="m17 2 4 4-4 4"/>
            //   <path d="M3 11v-1a4 4 0 0 1 4-4h14"/>
            //   <path d="m7 22-4-4 4-4"/>
            //   <path d="M21 13v1a4 4 0 0 1-4 4H3"/>
            strokeSvgPath("m17 2 4 4-4 4", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M3 11v-1a4 4 0 0 1 4-4h14", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("m7 22-4-4 4-4", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M21 13v1a4 4 0 0 1-4 4H3", x, y, size, strokeWidth, 24.0f);
        } else if (name == "repeat-1") {
            strokeSvgPath("m17 2 4 4-4 4", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M3 11v-1a4 4 0 0 1 4-4h14", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("m7 22-4-4 4-4", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M21 13v1a4 4 0 0 1-4 4H3", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M11 10h1v4", x, y, size, strokeWidth, 24.0f);
        } else if (name == "rotate-ccw") {
            strokeSvgPath("M3 12a9 9 0 1 0 9-9 9.75 9.75 0 0 0-6.74 2.74L3 8", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M3 3v5h5", x, y, size, strokeWidth, 24.0f);
        } else if (name == "volume-2") {
            if (filled) fillSvgPath("M11 5 6 9H2v6h4l5 4V5Z", x, y, size, 24.0f);
            strokeSvgPath("M11 5 6 9H2v6h4l5 4V5Z", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M15.54 8.46a5 5 0 0 1 0 7.07", x, y, size, strokeWidth, 24.0f);
            strokeSvgPath("M19.07 4.93a10 10 0 0 1 0 14.14", x, y, size, strokeWidth, 24.0f);
        } else if (name == "circle") {
            if (filled) fillEllipse(x + 3.0f * s, y + 3.0f * s, 18.0f * s, 18.0f * s);
            strokeEllipse(x + 3.0f * s, y + 3.0f * s, 18.0f * s, 18.0f * s, strokeWidth);
        } else if (name == "dot") {
            fillEllipse(x + 8.0f * s, y + 8.0f * s, 8.0f * s, 8.0f * s);
        } else {
            drawLucideExtra(name, x, y, size, strokeWidth);
        }
    }

    // Additional Lucide icons (stroke-only), looked up by name
    void drawLucideExtra(const std::string& name, float x, float y, float size, float strokeWidth) {
        // never destroyed (as the fonts): the drawing threads may outlive the static destructors at exit
        static const auto& icons = *new const std::map<std::string, std::vector<const char*>>{
            {"check-check",   {"M18 6 7 17l-5-5", "m22 10-7.5 7.5L13 16"}},
            {"move-right",    {"M18 8L22 12L18 16", "M2 12H22"}},
            {"log-out",       {"M9 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h4", "m16 17 5-5-5-5", "M21 12H9"}},
            {"merge-down",    {"m8 18 4 4 4-4", "M12 22V11.7a4 4 0 0 0-1.2-2.9L4 2", "m20 2-5 5"}},
            {"rows-3",        {"M5 3H19a2 2 0 0 1 2 2V19a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2Z", "M21 9H3", "M21 15H3"}},
            {"arrow-right-from-line", {"M3 5v14", "M21 12H7", "m15 18 6-6-6-6"}},
            {"chevron-down",  {"m6 9 6 6 6-6"}},
            {"asterisk",      {"M12 6v12", "M17.196 9 6.804 15", "m6.804 9 10.392 6"}},
            {"equal",         {"M5 9h14", "M5 15h14"}},
            {"list-tree",     {"M21 12h-8", "M21 6H8", "M21 18h-8", "M3 6v4c0 1.1.9 2 2 2h3", "M3 10v6c0 1.1.9 2 2 2h3"}},
            {"regex",         {"M17 3v10", "m12.67 5.5 8.66 5", "m12.67 10.5 8.66-5",
                               "M9 17a2 2 0 0 0-2-2H5a2 2 0 0 0-2 2v2a2 2 0 0 0 2 2h2a2 2 0 0 0 2-2v-2z"}},
            {"chevron-up",    {"m18 15-6-6-6 6"}},
            {"chevron-left",  {"m15 18-6-6 6-6"}},
            {"undo-2",        {"M9 14 4 9l5-5", "M4 9h10.5a5.5 5.5 0 0 1 5.5 5.5a5.5 5.5 0 0 1-5.5 5.5H11"}},
            {"redo-2",        {"m15 14 5-5-5-5", "M20 9H9.5A5.5 5.5 0 0 0 4 14.5A5.5 5.5 0 0 0 9.5 20H13"}},
            {"chevron-right", {"m9 18 6-6-6-6"}},
            {"chevrons-up-down", {"m7 15 5 5 5-5", "m7 9 5-5 5 5"}},
            {"chevrons-down-up", {"m7 20 5-5 5 5", "m7 4 5 5 5-5"}},
            {"external-link", {"M15 3h6v6", "M10 14 21 3",
                               "M18 13v6a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2h6"}},
            {"focus",         {"M3 7V5a2 2 0 0 1 2-2h2", "M17 3h2a2 2 0 0 1 2 2v2", "M21 17v2a2 2 0 0 1-2 2h-2",
                               "M7 21H5a2 2 0 0 1-2-2v-2", "M15 12a3 3 0 1 1-6 0 3 3 0 0 1 6 0"}},
            {"check",         {"M20 6 9 17l-5-5"}},
            {"x",             {"M18 6 6 18", "m6 6 12 12"}},
            {"plus",          {"M5 12h14", "M12 5v14"}},
            {"minus",         {"M5 12h14"}},
            {"arrow-down",    {"M12 5v14", "m19 12-7 7-7-7"}},
            {"arrow-up",      {"m5 12 7-7 7 7", "M12 19V5"}},
            {"menu",          {"M4 12h16", "M4 6h16", "M4 18h16"}},
            {"activity",      {"M22 12h-2.48a2 2 0 0 0-1.93 1.46l-2.35 8.36a.25.25 0 0 1-.48 0L9.24 2.18a.25.25 0 0 0-.48 0l-2.35 8.36A2 2 0 0 1 4.49 12H2"}},
            {"audio-waveform",{"M2 13a2 2 0 0 0 2-2V7a2 2 0 0 1 4 0v13a2 2 0 0 0 4 0V4a2 2 0 0 1 4 0v13a2 2 0 0 0 4 0v-4a2 2 0 0 1 2-2"}},
            {"music",         {"M9 18V5l12-2v13", "M9 18a3 3 0 1 1-6 0 3 3 0 0 1 6 0", "M21 16a3 3 0 1 1-6 0 3 3 0 0 1 6 0"}},
            {"folder",        {"M20 20a2 2 0 0 0 2-2V8a2 2 0 0 0-2-2h-7.9a2 2 0 0 1-1.69-.9L9.6 3.9A2 2 0 0 0 7.93 3H4a2 2 0 0 0-2 2v13a2 2 0 0 0 2 2Z"}},
            {"file",          {"M15 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7Z", "M14 2v4a2 2 0 0 0 2 2h4"}},
            {"star",          {"M11.525 2.295a.53.53 0 0 1 .95 0l2.31 4.679a2.123 2.123 0 0 0 1.595 1.16l5.166.756a.53.53 0 0 1 .294.904l-3.736 3.638a2.123 2.123 0 0 0-.611 1.878l.882 5.14a.53.53 0 0 1-.771.56l-4.618-2.428a2.122 2.122 0 0 0-1.973 0L6.396 21.01a.53.53 0 0 1-.77-.56l.881-5.139a2.122 2.122 0 0 0-.611-1.879L2.16 9.795a.53.53 0 0 1 .294-.906l5.165-.755a2.122 2.122 0 0 0 1.597-1.16z"}},
            {"rewind",        {"m11 19-9-7 9-7v14z", "m22 19-9-7 9-7v14z"}},
            {"fast-forward",  {"m13 19 9-7-9-7v14z", "m2 19 9-7-9-7v14z"}},
            {"skip-back",     {"M19 20 9 12l10-8z", "M5 19V5"}},
            {"skip-forward",  {"M5 4l10 8-10 8z", "M19 5v14"}},
            {"gauge",         {"m12 14 4-4", "M3.34 19a10 10 0 1 1 17.32 0"}},
            {"power",         {"M12 2v10", "M18.4 6.6a9 9 0 1 1-12.77.04"}},
            {"network",       {"M17 16h4a1 1 0 0 1 1 1v4a1 1 0 0 1-1 1h-4a1 1 0 0 1-1-1v-4a1 1 0 0 1 1-1z",
                               "M3 16h4a1 1 0 0 1 1 1v4a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1v-4a1 1 0 0 1 1-1z",
                               "M10 2h4a1 1 0 0 1 1 1v4a1 1 0 0 1-1 1h-4a1 1 0 0 1-1-1V3a1 1 0 0 1 1-1z",
                               "M5 16v-3a1 1 0 0 1 1-1h12a1 1 0 0 1 1 1v3", "M12 12V8"}},
            {"save",          {"M15.2 3a2 2 0 0 1 1.4.6l3.8 3.8a2 2 0 0 1 .6 1.4V19a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2z",
                               "M17 21v-7a1 1 0 0 0-1-1H8a1 1 0 0 0-1 1v7", "M7 3v4a1 1 0 0 0 1 1h7"}},
            {"settings",      {"M12.22 2h-.44a2 2 0 0 0-2 2v.18a2 2 0 0 1-1 1.73l-.43.25a2 2 0 0 1-2 0l-.15-.08a2 2 0 0 0-2.73.73l-.22.38a2 2 0 0 0 .73 2.73l.15.1a2 2 0 0 1 1 1.72v.51a2 2 0 0 1-1 1.74l-.15.09a2 2 0 0 0-.73 2.73l.22.38a2 2 0 0 0 2.73.73l.15-.08a2 2 0 0 1 2 0l.43.25a2 2 0 0 1 1 1.73V20a2 2 0 0 0 2 2h.44a2 2 0 0 0 2-2v-.18a2 2 0 0 1 1-1.73l.43-.25a2 2 0 0 1 2 0l.15.08a2 2 0 0 0 2.73-.73l.22-.39a2 2 0 0 0-.73-2.73l-.15-.08a2 2 0 0 1-1-1.74v-.5a2 2 0 0 1 1-1.74l.15-.09a2 2 0 0 0 .73-2.73l-.22-.38a2 2 0 0 0-2.73-.73l-.15.08a2 2 0 0 1-2 0l-.43-.25a2 2 0 0 1-1-1.73V4a2 2 0 0 0-2-2z",
                               "M15 12a3 3 0 1 1-6 0 3 3 0 0 1 6 0"}},
            {"mic",           {"M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3Z", "M19 10v2a7 7 0 0 1-14 0v-2", "M12 19v3"}},
            {"mic-off",       {"m2 2 20 20", "M18.89 13.23A7.12 7.12 0 0 0 19 12v-2", "M5 10v2a7 7 0 0 0 12 5",
                               "M15 9.34V5a3 3 0 0 0-5.68-1.33", "M9 9v3a3 3 0 0 0 5.12 2.12", "M12 19v3"}},
            {"volume-x",      {"M11 5 6 9H2v6h4l5 4V5Z", "m22 9-6 6", "m16 9 6 6"}},
            {"download",      {"M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4", "m7 10 5 5 5-5", "M12 15V3"}},
            {"upload",        {"M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4", "m17 8-5-5-5 5", "M12 3v12"}},
            {"trash-2",       {"M3 6h18", "M19 6v14c0 1-1 2-2 2H7c-1 0-2-1-2-2V6", "M8 6V4c0-1 1-2 2-2h4c1 0 2 1 2 2v2"}},
            {"search",        {"M19 11a8 8 0 1 1-16 0 8 8 0 0 1 16 0", "m21 21-4.3-4.3"}},
            {"repeat-2",      {"m2 9 3-3 3 3", "M13 18H7a2 2 0 0 1-2-2V6", "m22 15-3 3-3-3", "M11 6h6a2 2 0 0 1 2 2v10"}},
            {"list",          {"M3 5h1.5", "M3 12h1.5", "M3 19h1.5", "M9 5h12", "M9 12h12", "M9 19h12"}},
            {"chart-line",    {"M3 3v16a2 2 0 0 0 2 2h16", "m19 8-5 6-4-4-3 4"}},
            {"chart-scatter", {"M3 3v16a2 2 0 0 0 2 2h16", "M9 14a1 1 0 1 1-2 0 1 1 0 0 1 2 0",
                               "M13 7a1 1 0 1 1-2 0 1 1 0 0 1 2 0", "M17 15a1 1 0 1 1-2 0 1 1 0 0 1 2 0",
                               "M20 6a1 1 0 1 1-2 0 1 1 0 0 1 2 0"}},
            {"square-x",      {"M5 3h14a2 2 0 0 1 2 2v14a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2z",
                               "m15 9-6 6", "m9 9 6 6"}},
            {"repeat",        {"m17 2 4 4-4 4", "M3 11v-1a4 4 0 0 1 4-4h14", "m7 22-4-4 4-4", "M21 13v1a4 4 0 0 1-4 4H3"}},
        };
        auto it = icons.find(name);
        if (it == icons.end()) return;
        for (const char* d : it->second) strokeSvgPath(d, x, y, size, strokeWidth, 24.0f);
    }

    // true when drawing into our own raster surface (not through PlugData's draw callback)
    bool isRaster() const { return pd_cb_ == nullptr && surface_ != nullptr; }

    // Maps drawing coordinates to the pixels of our own raster (Pd Vanilla)
    float deviceX(float x) const { return x * sx_ + tx_; }
    float deviceY(float y) const { return y * sy_ + ty_; }
    float deviceScale() const { return sy_; }

    // Our own raster only: coverage mask in the current colour, with its top-left corner on a device pixel
    void blendMask(const unsigned char* mask, int w, int h, int x, int y) {
        if (pd_cb_ || !surface_) return;
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i) {
                const unsigned char a = mask[static_cast<size_t>(j) * static_cast<size_t>(w) + static_cast<size_t>(i)];
                if (a) surface_->blendPixel(x + i, y + j, current_color_, a / 255.0f);
            }
    }

    // PlugData 0.9.4 and later only: an SVG with its top-left corner at (x, y)
    void drawSvg(const std::string& svg, float x, float y) {
        if (!pd_cb_) return;
        t_atom args[3];
        SETSYMBOL(&args[0], gensym(svg.c_str()));
        SETFLOAT(&args[1], x);
        SETFLOAT(&args[2], y);
        pd_cb_(pd_obj_, layer_, gensym("lua_draw_svg"), 3, args);
    }

    // Composites a ready RGBA image (straight alpha, w*h*4 bytes, top row first) with its top-left corner at
    // (x, y), honouring translate(). Only available where we rasterize ourselves (Pd Vanilla); returns false
    // otherwise (PlugData has no image command: use plugdata_gpu.hpp or draw with primitives).
    // The image is in units of the object and follows the scale; devicePixels: it was already made at the
    // resolution of the surface.
    bool blitRGBA(const uint8_t* rgba, int w, int h, float x, float y, bool devicePixels = false) {
        if (pd_cb_ || !surface_ || !rgba || w <= 0 || h <= 0) return false;
        float right = x + static_cast<float>(w), bottom = y + static_cast<float>(h);
        transformPoint(x, y);
        transformPoint(right, bottom);
        const int x0 = static_cast<int>(std::round(x)), y0 = static_cast<int>(std::round(y));
        const int dw = static_cast<int>(std::round(right)) - x0, dh = static_cast<int>(std::round(bottom)) - y0;
        if (!devicePixels && (dw != w || dh != h)) {
            blitScaled(rgba, w, h, x0, y0, dw, dh);
            return true;
        }
        for (int j = 0; j < h; ++j) {
            const uint8_t* row = rgba + static_cast<size_t>(j) * static_cast<size_t>(w) * 4u;
            for (int i = 0; i < w; ++i) {
                const uint8_t* p = row + static_cast<size_t>(i) * 4u;
                if (p[3] == 0) continue;
                surface_->blendPixel(x0 + i, y0 + j, Color(p[0], p[1], p[2], p[3]), 1.0f);
            }
        }
        return true;
    }

    void translate(float tx, float ty) {
        if (pd_cb_) {
            t_atom args[2];
            SETFLOAT(&args[0], tx); SETFLOAT(&args[1], ty);
            pd_cb_(pd_obj_, layer_, gensym("lua_translate"), 2, args);
        } else {
            tx_ += tx * sx_;
            ty_ += ty * sy_;
        }
    }

    void scale(float sx, float sy) {
        if (pd_cb_) {
            t_atom args[2];
            SETFLOAT(&args[0], sx); SETFLOAT(&args[1], sy);
            pd_cb_(pd_obj_, layer_, gensym("lua_scale"), 2, args);
        } else {
            sx_ *= sx;
            sy_ *= sy;
        }
    }

    void resetTransform() {
        if (pd_cb_) {
            pd_cb_(pd_obj_, layer_, gensym("lua_reset_transform"), 0, nullptr);
        } else {
            tx_ = 0.0f; ty_ = 0.0f;
            sx_ = base_scale_; sy_ = base_scale_;
        }
    }

private:
    // bilinear; premultiplied while mixing, so that transparent pixels lend no color
    void blitScaled(const uint8_t* rgba, int w, int h, int x0, int y0, int dw, int dh) {
        for (int j = 0; j < dh; ++j) {
            const float v = std::clamp((static_cast<float>(j) + 0.5f) * static_cast<float>(h) / static_cast<float>(dh) - 0.5f,
                                       0.0f, static_cast<float>(h - 1));
            const int v0 = static_cast<int>(v), v1 = std::min(v0 + 1, h - 1);
            const float fv = v - static_cast<float>(v0);
            for (int i = 0; i < dw; ++i) {
                const float u = std::clamp((static_cast<float>(i) + 0.5f) * static_cast<float>(w) / static_cast<float>(dw) - 0.5f,
                                           0.0f, static_cast<float>(w - 1));
                const int u0 = static_cast<int>(u), u1 = std::min(u0 + 1, w - 1);
                const float fu = u - static_cast<float>(u0);
                float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                auto add = [&](int px, int py, float weight) {
                    const uint8_t* p = rgba + (static_cast<size_t>(py) * static_cast<size_t>(w) + static_cast<size_t>(px)) * 4u;
                    const float a = weight * static_cast<float>(p[3]);
                    for (int k = 0; k < 3; ++k) sum[k] += a * static_cast<float>(p[k]);
                    sum[3] += a;
                };
                add(u0, v0, (1.0f - fu) * (1.0f - fv));
                add(u1, v0, fu * (1.0f - fv));
                add(u0, v1, (1.0f - fu) * fv);
                add(u1, v1, fu * fv);
                if (sum[3] < 0.5f) continue;
                auto channel = [&](int k) { return static_cast<uint8_t>(std::min(255.0f, sum[k] / sum[3] + 0.5f)); };
                surface_->blendPixel(x0 + i, y0 + j,
                                     Color(channel(0), channel(1), channel(2), static_cast<uint8_t>(std::min(255.0f, sum[3] + 0.5f))), 1.0f);
            }
        }
    }

    bool exact_text_ = false;
    RasterSurface* surface_ = nullptr;
    void* pd_obj_ = nullptr;
    int layer_ = 0;
    PlugDataDrawCallback pd_cb_ = nullptr;
    Color current_color_{0, 0, 0, 255};
    float tx_ = 0.0f, ty_ = 0.0f, sx_ = 1.0f, sy_ = 1.0f;
    float base_scale_ = 1.0f;

    void transformPoint(float& x, float& y) const {
        x = x * sx_ + tx_;
        y = y * sy_ + ty_;
    }

    void transformRect(float& x, float& y, float& w, float& h) const {
        transformPoint(x, y);
        w *= sx_;
        h *= sy_;
    }
};

// ============================================================================
// 8. CRTP BASE OBJECT: OFF-THREAD RASTER ENGINE + PLUGDATA NATIVE BRIDGE
// ============================================================================

enum DirtyLayerMask : uint32_t {
    LAYER_BACKGROUND = (1u << 0),
    LAYER_MAIN       = (1u << 1),
    LAYER_ALL        = (LAYER_BACKGROUND | LAYER_MAIN)
};

template <typename Derived>
class Object {
public:
    // Must be the VERY FIRST member so thatreinterpret_cast<t_object*>(this)
    // and PlugData's t_pdlua offsets (0x78, 0x80, 0x98) match at offset 0!
    PdLuaCompatibleHeader hdr{};

    Object() {
        std::snprintf(object_tag_, sizeof(object_tag_), "gramsci_%p", static_cast<void*>(this));
        std::snprintf(image_tag_, sizeof(image_tag_), "gramsci_img_%p", static_cast<void*>(this));
        std::snprintf(photo_name_, sizeof(photo_name_), "gramsci_photo_%p", static_cast<void*>(this));
        std::snprintf(border_tag_, sizeof(border_tag_), "gramsci_bdr_%p", static_cast<void*>(this));
        std::snprintf(grip_tag_, sizeof(grip_tag_), "gramsci_grp_%p", static_cast<void*>(this));
        std::snprintf(ov_tag_, sizeof(ov_tag_), "gramsci_ov_%p", static_cast<void*>(this));
        std::snprintf(ov_photo_, sizeof(ov_photo_), "gramsci_ovph_%p", static_cast<void*>(this));
        std::snprintf(bind_name_, sizeof(bind_name_), "__gramsci_%p", static_cast<void*>(this));
        for (char* p = bind_name_; *p; ++p) {
            if (*p >= 'A' && *p <= 'Z') *p = static_cast<char>(*p - 'A' + 'a');
        }
#ifndef _WIN32
        int pid = static_cast<int>(getpid());
#else
        int pid = _getpid();
#endif
        for (int i = 0; i < 2; ++i) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s/gramsci_%d_%p_%d.png", tempDir().c_str(), pid, static_cast<void*>(this), i);
            png_paths_[i] = buf;
            std::snprintf(buf, sizeof(buf), "%s/gramsci_%d_%p_%d.tmp", tempDir().c_str(), pid, static_cast<void*>(this), i);
            tmp_paths_[i] = buf;
            std::snprintf(buf, sizeof(buf), "%s/gramsci_%d_%p_ov%d.png", tempDir().c_str(), pid, static_cast<void*>(this), i);
            ov_png_[i] = buf;
            std::snprintf(buf, sizeof(buf), "%s/gramsci_%d_%p_ov%d.tmp", tempDir().c_str(), pid, static_cast<void*>(this), i);
            ov_tmp_[i] = buf;
        }
    }

    ~Object() {
        stopRenderWorker();
        sys_unqueuegui(this);
#ifdef GR_PROPS_NATIVE
        gr_props::close(this);
#endif
        for (auto* p : proxies_) pd_free(&p->pd);
        for (auto& e : extras_) { pd_unbind(&e.first->pd, e.second); pd_free(&e.first->pd); }
        if (native_props_clock_) clock_free(native_props_clock_);
        if (recreate_clock_) clock_free(recreate_clock_);
        if (render_clock_) clock_free(render_clock_);
        if (refine_clock_) clock_free(refine_clock_);
        releaseStateSymbol(this);
        if (edit_clock_) clock_free(edit_clock_);
        if (watch_clock_) clock_free(watch_clock_);
        if (unbind_clock_) clock_free(unbind_clock_);
        if (drop_clock_) clock_free(drop_clock_);
        if (bind_sym_) pd_unbind(&hdr.pd.te_g.g_pd, bind_sym_);
        for (int i = 0; i < 2; ++i) {
            std::remove(png_paths_[i].c_str());
            std::remove(tmp_paths_[i].c_str());
            std::remove(ov_png_[i].c_str());
            std::remove(ov_tmp_[i].c_str());
        }
        if (hdr.out) {
            freebytes(hdr.out, static_cast<size_t>(hdr.outlets) * sizeof(t_outlet*));
        }
    }

    // --- Public API for Derived classes (p5.js / openFrameworks style) ---

    // size of the object itself; the box of the patch is larger when there is a caption
    // --- Zoom of the patch window (Pd Vanilla) ---
    // Up to Pd 0.56 a zoomed window doubles the coordinates Pd itself works with (glist_getzoom() is 1 or 2).
    // From 0.57 on the interface scales the canvas alone, by any factor, and glist_getzoom() is always 1; the
    // interface tells the object its factor (gramsciPhotoInitTk). Neither scales images: the picture is drawn
    // at the product of both. Everything the object draws and receives stays in its own units.
    static int hostZoom(t_glist* gl) {
        return gl && !isRunningInPlugData() ? std::max(1, glist_getzoom(gl)) : 1;
    }

    // Pixels of the picture per unit of the object. Limited for very large pictures (memory of Pd and Tk).
    float pictureScale() const {
        constexpr float kMaxPixels = 24.0e6f;
        const float area = static_cast<float>(std::max(1, hdr.gfx.width)) * static_cast<float>(std::max(1, hdr.gfx.height));
        return std::min(static_cast<float>(host_zoom_.load(std::memory_order_relaxed)) * view_zoom_.load(std::memory_order_relaxed),
                        std::max(1.0f, std::sqrt(kMaxPixels / area)));
    }
    static int scaled(int size, float scale) { return std::max(1, static_cast<int>(std::lround(static_cast<float>(size) * scale))); }
    // size in pixels of the object's own area, for objects that make the picture themselves
    int pictureWidth() const { return scaled(width(), pictureScale()); }
    int pictureHeight() const { return scaled(height(), pictureScale()); }
    float viewZoom() const { return view_zoom_.load(std::memory_order_relaxed); }

    int width() const { return hdr.gfx.width - cap_l_ - cap_r_; }
    int height() const { return hdr.gfx.height - cap_t_ - cap_b_; }

    // ------------------------------------------------------------------ caption
    //   @caption words...   @captionpos top|bottom|left|right       (messages with the same names)
    // Size and default position come from [gr.config] (captionsize, captionpos).
    static const char* captionSide(int i) {
        static const char* const names[5] = {"default", "top", "bottom", "left", "right"};
        return names[i < 0 || i > 4 ? 0 : i];
    }
    static int captionSideIndex(const std::string& s) {
        for (int i = 1; i < 5; ++i)
            if (s == captionSide(i)) return i;
        return 0;
    }
    static float captionSize() {
        const std::string s = theme::captionSizeSetting();
        const float v = s.empty() ? 9.0f : static_cast<float>(std::atof(s.c_str()));
        return std::clamp(v, 6.0f, 24.0f);
    }
    int captionPlace() const {
        if (caption_pos_) return caption_pos_;
        const int global = captionSideIndex(theme::captionPosSetting());
        return global ? global : 1;
    }
    void layoutCaption() {
        if (!hdr.has_gui) return;
        const int w = width(), h = height();
        int l = 0, t = 0, r = 0, b = 0;
        cap_min_w_ = 0;
        if (!caption_.empty()) {
            const float fs = captionSize();
            const int strip = static_cast<int>(std::ceil(fs * 1.25f + 6.0f));
            const int text = static_cast<int>(std::ceil(textWidth(caption_, fs))) + 8;
            const int side = captionPlace();
            if (side == 3) l = text;
            else if (side == 4) r = text;
            else {
                (side == 2 ? b : t) = strip;
                cap_min_w_ = text;                  // a long caption widens the box, not the object
                r = std::max(0, text - w);
            }
        }
        const bool changed = l != cap_l_ || t != cap_t_ || r != cap_r_ || b != cap_b_;
        cap_l_ = l; cap_t_ = t; cap_r_ = r; cap_b_ = b;
        if (changed) applyBoxSize(w, h);
        repaint(LAYER_ALL);
    }
    bool inBody(float x, float y) const {
        if (!(cap_l_ || cap_t_ || cap_r_ || cap_b_)) return true;     // without a caption, as before
        return x >= cap_l_ && y >= cap_t_ && x < hdr.gfx.width - cap_r_ && y < hdr.gfx.height - cap_b_;
    }
    void paintCaption(Graphics& g) {
        if (caption_.empty() || !hdr.has_gui) return;
        const float fs = captionSize(), tw = textWidth(caption_, fs);
        const int side = captionPlace();
        const float x = side == 4 ? static_cast<float>(hdr.gfx.width - cap_r_) + 4.0f : 2.0f;
        const float cy = side == 1 ? static_cast<float>(cap_t_) * 0.5f
                       : side == 2 ? static_cast<float>(hdr.gfx.height) - static_cast<float>(cap_b_) * 0.5f
                                   : static_cast<float>(hdr.gfx.height) * 0.5f;
        const std::string name = theme_name_.empty() ? theme::global() : theme_name_;
        theme::Theme look;
        const bool themed = !name.empty() && theme::find(name, look, hdr.canvas);
        g.setColor(themed ? look.textDim : Color(0x66, 0x66, 0x66));
        drawTextCY(g, caption_, x, cy, tw + 4.0f, fs);
    }
    void setCaption(const std::string& text) {
        if (text == caption_) return;
        caption_ = text;
        layoutCaption();
    }
    void setCaptionSide(int side) {
        caption_pos_ = std::clamp(side, 0, 4);
        layoutCaption();
    }
    static void dispatchCaption(Object* self, t_symbol* s, int argc, t_atom* argv) {
        StateLock lk(self->state_mutex_);
        self->beginEdit();
        if (std::strcmp(s->s_name, "captionpos") == 0)
            self->setCaptionSide(argc && argv[0].a_type == A_FLOAT ? static_cast<int>(atom_getfloat(argv))
                                                                  : captionSideIndex(atomsToText(argc, argv)));
        else self->setCaption(atomsToText(argc, argv));
    }

    // runModeZones: also treat the corner/edges as resize zones in run mode (large objects only).
    // Small widgets pass false: they resize with the edit-mode handle (Vanilla) / PlugData's own handles.
    void setResizable(bool enabled, int minW = 80, int minH = 50, bool runModeZones = true) {
        resizable_ = enabled;
        resize_zones_ = runModeZones;
        min_width_ = std::max(16, minW);
        min_height_ = std::max(16, minH);
    }

    bool isResizable() const { return resizable_; }

    // The value an unconnected main signal inlet reads (CLASS_MAINSIGNALIN): a float sent to the inlet
    // lands here when the object handles floats itself.
    void setSignalScalar(float f) { signal_in_dummy_ = f; }

    // The arguments the object was created with, as typed (for objects that parse them themselves).
    std::vector<t_atom>& creationAtoms() { return creation_atoms_; }

    // Another signal inlet, after the ones made so far.
    void addSignalInlet() {
        inlet_new(&hdr.pd, &hdr.pd.ob_pd, &s_signal, &s_signal);
        ++hdr.siginlets;
        ++hdr.inlets;
    }

    // Another message inlet (floats and messages), after the inlets made so far; they arrive in
    // onInlet(index, selector, argc, argv), with the index of the inlet. Returns that index.
    int addMessageInlet() {
        ensureProxyClass();
        auto* p = reinterpret_cast<ProxyInlet*>(pd_new(proxy_class_));
        p->owner = this;
        p->idx = hdr.inlets;
        proxies_.push_back(p);
        inlet_new(&hdr.pd, &p->pd, nullptr, nullptr);
        return hdr.inlets++;
    }

    // Files dragged from the system and dropped on the object arrive in onFileDrop(). Call from setup().
    // extensions: lower case, without the dot (empty list: any file). See gr_filedrop.h.
    void acceptFileDrops(std::vector<std::string> extensions) {
        drop_exts_ = std::move(extensions);
        accepts_drops_ = true;
        if (isRunningInPlugData() && filedrop::PlugDataDropWatcher::supported() && !drop_clock_) {
            drop_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::onDropTick));
            clock_delay(drop_clock_, filedrop::PlugDataDropWatcher::kPeriodMs);
        }
    }

    bool hasGui() const { return hdr.has_gui != 0; }

    void setSize(float w, float h) {
        if (!hdr.has_gui) return;
        int iw = std::max(min_width_, static_cast<int>(std::round(w)));
        int ih = std::max(min_height_, static_cast<int>(std::round(h)));
        if (iw == width() && ih == height()) return;
        applyBoxSize(iw, ih);
    }
    void configurePhotoSize() {
        const float s = pictureScale();
        pdgui_vmess(nullptr, "rriri", photo_name_, "configure -width", scaled(hdr.gfx.width, s),
                    "-height", scaled(hdr.gfx.height, s));
    }

    void applyBoxSize(int iw, int ih) {
        if (cap_min_w_) cap_r_ = std::max(0, cap_min_w_ - iw);
        hdr.gfx.width = iw + cap_l_ + cap_r_;
        hdr.gfx.height = ih + cap_t_ + cap_b_;
        const int bw = hdr.gfx.width, bh = hdr.gfx.height;     // the whole box, caption included

        if (hdr.drawCallback()) {
            t_atom args[2];
            SETFLOAT(&args[0], static_cast<t_float>(bw));
            SETFLOAT(&args[1], static_cast<t_float>(bh));
            hdr.drawCallback()(this, -1, gensym("lua_resized"), 2, args);
        } else if (tk_visible_ && hdr.canvas && glist_isvisible(hdr.canvas) &&
                   gobj_shouldvis(&hdr.pd.te_g, hdr.canvas)) {
            t_canvas* cnv = glist_getcanvas(hdr.canvas);
            int x1 = text_xpix(&hdr.pd, hdr.canvas);
            int y1 = text_ypix(&hdr.pd, hdr.canvas);
            const int hz = hostZoom(hdr.canvas);
            host_zoom_.store(hz);
            int x2 = x1 + bw * hz;
            int y2 = y1 + bh * hz;
            configurePhotoSize();
            pdgui_vmess(nullptr, "crs iiii", cnv, "coords", border_tag_, x1, y1, x2, y2);
            if (resizable_) {
                const int gs = gripSize() * hz;
                pdgui_vmess(nullptr, "crs iiiiiiii", cnv, "coords", grip_tag_,
                            x2 - gs, y2 - gs, x2, y2 - gs, x2, y2, x2 - gs, y2);
            }
            glist_drawiofor(hdr.canvas, &hdr.pd, 0, object_tag_, x1, y1, x2, y2);
            if (resizable_) pdgui_vmess(nullptr, "crs", cnv, "raise", grip_tag_);
            canvas_fixlinesfor(hdr.canvas, reinterpret_cast<t_text*>(this));
        }
        repaint(LAYER_ALL);
    }

    // --- Overlay (Pd Vanilla only) -------------------------------------------------
    // Extra image drawn by drawOverlay() as a separate Tk canvas item placed at (x, y)
    // relative to the object's top-left corner, OUTSIDE the object's rect: outlets and
    // connections do not move. While active, every click on the canvas is intercepted and
    // delivered to mousePressed() (object-relative coordinates, possibly outside the rect).
    // Returns false when unsupported (PlugData): the caller should fall back to setSize().
    // room a caption takes before the object's own drawing (popups drawn with setOverlay must add it)
    int captionLeft() const { return cap_l_; }
    int captionTop() const { return cap_t_; }
    bool overlaySupported() const { return !isRunningInPlugData(); }
    const char* bindName() const { return bind_name_; }
    const char* objectTag() const { return object_tag_; }
    bool tkVisible() const { return tk_visible_; }

    bool setOverlay(bool on, int x, int y, int w, int h) {
        if (!overlaySupported()) return false;
        const bool was = ov_active_.load();
        ov_x_.store(x); ov_y_.store(y);
        ov_w_.store(std::max(1, w)); ov_h_.store(std::max(1, h));
        ov_active_.store(on);
        if (hdr.canvas && glist_isvisible(hdr.canvas)) {
            if (on && !was) {
                gramsciOverlayInitTk();
                pdgui_vmess("gramsci_ov_set", "rc", bind_name_, glist_getcanvas(hdr.canvas));
            } else if (!on && was) {
                pdgui_vmess("gramsci_ov_clear", "", nullptr);
            }
        }
        repaint(LAYER_ALL);
        return true;
    }

    void setGuiFps(float fps) {
        gui_fps_ = std::clamp(fps, 1.0f, 120.0f);
    }

    // the redraw rate in use: the global setting (`; gramsci fps`), or the object's own
    float guiFps() const { return fps_override_ > 0.0f ? std::clamp(fps_override_, 1.0f, 120.0f) : gui_fps_; }

    // In Pd Vanilla, only a small square at the top left corner selects and clicks the object (as [cnv]): for
    // backgrounds, which other objects sit on. PlugData uses the whole object.
    void setHandleOnly(int pixels) { hit_handle_ = pixels; }

    // Pd Vanilla: brings the object's picture above the others (after it grows over them)
    void raiseSelf() {
        if (isPlugDataBackend() || !tk_visible_ || !hdr.canvas || !glist_isvisible(hdr.canvas)) return;
        pdgui_vmess(nullptr, "crs", glist_getcanvas(hdr.canvas), "raise", object_tag_);
    }

    // Inlet 0 is the object itself (onBang/onFloat/...). Extra inlets are proxies that
    // forward every message type to onInlet(idx, selector, argc, argv).
    void ensureProxyClass() {
        if (proxy_class_) return;
        proxy_class_ = class_new(gensym("gramsci_proxyinlet"), nullptr, nullptr,
                                 sizeof(ProxyInlet), CLASS_PD | CLASS_NOINLET, A_NULL);
        class_addbang(proxy_class_, reinterpret_cast<t_method>(&Object::proxyBang));
        class_addfloat(proxy_class_, reinterpret_cast<t_method>(&Object::proxyFloat));
        class_addsymbol(proxy_class_, reinterpret_cast<t_method>(&Object::proxySymbol));
        class_addlist(proxy_class_, reinterpret_cast<t_method>(&Object::proxyList));
        class_addanything(proxy_class_, reinterpret_cast<t_method>(&Object::proxyAnything));
    }

    // --- Themes (gr_theme.h) ----------------------------------------------------------
    // Read a color creation argument and remember that the user set it by hand. A later theme change then
    // keeps this object's colors instead of copying the theme over them.
    Color colorArg(const ArgParser& parser, const std::string& names, const Color& fallback) {
        if (parser.hasFlag(names)) manual_colors_ = true;
        return parser.getColor(names, fallback);
    }
    void markManualColors() { manual_colors_ = true; }
    void clearManualColors() { manual_colors_ = false; }

    // Call from setup(), after the object's own default colors and before its color attributes: applies
    // @theme (or the global theme) through Derived::onTheme() and makes the object follow the `theme`
    // message, the properties field and the global receiver. Returns true if a theme was applied.
    bool useTheme(const ArgParser& parser, const char* selector = "theme") {
        theme_selector_ = selector;
        bindExtra(theme::kBroadcast, kThemeInlet);
        bindExtra(theme::kSettings, kSettingsInlet);
        theme::loadSettings();
        readSettings();
        std::string name = parser.getText(selector, "");
        theme_pinned_ = !name.empty();   // a theme written in the box is the author's choice: the global theme leaves it alone
        if (name.empty()) name = theme::global();
        std::string wanted = parser.getString("scheme", "");
        if (wanted != "light" && wanted != "dark") wanted = theme::scheme();
        if (!wanted.empty()) {
            theme_base_ = name;
            return setScheme(wanted);
        }
        if (!name.empty()) return setThemeByName(name);
        applyDefaultTheme(parser);
        return false;
    }

    // The default look: not recorded as the object's theme, so patches follow the default of the library
    void applyDefaultTheme(const ArgParser& parser) {
        if (!Derived::followsDefaultTheme() || parser.hasFlag("dark light")) return;
        if (const theme::Theme* t = theme::builtin(theme::kDefaultTheme)) {
            dark_look_ = t->dark();
            static_cast<Derived*>(this)->onTheme(*t);
        }
    }

    bool setThemeByName(const std::string& name) {
        if (!applyTheme(name)) return false;
        theme_base_ = name;         // a theme asked for by name: the scheme starts again from it
        return true;
    }

    // light, dark or toggle: the light or dark version of the theme (theme::variant); none: back to the theme
    bool setScheme(const std::string& wanted) {
        std::string s = wanted;
        theme::Theme named;
        if (s != "light" && s != "dark" && s != "toggle" && s != "none" && s != "auto" &&
            theme::find(s, named, hdr.canvas))
            return setThemeByName(s);                     // "scheme nord" means the theme
        if (s == "toggle") s = dark_look_ ? "light" : "dark";
        if (s == "none" || s == "auto") return !theme_base_.empty() && applyTheme(theme_base_);
        if (s != "light" && s != "dark") {
            pd_error(this, "%s: scheme takes light, dark, toggle or none",
                     pd_class_ ? class_getname(pd_class_) : "gramsci");
            return false;
        }
        return applyTheme(theme::variant(theme_base_, s == "dark", hdr.canvas));
    }

    // For objects whose own colors, without a theme, are dark (so that `scheme toggle` goes to light)
    void noteDarkLook(bool dark) { dark_look_ = dark; }

    const std::string& themeName() const { return theme_name_; }
    // For objects that go back to their own palette (e.g. the `dark` message)
    void clearThemeName() {
        theme_name_.clear();
        theme_base_.clear();
    }

    bool applyTheme(const std::string& name) {
        theme::Theme t;
        if (!theme::find(name, t, hdr.canvas)) {
            pd_error(this, "%s: unknown theme '%s'", pd_class_ ? class_getname(pd_class_) : "gramsci", name.c_str());
            return false;
        }
        theme_name_ = name;
        dark_look_ = t.dark();
        if (!manual_colors_) static_cast<Derived*>(this)->onTheme(t);
        return true;
    }

    // Override: copy the roles of the theme into the object's own colors
    void onTheme(const theme::Theme&) {}
    // Override: the colors of the balloons changed (theme::balloonColor)
    void onBalloonColors() {}

    // Receive messages sent to a global symbol (e.g. "#key", "#keyname"): delivered to
    // onInlet(id, selector, argc, argv). Use ids >= 100 to stay clear of the real inlets.
    void bindExtra(const char* name, int id) {
        ensureProxyClass();
        auto* p = reinterpret_cast<ProxyInlet*>(pd_new(proxy_class_));
        p->owner = this;
        p->idx = id;
        t_symbol* sym = gensym(name);
        pd_bind(&p->pd, sym);
        extras_.push_back({p, sym});
    }

    void createInlets(int totalInlets) {
        hdr.inlets = std::max(1, totalInlets);
        ensureProxyClass();
        for (int i = static_cast<int>(proxies_.size()) + 1; i < hdr.inlets; ++i) {
            auto* p = reinterpret_cast<ProxyInlet*>(pd_new(proxy_class_));
            p->owner = this;
            p->idx = i;
            proxies_.push_back(p);
            inlet_new(&hdr.pd, &p->pd, nullptr, nullptr);
        }
    }

    void createOutlets(int totalOutlets) {
        if (hdr.out) return;
        hdr.outlets = std::max(0, totalOutlets);
        if (hdr.outlets > 0) {
            hdr.out = static_cast<t_outlet**>(getbytes(static_cast<size_t>(hdr.outlets) * sizeof(t_outlet*)));
            for (int i = 0; i < hdr.outlets; ++i) {
                hdr.out[i] = outlet_new(&hdr.pd, nullptr);
            }
        }
    }

    // Create hybrid signal (~) outlets followed by optional control message outlets
    void createDspOutlets(int numSignalOutlets, int numControlOutlets = 0) {
        if (hdr.out) return;
        hdr.siginlets = 1;
        hdr.sigoutlets = std::max(0, numSignalOutlets);
        hdr.outlets = hdr.sigoutlets + std::max(0, numControlOutlets);
        if (hdr.outlets > 0) {
            hdr.out = static_cast<t_outlet**>(getbytes(static_cast<size_t>(hdr.outlets) * sizeof(t_outlet*)));
            for (int i = 0; i < hdr.sigoutlets; ++i) {
                hdr.out[i] = outlet_new(&hdr.pd, &s_signal);
            }
            for (int i = hdr.sigoutlets; i < hdr.outlets; ++i) {
                hdr.out[i] = outlet_new(&hdr.pd, nullptr);
            }
        }
    }

    // Signal inlets only (e.g. a meter): the first is the class's main signal inlet, the others are added
    // here. Use with registerClass(name, true); performDsp() receives one input pointer per inlet.
    void createSignalInlets(int n) {
        hdr.siginlets = std::max(1, n);
        hdr.inlets = hdr.siginlets;
        hdr.sigoutlets = 0;
        for (int i = 1; i < hdr.siginlets; ++i)
            inlet_new(&hdr.pd, &hdr.pd.ob_pd, &s_signal, &s_signal);
    }

    t_canvas* canvas() const { return hdr.canvas; }

    void outletFloat(int idx, float f) {
        if (idx >= 0 && idx < hdr.outlets && hdr.out[idx]) {
            outlet_float(hdr.out[idx], f);
        }
    }

    void outletBang(int idx) {
        if (idx >= 0 && idx < hdr.outlets && hdr.out[idx]) {
            outlet_bang(hdr.out[idx]);
        }
    }

    void outletSymbol(int idx, t_symbol* s) {
        if (idx >= 0 && idx < hdr.outlets && hdr.out[idx]) {
            outlet_symbol(hdr.out[idx], s);
        }
    }

    void outletList(int idx, int argc, t_atom* argv) {
        if (idx >= 0 && idx < hdr.outlets && hdr.out[idx]) {
            outlet_list(hdr.out[idx], &s_list, argc, argv);
        }
    }

    void outletAnything(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (idx >= 0 && idx < hdr.outlets && hdr.out[idx]) {
            outlet_anything(hdr.out[idx], s, argc, argv);
        }
    }

    // Request a throttled, non-blocking repaint of one or more layers
    void repaint(uint32_t layerMask = LAYER_MAIN) {
        propertiesMayHaveChanged();
        if (!hdr.has_gui) return;
        dirty_layers_.fetch_or(layerMask, std::memory_order_relaxed);
        if (!clock_running_) {
            clock_running_ = true;
            clock_delay(render_clock_, 1000.0 / static_cast<double>(guiFps()));
        }
    }

    // --- Text helpers that hide the Vanilla (bitmap) / PlugData (vector font) differences ---
    bool isPlugDataBackend() const { return isRunningInPlugData() || hdr.drawCallback() != nullptr; }

    // PlugData <= 0.9.3 sends the keyboard only to real [key] objects: capture it ourselves (gr_keymon.h).
    // 0.9.4+ broadcasts #key / #keyname like Pd Vanilla.
    bool needsKeyCapture() const { return isPlugDataBackend() && !isPlugDataLuaHost(); }

    // Approximate advance width of one character at font size fs
    // true when text is drawn with a scalable, antialiased font (PlugData, or a system font on Vanilla);
    // false for the 5x7 bitmap font (integer scales only, ASCII only)
    bool vectorText() const { return isPlugDataBackend() || rasterFontAvailable(); }

    // For typography objects: the sizes asked for are the sizes drawn (call g.exactText() in draw() too)
    void exactTextSizes() { exact_text_sizes_ = true; }
    float shownFontSize(float fs) const { return exact_text_sizes_ ? fs : uiFontSize(fs); }

    float charWidth(float fs) const {
        fs = shownFontSize(fs);
        if (isPlugDataBackend()) return fs * 0.56f;
        if (rasterFontAvailable()) return fs * 0.58f;
        return 6.0f * std::max(1.0f, fs / 8.0f);
    }

    float textWidth(const std::string& t, float fs) const {
        if (isPlugDataBackend()) return inter::textWidth(t, shownFontSize(fs));
#ifdef GR_CORETEXT
        return ct::textWidth(t, shownFontSize(fs));
#else
        if (const uifont::Font* font = uifont::Font::get()) return font->width(t, shownFontSize(fs));
        return static_cast<float>(t.size()) * charWidth(fs);
#endif
    }

    // Draws text vertically centered on cy. Vanilla's bitmap font is ASCII only.
    void drawTextCY(Graphics& g, const std::string& text, float x, float cy, float w, float fs) const {
        // PlugData's vector text is positioned by its top edge; our raster text (bitmap or CoreText) by the legacy 7*scale box
        const float shown = shownFontSize(fs);
        float ty = g.isRaster() ? cy - 3.5f * std::max(1.0f, shown / 8.0f) : cy - shown * 0.5f;
        g.drawText(text, x, ty, w, fs);
    }

    // The object's name as in the logo: "gr." in the red of the brand (lighter over a dark background), the rest in
    // ink. Any other text (a label set by the user) is drawn in ink. Returns the width. The drawn rectangle is kept
    // so that a plain click on the name can print the creation line (see handleNameClick).
    float drawObjectName(Graphics& g, const std::string& name, float x, float cy, float fs, const Color& ink,
                         const Color& background) const {
        const float w = textWidth(name, fs);
        name_x1_ = x - 2.0f;
        name_x2_ = x + w + 4.0f;
        name_y1_ = cy - fs * 0.8f;
        name_y2_ = cy + fs * 0.8f;
        name_valid_ = true;
        if (name.rfind("gr.", 0) != 0) {
            g.setColor(ink);
            drawTextCY(g, name, x, cy, w + 4.0f, fs);
            return w;
        }
        const bool dark = 0.299f * background.r + 0.587f * background.g + 0.114f * background.b < 128.0f;
        const float pw = textWidth("gr.", fs);
        g.setColor(theme::brandRed(dark));
        drawTextCY(g, "gr.", x, cy, pw + 4.0f, fs);
        g.setColor(ink);
        const std::string rest = name.substr(3);
        drawTextCY(g, rest, x + pw, cy, textWidth(rest, fs) + 4.0f, fs);
        return w;
    }

    // ============================================================================
    // Saving with the patch (opt-in: @keep 1, message `keep`, "Save with patch")
    //
    // The state follows the object's line in the file as messages to #A (the scheme of
    // `text define -k`), so the box keeps the arguments that were typed:
    //   #A gr-keep 1;  #A gr-theme name;  #A gr-prop kind method value;
    //   #A gr-size w h;  #A gr-data selector arguments;
    // The core saves the theme, every field of declareProperties() and the size. An object
    // adds whatever else it holds (values, points, files) with saveState().
    // ============================================================================
    struct StateField { std::string kind, method, value, arg_value; };

    // Argument list of a state message
    struct Atoms {
        std::vector<t_atom> v;
        Atoms() = default;
        Atoms(std::initializer_list<float> list) { for (float x : list) f(x); }
        Atoms& f(float x) { t_atom a; SETFLOAT(&a, x); v.push_back(a); return *this; }
        // one symbol, spaces included
        Atoms& s(const std::string& x) { t_atom a; SETSYMBOL(&a, gensym(x.c_str())); v.push_back(a); return *this; }
        // as typed in a message box: one atom per word, numbers as floats
        Atoms& words(const std::string& text) {
            std::istringstream in(text);
            std::string w;
            while (in >> w) {
                float x = 0.0f;
                if (parseNumber(w, x)) f(x); else s(w);
            }
            return *this;
        }
    };

    struct StateWriter {
        t_binbuf* b;
        // one message, given back to restoreState() when the patch is loaded
        void msg(const char* selector, const Atoms& a = {}) {
            binbuf_addv(b, "sss", gensym("#A"), gensym("gr-data"), gensym(selector));
            if (!a.v.empty()) binbuf_add(b, static_cast<int>(a.v.size()), const_cast<t_atom*>(a.v.data()));
            binbuf_addsemi(b);
        }
    };

    // For an object whose contents live only in its saved state (call from setup()): saved with the
    // patch unless "@keep 0" was typed
    void keepWithPatch(const ArgParser& p, bool byDefault = true) { keep_ = keep_args_ = p.getBool("keep", byDefault); }

    bool keepsState() const { return keep_; }
    // true while the saved state is being applied (each saved value stands on its own)
    bool restoringState() const { return restoring_; }

    void setLoadbang(bool on) {
        if (on == loadbang_ || !Derived::hasLoadbang()) return;
        loadbang_ = on;
        if (!restoring_ && hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }

    void setKeep(bool on) {
        if (on == keep_) return;
        keep_ = on;
        if (!restoring_ && hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }

    // Call before a change made by hand (mouse, keyboard, properties): if the saved state
    // turns out different shortly after, the patch is marked as modified
    void beginEdit() {
        if (!keep_ || restoring_ || edit_pending_ || !edit_clock_) return;
        edit_before_ = stateText();
        edit_pending_ = true;
        clock_delay(edit_clock_, 400.0);
    }

    // ============================================================================
    // PlugData Inspector & Native Property Bridge
    // ============================================================================
    struct PropertyBuilder {
        Object* obj = nullptr;
        PlugDataPropertiesCallback cb = nullptr;
        // Collecting mode (Vanilla dialog): each field becomes an item {type label method init min max options}
        std::string* collect = nullptr;
        // State mode (saving with the patch): only the current values are collected
        std::vector<StateField>* state = nullptr;

        void keepValue(const char* kind, const char* method, const std::string& value, const std::string& arg_value = "") {
            state->push_back({kind, method ? method : "", value, arg_value.empty() ? value : arg_value});
        }

        // Encoding without braces: fields separated by '~', items by '^', options by '`'
        static std::string tclq(const std::string& in) {
            std::string o;
            for (char c : in) o += (c == '~' || c == '^' || c == '`' || c == '{' || c == '}' || c == '\\' ||
                                    c == '"' || c == '$' || c == '[' || c == ']' || c == ';' || c == ',') ? ' ' : c;
            return o;
        }
        static std::string num(float v) { char b[32]; snprintf(b, sizeof b, "%.8g", v); return b; }
        void item(const char* kind, const char* label, const char* method, const std::string& init,
                  float mn = 0, float mx = 0, const std::string& opts = "") {
            *collect += tclq(kind) + "~" + tclq(label) + "~" + tclq(method ? method : "") + "~" + tclq(init) +
                        "~" + num(mn) + "~" + num(mx) + "~" + opts + "^";
        }

        void section(const char* name) {
        if (state) return;
        if (collect) { item("section", name, "", ""); return; }
            if (!cb || !obj) return;
            t_atom a;
            SETSYMBOL(&a, gensym(name));
            cb(obj, gensym("add_frame_property"), 1, &a);
        }

        // Read-only text at the top of the panel: the creation line with the current arguments. It is not a
        // saved field; in the PlugData Inspector it appears as a text parameter named "instargs".
        void addInfo(const char* label, const std::string& text) {
        if (state) return;
        if (collect) { item("info", label, "instargs", text); return; }
            if (!cb || !obj) return;
            t_atom args[3];
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym("instargs"));
            SETSYMBOL(&args[2], gensym(text.c_str()));
            cb(obj, gensym("add_text_property"), 3, args);
        }

        void addFloat(const char* label, const char* method, float init, float min = -1e6f, float max = 1e6f) {
        if (state) { keepValue("float", method, num(init)); return; }
        if (collect) { item("float", label, method, num(init), min, max); return; }
            if (!cb || !obj) return;
            t_atom args[5];
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym(method));
            SETFLOAT(&args[2], init);
            SETFLOAT(&args[3], min);
            SETFLOAT(&args[4], max);
            cb(obj, gensym("add_float_property"), 5, args);
        }

        void addInt(const char* label, const char* method, int init, int min = -1000000, int max = 1000000) {
        if (state) { keepValue("int", method, std::to_string(init)); return; }
        if (collect) { item("int", label, method, num((float)init), (float)min, (float)max); return; }
            if (!cb || !obj) return;
            t_atom args[5];
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym(method));
            SETFLOAT(&args[2], static_cast<float>(init));
            SETFLOAT(&args[3], static_cast<float>(min));
            SETFLOAT(&args[4], static_cast<float>(max));
            cb(obj, gensym("add_int_property"), 5, args);
        }

        void addBool(const char* label, const char* method, bool init) {
        if (state) { keepValue("bool", method, init ? "1" : "0"); return; }
        if (collect) { item("bool", label, method, init ? "1" : "0"); return; }
            if (!cb || !obj) return;
            t_atom args[3];
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym(method));
            SETFLOAT(&args[2], init ? 1.0f : 0.0f);
            cb(obj, gensym("add_check_property"), 3, args);
        }

        void addText(const char* label, const char* method, const char* init) {
        if (state) { keepValue("text", method, init ? init : ""); return; }
        if (collect) { item("text", label, method, init ? init : ""); return; }
            if (!cb || !obj) return;
            t_atom args[3];
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym(method));
            SETSYMBOL(&args[2], gensym(init ? init : ""));
            cb(obj, gensym("add_text_property"), 3, args);
        }

        void addColor(const char* label, const char* method, const char* hexColor) {
        if (state) { keepValue("color", method, hexColor ? hexColor : "#ffffff"); return; }
        if (collect) { item("color", label, method, hexColor ? hexColor : "#ffffff"); return; }
            if (!cb || !obj) return;
            t_atom args[3];
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym(method));
            SETSYMBOL(&args[2], gensym(hexColor ? hexColor : "#ffffff"));
            cb(obj, gensym("add_color_property"), 3, args);
        }

        void addCombo(const char* label, const char* method, int initIdx, const std::vector<const char*>& opts) {
        if (state) {
            const std::string av = (initIdx >= 0 && initIdx < static_cast<int>(opts.size()) && opts[static_cast<size_t>(initIdx)])
                ? opts[static_cast<size_t>(initIdx)] : "";
            keepValue("combo", method, std::to_string(initIdx), av);
            return;
        }
        if (collect) { { std::string o; for (auto* x : opts) o += tclq(x) + "`"; item("combo", label, method, num((float)initIdx), 0, 0, o); } return; }
            if (!cb || !obj) return;
            std::vector<t_atom> args(3 + opts.size());
            SETSYMBOL(&args[0], gensym(label));
            SETSYMBOL(&args[1], gensym(method));
            // the 0.9.4+ Inspector numbers menu entries from 1
            const int base = isPlugDataLuaHost() ? 1 : 0;
            if (base) obj->combo_methods_.insert(method);
            SETFLOAT(&args[2], static_cast<float>(initIdx + base));
            for (size_t i = 0; i < opts.size(); ++i) {
                SETSYMBOL(&args[3 + i], gensym(opts[i]));
            }
            cb(obj, gensym("add_combo_property"), static_cast<int>(args.size()), args.data());
        }
    };

    void captionProperty(PropertyBuilder& b) {
        if (!hdr.has_gui) return;
        b.section("Caption");
        b.addText("Caption", "caption", caption_.c_str());
        b.addCombo("Caption position", "captionpos", caption_pos_, {"default", "top", "bottom", "left", "right"});
    }
    void declareAll(PropertyBuilder& b) {
        static_cast<Derived*>(this)->declareProperties(b);
        captionProperty(b);
    }
    // "Theme" field of the properties panel (for objects that called useTheme)
    void themeProperty(PropertyBuilder& b) {
        if (!theme_selector_) return;
        const auto choices = themeChoices();
        std::vector<const char*> labels;
        int current = static_cast<int>(choices.size()) - 1;
        for (size_t i = 0; i < choices.size(); ++i) {
            labels.push_back(choices[i].c_str());
            if (choices[i] == theme_name_) current = static_cast<int>(i);
        }
        b.addCombo("Theme", theme_selector_, current, labels);
    }

    // Default hooks (can be overridden by Derived)
    void setup(const ArgParser&) {}
    void declareProperties(PropertyBuilder&) {}
    // Saving with the patch: state that is not in declareProperties()
    void saveState(StateWriter&) {}
    // Settings that shape the object's connections (channel count, Ambisonics order) changed after creation:
    // saved even without "Save with patch", like the size, so the patch reopens with the same signals
    void saveLayout(StateWriter&) {}
    // One message written by saveState(); by default it goes to onAnything()
    void restoreState(const char* selector, int argc, t_atom* argv) {
        if (selector && isColorSelector(selector) && isColorValue(argc, argv)) manual_colors_ = true;
        static_cast<Derived*>(this)->onAnything(0, gensym(selector), argc, argv);
    }
    // false for fields that saveState() covers or that are not worth keeping
    bool savesProperty(const std::string&) const { return true; }
    // true for an object that is saved with the patch unless "keep" is turned off ([gr.preset])
    static constexpr bool keepsByDefault() { return false; }
    // true for an object that can send its value when the patch is loaded (option "loadbang": @loadbang 1, the
    // property "Output on load"); it then calls onBang(0) on the loadbang of the patch
    static constexpr bool hasLoadbang() { return false; }
    // true for the object that holds the presets: it takes no part in them
    static constexpr bool storesPresets() { return false; }
    // false for objects that draw straight on the canvas: without a theme they keep their own colors
    static constexpr bool followsDefaultTheme() { return true; }
    // true for an object whose `theme` and `scheme` messages mean something else than its own look ([gr.config])
    static constexpr bool ownsThemeMessages() { return false; }

    // Presets ([gr.preset]). An object takes part when it overrides saveState() or savePreset()
    // (except the one that stores them).
    // savePreset(): values and contents only, no appearance and no size; nothing written = nothing to store.
    // A recall calls presetBegin(), applyPreset() once per stored message (no output: restoringState() is
    // true), presetEnd() and, after every object of the preset has been updated, presetOutput(), which
    // sends the recalled values.
    void savePreset(StateWriter& w) { static_cast<Derived*>(this)->saveState(w); }
    void applyPreset(const char* selector, int argc, t_atom* argv) {
        static_cast<Derived*>(this)->restoreState(selector, argc, argv);
    }
    void presetBegin() {}
    void presetEnd() {}
    void presetOutput() {}
    // true for an object that handles Shift+Alt+click itself (PlugData 0.9.3 opens the properties with it)
    bool usesShiftAltClick() const { return false; }

    // Size to be saved (e.g. without a list that is open)
    void savedSize(int&, int&) const {}
    void onPropertyChange(const char* /*kind*/, const char* /*method*/, int /*argc*/, t_atom* /*argv*/) {}
    void drawBackground(Graphics&) {}
    void draw(Graphics&) {}
    void drawOverlay(Graphics&) {}
    // Layered drawing: drawBackground() is kept and only redrawn when LAYER_BACKGROUND is requested (or the
    // size changes); draw() is the layer on top, redrawn every frame.
    // prepareRender() runs on Pd's thread before each frame, with the state locked: it may gather data and
    // returns the layers to redraw. An object whose drawBackground() reads only an immutable snapshot taken
    // there can return false from backgroundNeedsLock(), so that a slow background never blocks Pd.
    uint32_t prepareRender(uint32_t mask) { return mask; }
    bool backgroundNeedsLock() const { return true; }
    void mousePressed(float, float, int, int) {}
    void mouseDragged(float, float, float, float, int) {}
    void mouseReleased(float, float, int) {}
    void mouseMoved(float, float, int) {}
    void onResized(int, int) {}
    void onVis(bool) {}
    void onZoomChanged() {}      // Pd Vanilla: the zoom of the window changed
    void onFileDrop(const std::vector<std::string>&) {} // see acceptFileDrops()
    void onGuiFlushed() {}
    void onBang(int) {}
    // the loadbang of the patch with the option "loadbang" on (hasLoadbang()): send the value without changing it
    void onLoadbang() { static_cast<Derived*>(this)->onBang(0); }
    void onFloat(int, float) {}
    void onSymbol(int, t_symbol*) {}
    void onList(int, int, t_atom*) {}
    void onAnything(int, t_symbol*, int, t_atom*) {}
    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        (void)id; (void)argc; (void)argv;
    } // extra inlets (idx >= 1); the argument-mode keys are routed by proxyDeliver

    bool isSelected() const {
        if (!hdr.canvas || !hdr.canvas->gl_editor) return false;
        return glist_isselected(hdr.canvas, reinterpret_cast<t_gobj*>(const_cast<Object*>(this)));
    } // extra inlets (idx >= 1)
    void menuOpen() {}                          // PlugData's "Open lua editor" / double click in edit mode
    // The object has a creation line to print (right-click > Open, Ctrl/Cmd+R, the name) and the
    // `arguments`/`saveargs` messages. On by default for every core object; override with false if not.
    static constexpr bool editsArguments() { return true; }
    // Right click > Open prints the creation line. An object whose Open already does something else (gr.text
    // edits its own text) overrides this with false; Ctrl/Cmd+R still prints the line there.
    static constexpr bool menuOpenUsesArguments() { return true; }
    // true when the object has a canonical argumentLine() and saves the panel fields as arguments, instead
    // of relying on the #A gr-prop state. Ordinary messages then do not become permanent on save.
    static constexpr bool usesArgumentLine() { return false; }
    void dspInit(float, int) {}
    void performDsp(int, const float* const*, float* const*) {}
    // Vanilla properties dialog: builds the Tcl window from declareProperties()
    void openPropertiesDialog() {
        if (isPlugDataLuaHost()) {   // the properties live in PlugData's Inspector, which we cannot open
            post("%s: properties are in the Inspector (right-click the object in edit mode > Properties)",
                 pd_class_ ? class_getname(pd_class_) : "gramsci");
            return;
        }
        std::string spec;
        PropertyBuilder b{static_cast<Object*>(this), nullptr};
        b.collect = &spec;
        declareAll(b);
        if (spec.empty()) return;
        {
            std::string head;
            PropertyBuilder hb{static_cast<Object*>(this), nullptr};
            hb.collect = &head;
            hb.addInfo("Instantiation", creationLine());
            spec = head + spec;
        }
        patchProperty(b);
        std::string title = std::string(pd_class_ ? class_getname(pd_class_) : "gramsci") + " properties";
        if (isPlugDataBackend()) {
#ifdef GR_PROPS_NATIVE
            if (!native_props_clock_)
                native_props_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::onNativePropsTick));
            gr_props::open(this, title.c_str(), spec.c_str(), &Object::nativePropsCb);
            clock_delay(native_props_clock_, 30.0);
#endif
            return;   // PlugData does not run Tcl
        }
        gramsciPropsInitTk();
        pdgui_stub_vnew(&hdr.pd.te_g.g_pd, "gramsci_props_dialog", this, "ss", title.c_str(), spec.c_str());
    }

    // Acquire state lock before mutating visual state if needed
    StateMutex& stateMutex() { return state_mutex_; }

    // Allow external out-of-process renderers (like a WKWebView host) to push a pre-rendered PNG slot
    const std::string& pngPath(int slot) const { return png_paths_[slot & 1]; }
    const std::string& tmpPath(int slot) const { return tmp_paths_[slot & 1]; }

    void notifyExternalFrameReady(int slot) {
        ready_png_slot_.store(slot & 1, std::memory_order_release);
        frame_ready_.store(true, std::memory_order_release);
    }

    // PlugData: sends a BGRA frame (w*h*4, top row first) to the [pic -receive name] of the object. The PNG
    // goes to one of two alternating files; [pic] takes the size of the image (hence of the object). Pd thread.
    bool sendPicture(PicSink& sink, const uint8_t* bgra, int w, int h) {
        if (!sink.active() || !bgra || w <= 0 || h <= 0) return false;
        t_symbol* target = gensym(sink.name.c_str());
        if (!target->s_thing) {
            debugLog("sendPicture: no receiver bound to '%s'", sink.name.c_str());
            if (!sink.warned) {
                sink.warned = true;
                pd_error(&hdr.pd, "no [pic -receive %s] found: put one behind this object", sink.name.c_str());
            }
            return false;
        }
        RasterSurface surf(w, h);
        uint8_t* d = surf.pixels().data();
        const size_t npx = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < npx; ++i, d += 4, bgra += 4) {
            d[0] = bgra[2]; d[1] = bgra[1]; d[2] = bgra[0]; d[3] = 255;
        }
        const int slot = sink.slot;
        sink.slot ^= 1;
        if (!surf.writePNGFile(tmpPath(slot), pngPath(slot))) return false;
        t_atom a;
        SETSYMBOL(&a, gensym(pngPath(slot).c_str()));
        pd_typedmess(target->s_thing, gensym("open"), 1, &a);
        debugLog("sendPicture: open %s (%dx%d)", pngPath(slot).c_str(), w, h);
        return true;
    }

    // Pd Vanilla: publishes an opaque BGRA picture (w*h*4, top row first), pictureWidth() x pictureHeight(), through its
    // photo image, bypassing the rasterizer (PPM, no compression). Any thread; call
    // pollExternalFrameOnMainThread() from Pd's thread afterwards.
    bool writeFramePPM(const uint8_t* bgra, int w, int h) {
        if (!bgra || w <= 0 || h <= 0) return false;
        char head[64];
        const int hl = std::snprintf(head, sizeof head, "P6\n%d %d\n255\n", w, h);
        const size_t npx = static_cast<size_t>(w) * static_cast<size_t>(h);
        std::vector<uint8_t> ppm(static_cast<size_t>(hl) + npx * 3);
        std::memcpy(ppm.data(), head, static_cast<size_t>(hl));
        uint8_t* d = ppm.data() + hl;
        for (size_t i = 0; i < npx; ++i, d += 3, bgra += 4) {
            d[0] = bgra[2]; d[1] = bgra[1]; d[2] = bgra[0];
        }
        std::lock_guard<std::mutex> fileLock(frame_file_mutex_);
        const int slot = 1 - ready_png_slot_.load(std::memory_order_relaxed);
        FILE* fp = std::fopen(tmp_paths_[slot].c_str(), "wb");
        if (!fp) return false;
        const bool ok = std::fwrite(ppm.data(), 1, ppm.size(), fp) == ppm.size();
        std::fclose(fp);
        // Tk detects the format by content, so the .png name is fine
        if (!ok || !replaceFile(tmp_paths_[slot].c_str(), png_paths_[slot].c_str())) return false;
        notifyExternalFrameReady(slot);
        return true;
    }

    // Must be called from Pd's main scheduler thread (e.g. a t_clock callback)
    void pollExternalFrameOnMainThread() {
        if (!frame_ready_.exchange(false, std::memory_order_acq_rel)) return;
        if (hdr.drawCallback()) {
            triggerImmediateOrAsyncRender(LAYER_MAIN);
        } else if (hdr.canvas && glist_isvisible(hdr.canvas) &&
                   gobj_shouldvis(&hdr.pd.te_g, hdr.canvas)) {
            sys_queuegui(this, hdr.canvas, &Object::onGuiQueueFlush);
        }
    }

    // --- Internal Lifecycle & Dual-Backend Engine ---

    bool initInternal(t_symbol*, int argc, t_atom* argv) {
        hdr.canvas = canvas_getcurrent();
        ArgParser parser(argc, argv);
        const bool want_gui = parser.getBool("gui ui", Derived::isGraphicalByDefault());
        hdr.has_gui = want_gui ? 1 : 0;
        hdr.gfx.width = 80;
        hdr.gfx.height = 80;
        hdr.gfx.object = this;
        hdr.gfx.current_layer = -1;
        detectPdluaLayout();   // before anything below touches the v1/v2 tail
        hdr.drawCallback() = nullptr;

        if (pdluaLayoutV2()) {
            auto& t = hdr.gfx.v2;
            t.pdlua_class = t.pdlua_class_gfx = pd_class_;
            if (want_gui && isPlugDataLuaHost()) {   // PlugData calls these directly (a null one crashes it)
                t.pdlua_gfx_select = &Object::luaSelect;
                t.pdlua_gfx_repaint = &Object::luaRepaint;
                t.pdlua_gfx_mouse_down = &Object::luaMouseDown;
                t.pdlua_gfx_mouse_up = &Object::luaMouseUp;
                t.pdlua_gfx_mouse_move = &Object::luaMouseMove;
                t.pdlua_gfx_mouse_drag = &Object::luaMouseDrag;
                t.pdlua_gfx_mouse_enter = &Object::luaMouseIgnore;
                t.pdlua_gfx_mouse_exit = &Object::luaMouseIgnore;
            }
        } else {
            auto& t = hdr.gfx.v1;
            t.pdlua_class = t.pdlua_class_gfx = pd_class_;
            if (want_gui && isPlugDataLuaHost()) {   // 0.9.4-test1
                t.pdlua_gfx_repaint = &Object::luaRepaint;
                t.pdlua_gfx_mouse_down = &Object::luaMouseDown;
                t.pdlua_gfx_mouse_up = &Object::luaMouseUp;
                t.pdlua_gfx_mouse_move = &Object::luaMouseMove;
                t.pdlua_gfx_mouse_drag = &Object::luaMouseDrag;
                t.pdlua_gfx_mouse_enter = &Object::luaMouseIgnore;
                t.pdlua_gfx_mouse_exit = &Object::luaMouseIgnore;
            }
        }

        if (want_gui) {
            render_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::onRenderClockTick));
        }
        bind_sym_ = gensym(bind_name_);
        pd_bind(&hdr.pd.te_g.g_pd, bind_sym_);
        if (want_gui && Derived::editsArguments()) {
            // Ctrl/Cmd+R (a canvas bindtag) prints the creation line; the in-object editor was removed
            bindExtra("gramsci-args", kArgsInlet);
            gramsciArgsInitTk();
        }

        if (want_gui) {
            if (!isRunningInPlugData()) {
                startRenderWorker();
            } else {
                refine_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::onRefineTick));
            }
        }

        keep_ = keep_args_ = parser.getBool("keep", Derived::keepsByDefault());
        loadbang_ = loadbang_args_ = Derived::hasLoadbang() && parser.getBool("loadbang", false);
        caption_pos_ = captionSideIndex(parser.getString("captionpos", ""));
        caption_ = parser.getText("caption", "");
        if (!caption_.empty()) layoutCaption();
        preset_name_ = preset_name_args_ = parser.getText("presetname", "");
        creation_atoms_.assign(argv, argv + std::max(0, argc));
        static_cast<Derived*>(this)->setup(parser);
        if (argc > 0) {
            t_binbuf* b = binbuf_new();
            binbuf_add(b, argc, const_cast<t_atom*>(argv));
            char* text = nullptr;
            int n = 0;
            binbuf_gettext(b, &text, &n);
            orig_args_ = std::string(text ? text : "", static_cast<size_t>(std::max(0, n)));
            if (text) freebytes(text, static_cast<size_t>(n));
            binbuf_free(b);
            while (!orig_args_.empty() && (orig_args_.back() == '\n' || orig_args_.back() == ' '))
                orig_args_.pop_back();
        }
        arg_line_ = orig_args_;
        init_fields_ = stateFields();
        edit_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::onEditTick));
        watch_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::onWatchTick));
        unbind_clock_ = clock_new(this, reinterpret_cast<t_method>(&Object::releaseStateSymbol));
        bindStateSymbol();     // after setup(): creating arrays also takes #A
        if (want_gui) {
            dirty_layers_.store(LAYER_ALL, std::memory_order_release);
            if (!clock_running_) {
                clock_running_ = true;
                clock_delay(render_clock_, 1.0);
            }
            scheduleRefine();
        }
        return true;
    }

    // PlugData creates an object's framebuffer at the resolution known at that moment, which may still be
    // lower than the screen's (the picture looks blurred until something else redraws it). Draw again a few
    // times after the object appears or PlugData asks for a repaint.
    static constexpr int kRefineSteps = 4;
    void scheduleRefine() {
        if (!refine_clock_) return;
        refine_step_ = 0;
        clock_delay(refine_clock_, 60.0);
    }

    static void onRefineTick(Object* self) {
        static constexpr double kNext[kRefineSteps] = {250.0, 900.0, 2500.0, 0.0};
        if (self->hdr.drawCallback()) {
            StateLock lk(self->state_mutex_);
            self->triggerImmediateOrAsyncRender(LAYER_ALL);
        }
        if (self->refine_step_ < kRefineSteps - 1) clock_delay(self->refine_clock_, kNext[self->refine_step_++]);
    }

    // Background Render Worker (Pd Vanilla only - 100% off the audio thread!)
    void startRenderWorker() {
        worker_running_.store(true, std::memory_order_release);
        worker_thread_ = std::thread([this]() {
            RasterSurface bgSurface;
            RasterSurface mainSurface;
            RasterSurface compositeSurface;
            RasterSurface ovSurface;

            while (worker_running_.load(std::memory_order_acquire)) {
                uint32_t mask = 0;
                uint64_t gen = 0;
                {
                    std::unique_lock<std::mutex> lk(worker_cv_mutex_);
                    worker_cv_.wait(lk, [this]() {
                        return !worker_running_.load(std::memory_order_acquire) ||
                               worker_wakeup_.load(std::memory_order_acquire);
                    });
                    if (!worker_running_.load(std::memory_order_acquire)) break;
                    worker_wakeup_.store(false, std::memory_order_release);
                    gen = worker_target_gen_.load(std::memory_order_acquire);
                    mask = worker_job_mask_.exchange(0, std::memory_order_acq_rel);
                }
                if (mask == 0) continue;

                const float zoom = pictureScale();
                const int w = scaled(hdr.gfx.width, zoom);
                const int h = scaled(hdr.gfx.height, zoom);
                if (bgSurface.width() != w || bgSurface.height() != h) {
                    bgSurface.resize(w, h);
                    mainSurface.resize(w, h);
                    compositeSurface.resize(w, h);
                    mask |= LAYER_BACKGROUND; // Force background redraw on resize
                }

                const bool lockBg = static_cast<Derived*>(this)->backgroundNeedsLock();
                auto paintLayer = [&]() {
                    bgSurface.clearTransparent();
                    Graphics gBg(&bgSurface, this, 0, nullptr, zoom);
                    Object::paintBackground(gBg);
                };
                if ((mask & LAYER_BACKGROUND) && !lockBg) paintLayer();

                {
                    StateLock stateLock(state_mutex_);
                    if ((mask & LAYER_BACKGROUND) && lockBg) paintLayer();
                    mainSurface.clearTransparent();
                    Graphics gMain(&mainSurface, this, 1, nullptr, zoom);
                    Object::paintMain(gMain);
                    if (ov_active_.load()) {
                        ovSurface.resize(scaled(ov_w_.load(), zoom), scaled(ov_h_.load(), zoom));
                        ovSurface.clearTransparent();
                        Graphics gOv(&ovSurface, this, 2, nullptr, zoom);
                        static_cast<Derived*>(this)->drawOverlay(gOv);
                    }
                }

                compositeSurface.copyFrom(bgSurface);
                compositeSurface.compositeOver(mainSurface);

                int nextSlot = 1 - ready_png_slot_.load(std::memory_order_relaxed);
                if (ov_active_.load()) ovSurface.writePNGFile(ov_tmp_[nextSlot], ov_png_[nextSlot]);
                std::lock_guard<std::mutex> fileLock(frame_file_mutex_);
                nextSlot = 1 - ready_png_slot_.load(std::memory_order_relaxed);
                if (compositeSurface.writePNGFile(tmp_paths_[nextSlot], png_paths_[nextSlot])) {
                    ready_png_slot_.store(nextSlot, std::memory_order_release);
                    render_completed_.store(gen, std::memory_order_release);
                    frame_ready_.store(true, std::memory_order_release);
                }
            }
        });
    }

    void stopRenderWorker() {
        {
            // Under the mutex the worker waits with: otherwise the flag can change between its test of the
            // condition and its sleep, the notification is lost and join() never returns
            std::lock_guard<std::mutex> lk(worker_cv_mutex_);
            if (!worker_running_.exchange(false, std::memory_order_acq_rel)) return;
        }
        worker_cv_.notify_all();
        if (worker_thread_.joinable()) worker_thread_.join();
    }

    void triggerImmediateOrAsyncRender(uint32_t mask) {
        if (mask == 0) return;

        // Path A: PlugData Native NanoVG Backend
        if (hdr.drawCallback()) {
            ensurePlugDataBridgeLoaded(hdr.canvas);
            mask = prepareLayers(mask);
            if (mask & LAYER_BACKGROUND) {
                hdr.gfx.current_layer = 1;
                hdr.drawCallback()(this, 1, gensym("lua_start_paint"), 0, nullptr);
                Graphics gBg(nullptr, this, 1, hdr.drawCallback());
                paintBackground(gBg);
                hdr.drawCallback()(this, 1, gensym("lua_end_paint"), 0, nullptr);
            }
            if (mask & LAYER_MAIN) {
                hdr.gfx.current_layer = 2;
                hdr.drawCallback()(this, 2, gensym("lua_start_paint"), 0, nullptr);
                Graphics gMain(nullptr, this, 2, hdr.drawCallback());
                paintMain(gMain);
                hdr.drawCallback()(this, 2, gensym("lua_end_paint"), 0, nullptr);
            }
            hdr.gfx.current_layer = -1;
            return;
        }

        if (isRunningInPlugData()) return;   // no graphics component yet

        // Path B: Pd Vanilla Off-Thread Rasterizer + sys_queuegui Backpressure
        if (!hdr.canvas || !glist_isvisible(hdr.canvas) || !gobj_shouldvis(&hdr.pd.te_g, hdr.canvas)) {
            return;
        }

        mask = prepareLayers(mask);

        // First see if the previous frame from the background worker is ready to flush
        if (frame_ready_.exchange(false, std::memory_order_acq_rel)) {
            render_flushed_ = render_completed_.load(std::memory_order_acquire);
            sys_queuegui(this, hdr.canvas, &Object::onGuiQueueFlush);
        }

        // Wake up background worker for the new frame without blocking the audio thread
        {
            std::lock_guard<std::mutex> lk(worker_cv_mutex_);
            const uint64_t gen = ++render_submitted_;
            worker_job_mask_.fetch_or(mask, std::memory_order_acq_rel);
            worker_target_gen_.store(gen, std::memory_order_release);
            worker_wakeup_.store(true, std::memory_order_release);
        }
        worker_cv_.notify_one();
    }

    uint32_t prepareLayers(uint32_t mask) {
        StateLock lk(state_mutex_);
        return static_cast<Derived*>(this)->prepareRender(mask);
    }

    static void onRenderClockTick(Object* self) {
        self->clock_running_ = false;
        uint32_t mask = self->dirty_layers_.exchange(0, std::memory_order_acq_rel);
        if (mask != 0) {
            self->triggerImmediateOrAsyncRender(mask);
        }
        // If worker finished a frame while clock was ticking, queue the 60-byte GUI flush
        if (!self->hdr.drawCallback()) {
            const bool visible = self->hdr.canvas && glist_isvisible(self->hdr.canvas) &&
                                 gobj_shouldvis(&self->hdr.pd.te_g, self->hdr.canvas);
            if (self->frame_ready_.exchange(false, std::memory_order_acq_rel)) {
                self->render_flushed_ = self->render_completed_.load(std::memory_order_acquire);
                if (visible) {
                    sys_queuegui(self, self->hdr.canvas, &Object::onGuiQueueFlush);
                }
            }
            if (!self->clock_running_ && visible &&
                self->worker_running_.load(std::memory_order_acquire) &&
                self->render_flushed_ < self->render_submitted_) {
                // Poll once more on next frame interval to pick up completed background PNG
                self->clock_running_ = true;
                clock_delay(self->render_clock_, 1000.0 / static_cast<double>(self->guiFps()));
            }
        }
    }

    // Invoked by Pd's idle GUI scheduler (s_inter.c) ONLY when pd-gui has acknowledged pdtk_ping!
    static void onGuiQueueFlush(t_gobj* client, t_glist* glist) {
        auto* self = reinterpret_cast<Object*>(client);
        static_cast<Derived*>(self)->onGuiFlushed();
        if (!self->tk_visible_ || !glist_isvisible(glist)) return;

        int slot = self->ready_png_slot_.load(std::memory_order_acquire);
        const char* pngFile = self->png_paths_[slot].c_str();

        // Update the Tk photo object from the pre-rendered /tmp PNG file (only ~60 bytes over socket!)
        pdgui_vmess("gramsci_photo_set", "rs", self->photo_name_, pngFile);
        self->flushOverlay(glist, slot);
        // Hint Pd's ping throttle so 20+ complex GUI objects yield gracefully to audio
        sys_pretendguibytes(128);
    }

    // Creates / updates / removes the overlay Tk item (runs on the main thread, outside the state lock)
    void flushOverlay(t_glist* glist, int slot) {
        t_canvas* cnv = glist_getcanvas(glist);
        if (ov_active_.load()) {
            const char* f = ov_png_[slot].c_str();
            if (FILE* fp = std::fopen(f, "rb")) std::fclose(fp);
            else { repaint(LAYER_MAIN); return; } // overlay frame not rendered yet
            int x = text_xpix(&hdr.pd, glist) + ov_x_.load() * hostZoom(glist);
            int y = text_ypix(&hdr.pd, glist) + ov_y_.load() * hostZoom(glist);
            if (!ov_created_) {
                pdgui_vmess("image create photo", "r rs", ov_photo_, "-file", f);
                const char* tags[] = {object_tag_, ov_tag_};
                pdgui_vmess(nullptr, "crr ii rs rr rS", cnv, "create", "image",
                            x, y, "-anchor", "nw", "-image", ov_photo_, "-tags", 2, tags);
                ov_created_ = true;
            } else {
                pdgui_vmess("gramsci_photo_set", "rs", ov_photo_, f);
                pdgui_vmess(nullptr, "crs ii", cnv, "coords", ov_tag_, x, y);
            }
            pdgui_vmess(nullptr, "crs", cnv, "raise", ov_tag_);
        } else if (ov_created_) {
            pdgui_vmess(nullptr, "crs", cnv, "delete", ov_tag_);
            pdgui_vmess("gramsci_photo_del", "r", ov_photo_);
            ov_created_ = false;
        }
    }

    // ============================================================================
    // Creation arguments: stored line, printed by Ctrl/Cmd+R, Open and the name.
    // ============================================================================

    // The arguments as they appear in the box, without the class name ("gr.slider 0 1 @style x" -> "0 1 @style x")
    std::string currentArgs() const {
        if (!hdr.pd.te_binbuf) return {};
        char* text = nullptr;
        int n = 0;
        binbuf_gettext(hdr.pd.te_binbuf, &text, &n);
        std::string full(text ? text : "", static_cast<size_t>(std::max(0, n)));
        if (text) freebytes(text, static_cast<size_t>(n));
        const size_t cut = full.find_first_of(" \t\n;,");
        return cut == std::string::npos ? std::string() : full.substr(full.find_first_not_of(" \t\n;,", cut));
    }

    // The creation line shown in the properties panel and printed by the name / Ctrl+R. It starts from the
    // original instantiation arguments and adds/updates only the fields changed in the panel (or on saveargs)
    // that differ from the initial configuration.
    std::string creationLine() const {
        const std::string cls = class_getname(pd_class(&hdr.pd.te_g.g_pd));
        return arg_line_.empty() ? cls : (cls + " " + arg_line_);
    }

    void postCreationLine() {
        StateLock lk(state_mutex_);
        post("%s", creationLine().c_str());
    }

    std::string propertyArgName(const std::string& method) const {
        return method.rfind("set_", 0) == 0 ? method.substr(4) : method;
    }

    static bool isArgFlagToken(const std::string& s) {
        return !s.empty() && (s[0] == '@' || (s[0] == '-' && s.size() > 1 && std::isalpha(static_cast<unsigned char>(s[1]))));
    }

    static std::string mergeArgumentTokens(const std::string& orig,
                                           const std::vector<std::pair<std::string, std::string>>& updates) {
        std::vector<std::string> toks;
        {
            std::istringstream iss(orig);
            std::string w;
            while (iss >> w) toks.push_back(w);
        }
        std::map<std::string, std::string> updMap;
        for (const auto& kv : updates) updMap[kv.first] = kv.second;
        std::set<std::string> consumed;
        std::vector<std::string> out;
        for (size_t i = 0; i < toks.size(); ) {
            if (isArgFlagToken(toks[i])) {
                const std::string name = toks[i].substr(1);
                size_t k = i + 1;
                while (k < toks.size() && !isArgFlagToken(toks[k])) ++k;
                auto it = updMap.find(name);
                if (it != updMap.end()) {
                    out.push_back(toks[i]);
                    if (!it->second.empty()) out.push_back(it->second);
                    consumed.insert(name);
                } else {
                    for (size_t j = i; j < k; ++j) out.push_back(toks[j]);
                }
                i = k;
            } else {
                out.push_back(toks[i]);
                ++i;
            }
        }
        for (const auto& kv : updates) {
            if (consumed.count(kv.first)) continue;
            out.push_back("@" + kv.first);
            if (!kv.second.empty()) out.push_back(kv.second);
        }
        std::string res;
        for (size_t i = 0; i < out.size(); ++i) {
            if (i) res += ' ';
            res += out[i];
        }
        return res;
    }

    std::string buildArgumentLine(bool includeAllChanged) {
        const auto cur = stateFields();
        std::vector<std::pair<std::string, std::string>> updates;
        for (const auto& f : cur) {
            if (!includeAllChanged && !panel_touched_.count(f.method)) continue;
            if (theme_selector_ && f.method == theme_selector_ && f.arg_value == "default") continue;
            const std::string attr = static_cast<const Derived*>(this)->propertyArgName(f.method);
            if (attr.empty()) continue;
            bool sameAsInit = false;
            for (const auto& inf : init_fields_) {
                if (inf.method == f.method) {
                    sameAsInit = sameValue(f.arg_value, inf.arg_value);
                    break;
                }
            }
            if (!sameAsInit) updates.emplace_back(attr, f.arg_value);
        }
        return mergeArgumentTokens(orig_args_, updates);
    }

    bool panelTouched(const std::string& method) const { return panel_touched_.count(method) > 0; }

    // Called when the properties panel changes a field, and by the explicit `saveargs` message: stores the
    // canonical line and writes it into the box text, so the next save of the patch carries the arguments.
    void syncArguments(bool includeAllChanged = false) {
        arg_line_ = buildArgumentLine(includeAllChanged);
        if (!hdr.pd.te_binbuf) return;
        const std::string full = creationLine();
        binbuf_text(hdr.pd.te_binbuf, full.c_str(), static_cast<size_t>(full.size()));
    }

    bool nameHit(float x, float y) const {
        return name_valid_ && x >= name_x1_ && x <= name_x2_ && y >= name_y1_ && y <= name_y2_;
    }

    bool handleNameClick(float x, float y) {
        if (!Derived::editsArguments()) return false;
        std::string line;
        {
            StateLock lk(state_mutex_);
            if (!nameHit(x, y)) return false;
            line = creationLine();
        }
        post("%s", line.c_str());
        return true;
    }

    // Gives the box a new text, which recreates the object (`o` is freed), and connects it again.
    // text_setto() would restore the connections written in e_connectbuf, by the numbers of the boxes: but they
    // change, as the new box goes to the end of the list. So the connections are kept here, by the other box.
    static void recreate(t_glist* gl, t_text* o, const std::string& text) {
        struct Link { t_gobj* from; int outlet; t_gobj* to; int inlet; };      // nullptr: the recreated box
        std::vector<Link> links;
        {
            t_gobj* me = &o->te_g;
            Connections connections(gl);
            while (const t_linetraverser* t = connections.next()) {
                t_gobj *from = &t->tr_ob->ob_g, *to = &t->tr_ob2->ob_g;
                if (from == me || to == me)
                    links.push_back({from == me ? nullptr : from, t->tr_outno, to == me ? nullptr : to, t->tr_inno});
            }
        }
        std::set<t_gobj*> others;
        for (t_gobj* g = gl->gl_list; g; g = g->g_next)
            if (g != &o->te_g) others.insert(g);

        // text_setto() needs the editor, which a canvas without a window does not have
        t_canvas* window = glist_getcanvas(gl);
        const bool borrowed = !window->gl_editor;
        if (borrowed) canvas_create_editor(window);
        if (window->gl_editor && window->gl_editor->e_connectbuf) binbuf_clear(window->gl_editor->e_connectbuf);
        text_setto(o, gl, text.c_str(), static_cast<int>(text.size()));
        if (borrowed) canvas_destroy_editor(window);

        t_gobj* made = nullptr;
        for (t_gobj* g = gl->gl_list; g; g = g->g_next)
            if (!others.count(g)) made = g;
        if (!made) return;
        for (const Link& l : links) {
            t_atom at[4];
            SETFLOAT(&at[0], static_cast<t_float>(glist_getindex(gl, l.from ? l.from : made)));
            SETFLOAT(&at[1], static_cast<t_float>(l.outlet));
            SETFLOAT(&at[2], static_cast<t_float>(glist_getindex(gl, l.to ? l.to : made)));
            SETFLOAT(&at[3], static_cast<t_float>(l.inlet));
            pd_typedmess(&gl->gl_pd, gensym("connect"), 4, at);
        }
    }

    static void gramsciArgsInitTk() {
        static bool done = false;
        if (done) return;
        done = true;
        pdgui_vmess("eval", "r",
            "{proc gramsci_args_attach {c} {"
              "if {[lsearch [bindtags $c] gramsci_args] < 0} "
                "{bindtags $c [linsert [bindtags $c] 0 gramsci_args]}};"
            "set ::gramsci_args_mod [expr {$::windowingsystem eq \"aqua\" ? 8 : 4}];"
            "bind gramsci_args <KeyPress> {"
              "if {(%s & $::gramsci_args_mod) != 0 && [string tolower %K] eq \"r\"} {"
                "pdsend \"gramsci-args shortcut %W [%W canvasx %x] [%W canvasy %y]\"; break}};}");
    }

    static void dispatchShortcut(Object* owner, t_symbol* s, int argc, t_atom* argv) {
        if (!owner || argc < 3) return;
        (void)s;
        t_canvas* cnv = owner->hdr.canvas;
        if (!cnv || !cnv->gl_editor || !cnv->gl_edit) return;
        const float x = atom_getfloat(&argv[1]);
        const float y = atom_getfloat(&argv[2]);
        for (t_gobj* y2 = cnv->gl_list; y2; y2 = y2->g_next) {
            int x1, y1, x2, y2i;
            gobj_getrect(y2, cnv, &x1, &y1, &x2, &y2i);
            if (x < x1 || x > x2 || y < y1 || y > y2i) continue;
            auto* ob = pd_checkobject(&y2->g_pd);
            if (!ob) return;
            // the `gramsci-args` receiver is bound on every object: only the one under the cursor prints
            if (reinterpret_cast<Object*>(ob) != owner) return;
            // [menu-open] is registered exactly on the classes with a creation line
            if (!zgetfn(&ob->te_g.g_pd, gensym("menu-open"))) return;
            if (!glist_isselected(cnv, y2)) return;
            owner->postCreationLine();
            return;
        }
    }
    void paintBackground(Graphics& g) {
        if (cap_l_ || cap_t_) g.translate(static_cast<float>(cap_l_), static_cast<float>(cap_t_));
        static_cast<Derived*>(this)->drawBackground(g);
    }
    void paintMain(Graphics& g) {
        name_valid_ = false;                          // the draw may set it again with drawObjectName()
        if (cap_l_ || cap_t_) g.translate(static_cast<float>(cap_l_), static_cast<float>(cap_t_));
        static_cast<Derived*>(this)->draw(g);
        if (cap_l_ || cap_t_) g.translate(static_cast<float>(-cap_l_), static_cast<float>(-cap_t_));
        paintCaption(g);
    }


    static void widgetGetRect(t_gobj* z, t_glist* glist, int* xp1, int* yp1, int* xp2, int* yp2) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui && text_widgetbehavior.w_getrectfn) {
            text_widgetbehavior.w_getrectfn(z, glist, xp1, yp1, xp2, yp2);
            return;
        }
        int x1 = text_xpix(&self->hdr.pd, glist);
        int y1 = text_ypix(&self->hdr.pd, glist);
        *xp1 = x1;
        *yp1 = y1;
        const int hz = hostZoom(glist);
        *xp2 = x1 + self->hdr.gfx.width * hz;
        *yp2 = y1 + self->hdr.gfx.height * hz;
        if (self->hit_handle_ > 0 && !self->isPlugDataBackend()) {
            *xp2 = x1 + std::min(self->hit_handle_, self->hdr.gfx.width) * hz;
            *yp2 = y1 + std::min(self->hit_handle_, self->hdr.gfx.height) * hz;
        }
    }

    static void widgetDisplace(t_gobj* z, t_glist* glist, int dx, int dy) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui && text_widgetbehavior.w_displacefn) {
            text_widgetbehavior.w_displacefn(z, glist, dx, dy);
            return;
        }
        if (self->tk_resizing_) return; // dragging the handle does not move the object
        self->hdr.pd.te_xpix += dx;
        self->hdr.pd.te_ypix += dy;
        if (!isRunningInPlugData() && glist_isvisible(glist)) {
            t_canvas* cnv = glist_getcanvas(glist);
            const int hz = hostZoom(glist);
            pdgui_vmess(nullptr, "crs ii", cnv, "move", self->object_tag_, dx * hz, dy * hz);
            int x1 = text_xpix(&self->hdr.pd, glist);
            int y1 = text_ypix(&self->hdr.pd, glist);
            glist_drawiofor(glist, &self->hdr.pd, 0, self->object_tag_,
                            x1, y1, x1 + self->hdr.gfx.width * hz, y1 + self->hdr.gfx.height * hz);
        }
        canvas_fixlinesfor(glist, reinterpret_cast<t_text*>(self));
    }

    static void widgetSelect(t_gobj* z, t_glist* glist, int state) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui && text_widgetbehavior.w_selectfn) {
            text_widgetbehavior.w_selectfn(z, glist, state);
            return;
        }
        self->selected_ = (state != 0);
        if (!isRunningInPlugData() && self->tk_visible_ && glist_isvisible(glist)) {
            t_canvas* cnv = glist_getcanvas(glist);
            if (state) {
                pdgui_vmess(nullptr, "crs rk rs", cnv, "itemconfigure", self->border_tag_, "-outline", THISGUI->i_selectcolor, "-state", "normal");
            } else {
                pdgui_vmess(nullptr, "crs rs", cnv, "itemconfigure", self->border_tag_, "-state", "hidden");
            }
        }
    }

    static void widgetActivate(t_gobj* z, t_glist* glist, int state) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui && text_widgetbehavior.w_activatefn)
            text_widgetbehavior.w_activatefn(z, glist, state);
    }

    static void widgetDelete(t_gobj* z, t_glist* glist) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui && text_widgetbehavior.w_deletefn) {
            text_widgetbehavior.w_deletefn(z, glist);
            if (dying_class_) self->hdr.pd.te_g.g_pd = dying_class_;
            return;
        }
        sys_unqueuegui(self);
        if (glist_isvisible(glist) && gobj_shouldvis(z, glist)) {
            widgetVis(z, glist, 0);
        }
        canvas_deletelinesfor(glist, reinterpret_cast<t_text*>(z));
        // PlugData 0.9.4+: our class frees with pdlua_free (that is what makes it a graphical object).
        // Pd calls pd_free() right after this, so switch to the twin class that runs our destructor.
        if (dying_class_) self->hdr.pd.te_g.g_pd = dying_class_;
    }

    // Render synchronously to PNG slot (used once at initial widgetVis so the object appears immediately)
    void renderInitialFrameSync() {
        const float zoom = pictureScale();
        const int w = scaled(hdr.gfx.width, zoom);
        const int h = scaled(hdr.gfx.height, zoom);
        RasterSurface bgSurface(w, h);
        RasterSurface mainSurface(w, h);
        prepareLayers(LAYER_ALL);
        // the render worker keeps its own background: it may be older than what is drawn here
        worker_job_mask_.fetch_or(LAYER_BACKGROUND, std::memory_order_acq_rel);
        {
            StateLock stateLock(state_mutex_);
            bgSurface.clearTransparent();
            Graphics gBg(&bgSurface, this, 0, nullptr, zoom);
            paintBackground(gBg);

            mainSurface.clearTransparent();
            Graphics gMain(&mainSurface, this, 1, nullptr, zoom);
            paintMain(gMain);
        }
        bgSurface.compositeOver(mainSurface);
        int slot = ready_png_slot_.load(std::memory_order_relaxed);
        bgSurface.writePNGFile(tmp_paths_[slot], png_paths_[slot]);
        dirty_layers_.store(0, std::memory_order_release);
    }

    static void widgetVis(t_gobj* z, t_glist* glist, int vis) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui && text_widgetbehavior.w_visfn) {
            text_widgetbehavior.w_visfn(z, glist, vis);
            return;
        }
        if (isRunningInPlugData()) {
            if (vis) self->triggerImmediateOrAsyncRender(LAYER_ALL);
            static_cast<Derived*>(self)->onVis(vis != 0);
            return;
        }

        t_canvas* cnv = glist_getcanvas(glist);
        if (vis) {
            // Closing a window, Pd clears the whole canvas without calling vis(0), so tk_visible_ says
            // nothing about the items being there: remove what may be left and draw again
            if (self->tk_visible_) {
                pdgui_vmess(nullptr, "crs", cnv, "delete", self->object_tag_);
                glist_eraseiofor(glist, &self->hdr.pd, self->object_tag_);
            }
            gramsciPhotoInitTk();
            self->tk_visible_ = true;
            if (Derived::editsArguments()) pdgui_vmess("gramsci_args_attach", "c", cnv);
            if (self->ov_active_.load()) {
                gramsciOverlayInitTk();
                pdgui_vmess("gramsci_ov_set", "rc", self->bind_name_, cnv);
                self->repaint(LAYER_ALL);
            }
            int x1 = text_xpix(&self->hdr.pd, glist);
            int y1 = text_ypix(&self->hdr.pd, glist);
            const int hz = hostZoom(glist);
            self->host_zoom_.store(hz);
            int x2 = x1 + self->hdr.gfx.width * hz;
            int y2 = y1 + self->hdr.gfx.height * hz;

            // Render initial PNG frame so image create photo can load it immediately
            self->renderInitialFrameSync();
            int slot = self->ready_png_slot_.load(std::memory_order_acquire);

            // Create Tk photo image directly from the initial RGBA PNG file
            pdgui_vmess("image create photo", "r rs ri ri",
                        self->photo_name_,
                        "-file", self->png_paths_[slot].c_str(),
                        "-width", scaled(self->hdr.gfx.width, self->pictureScale()),
                        "-height", scaled(self->hdr.gfx.height, self->pictureScale()));

            char dropTag[80];   // "gramsci_dnd_X" <-> bind name "__gramsci_X"
            std::snprintf(dropTag, sizeof dropTag, "gramsci_dnd%s", self->bind_name_ + std::strlen("__gramsci"));
            const char* imgTags[] = {self->object_tag_, self->image_tag_, "gramsci_picture", dropTag};
            pdgui_vmess(nullptr, "crr ii rs rr rS", cnv, "create", "image",
                        x1, y1, "-anchor", "nw", "-image", self->photo_name_, "-tags",
                        self->accepts_drops_ ? 4 : 3, imgTags);
            pdgui_vmess("gramsci_zoom_ask", "cr f", cnv, self->bind_name_, self->viewZoom());
            if (self->accepts_drops_ && pd_class_->c_externdir) {
                filedrop::initTk();
                pdgui_vmess("gramsci_dnd_attach", "css", cnv, pd_class_->c_externdir->s_name,
                            filedrop::tkdndLibrary());
            }

            // Create selection border (hidden during run mode, highlights blue when selected in Edit Mode)
            const char* bdrTags[] = {self->object_tag_, self->border_tag_};
            pdgui_vmess(nullptr, "crr iiii ri rk rs rS", cnv, "create", "rectangle",
                        x1, y1, x2, y2, "-width", 1, "-outline", THISGUI->i_selectcolor,
                        "-state", self->selected_ ? "normal" : "hidden", "-tags", 2, bdrTags);

            // Create interactive bottom-right corner resize handle if resizable
            if (self->resizable_) {
                const char* grpTags[] = {self->object_tag_, self->grip_tag_, "gramsci_grip"};
                const bool editing = glist_getcanvas(glist)->gl_edit != 0;
                const int gs = self->gripSize() * hz;
                pdgui_vmess(nullptr, "crr iiiiiiii ri rs rs rS", cnv, "create", "polygon",
                            x2 - gs, y2 - gs, x2, y2 - gs, x2, y2, x2 - gs, y2,
                            "-width", 0, "-fill", "#C8C8C8",
                            "-state", editing ? "normal" : "hidden", "-tags", 3, grpTags);
                // The handle gets the click before Pd (bindtag placed first, with break),
                // otherwise the corner becomes an outlet area and Pd starts a connection.
                gramsciResizeInitTk();
                pdgui_vmess("gramsci_rs_attach", "c", cnv);
            }

            // Draw Pd inlets & outlets on top
            glist_drawiofor(glist, &self->hdr.pd, 1, self->object_tag_, x1, y1, x2, y2);
            if (self->resizable_) pdgui_vmess(nullptr, "crs", cnv, "raise", self->grip_tag_);
            static_cast<Derived*>(self)->onVis(true);
        } else {
            // Idempotent: Pd calls vis(0) and widgetDelete() calls it again; a second
            // "image delete" would raise a Tcl error and freeze the GUI.
            if (!self->tk_visible_) return;
            static_cast<Derived*>(self)->onVis(false);
            self->tk_visible_ = false;
            sys_unqueuegui(self);
            pdgui_vmess(nullptr, "crs", cnv, "delete", self->object_tag_);
            pdgui_vmess("gramsci_photo_del", "r", self->photo_name_);
            if (self->ov_created_) {
                pdgui_vmess("gramsci_photo_del", "r", self->ov_photo_);
                self->ov_created_ = false;
            }
            if (self->ov_active_.load()) pdgui_vmess("gramsci_ov_clear", "", nullptr);
            glist_eraseiofor(glist, &self->hdr.pd, self->object_tag_);
        }
    }

    // edit-mode resize handle: 20 px, smaller on small widgets
    int gripSize() const {
        return std::clamp(static_cast<int>(std::min(hdr.gfx.width, hdr.gfx.height) / 2), 8, 20);
    }

    int hitTestResizeZone(float lx, float ly) const {
        if (!resizable_ || !resize_zones_) return 0;
        float w = static_cast<float>(hdr.gfx.width);
        float h = static_cast<float>(hdr.gfx.height);
        if (lx >= w - 14.0f && ly >= h - 14.0f) return 3; // Corner (both width & height)
        if (lx >= w - 6.0f) return 1;                     // Right edge (width)
        if (ly >= h - 6.0f) return 2;                     // Bottom edge (height)
        return 0;
    }

    static void onGrabMotion(void* z, t_floatarg dx, t_floatarg dy, t_floatarg up) {
        auto* self = reinterpret_cast<Object*>(z);
        const float hz = static_cast<float>(hostZoom(self->hdr.canvas));
        if (self->active_resize_zone_ != 0) {
            if (up != 0.0f) {
                self->active_resize_zone_ = 0;
                self->mouse_down_ = false;
                StateLock lk(self->state_mutex_);
                self->beginEdit();
                static_cast<Derived*>(self)->onResized(self->width(), self->height());
            } else {
                self->resize_accum_dx_ += dx / hz;
                self->resize_accum_dy_ += dy / hz;
                int newW = (self->active_resize_zone_ & 1)
                    ? std::max(self->min_width_, static_cast<int>(std::round(self->resize_start_w_ + self->resize_accum_dx_)))
                    : self->width();
                int newH = (self->active_resize_zone_ & 2)
                    ? std::max(self->min_height_, static_cast<int>(std::round(self->resize_start_h_ + self->resize_accum_dy_)))
                    : self->height();
                if (newW != self->width() || newH != self->height()) {
                    self->setSize(static_cast<float>(newW), static_cast<float>(newH));
                    StateLock lk(self->state_mutex_);
                    self->beginEdit();
                    static_cast<Derived*>(self)->onResized(newW, newH);
                }
            }
            return;
        }

        if (up != 0.0f) {
            if (self->mouse_down_) {
                self->mouse_down_ = false;
                float lx = (self->drag_x_ - text_xpix(&self->hdr.pd, self->hdr.canvas)) / hz;
                float ly = (self->drag_y_ - text_ypix(&self->hdr.pd, self->hdr.canvas)) / hz;
                StateLock lk(self->state_mutex_);
                self->beginEdit();
                static_cast<Derived*>(self)->mouseReleased(lx - self->cap_l_, ly - self->cap_t_, self->last_mods_);
            }
        } else {
            self->drag_x_ += dx;
            self->drag_y_ += dy;
            float lx = (self->drag_x_ - text_xpix(&self->hdr.pd, self->hdr.canvas)) / hz;
            float ly = (self->drag_y_ - text_ypix(&self->hdr.pd, self->hdr.canvas)) / hz;
            StateLock lk(self->state_mutex_);
            self->beginEdit();
            static_cast<Derived*>(self)->mouseDragged(lx - self->cap_l_, ly - self->cap_t_, dx / hz, dy / hz, self->last_mods_);
        }
    }

    static int widgetClick(t_gobj* z, t_glist* gl, int xpix, int ypix, int shift, int alt, int dbl, int doit) {
        auto* self = reinterpret_cast<Object*>(z);
        if (!self->hdr.has_gui) {
            return text_widgetbehavior.w_clickfn
                ? text_widgetbehavior.w_clickfn(z, gl, xpix, ypix, shift, alt, dbl, doit)
                : 0;
        }
        const float hz = static_cast<float>(hostZoom(gl));
        float lx = static_cast<float>(xpix - text_xpix(&self->hdr.pd, gl)) / hz;
        float ly = static_cast<float>(ypix - text_ypix(&self->hdr.pd, gl)) / hz;
        int mods = (shift ? 1 : 0) | (alt ? 2 : 0) | (dbl ? 4 : 0);
        self->last_mods_ = mods;

        // a plain click on the object name prints its creation line (Ctrl/Cmd+R still opens it for editing)
        if (doit && !shift && !alt && !dbl && self->handleNameClick(lx - self->cap_l_, ly - self->cap_t_)) return 1;

        int rzone = self->hitTestResizeZone(lx, ly);

        if (doit) {
            self->mouse_down_ = true;
            self->drag_x_ = static_cast<float>(xpix);
            self->drag_y_ = static_cast<float>(ypix);
            if (rzone != 0) {
                self->active_resize_zone_ = rzone;
                self->resize_start_w_ = self->width();
                self->resize_start_h_ = self->height();
                self->resize_accum_dx_ = 0.0f;
                self->resize_accum_dy_ = 0.0f;
            } else {
                self->active_resize_zone_ = 0;
                StateLock lk(self->state_mutex_);
                self->beginEdit();
                if (self->inBody(lx, ly)) static_cast<Derived*>(self)->mousePressed(lx - self->cap_l_, ly - self->cap_t_, 0, mods);
            }
            glist_grab(self->hdr.canvas, &self->hdr.pd.te_g,
                       reinterpret_cast<t_glistmotionfn>(&Object::onGrabMotion),
                       nullptr, xpix, ypix);
        } else {
            if (self->resizable_) {
                // the window's canvas: inside a graph-on-parent subpatch `gl` is that subpatch, which may have no
                // Tk window of its own (".x... configure -cursor" would fail)
                canvas_setcursor(glist_getcanvas(gl), rzone != 0 ? CURSOR_EDITMODE_RESIZE : CURSOR_RUNMODE_CLICKME);
            }
            StateLock lk(self->state_mutex_);
            static_cast<Derived*>(self)->mouseMoved(lx - self->cap_l_, ly - self->cap_t_, mods);
        }
        return 1;
    }

    static void widgetProperties(t_gobj* z, t_glist* /*gl*/) {
        auto* self = reinterpret_cast<Object*>(z);
        if (isPlugDataLuaHost()) {
            // PlugData sets the callback only while it fills the Inspector (a call without it comes from
            // the context menu, just before that)
            if (auto cb = self->hdr.propertiesCallback()) {
                StateLock lk(self->state_mutex_);
                self->combo_methods_.clear();
                PropertyBuilder b{self, cb};
                b.addInfo("Instantiation", self->creationLine());
                self->declareAll(b);
                self->patchProperty(b);
            }
            return;
        }
        if (self->hdr.propertiesCallback()) {
            PropertyBuilder b{self, self->hdr.propertiesCallback()};
            b.addInfo("Instantiation", self->creationLine());
            self->declareAll(b);
            self->patchProperty(b);
        } else {
            static_cast<Derived*>(self)->openPropertiesDialog();
        }
    }

    // Native panel (PlugData): called on the interface thread, where nothing of Pd may be touched (not even
    // gensym). The change waits in a queue that a clock empties on Pd's thread while the panel is open.
    static void nativePropsCb(void* ctx, const char* kind, const char* method, const char* value) {
        auto* self = static_cast<Object*>(ctx);
        std::lock_guard<std::mutex> lk(self->native_props_mutex_);
        self->native_props_.push_back({kind ? kind : "", method ? method : "", value ? value : ""});
    }

    static void onNativePropsTick(Object* self) {
#ifdef GR_PROPS_NATIVE
        const bool open = gr_props::isOpen(self);    // before emptying the queue: closing may send a last change
#else
        const bool open = false;
#endif
        std::vector<NativeChange> changes;
        {
            std::lock_guard<std::mutex> lk(self->native_props_mutex_);
            changes.swap(self->native_props_);
        }
        if (open) clock_delay(self->native_props_clock_, 30.0);
        for (const auto& c : changes) {              // converts to the same format as the Tcl dialog
            t_atom a[3];
            SETSYMBOL(&a[0], gensym(c.kind.c_str()));
            SETSYMBOL(&a[1], gensym(c.method.c_str()));
            if (c.kind == "text" || c.kind == "color") SETSYMBOL(&a[2], gensym(c.value.c_str()));
            else SETFLOAT(&a[2], static_cast<float>(atof(c.value.c_str())));
            dispatchDialog(self, nullptr, 3, a);
        }
    }

    // --- Introspection ([gr.prop]) ---
    //   gr-describe <receiver>    send to <receiver>: begin <class>, field <kind> <label> <name> <value> <min>
    //                             <max> [options...] once per field of declareProperties(), then end
    //   gr-watch <receiver>       the same, with "section <label>" lines and the object's address after the class;
    //                             sent again whenever a field changes, while <receiver> exists
    //   gr-set <name> <value...>  change one field like the properties panel, without touching what is saved
    static void dispatchDescribe(Object* self, t_symbol* to) {
        if (to && to->s_thing) self->sendDescription(to, self->description(), false);
    }

    static void dispatchWatch(Object* self, t_symbol* to) {
        if (!to || !to->s_thing) return;
        const std::string all = self->description();
        bool known = false;
        for (auto& w : self->watchers_)
            if (w.first == to) { w.second = all; known = true; }
        if (!known) self->watchers_.push_back({to, all});
        self->sendDescription(to, all, true);
    }

    // something a watcher may be showing has changed (cheap when nobody watches)
    void propertiesMayHaveChanged() {
        if (watchers_.empty() || watch_pending_ || !watch_clock_) return;
        watch_pending_ = true;
        clock_delay(watch_clock_, 60.0);
    }

    static void onWatchTick(Object* self) {
        self->watch_pending_ = false;
        auto& list = self->watchers_;
        list.erase(std::remove_if(list.begin(), list.end(), [](const auto& w) { return !w.first->s_thing; }), list.end());
        if (list.empty()) return;
        const std::string all = self->description();
        std::vector<t_symbol*> due;
        for (auto& w : list)
            if (w.second != all) { w.second = all; due.push_back(w.first); }
        for (t_symbol* to : due) self->sendDescription(to, all, true);
    }

    std::string description() {
        std::string all;
        StateLock lk(state_mutex_);
        PropertyBuilder b{this, nullptr};
        b.collect = &all;
        declareAll(b);
        return all;
    }

    void sendDescription(t_symbol* to, const std::string& all, bool watched) {
        if (!to->s_thing) return;
        t_atom head[2];
        SETSYMBOL(&head[0], gensym(class_getname(hdr.pd.te_g.g_pd)));
        char id[32];
        std::snprintf(id, sizeof id, "%p", static_cast<void*>(&hdr.pd));
        SETSYMBOL(&head[1], gensym(id));
        pd_typedmess(to->s_thing, gensym("begin"), watched ? 2 : 1, head);
        auto split = [](const std::string& in, char sep) {
            std::vector<std::string> out;
            std::string part;
            for (char c : in) {
                if (c == sep) { out.push_back(part); part.clear(); }
                else part += c;
            }
            if (!part.empty()) out.push_back(part);
            return out;
        };
        for (const auto& item : split(all, '^')) {
            auto f = split(item, '~');
            f.resize(7);
            if (watched && f[0] == "section" && to->s_thing) {
                t_atom label;
                SETSYMBOL(&label, gensym(f[1].c_str()));
                pd_typedmess(to->s_thing, gensym("section"), 1, &label);
            }
            if (f[0] == "section" || f[0] == "info" || f[2].empty()) continue;
            std::vector<t_atom> a;
            auto sym = [&](const std::string& x) { t_atom v; SETSYMBOL(&v, gensym(x.c_str())); a.push_back(v); };
            auto num = [&](const std::string& x) { t_atom v; SETFLOAT(&v, static_cast<float>(std::atof(x.c_str()))); a.push_back(v); };
            sym(f[0]); sym(f[1]); sym(f[2]);
            if (f[0] == "text" || f[0] == "color") sym(f[3]); else num(f[3]);
            num(f[4]); num(f[5]);
            for (const auto& o : split(f[6], '`')) sym(o);
            if (to->s_thing) pd_typedmess(to->s_thing, gensym("field"), static_cast<int>(a.size()), a.data());
        }
        if (to->s_thing) pd_typedmess(to->s_thing, gensym("end"), 0, nullptr);
    }

    static void dispatchSet(Object* self, t_symbol*, int argc, t_atom* argv) {
        if (argc < 2 || argv[0].a_type != A_SYMBOL) return;
        const std::string name = argv[0].a_w.w_symbol->s_name;
        for (const auto& f : self->stateFields()) {
            if (f.method != name) continue;
            std::vector<t_atom> a(2);
            SETSYMBOL(&a[0], gensym(f.kind.c_str()));
            SETSYMBOL(&a[1], argv[0].a_w.w_symbol);
            a.insert(a.end(), argv + 1, argv + argc);
            const bool was = self->restoring_;
            self->restoring_ = true;
            dispatchDialog(self, nullptr, static_cast<int>(a.size()), a.data());
            self->restoring_ = was;
            return;
        }
        pd_error(self, "%s: no property '%s'", class_getname(self->hdr.pd.te_g.g_pd), name.c_str());
    }

    // --- Saving with the patch ---

    static bool parseNumber(const std::string& w, float& out) {
        if (w.empty() || !(std::isdigit(static_cast<unsigned char>(w[0])) || w[0] == '-' || w[0] == '+' || w[0] == '.'))
            return false;
        char* end = nullptr;
        out = std::strtof(w.c_str(), &end);
        return end == w.c_str() + w.size();
    }

    // Same words; numbers compared with the precision of a saved patch
    static bool sameValue(const std::string& a, const std::string& b) {
        std::istringstream ia(a), ib(b);
        std::string x, y;
        while (true) {
            const bool ha = static_cast<bool>(ia >> x), hb = static_cast<bool>(ib >> y);
            if (!ha || !hb) return ha == hb;
            float u = 0.0f, v = 0.0f;
            if (parseNumber(x, u) && parseNumber(y, v)) {
                if (std::fabs(u - v) > 1e-5f * std::max(1.0f, std::fabs(u))) return false;
            } else if (x != y) return false;
        }
    }

    std::vector<StateField> stateFields() {
        std::vector<StateField> out;
        PropertyBuilder b{this, nullptr};
        b.state = &out;
        declareAll(b);
        return out;
    }

    bool isSavedField(const std::string& method) {
        if (method == "keep" || method == "loadbang" || method == "presetname" || (theme_selector_ && method == theme_selector_)) return false;
        return static_cast<Derived*>(this)->savesProperty(method);
    }

    void writeState(t_binbuf* b) {
        auto* self = static_cast<Derived*>(this);
        auto head = [&](const char* sel) { binbuf_addv(b, "ss", gensym("#A"), gensym(sel)); };
        // independent of "keep": the preset identity of the object
        if (preset_name_ != preset_name_args_) {
            head("gr-id");
            binbuf_addv(b, "ss;", gensym("name"), gensym(preset_name_.c_str()));
        }
        if (!preset_id_.empty()) {
            head("gr-id");
            binbuf_addv(b, "ss;", gensym("auto"), gensym(preset_id_.c_str()));
        }
        // the size set by hand (dragging the corner) is user data: kept even without "Save with patch"
        int w = width(), h = height();
        self->savedSize(w, h);
        head("gr-size");
        binbuf_addv(b, "ii;", w, h);
        if (loadbang_ != loadbang_args_) { head("gr-loadbang"); binbuf_addv(b, "i;", loadbang_ ? 1 : 0); }
        {
            StateWriter layout{b};
            self->saveLayout(layout);
        }
        if (!keep_) {
            if (keep_args_) { head("gr-keep"); binbuf_addv(b, "i;", 0); }   // turned off against @keep
            return;
        }
        head("gr-keep");
        binbuf_addv(b, "i;", 1);
        if (!theme_name_.empty()) {
            head("gr-theme");
            binbuf_addv(b, "s;", gensym(theme_name_.c_str()));
        }
        for (const auto& f : stateFields()) {
            if (!isSavedField(f.method)) continue;
            head("gr-prop");
            binbuf_addv(b, "ss", gensym(f.kind.c_str()), gensym(f.method.c_str()));
            Atoms a;
            a.words(f.value);
            if (!a.v.empty()) binbuf_add(b, static_cast<int>(a.v.size()), a.v.data());
            binbuf_addsemi(b);
        }
        StateWriter writer{b};
        self->saveState(writer);
    }

    std::string stateText() {
        t_binbuf* b = binbuf_new();
        writeState(b);
        char* text = nullptr;
        int n = 0;
        binbuf_gettext(b, &text, &n);
        std::string out(text ? text : "", static_cast<size_t>(std::max(0, n)));
        if (text) freebytes(text, static_cast<size_t>(n));
        binbuf_free(b);
        return out;
    }

    static void onEditTick(Object* self) {
        StateLock lk(self->state_mutex_);
        self->edit_pending_ = false;
        if (self->hdr.canvas && self->stateText() != self->edit_before_) canvas_dirty(self->hdr.canvas, 1);
    }

    // #A receives the state lines that follow the object in the file; released right after loading
    void bindStateSymbol() {
        t_symbol* a = gensym("#A");
        a->s_thing = nullptr;
        pd_bind(&hdr.pd.te_g.g_pd, a);
        clock_delay(unbind_clock_, 0.0);
    }

    static void releaseStateSymbol(Object* self) {
        t_symbol* a = gensym("#A");
        if (a->s_thing == &self->hdr.pd.te_g.g_pd) a->s_thing = nullptr;
    }

    static void dispatchState(Object* self, t_symbol* s, int argc, t_atom* argv) {
        auto* derived = static_cast<Derived*>(self);
        const std::string what = s->s_name;
        StateLock lk(self->state_mutex_);
        self->restoring_ = true;
        if (what == "gr-keep") {
            self->keep_ = argc >= 1 && atom_getfloat(argv) != 0.0f;
        } else if (what == "gr-loadbang") {
            if (Derived::hasLoadbang()) self->loadbang_ = argc >= 1 && atom_getfloat(argv) != 0.0f;
        } else if (what == "gr-theme" && argc >= 1) {
            self->setThemeByName(atomsToText(argc, argv));
            if (!theme::scheme().empty()) self->setScheme(theme::scheme());     // the global scheme wins
            if (Derived::usesArgumentLine()) self->syncArguments();
        } else if (what == "gr-size" && argc >= 2) {
            int w = self->width(), h = self->height();
            const int nw = static_cast<int>(atom_getfloat(argv)), nh = static_cast<int>(atom_getfloat(argv + 1));
            derived->savedSize(w, h);
            if (nw != w || nh != h) {
                self->setSize(static_cast<float>(nw), static_cast<float>(nh));
                derived->onResized(self->width(), self->height());
            }
            if (Derived::usesArgumentLine()) self->syncArguments();
        } else if (what == "gr-prop" && argc >= 2) {
            const std::string method = atom_getsymbol(argv + 1)->s_name;
            std::string wanted;
            for (int i = 2; i < argc; ++i) {
                char num[32];
                if (argv[i].a_type == A_FLOAT) std::snprintf(num, sizeof num, "%.8g", atom_getfloat(argv + i));
                wanted += (i > 2 ? " " : "") + std::string(argv[i].a_type == A_FLOAT ? num : atom_getsymbol(argv + i)->s_name);
            }
            // only what differs is applied: a setter may reset related values (theme, mode)
            for (const auto& f : self->stateFields()) {
                if (f.method != method) continue;
                if (self->isSavedField(method) && !sameValue(f.value, wanted)) dispatchDialog(self, nullptr, argc, argv);
                break;
            }
        } else if (what == "gr-data" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            derived->restoreState(atom_getsymbol(argv)->s_name, argc - 1, argv + 1);
        } else if (what == "gr-id" && argc >= 1) {
            const std::string kind = atom_getsymbol(argv)->s_name;
            if (kind == "name") self->preset_name_ = atomsToText(argc - 1, argv + 1);
            else if (kind == "auto" && argc >= 2) self->preset_id_ = atomsToText(argc - 1, argv + 1);
        }
        self->restoring_ = false;
        self->repaint(LAYER_ALL);
        self->bindStateSymbol();     // restoring may have created arrays, which take #A
    }

    void patchProperty(PropertyBuilder& b) {
        b.section("Patch");
        b.addBool("Save with patch", "keep", keep_);
        if (Derived::hasLoadbang()) b.addBool("Output on load (loadbang)", "loadbang", loadbang_);
        if (takesPresets()) b.addText("Preset name", "presetname", preset_name_.c_str());
    }

    // ============================================================================
    // Presets: the messages [gr.preset] exchanges with each object (separate binaries,
    // so only Pd messages are used). Any other external can take part by providing the
    // method `gr-preset`:
    //   gr-preset get <receiver>      send to <receiver>: data <selector> <arguments>, once per message
    //   gr-preset key <receiver>      optional; send: key <symbol> <1 if automatic>
    //   gr-preset assign <symbol>     optional; keep this automatic key (saved with the patch)
    //   gr-preset begin | set <selector> <arguments> | end     apply a recalled state, without output
    //   gr-preset output              send the recalled values to the outlets
    //   gr-preset describe <receiver> optional; send to <receiver>, once per line (see sendInfo())
    // ============================================================================
    static constexpr bool takesPresets() {
        return !Derived::storesPresets() &&
               (!std::is_same_v<decltype(&Derived::saveState), decltype(&Object::saveState)> ||
                !std::is_same_v<decltype(&Derived::savePreset), decltype(&Object::savePreset)>);
    }

    void setPresetName(const std::string& name) {
        if (name == preset_name_) return;
        preset_name_ = name;
        if (!restoring_ && hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }

    static void dispatchPreset(Object* self, t_symbol*, int argc, t_atom* argv) {
        if (!takesPresets() || argc < 1 || argv[0].a_type != A_SYMBOL) return;
        auto* derived = static_cast<Derived*>(self);
        const std::string what = atom_getsymbol(argv)->s_name;
        t_symbol* word = argc >= 2 && argv[1].a_type == A_SYMBOL ? argv[1].a_w.w_symbol : nullptr;
        StateLock lk(self->state_mutex_);
        if (what == "get" && word) {
            t_binbuf* b = binbuf_new();
            StateWriter writer{b};
            derived->savePreset(writer);
            t_atom* v = binbuf_getvec(b);
            const int n = binbuf_getnatom(b);
            for (int i = 0, start = 0; i < n; ++i) {
                if (v[i].a_type != A_SEMI) continue;
                // each message is "#A gr-data selector arguments"
                if (i - start >= 3 && word->s_thing) pd_typedmess(word->s_thing, gensym("data"), i - start - 2, v + start + 2);
                start = i + 1;
            }
            binbuf_free(b);
        } else if (what == "key" && word) {
            const bool automatic = self->preset_name_.empty();
            const std::string& key = automatic ? self->preset_id_ : self->preset_name_;
            if (key.empty() || !word->s_thing) return;
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(key.c_str()));
            SETFLOAT(&a[1], automatic ? 1.0f : 0.0f);
            pd_typedmess(word->s_thing, gensym("key"), 2, a);
        } else if (what == "assign" && word) {
            if (self->preset_id_ == word->s_name) return;
            self->preset_id_ = word->s_name;
            if (self->hdr.canvas) canvas_dirty(self->hdr.canvas, 1);
        } else if (what == "begin") {
            self->beginEdit();      // with "keep" on, a recall that changes the saved state marks the patch
            derived->presetBegin();
        } else if (what == "set" && word) {
            const bool was = self->restoring_;
            self->restoring_ = true;
            derived->applyPreset(word->s_name, argc - 2, argv + 2);
            self->restoring_ = was;
        } else if (what == "end") {
            const bool was = self->restoring_;
            self->restoring_ = true;
            derived->presetEnd();
            self->restoring_ = was;
            self->repaint(LAYER_ALL);
        } else if (what == "output") {
            derived->presetOutput();
        } else if (what == "describe" && word) {
            self->sendInfo(word);
        }
    }

    // What a remote view of the object needs to draw it:
    //   info box <x> <y> <width> <height>       position in its canvas and size of the whole box, caption included
    //   info caption <text>                     only with a caption
    //   info colors <background> <text> <accent>    of the theme in use, as #rrggbb
    //   info prop <name> <kind> <value>         once per field of declareProperties(); a menu gives the chosen
    //                                           word, a text field one symbol
    void sendInfo(t_symbol* to) {
        auto send = [&](const char* what, const std::vector<t_atom>& args) {
            if (!to->s_thing) return;
            std::vector<t_atom> a(args.size() + 1);
            SETSYMBOL(&a[0], gensym(what));
            std::copy(args.begin(), args.end(), a.begin() + 1);
            pd_typedmess(to->s_thing, gensym("info"), static_cast<int>(a.size()), a.data());
        };
        if (hdr.has_gui) {
            int w = width(), h = height();
            static_cast<Derived*>(this)->savedSize(w, h);
            send("box", Atoms{static_cast<float>(hdr.pd.te_xpix), static_cast<float>(hdr.pd.te_ypix),
                              static_cast<float>(w + cap_l_ + cap_r_), static_cast<float>(h + cap_t_ + cap_b_)}.v);
        }
        if (!caption_.empty()) send("caption", Atoms().s(caption_).v);
        std::string name = theme_name_.empty() ? theme::global() : theme_name_;
        if (name.empty() && Derived::followsDefaultTheme()) name = theme::kDefaultTheme;
        theme::Theme look;
        if (!name.empty() && theme::find(name, look, hdr.canvas))
            send("colors", Atoms().s(look.surface.toHex()).s(look.text.toHex()).s(look.accent.toHex()).v);
        for (const auto& f : stateFields()) {
            Atoms a;
            a.s(f.method).s(f.kind);
            float x = 0.0f;
            if (f.kind == "combo") a.s(f.arg_value);
            else if (f.kind != "text" && f.kind != "color" && parseNumber(f.value, x)) a.f(x);
            else a.s(f.value);
            send("prop", a.v);
        }
    }

    static void widgetSave(t_gobj* z, t_binbuf* b) {
        auto* self = reinterpret_cast<Object*>(z);
        t_object* o = &self->hdr.pd;
        StateLock lk(self->state_mutex_);
        binbuf_addv(b, "ssii", gensym("#X"), gensym("obj"), static_cast<int>(o->te_xpix), static_cast<int>(o->te_ypix));
        binbuf_addbinbuf(b, o->te_binbuf);
        binbuf_addsemi(b);
        self->writeState(b);
        if (o->te_width) binbuf_addv(b, "ssi;", gensym("#X"), gensym("f"), static_cast<int>(o->te_width));
    }

    static void dispatchProperties(Object* self, t_symbol*, int, t_atom*) {
        static_cast<Derived*>(self)->openPropertiesDialog();
    }

    static void dispatchDialog(Object* self, t_symbol*, int argc, t_atom* argv) {
        if (argc >= 2) {
            const char* kind = atom_getsymbol(&argv[0])->s_name;
            t_symbol* method = atom_getsymbol(&argv[1]);
            // 0.9.4+ Inspector: "colorpicker" is our "color"; menu choices come numbered from 1
            std::vector<t_atom> zeroBased;
            if (std::strcmp(kind, "colorpicker") == 0) kind = "color";
            if (std::strcmp(kind, "color") == 0) self->manual_colors_ = true;
            if (argc >= 3 && std::strcmp(kind, "number") == 0 && self->combo_methods_.count(method->s_name)) {
                zeroBased.assign(argv, argv + argc);
                SETFLOAT(&zeroBased[2], atom_getfloat(&argv[2]) - 1.0f);
                argv = zeroBased.data();
            }
            if (method && std::strcmp(method->s_name, "loadbang") == 0) {
                StateLock lk(self->state_mutex_);
                if (argc >= 3) self->setLoadbang(atom_getfloat(&argv[2]) != 0.0f);
                return;
            }
            if (method && std::strcmp(method->s_name, "keep") == 0) {
                StateLock lk(self->state_mutex_);
                if (argc >= 3) self->setKeep(atom_getfloat(&argv[2]) != 0.0f);
                return;
            }
            if (takesPresets() && method && std::strcmp(method->s_name, "presetname") == 0) {
                StateLock lk(self->state_mutex_);
                self->setPresetName(atomsToText(argc - 2, argv + 2));
                return;
            }
            if (method && std::strcmp(method->s_name, "instargs") == 0) return;   // display only
            if (method && (std::strcmp(method->s_name, "caption") == 0 || std::strcmp(method->s_name, "captionpos") == 0)) {
                if (!self->restoring_) self->setKeep(true);
                if (argc >= 3) dispatchCaption(self, method, argc - 2, argv + 2);
                return;
            }
            // An object with a canonical argumentLine() persists the fields in its own creation line; the
            // others fall back to "save with the patch" (#A gr-prop) from the first panel change on.
            if (!self->restoring_ && !Derived::usesArgumentLine()) self->setKeep(true);
            {
                StateLock lk(self->state_mutex_);
                self->beginEdit();
            }
            if (self->theme_selector_ && method && std::strcmp(method->s_name, self->theme_selector_) == 0) {
                StateLock lk(self->state_mutex_);
                if (argc >= 3) {
                    const auto choices = self->themeChoices();
                    std::string name = atomsToText(argc - 2, argv + 2);
                    if (argv[2].a_type == A_FLOAT) {
                        const int i = static_cast<int>(atom_getfloat(&argv[2]));
                        name = (i >= 0 && i < static_cast<int>(choices.size())) ? choices[static_cast<size_t>(i)] : "";
                    }
                    if (!name.empty() && name != "default" && self->setThemeByName(name)) self->repaint(LAYER_ALL);
                    if (!self->restoring_ && method && method->s_name)
                        self->panel_touched_.insert(method->s_name);
                    self->syncArguments();
                    if (!self->restoring_ && Derived::usesArgumentLine() && self->hdr.canvas)
                        canvas_dirty(self->hdr.canvas, 1);
                }
                return;
            }
            static_cast<Derived*>(self)->onPropertyChange(kind ? kind : "",
                                                          method && method->s_name ? method->s_name : "",
                                                          argc - 2, argv + 2);
            {
                StateLock lk(self->state_mutex_);
                if (!self->restoring_ && method && method->s_name)
                    self->panel_touched_.insert(method->s_name);
                self->syncArguments();      // the panel's command follows the new field values
            }
            if (!self->restoring_ && Derived::usesArgumentLine() && self->hdr.canvas)
                canvas_dirty(self->hdr.canvas, 1);
            self->repaint(LAYER_ALL);      // also tells the watchers
        }
    }

    // --- PlugData Bridge Callbacks (via pd_bind) ---

    static void dispatchPlugDataRepaint(Object* self, t_symbol*, int, t_atom*) {
        if (self->hdr.gfx.width != self->last_known_w_ || self->hdr.gfx.height != self->last_known_h_) {
            self->last_known_w_ = self->hdr.gfx.width;
            self->last_known_h_ = self->hdr.gfx.height;
            StateLock lk(self->state_mutex_);
            static_cast<Derived*>(self)->onResized(self->width(), self->height());
        }
        self->triggerImmediateOrAsyncRender(LAYER_ALL);
        self->scheduleRefine();
    }

    // Installs (once) the Tcl bindings of the resize handle.
    static void gramsciResizeInitTk() {
        static bool done = false;
        if (done) return;
        done = true;
        pdgui_vmess("eval", "r",
            "{"
            "set ::gramsci_rs_active {};"
            "set ::gramsci_rs_cname {};"
            "proc gramsci_rs_attach {c} {"
              "if {[lsearch [bindtags $c] gramsci_rs] < 0} "
                "{bindtags $c [linsert [bindtags $c] 0 gramsci_rs]};"
              "if {[lsearch [bindtags $c] gramsci_rs_post] < 0} "
                "{bindtags $c [concat [bindtags $c] gramsci_rs_post]}};"
            // returns the tag of the handle whose area (with tolerance) holds the pointer
            "proc gramsci_rs_hit {w X Y} {"
              "set x [$w canvasx [expr {$X - [winfo rootx $w]}]];"
              "set y [$w canvasy [expr {$Y - [winfo rooty $w]}]];"
              "set m 8;"
              "foreach g [$w find withtag gramsci_grip] {"
                "if {[$w itemcget $g -state] ne {normal}} continue;"
                "lassign [$w bbox $g] x1 y1 x2 y2;"
                "if {$x >= $x1-$m && $x <= $x2+$m && $y >= $y1-$m && $y <= $y2+$m} {"
                  "foreach t [$w gettags $g] {"
                    "if {[string match gramsci_grp_* $t]} {return $t}}}};"
              "return {}};"
            "proc gramsci_rs_press {w X Y s} {"
              "if {$s & 12} {return 0};"
              "set top [winfo toplevel $w];"
              "if {![info exists ::editmode($top)] || !$::editmode($top)} {return 0};"
              "set t [gramsci_rs_hit $w $X $Y];"
              "if {$t eq {}} {return 0};"
              "set ::gramsci_rs_active [string map {gramsci_grp_ __gramsci_} $t];"
              "pdsend \"$::gramsci_rs_active resizedown $X $Y $s\"; return 1};"
            "proc gramsci_rs_motion {w X Y} {"
              "if {$::gramsci_rs_active ne {}} return;"
              "set top [winfo toplevel $w];"
              "set ed [expr {[info exists ::editmode($top)] && $::editmode($top)}];"
              "if {$ed && [gramsci_rs_hit $w $X $Y] ne {}} {"
                "if {$::gramsci_rs_cname eq {}} {"
                  "foreach c {bottom_right_corner sizing sb_h_double_arrow} "
                    "{if {![catch {$w configure -cursor $c}]} {set ::gramsci_rs_cname $c; break}}};"
                "catch {$w configure -cursor $::gramsci_rs_cname};"
                "set ::gramsci_rs_in($w) 1"
              "} elseif {[info exists ::gramsci_rs_in($w)]} {"
                "unset ::gramsci_rs_in($w);"
                "if {$ed} {catch {$w configure -cursor $::cursor_editmode_nothing}}}};"
            "bind gramsci_rs <ButtonPress-1> {if {[gramsci_rs_press %W %X %Y %s]} {break}};"
            "bind gramsci_rs <B1-Motion> {if {$::gramsci_rs_active ne {}} "
              "{pdsend \"$::gramsci_rs_active resizemove %X %Y %s\"; break}};"
            "bind gramsci_rs <ButtonRelease-1> {if {$::gramsci_rs_active ne {}} "
              "{pdsend \"$::gramsci_rs_active resizeup %X %Y %s\"; set ::gramsci_rs_active {}; break}};"
            "bind gramsci_rs_post <Motion> {gramsci_rs_motion %W %X %Y};"
            "proc gramsci_rs_edit {n el op} {catch {$el.c itemconfigure gramsci_grip "
              "-state [expr {$::editmode($el) ? {normal} : {hidden}}]}; "
              "catch {unset ::gramsci_rs_in($el.c)}};"
            "trace add variable ::editmode write gramsci_rs_edit"
            "}");
    }

    // Tolerant photo operations: the GUI runs behind Pd, so a queued "configure -file" can arrive
    // after the temp PNG was removed, and a double "image delete" after the image is gone.
    // Both used to raise a Tcl error that froze the GUI; here they are swallowed.
    static void gramsciPhotoInitTk() {
        static bool done = false;
        if (done) return;
        done = true;
        pdgui_vmess("eval", "r",
            "{proc gramsci_photo_set {p f} {catch {$p configure -file $f}};"
            "proc gramsci_photo_del {p} {catch {image delete $p}};"
            // The zoom of Pd 0.57+ belongs to the interface (pd_canvaszoom.tcl): it moves and scales the canvas
            // items, but not images. Objects are told the factor when they appear and when it changes.
            "proc gramsci_zoom_of {c} {"
              "if {[info exists ::pd_canvaszoom::zdepth($c)]} {return $::pd_canvaszoom::zdepth($c)};"
              "return 1.0};"
            "proc gramsci_zoom_ask {c name known} {"
              "set z [gramsci_zoom_of $c];"
              "if {abs($z - $known) > 0.00001 * $z} {pdsend \"$name _gramsci_zoom $z\"}};"
            "proc gramsci_zoom_tell {c} {"
              "if {![winfo exists $c]} return;"
              "set z [gramsci_zoom_of $c];"
              "foreach i [$c find withtag gramsci_picture] {"
                "foreach t [$c gettags $i] {"
                  "if {[string match gramsci_img_* $t]} {"
                    "pdsend \"[string tolower [string map {gramsci_img_ __gramsci_} $t]] _gramsci_zoom $z\"}}}};"
            // many steps arrive while the wheel turns: draw only when it rests
            "proc gramsci_zoom_changed {n c op} {"
              "if {[info exists ::gramsci_zoom_job($c)]} {after cancel $::gramsci_zoom_job($c)};"
              "set ::gramsci_zoom_job($c) [after 50 [list gramsci_zoom_tell $c]]};"
            "if {[namespace exists ::pd_canvaszoom] && ![info exists ::gramsci_zoom_on]} {"
              "set ::gramsci_zoom_on 1;"
              "trace add variable ::pd_canvaszoom::zdepth write gramsci_zoom_changed}}");
    }

    static void gramsciPropsInitTk() {
        static bool done = false;
        if (done) return;
        done = true;
        pdgui_vmess("eval", "r",
            "{proc gramsci_props_dialog {name title spec} {"
            "catch {destroy $name};"
            "toplevel $name -class PdDialog; wm title $name $title;"
            "wm protocol $name WM_DELETE_WINDOW [list pdsend \"$name cancel\"];"
            "frame $name.f -padx 10 -pady 8; pack $name.f -fill both -expand 1;"
            "set r 0;"
            "foreach it [split $spec ^] {"
            " if {$it eq \"\"} continue;"
            " lassign [split $it ~] kind label method init mn mx opts;"
            " set opts [split $opts `]; if {[lindex $opts end] eq \"\"} {set opts [lrange $opts 0 end-1]};"
            " set v ::gramsci_pv($name,$r); set $v $init; set f $name.f;"
            " if {$kind eq \"section\"} {"
            "  label $f.l$r -text $label -font {TkDefaultFont 11 bold} -anchor w;"
            "  grid $f.l$r -row $r -column 0 -columnspan 3 -sticky we -pady {8 2};"
            " } else {"
            "  label $f.l$r -text $label -anchor w; grid $f.l$r -row $r -column 0 -sticky w -padx {0 8};"
            "  if {0} {} "
            "   elseif {$kind eq \"info\"} {entry $f.w$r -textvariable $v -state readonly -width 64}"
            "   elseif {$kind eq \"bool\"} {checkbutton $f.w$r -variable $v -command [list apply {{n k m v} {pdsend \"$n dialog $k $m [set $v]\"}} $name $kind $method $v]}"
            "   elseif {$kind eq \"combo\"} {ttk::combobox $f.w$r -values $opts -state readonly -width 14;"
            "     $f.w$r current $init;"
            "     bind $f.w$r <<ComboboxSelected>> [list apply {{n k m w} {pdsend \"$n dialog $k $m [$w current]\"}} $name $kind $method $f.w$r]}"
            "   elseif {$kind eq \"color\"} {frame $f.w$r; entry $f.w$r.e -textvariable $v -width 10;"
            "     button $f.w$r.b -text \"...\" -command [list apply {{n k m v} {set c [tk_chooseColor -initialcolor [set $v]]; if {$c ne \"\"} {set $v $c; pdsend \"$n dialog $k $m $c\"}}} $name $kind $method $v];"
            "     pack $f.w$r.e $f.w$r.b -side left;"
            "     bind $f.w$r.e <Return> [list apply {{n k m v} {pdsend \"$n dialog $k $m [set $v]\"}} $name $kind $method $v]}"
            "   else {entry $f.w$r -textvariable $v -width 14;"
            "     set cmd [list apply {{n k m v} {pdsend \"$n dialog $k $m [set $v]\"}} $name $kind $method $v];"
            "     bind $f.w$r <Return> $cmd; bind $f.w$r <FocusOut> $cmd};"
            "  grid $f.w$r -row $r -column 1 -sticky we;"
            " };"
            " incr r"
            "};"
            "button $f.close -text Close -command [list pdsend \"$name cancel\"];"
            "grid $f.close -row $r -column 0 -columnspan 2 -pady {10 0}}}");
    }

    // Intercepts clicks on the canvas while an overlay is active (open popup).
    static void gramsciOverlayInitTk() {
        static bool done = false;
        if (done) return;
        done = true;
        pdgui_vmess("eval", "r",
            "{"
            "set ::gramsci_ov_active {};"
            "set ::gramsci_ov_cv {};"
            "set ::gramsci_ov_down 0;"
            "proc gramsci_ov_set {name c} {"
              "set ::gramsci_ov_active $name; set ::gramsci_ov_cv $c;"
              "if {[lsearch [bindtags $c] gramsci_ov] < 0} "
                "{bindtags $c [linsert [bindtags $c] 0 gramsci_ov]}};"
            "proc gramsci_ov_clear {} {set ::gramsci_ov_active {}; set ::gramsci_ov_cv {}};"
            "proc gramsci_ov_live {w} {"
              "if {$::gramsci_ov_active eq {} || $::gramsci_ov_cv ne $w} {return 0};"
              "set top [winfo toplevel $w];"
              "if {[info exists ::editmode($top)] && $::editmode($top)} {return 0};"
              "return 1};"
            "bind gramsci_ov <ButtonPress-1> {if {[gramsci_ov_live %W]} {"
              "set ::gramsci_ov_down 1;"
              "pdsend \"$::gramsci_ov_active ovclick [%W canvasx %x] [%W canvasy %y]\"; break}};"
            "bind gramsci_ov <B1-Motion> {if {$::gramsci_ov_down} {break}};"
            "bind gramsci_ov <ButtonRelease-1> {if {$::gramsci_ov_down} {set ::gramsci_ov_down 0; break}};"
            "bind gramsci_ov <Motion> {if {[gramsci_ov_live %W]} {"
              "pdsend \"$::gramsci_ov_active ovmove [%W canvasx %x] [%W canvasy %y]\"}}"
            "}");
    }

    // Intercepted clicks/moves (canvas coordinates) -> object hooks
    static void dispatchTkOverlay(Object* self, t_symbol* s, int argc, t_atom* argv) {
        if (argc < 2 || !self->hdr.canvas) return;
        const float hz = static_cast<float>(hostZoom(self->hdr.canvas));
        float lx = (atom_getfloat(&argv[0]) - static_cast<float>(text_xpix(&self->hdr.pd, self->hdr.canvas))) / hz;
        float ly = (atom_getfloat(&argv[1]) - static_cast<float>(text_ypix(&self->hdr.pd, self->hdr.canvas))) / hz;
        StateLock lk(self->state_mutex_);
        if (std::string(s->s_name) == "ovclick") { self->beginEdit(); static_cast<Derived*>(self)->mousePressed(lx, ly, 0, 0); }
        else static_cast<Derived*>(self)->mouseMoved(lx, ly, 0);
    }

    // The interface zoomed the window (Pd 0.57 and later): draw the picture again at the new size
    static void dispatchZoom(Object* self, t_symbol*, int argc, t_atom* argv) {
        if (argc < 1 || !self->hdr.has_gui) return;
        const float z = atom_getfloat(&argv[0]);
        if (!(z > 0.0f)) return;
        const float zoom = std::clamp(z, 1.0f / 32.0f, 32.0f);
        if (zoom == self->viewZoom()) return;
        self->view_zoom_.store(zoom);
        if (!self->tk_visible_) return;
        self->configurePhotoSize();
        self->repaint(LAYER_ALL);
        static_cast<Derived*>(self)->onZoomChanged();
    }

    // Resize by the handle in edit mode (without Cmd/Ctrl). Arrives through a Tk binding.
    static void dispatchTkResize(Object* self, t_symbol* s, int argc, t_atom* argv) {
        if (argc < 3 || !self->resizable_ || !self->hdr.canvas) return;
        // screen pixels to units of the object
        const float zoom = static_cast<float>(hostZoom(self->hdr.canvas)) * self->viewZoom();
        float X = atom_getfloat(&argv[0]) / zoom;
        float Y = atom_getfloat(&argv[1]) / zoom;
        int state = static_cast<int>(atom_getfloat(&argv[2]));
        const std::string name = s->s_name;
        if (name == "resizedown") {
            bool ctrl = (state & (0x4 | 0x8)) != 0; // Ctrl/Cmd: widgetClick already handles it
            if (!glist_getcanvas(self->hdr.canvas)->gl_edit || ctrl) return;
            self->tk_resizing_ = true;
            self->resize_start_w_ = self->width();
            self->resize_start_h_ = self->height();
            self->tk_resize_x0_ = X;
            self->tk_resize_y0_ = Y;
        } else if (!self->tk_resizing_) {
            return;
        } else if (name == "resizemove") {
            int newW = std::max(self->min_width_, static_cast<int>(std::round(self->resize_start_w_ + (X - self->tk_resize_x0_))));
            int newH = std::max(self->min_height_, static_cast<int>(std::round(self->resize_start_h_ + (Y - self->tk_resize_y0_))));
            if (newW != self->width() || newH != self->height()) {
                self->setSize(static_cast<float>(newW), static_cast<float>(newH));
                StateLock lk(self->state_mutex_);
                self->beginEdit();
                static_cast<Derived*>(self)->onResized(newW, newH);
            }
        } else if (name == "resizeup") {
            self->tk_resizing_ = false;
            StateLock lk(self->state_mutex_);
            self->beginEdit();
            static_cast<Derived*>(self)->onResized(self->width(), self->height());
        }
    }

    static void dispatchPlugDataMouse(Object* self, t_symbol*, int argc, t_atom* argv) {
        if (argc < 3) return;
        float x = atom_getfloat(&argv[0]);
        float y = atom_getfloat(&argv[1]);
        int type = static_cast<int>(atom_getfloat(&argv[2]));
        int mods = (argc >= 4) ? static_cast<int>(atom_getfloat(&argv[3])) : 0;
#ifdef __APPLE__
        CGEventFlags cgFlags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        if (cgFlags & kCGEventFlagMaskShift) mods |= 1;
        if (cgFlags & (kCGEventFlagMaskControl | kCGEventFlagMaskCommand)) mods |= 2;
        if (cgFlags & kCGEventFlagMaskAlternate) mods |= 4;
#endif
        self->last_mods_ = mods;
        if (type == 0) {
            self->name_click_ = false;                 // a new press always starts a new gesture
            if ((mods & 5) == 5 && !isPlugDataLuaHost() &&
                !static_cast<Derived*>(self)->usesShiftAltClick()) {   // Shift+Alt+click: properties panel
                static_cast<Derived*>(self)->openPropertiesDialog();
                return;
            }
            if (mods == 0 && self->handleNameClick(x - self->cap_l_, y - self->cap_t_)) {   // plain click on the name: print the creation line
                self->name_click_ = true;
                return;
            }
            self->drag_x_ = x;
            self->drag_y_ = y;
            int rzone = self->hitTestResizeZone(x, y);
            if (rzone != 0) {
                self->active_resize_zone_ = rzone;
                return;
            }
            self->active_resize_zone_ = 0;
            StateLock lk(self->state_mutex_);
            self->beginEdit();
            if (self->inBody(x, y)) static_cast<Derived*>(self)->mousePressed(x - self->cap_l_, y - self->cap_t_, 0, mods);
        } else if (type == 1) {
            if (self->name_click_) {                     // the release of a click on the name: nothing else to do
                self->name_click_ = false;
                return;
            }
            if (self->active_resize_zone_ != 0) {
                self->active_resize_zone_ = 0;
                return;
            }
            StateLock lk(self->state_mutex_);
            self->beginEdit();
            static_cast<Derived*>(self)->mouseReleased(x - self->cap_l_, y - self->cap_t_, mods);
        } else if (type == 2) {
            StateLock lk(self->state_mutex_);
            static_cast<Derived*>(self)->mouseMoved(x - self->cap_l_, y - self->cap_t_, mods);
        } else if (type == 3) {
            float dx = x - self->drag_x_;
            float dy = y - self->drag_y_;
            self->drag_x_ = x;
            self->drag_y_ = y;
            if (self->active_resize_zone_ != 0) {
                int newW = (self->active_resize_zone_ & 1) ? std::max(self->min_width_, static_cast<int>(std::round(x)) - self->cap_l_ - self->cap_r_) : self->width();
                int newH = (self->active_resize_zone_ & 2) ? std::max(self->min_height_, static_cast<int>(std::round(y)) - self->cap_t_ - self->cap_b_) : self->height();
                self->setSize(static_cast<float>(newW), static_cast<float>(newH));
                StateLock lk(self->state_mutex_);
                self->beginEdit();
                static_cast<Derived*>(self)->onResized(newW, newH);
                return;
            }
            StateLock lk(self->state_mutex_);
            self->beginEdit();
            static_cast<Derived*>(self)->mouseDragged(x - self->cap_l_, y - self->cap_t_, dx, dy, mods);
        }
    }

    // --- PlugData 0.9.4+: function pointers of t_pdlua_gfx (called from Pd's thread) ---
    static void luaRepaint(void* o, int) { dispatchPlugDataRepaint(static_cast<Object*>(o), nullptr, 0, nullptr); }
    static void luaMouse(void* o, int x, int y, int type) {
        t_atom a[3];
        SETFLOAT(&a[0], static_cast<t_float>(x));
        SETFLOAT(&a[1], static_cast<t_float>(y));
        SETFLOAT(&a[2], static_cast<t_float>(type));
        dispatchPlugDataMouse(static_cast<Object*>(o), nullptr, 3, a);
    }
    static void luaMouseDown(void* o, int x, int y) { luaMouse(o, x, y, 0); }
    static void luaMouseUp(void* o, int x, int y)   { luaMouse(o, x, y, 1); }
    static void luaMouseMove(void* o, int x, int y) { luaMouse(o, x, y, 2); }
    static void luaMouseDrag(void* o, int x, int y) { luaMouse(o, x, y, 3); }
    static void luaMouseIgnore(void*, int, int) {}
    // 0.9.4-test2+: PlugData reports its own selection (it draws the outline itself)
    static void luaSelect(void* o, int state) {
        auto* self = static_cast<Object*>(o);
        self->hdr.gfx.v2.is_selected = state;
        self->selected_ = (state != 0);
    }
    // "Open lua editor" in PlugData's context menu of graphical objects: the object may hook it (gr.text
    // starts editing its text there, which also covers the double click in PlugData's edit mode)
    static void dispatchMenuOpen(Object* o) { static_cast<Derived*>(o)->menuOpen(); }

    // Right-click > Open (and Ctrl/Cmd+R): prints the creation line. Editing a gr.* object's arguments by
    // hand was removed: the properties panel is the editor. gr.text keeps its own Open (editing the text).
    static void dispatchMenuOpenArgs(Object* o) {
        if (Derived::editsArguments() && Derived::menuOpenUsesArguments()) o->postCreationLine();
        else static_cast<Derived*>(o)->menuOpen();
    }

    // saveargs: the explicit message that makes the current state permanent in the creation arguments.
    // Ordinary messages do not touch the stored line; this one does.
    static void dispatchSaveArgs(Object* o, t_symbol*, int, t_atom*) {
        if (!Derived::editsArguments()) return;
        std::string line;
        {
            StateLock lk(o->state_mutex_);
            o->syncArguments(true);
            o->beginEdit();
            line = o->creationLine();
        }
        if (o->hdr.canvas) canvas_dirty(o->hdr.canvas, 1);
        post("%s", line.c_str());
    }

    // arguments: with no arguments, prints the creation line; with arguments, reinstantiates the object
    // with them (a native message box is enough, in every host).
    static void dispatchArguments(Object* o, t_symbol*, int argc, t_atom* argv) {
        if (!Derived::editsArguments()) return;
        if (argc == 0) { o->postCreationLine(); return; }
        t_binbuf* b = binbuf_new();
        binbuf_addv(b, "s", gensym(class_getname(pd_class(&o->hdr.pd.te_g.g_pd))));
        binbuf_add(b, argc, argv);
        char* text = nullptr;
        int n = 0;
        binbuf_gettext(b, &text, &n);
        o->recreate_as_.assign(text ? text : "", static_cast<size_t>(std::max(0, n)));
        if (text) freebytes(text, static_cast<size_t>(n));
        binbuf_free(b);
        // Not now: the message may be on its way through a connection of this object, and recreating the
        // object frees that connection while Pd still walks along it.
        if (!o->recreate_clock_) o->recreate_clock_ = clock_new(o, reinterpret_cast<t_method>(&Object::onRecreateTick));
        clock_delay(o->recreate_clock_, 0);
    }

    static void onRecreateTick(Object* o) {
        t_canvas* cnv = o->hdr.canvas;
        const std::string full = o->recreate_as_;       // `o` is freed below
        if (!cnv || full.empty()) return;
        recreate(cnv, reinterpret_cast<t_text*>(o), full);
    }

    // --- Standard Pd Message Dispatchers ---

    // --- Proxy inlets (extra inlets) ---
    struct ProxyInlet {
        t_pd pd;
        Object* owner;
        int idx;
    };

    static void proxyDeliver(ProxyInlet* p, t_symbol* s, int argc, t_atom* argv) {
        StateLock lk(p->owner->state_mutex_);
        if (p->idx == kSettingsInlet) {
            p->owner->settingsBroadcast(s, argc, argv);
            return;
        }
        if (p->idx == kThemeInlet) {
            p->owner->themeBroadcast(s, argc, argv);
            return;
        }
        if (p->idx == kArgsInlet) {
            Object::dispatchShortcut(p->owner, s, argc, argv);
            return;
        }
        if (p->idx >= 100) p->owner->beginEdit();     // bound symbols: the keyboard
        static_cast<Derived*>(p->owner)->onInlet(p->idx, s, argc, argv);
    }
    static void proxyBang(ProxyInlet* p) { proxyDeliver(p, &s_bang, 0, nullptr); }
    static void proxyFloat(ProxyInlet* p, t_floatarg f) {
        t_atom a; SETFLOAT(&a, f);
        proxyDeliver(p, &s_float, 1, &a);
    }
    static void proxySymbol(ProxyInlet* p, t_symbol* sym) {
        t_atom a; SETSYMBOL(&a, sym);
        proxyDeliver(p, &s_symbol, 1, &a);
    }
    static void proxyList(ProxyInlet* p, t_symbol*, int argc, t_atom* argv) {
        proxyDeliver(p, &s_list, argc, argv);
    }
    static void proxyAnything(ProxyInlet* p, t_symbol* s, int argc, t_atom* argv) {
        proxyDeliver(p, s, argc, argv);
    }

    // Pd Vanilla: filedrop <canvas x> <canvas y> <index> <count> <path in hexadecimal...>
    static void dispatchFileDrop(Object* self, t_symbol*, int argc, t_atom* argv) {
        if (!self->accepts_drops_ || argc < 5) return;
        const int index = static_cast<int>(atom_getfloat(&argv[2]));
        const int count = static_cast<int>(atom_getfloat(&argv[3]));
        if (index == 0) self->drop_paths_.clear();
        std::string path = filedrop::decodeHex(argc - 4, argv + 4);
        if (!path.empty()) self->drop_paths_.push_back(std::move(path));
        if (index + 1 < count) return;
        std::vector<std::string> paths;
        paths.swap(self->drop_paths_);
        self->deliverFileDrop(paths);
    }

    void deliverFileDrop(const std::vector<std::string>& paths) {
        std::vector<std::string> accepted;
        for (const auto& p : paths)
            if (filedrop::hasExtension(p, drop_exts_)) accepted.push_back(p);
        if (accepted.empty()) {
            if (!paths.empty())
                pd_error(this, "%s: unsupported file: %s", class_getname(pd_class_), paths.front().c_str());
            return;
        }
        StateLock lk(state_mutex_);
        beginEdit();
        static_cast<Derived*>(this)->onFileDrop(accepted);
    }

    // PlugData: see filedrop::PlugDataDropWatcher
    static void onDropTick(Object* self) {
        clock_delay(self->drop_clock_, filedrop::PlugDataDropWatcher::kPeriodMs);
        std::vector<std::string> paths;
        if (self->drop_watcher_.poll(self->hdr.canvas, &self->hdr.pd, self->hdr.gfx.width, self->hdr.gfx.height,
                                     self->drop_exts_, paths))
            self->deliverFileDrop(paths);
    }

    static void dispatchBang(Object* self) {
        StateLock lk(self->state_mutex_);
        static_cast<Derived*>(self)->onBang(0);
    }

    static void dispatchFloat(Object* self, t_floatarg f) {
        StateLock lk(self->state_mutex_);
        static_cast<Derived*>(self)->onFloat(0, f);
    }

    static void dispatchSymbol(Object* self, t_symbol* s) {
        StateLock lk(self->state_mutex_);
        static_cast<Derived*>(self)->onSymbol(0, s);
    }

    static void dispatchList(Object* self, t_symbol*, int argc, t_atom* argv) {
        StateLock lk(self->state_mutex_);
        static_cast<Derived*>(self)->onList(0, argc, argv);
    }

    // [; gramsci-theme name(, [; gramsci-theme theme name(, [; gramsci-theme none(,
    // [; gramsci-theme define name key value ...(
    void themeBroadcast(t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        std::string name = s->s_name;
        if (name == "define") {
            if (argc < 1) return;
            const std::string defined = atomsToText(1, argv);
            theme::define(defined, atomsToText(argc - 1, argv + 1));
            if (defined == theme_name_ && setThemeByName(defined)) repaint(LAYER_ALL);
            return;
        }
        if (name == "scheme") {
            if (argc >= 1) schemeBroadcast(atomsToText(1, argv));
            return;
        }
        if (name == "theme" || name == "symbol" || name == "list") {
            if (argc < 1) return;
            name = atomsToText(argc, argv);
        }
        if (name == "none") {
            theme::setGlobal("");
            theme::setScheme("");
            return;
        }
        if (theme_pinned_) {   // @theme in the box: only a message to this object (or its properties) changes it
            if (theme::find(name, pinned_probe_, hdr.canvas)) {
                theme::setGlobal(name);
                theme::setScheme("");
            }
            return;
        }
        if (setThemeByName(name)) {
            theme::setGlobal(name);
            theme::setScheme("");
            repaint(LAYER_ALL);
        }
    }

    void readSettings() {
        fps_override_ = theme::globalFps();
        const std::string boost = theme::textBoostSetting();
        uiTextBoost() = boost.empty() ? kUiTextBoost : std::clamp(static_cast<float>(std::atof(boost.c_str())), -2.0f, 6.0f);
    }

    // [; gramsci theme|scheme|fps|textsize|define|balloon ...(
    void settingsBroadcast(t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string key = s->s_name;
        const bool none = argc < 1 || (argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(argv)->s_name) != "toggle");
        if (key == "theme" || key == "define") {
            themeBroadcast(s, argc, argv);
        } else if (key == "scheme") {
            if (argc >= 1) schemeBroadcast(atomsToText(1, argv));
        } else if (key == "fps") {
            theme::setGlobalFps(none ? 0.0f : std::clamp(atom_getfloat(argv), 0.0f, 120.0f));
            readSettings();
            repaint(LAYER_ALL);
        } else if (key == "captionsize" || key == "captionpos") {
            const std::string v = argc >= 1 ? atomsToText(argc, argv) : "none";
            if (key == "captionsize") theme::setCaptionSizeSetting(v == "none" ? "" : v);
            else theme::setCaptionPosSetting(v == "none" ? "" : v);
            layoutCaption();
        } else if (key == "textsize") {
            theme::setTextBoostSetting(none ? "" : std::to_string(atom_getfloat(argv)));
            readSettings();
            repaint(LAYER_ALL);
        } else if (key == "balloon") {
            if (argc >= 2 && theme::setBalloonSetting(atomsToText(1, argv), atomsToText(argc - 1, argv + 1))) {
                static_cast<Derived*>(this)->onBalloonColors();
                repaint(LAYER_ALL);
            } else if (reportOnce()) {
                pd_error(this, "gramsci: balloon takes note, tip, warning, error or fixed and #RRGGBB or reset");
            }
        } else if (reportOnce()) {
            pd_error(this, "gramsci: unknown setting '%s' (theme, scheme, fps, textsize, balloon)", key.c_str());
        }
    }

    // every object receives a global message: only the first of this logical time reports a mistake in it
    static bool reportOnce() {
        const std::string now = std::to_string(clock_getlogicaltime());
        if (theme::env("GRAMSCI_REPORTED") == now) return false;
        theme::setEnv("GRAMSCI_REPORTED", now);
        return true;
    }

    // [; gramsci-theme scheme light|dark|toggle|none(; a theme name is taken as that theme
    void schemeBroadcast(std::string s) {
        theme::Theme named;
        if (s != "light" && s != "dark" && s != "toggle" && s != "none" && s != "auto") {
            if (theme::find(s, named, hdr.canvas)) {
                t_atom a;
                SETSYMBOL(&a, gensym(s.c_str()));
                themeBroadcast(gensym("theme"), 1, &a);
            } else if (reportOnce()) {
                pd_error(this, "gramsci: scheme takes light, dark, toggle or none (and '%s' is not a theme)", s.c_str());
            }
            return;
        }
        if (s == "toggle") {
            const std::string now = std::to_string(clock_getlogicaltime());
            if (theme::toggleStamp() != now) {      // the first object to receive it turns the global scheme over
                const std::string current = theme::scheme();
                const bool dark = current.empty() ? dark_look_ : current == "dark";
                theme::setScheme(dark ? "light" : "dark");
                theme::setToggleStamp(now);
            }
            s = theme::scheme();
        } else if (s == "light" || s == "dark") {
            theme::setScheme(s);
        } else if (s == "none" || s == "auto") {
            theme::setScheme("");
            s = "none";
        }
        if (setScheme(s)) repaint(LAYER_ALL);
    }

    // Combo entries: the ready-made themes, plus the current one if it is the user's
    std::vector<std::string> themeChoices() const {
        std::vector<std::string> out;
        for (const auto& t : theme::builtins()) out.push_back(t.name);
        if (!theme_name_.empty() && !theme::builtin(theme_name_)) out.push_back(theme_name_);
        if (theme_name_.empty()) out.push_back("default");   // the object's own colors
        return out;
    }

    // the loadbang of the patch (LB_LOAD = 0): sends the value when the option is on
    static void dispatchLoadbang(Object* self, t_floatarg action) {
        if (static_cast<int>(action) != 0 || !self->loadbang_) return;
        StateLock lk(self->state_mutex_);
        static_cast<Derived*>(self)->onLoadbang();
    }

    static void dispatchAnything(Object* self, t_symbol* s, int argc, t_atom* argv) {
        StateLock lk(self->state_mutex_);
        if (std::strcmp(s->s_name, "keep") == 0) {
            self->setKeep(argc == 0 || atom_getfloat(argv) != 0.0f);
            return;
        }
        if (takesPresets() && std::strcmp(s->s_name, "presetname") == 0) {
            self->setPresetName(atomsToText(argc, argv));
            return;
        }
        const bool looks = !Derived::ownsThemeMessages();
        if (looks && self->theme_selector_ && argc >= 1 && std::strcmp(s->s_name, self->theme_selector_) == 0) {
            if (self->setThemeByName(atomsToText(argc, argv))) self->repaint(LAYER_ALL);
            return;
        }
        if (looks && self->theme_selector_ && argc >= 1 && std::strcmp(s->s_name, "scheme") == 0) {
            if (self->setScheme(atomsToText(1, argv))) self->repaint(LAYER_ALL);
            return;
        }
        if (isColorSelector(s->s_name) && isColorValue(argc, argv)) self->manual_colors_ = true;
        static_cast<Derived*>(self)->onAnything(0, s, argc, argv);
    }

    static t_int* performTrampoline(t_int* w) {
        auto* self = reinterpret_cast<Object*>(w[1]);
        int n = static_cast<int>(w[2]);
        static_cast<Derived*>(self)->performDsp(n, self->dsp_ins_.data(), self->dsp_outs_.data());
        return w + 3;
    }

    void dspSetup(t_signal** sp) {
        int totalSigs = hdr.siginlets + hdr.sigoutlets;
        if (totalSigs <= 0) return;
        dsp_ins_.resize(static_cast<size_t>(hdr.siginlets));
        dsp_outs_.resize(static_cast<size_t>(hdr.sigoutlets));
        for (int i = 0; i < hdr.siginlets; ++i) {
            dsp_ins_[static_cast<size_t>(i)] = sp[i]->s_vec;
        }
        for (int i = 0; i < hdr.sigoutlets; ++i) {
            dsp_outs_[static_cast<size_t>(i)] = sp[hdr.siginlets + i]->s_vec;
        }
        static_cast<Derived*>(this)->dspInit(sys_getsr(), sp[0]->s_n);
        dsp_add(&Object::performTrampoline, 2, this, static_cast<t_int>(sp[0]->s_n));
    }

    static void dispatchDsp(Object* self, t_signal** sp) {
        static_cast<Derived*>(self)->dspSetup(sp);
    }

    static constexpr bool isGraphicalByDefault() { return true; }

    static void* pdNew(t_symbol* s, int argc, t_atom* argv) {
        ArgParser p(argc, argv);
        const bool wantsGui = p.getBool("gui ui", Derived::isGraphicalByDefault());
        t_class* cls = (wantsGui || !pd_text_class_) ? pd_class_ : pd_text_class_;
        void* mem = pd_new(cls);
        if (!mem) return nullptr;
        t_object saved_pd = *reinterpret_cast<t_object*>(mem);
        Derived* obj = new (mem) Derived();
        obj->hdr.pd = saved_pd;
        if (!obj->initInternal(s, argc, argv)) {
            obj->~Derived();
            return nullptr;
        }
        return obj;
    }

    static void pdFree(Object* self) {
        if (self) {
            // the render worker calls the derived draw(): stop it while the object is still whole
            static_cast<Derived*>(self)->stopRenderWorker();
            static_cast<Derived*>(self)->~Derived();
        }
    }

    // For methods the core does not forward (e.g. loadbang): add them after registerClass()
    static t_class* pdClass() { return pd_class_; }

    static void registerClass(const char* className, bool enableDsp = false, int classFlags = CLASS_DEFAULT) {
        theme::settingsApi();      // before any thread of ours
        const auto freeFn = reinterpret_cast<t_method>(&Object::pdFree);
        const auto luaFree = reinterpret_cast<t_method>(plugDataLuaFreeMethod());
        if (isPlugDataLuaHost() && !luaFree)
            pd_error(nullptr, "%s: this plugdata version is not supported (no graphical interface)", className);

        auto addBasicMethods = [&](t_class* cls) {
            if (enableDsp) {
                CLASS_MAINSIGNALIN(cls, Object, signal_in_dummy_);
                class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchDsp),
                                gensym("dsp"), A_CANT, 0);
            }
            if (Derived::hasLoadbang())
                class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchLoadbang),
                                gensym("loadbang"), A_DEFFLOAT, 0);
            class_addbang(cls, reinterpret_cast<t_method>(&Object::dispatchBang));
            class_addfloat(cls, reinterpret_cast<t_method>(&Object::dispatchFloat));
            class_addsymbol(cls, reinterpret_cast<t_method>(&Object::dispatchSymbol));
            class_addlist(cls, reinterpret_cast<t_method>(&Object::dispatchList));
            class_addanything(cls, reinterpret_cast<t_method>(&Object::dispatchAnything));
            class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchDialog),
                            gensym("dialog"), A_GIMME, 0);
            class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchProperties),
                            gensym("properties"), A_GIMME, 0);
            class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchDescribe),
                            gensym("gr-describe"), A_SYMBOL, 0);
            class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchWatch),
                            gensym("gr-watch"), A_SYMBOL, 0);
            class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchSet),
                            gensym("gr-set"), A_GIMME, 0);
            if (takesPresets())
                class_addmethod(cls, reinterpret_cast<t_method>(&Object::dispatchPreset),
                                gensym("gr-preset"), A_GIMME, 0);
            class_sethelpsymbol(cls, gensym(className));
            class_setpropertiesfn(cls, reinterpret_cast<t_propertiesfn>(&Object::widgetProperties));
        };

        if (!Derived::isGraphicalByDefault()) {
            pd_text_class_ = class_new(gensym(className),
                                       reinterpret_cast<t_newmethod>(&Object::pdNew),
                                       freeFn,
                                       sizeof(Derived),
                                       classFlags,
                                       A_GIMME, 0);
            addBasicMethods(pd_text_class_);
        }

        pd_class_ = class_new(gensym(className),
                              reinterpret_cast<t_newmethod>(&Object::pdNew),
                              luaFree ? luaFree : freeFn,
                              sizeof(Derived),
                              classFlags,
                              A_GIMME, 0);
        addBasicMethods(pd_class_);

        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchPlugDataRepaint),
                        gensym("_gramsci_repaint"), A_GIMME, 0);
        for (const char* m : {"ovclick", "ovmove"})
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchTkOverlay),
                            gensym(m), A_GIMME, 0);
        for (const char* m : {"resizedown", "resizemove", "resizeup"})
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchTkResize),
                            gensym(m), A_GIMME, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchZoom),
                        gensym("_gramsci_zoom"), A_GIMME, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchFileDrop),
                        gensym("filedrop"), A_GIMME, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchPlugDataMouse),
                        gensym("_gramsci_mouse"), A_GIMME, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchDialog),
                        gensym("dialog"), A_GIMME, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchProperties),
                        gensym("properties"), A_GIMME, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchDescribe),
                        gensym("gr-describe"), A_SYMBOL, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchWatch),
                        gensym("gr-watch"), A_SYMBOL, 0);
        class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchSet),
                        gensym("gr-set"), A_GIMME, 0);
        for (const char* m : {"caption", "captionpos"})
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchCaption),
                            gensym(m), A_GIMME, 0);

        widget_behavior_.w_getrectfn  = &Object::widgetGetRect;
        widget_behavior_.w_displacefn = &Object::widgetDisplace;
        widget_behavior_.w_selectfn   = &Object::widgetSelect;
        widget_behavior_.w_activatefn = &Object::widgetActivate;
        widget_behavior_.w_deletefn   = &Object::widgetDelete;
        widget_behavior_.w_visfn      = &Object::widgetVis;
        widget_behavior_.w_clickfn    = &Object::widgetClick;
        class_setwidget(pd_class_, &widget_behavior_);
        if (Derived::editsArguments()) {
            // right-click > Open and Ctrl/Cmd+R print the creation line; `arguments` reinstantiates it
            // and `saveargs` is the only message that stores the current state as new arguments.
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchMenuOpenArgs),
                            gensym("menu-open"), A_NULL);
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchArguments),
                            gensym("arguments"), A_GIMME, 0);
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchSaveArgs),
                            gensym("saveargs"), A_NULL);
        }
        if (luaFree) {   // twin class used only while the object is being freed (see widgetDelete)
            dying_class_ = class_new(gensym(className), nullptr, freeFn, sizeof(Derived), classFlags, A_NULL);
            class_setwidget(dying_class_, &widget_behavior_);
            // PlugData (0.9.4+) routes its own "Open object" here; the argument-mode classes already
            // registered it above, so only the others need it here (their menuOpen() override)
            if (!Derived::editsArguments())
                class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchMenuOpenArgs),
                                gensym("menu-open"), A_NULL);
        }
        class_setsavefn(pd_class_, &Object::widgetSave);
        for (const char* m : {"gr-keep", "gr-loadbang", "gr-theme", "gr-size", "gr-prop", "gr-data", "gr-id"})
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchState),
                            gensym(m), A_GIMME, 0);
        if (takesPresets())     // [gr.preset] takes any class that has this method as a participant
            class_addmethod(pd_class_, reinterpret_cast<t_method>(&Object::dispatchPreset),
                            gensym("gr-preset"), A_GIMME, 0);
        class_sethelpsymbol(pd_class_, gensym(className));
        class_setpropertiesfn(pd_class_, reinterpret_cast<t_propertiesfn>(&Object::widgetProperties));

        prioritizeInObjectMaker(gensym(className));

        if (Derived::isGraphicalByDefault()) {
            if (auto regFn = getPlugDataRegisterClass()) {
                regFn(className);
            }
        }
    }

    static void registerAlias(const char* aliasName) {
        if (!pd_class_ || !aliasName) return;
        class_addcreator(reinterpret_cast<t_newmethod>(&Object::pdNew), gensym(aliasName), A_GIMME, 0);
        prioritizeInObjectMaker(gensym(aliasName));
        if (Derived::isGraphicalByDefault()) {
            if (auto regFn = getPlugDataRegisterClass()) {
                regFn(aliasName);
            }
        }
    }

    // If another library already registered a constructor with the same name in
    // pd_objectmaker (e.g. ELSE's [slider] inside PlugData), Pd would keep using the
    // older entry since methods are searched from the start of the list. Copy our
    // (last) entry over the older one so this class wins.
    static void prioritizeInObjectMaker(t_symbol* name) {
#ifndef PDINSTANCE
#if !defined(_WIN32)
        // Multi-instance builds of Pd keep c_methods per instance (different layout): skip.
        if (dlsym(RTLD_DEFAULT, "pd_getinstance")) return;
#endif
        t_class* maker = pd_objectmaker;
        if (!maker || !maker->c_methods || maker->c_nmethod < 2) return;
        int last = maker->c_nmethod - 1;
        if (maker->c_methods[last].me_name != name) return;
        for (int i = 0; i < last; ++i) {
            if (maker->c_methods[i].me_name == name) {
                maker->c_methods[i] = maker->c_methods[last];
                break;
            }
        }
#else
        (void)name;
#endif
    }

private:
    inline static t_class* pd_class_ = nullptr;
    inline static t_class* pd_text_class_ = nullptr;
    inline static t_class* proxy_class_ = nullptr;
    inline static t_class* dying_class_ = nullptr;   // PlugData 0.9.4+ only
    std::set<std::string> combo_methods_;            // menus declared to the 0.9.4+ Inspector
    std::vector<ProxyInlet*> proxies_;
    std::vector<std::pair<ProxyInlet*, t_symbol*>> extras_;
    inline static t_widgetbehavior widget_behavior_{};

    char object_tag_[64]{};
    char image_tag_[64]{};
    char photo_name_[64]{};
    char border_tag_[64]{};
    char grip_tag_[64]{};
    char bind_name_[64]{};
    char ov_tag_[64]{};
    char ov_photo_[64]{};
    std::string ov_png_[2];
    std::string ov_tmp_[2];
    std::atomic<bool> ov_active_{false};
    std::atomic<int> ov_x_{0}, ov_y_{0}, ov_w_{1}, ov_h_{1};
    bool ov_created_ = false;
    t_symbol* bind_sym_ = nullptr;

    bool resizable_ = false;
    bool resize_zones_ = true;
    bool tk_resizing_ = false;
    float tk_resize_x0_ = 0.0f, tk_resize_y0_ = 0.0f;
    int min_width_ = 16;
    int min_height_ = 16;
    int active_resize_zone_ = 0;
    int resize_start_w_ = 80;
    int resize_start_h_ = 80;
    float resize_accum_dx_ = 0.0f;
    float resize_accum_dy_ = 0.0f;
    int last_known_w_ = 0;
    int last_known_h_ = 0;

    std::string png_paths_[2];
    std::string tmp_paths_[2];
    std::atomic<int> ready_png_slot_{0};
    std::atomic<bool> frame_ready_{false};

    std::thread worker_thread_;
    std::mutex worker_cv_mutex_;
    std::condition_variable worker_cv_;
    std::atomic<bool> worker_running_{false};
    std::atomic<bool> worker_wakeup_{false};
    std::atomic<uint32_t> worker_job_mask_{0};
    uint64_t render_submitted_ = 0;
    uint64_t render_flushed_ = 0;
    std::atomic<uint64_t> worker_target_gen_{0};
    std::atomic<uint64_t> render_completed_{0};

    StateMutex state_mutex_;
    bool loadbang_ = false, loadbang_args_ = false;   // send the value on loading; asked by @loadbang
    bool keep_ = false, keep_args_ = false;      // save with the patch; asked by @keep
    bool restoring_ = false, edit_pending_ = false;
    std::string preset_name_, preset_name_args_;   // key chosen by the user (@presetname)
    std::string preset_id_;                        // automatic key, given by [gr.preset]
    std::string edit_before_;
    t_clock* edit_clock_ = nullptr;
    t_clock* watch_clock_ = nullptr;
    bool watch_pending_ = false;
    std::vector<std::pair<t_symbol*, std::string>> watchers_;      // [gr.prop]: receiver and what it was last sent
    t_clock* unbind_clock_ = nullptr;
    bool accepts_drops_ = false;
    std::vector<std::string> drop_exts_, drop_paths_;
    t_clock* drop_clock_ = nullptr;     // PlugData only
    filedrop::PlugDataDropWatcher drop_watcher_;
    static constexpr int kThemeInlet = 990, kSettingsInlet = 991, kArgsInlet = 992;
    float fps_override_ = 0.0f;   // global redraw rate, 0: none
    int hit_handle_ = 0;
    std::string caption_;
    int caption_pos_ = 0;                                  // 0: as set in [gr.config]
    int cap_l_ = 0, cap_t_ = 0, cap_r_ = 0, cap_b_ = 0;
    int cap_min_w_ = 0;                                    // width a caption above or below needs    // room taken by the caption around the object
    const char* theme_selector_ = nullptr;   // null until useTheme()
    bool exact_text_sizes_ = false;
    std::string theme_name_;
    bool theme_pinned_ = false;   // @theme was given in the box
    theme::Theme pinned_probe_;
    std::string theme_base_;      // the theme asked for; theme_name_ may be its light or dark version
    bool dark_look_ = false;
    bool manual_colors_ = false;  // a color was set by hand: a later theme change leaves the colors alone
    struct NativeChange { std::string kind, method, value; };
    std::mutex native_props_mutex_;
    std::vector<NativeChange> native_props_;      // changes made in the native panel, for Pd's thread
    t_clock* native_props_clock_ = nullptr;
    std::string recreate_as_;                     // the `arguments` message: the new text of the box
    t_clock* recreate_clock_ = nullptr;
    std::mutex frame_file_mutex_;   // PNG/PPM slot files: render worker and external frame writers
    std::atomic<uint32_t> dirty_layers_{LAYER_ALL};
    t_clock* render_clock_ = nullptr;
    t_clock* refine_clock_ = nullptr;   // PlugData only
    int refine_step_ = 0;
    bool clock_running_ = false;
    float gui_fps_ = 30.0f;

    std::atomic<int> host_zoom_{1};         // see hostZoom()
    std::atomic<float> view_zoom_{1.0f};
    bool tk_visible_ = false;
    bool selected_ = false;
    bool mouse_down_ = false;
    float drag_x_ = 0.0f;
    float drag_y_ = 0.0f;
    int last_mods_ = 0;

    // rectangle of the object name as last drawn, for the click that prints the creation line
    mutable bool name_valid_ = false;
    mutable float name_x1_ = 0.0f, name_y1_ = 0.0f, name_x2_ = 0.0f, name_y2_ = 0.0f;
    bool name_click_ = false;         // PlugData: swallow the release after a click on the name

    // the creation arguments as last stored by the properties panel or by `saveargs` (without the class name)
    std::string orig_args_;
    std::string arg_line_;
    std::vector<StateField> init_fields_;
    std::set<std::string> panel_touched_;

    t_float signal_in_dummy_ = 0.0f;
    std::vector<t_atom> creation_atoms_;
    std::vector<const t_sample*> dsp_ins_;
    std::vector<t_sample*> dsp_outs_;
};

} // namespace gramsci

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif // GRAMSCI_HPP
