/**
 * @file gr_theme.h
 * @brief Visual themes: one set of colors by role, shared by all objects
 *
 * Included by gramsci.hpp (after Color); do not include on its own.
 *
 * An object that opts in (Object::useTheme) accepts `@theme name`, the message `theme name`, the "Theme"
 * field of the properties panel and the global symbol `gramsci-theme`:
 *     [; gramsci-theme nord(                       changes all and applies to those created later
 *     [; gramsci-theme none(                       the next ones go back to their own looks
 *     [; gramsci-theme scheme dark(                light, dark or toggle, all objects; none: stop applying it
 *     [; gramsci-theme define mine parent nord accent #FF8800(      creates or changes a theme
 * An object that opts in also accepts `@scheme light|dark` and the message `scheme light|dark|toggle|none`, which
 * switch between the light and dark versions of its theme (see variant()).
 * A color set by hand on an object (creation attribute, message or properties field) makes the object keep its
 * colors: a later theme change still updates the theme name, but does not copy the theme over those colors.
 * The receiver `gramsci` takes the settings shared by all objects: `theme <name>`, `scheme light|dark|toggle|none`,
 * `fps <n>|none` (redraw rate) and `textsize <points>` (added to small interface text; 1 is the default).
 * `balloon <kind> <#RRGGBB|reset>` changes the color of a kind of [gr.text] balloon (the same in every theme).
 * [gr.config] (alias [gr.amsci]) edits them and can write them to the settings file, read once per process (settingsPath()).
 * An object with @theme in its box keeps that theme when the global theme changes (`theme <name>` to the receiver):
 * only a message to the object or its properties field changes it. `scheme` still applies to every object.
 * Without any of these, objects use the theme kDefaultTheme (except those that draw straight on the canvas, such
 * as [gr.text] and [gr.svg]); `@dark` or `@light` in the box asks for the object's own palette instead.
 * User themes may also come from a file `name.grtheme` (next to the patch, in themes/ or in Pd's search
 * path). Each external is a separate binary: what they share (global theme and definitions) lives in
 * environment variables of the process, used only by the Pd thread.
 */
#ifndef GR_THEME_H
#define GR_THEME_H

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace gramsci {
namespace theme {

constexpr const char* kBroadcast = "gramsci-theme";
constexpr const char* kDefaultTheme = "default";   // what objects without a theme use

struct Theme {
    std::string name;
    bool background = true;   // the theme paints the background of objects whose background is optional
    Color surface;            // object background
    Color surface2;           // secondary panel / nested background
    Color surface3;           // card / alternate surface / divider
    Color well;               // recessed area: track, unlit cell or key, plane of a graph
    Color raised;             // piece on the background: body of a button, knob, card, thumb
    Color border;             // outlines
    Color grid;               // guide lines, dividers
    Color text;               // main text
    Color textDim;            // secondary labels, scales
    Color accent;             // the color of the theme: what is chosen, active, linked
    Color onAccent;           // text and icons over the accent
    Color button;             // fill of an active button / switch / tab
    Color slider;             // handle of sliders, arc of knobs, active part of a track
    Color led;                // lit readouts: values and selections drawn as LED letters (text and thin marks, no fill)
    Color ledOn;              // lit power/status LED (derived from play: green)
    Color ledOff;             // unlit power/status LED (derived from ledOn: faded green)
    Color graph;              // curves, bars, nodes and plot items
    Color wave;               // waveform
    Color playhead;           // playback ruler / cursor
    Color rechead;            // record head / ruler
    Color play;               // play button, active transport
    Color pause;              // pause, warning
    Color rec;                // recording, clip
    Color vu;                 // normal meter zone before warning/clip
    bool hasGap = false;      // the theme gives matrices their own color between the cells (key "gap")
    Color gap;

    bool dark() const { return 0.299f * surface.r + 0.587f * surface.g + 0.114f * surface.b < 128.0f; }
};

inline Color contrastInk(const Color& bg) {
    const float luma = 0.299f * bg.r + 0.587f * bg.g + 0.114f * bg.b;
    return luma > 150.0f ? Color(20, 20, 24) : Color(250, 250, 252);
}

// Fills the derived roles from the main ones
inline void derive(Theme& t) {
    const float surfLuma = 0.299f * t.surface.r + 0.587f * t.surface.g + 0.114f * t.surface.b;
    t.surface2 = Color::lerp(t.surface, t.well, 0.45f);
    if (t.dark()) {
        t.surface3 = surfLuma > 24.0f ? Color::lerp(t.surface, Color(0, 0, 0), 0.28f)
                                      : Color::lerp(t.well, t.border, 0.35f);
    } else {
        t.surface3 = surfLuma < 245.0f ? Color::lerp(t.surface, Color(255, 255, 255), 0.70f)
                                       : Color::lerp(t.well, t.border, 0.35f);
    }
    t.raised = Color::lerp(t.well, t.text, 0.10f);
    t.textDim = Color::lerp(t.text, t.surface, 0.38f);
    t.grid = Color::lerp(t.surface, t.border, 0.65f);
    t.onAccent = contrastInk(t.accent);
    // Three uses of the accent, kept apart so that a lit value, a pressed button and a handle do not look alike:
    //  - button: the accent itself, a fill with onAccent ink;
    //  - led: lit text, in an indicator hue away from the accent (amber, else yellow, green or cyan), bright on dark
    //    themes and deep on light ones; in a gray theme, the strongest ink;
    //  - slider: the accent softened (less saturation) and turned a little away from the led, light on dark themes.
    auto hueGap = [](float a, float b) {
        const float d = std::fabs(a - b);
        return std::min(d, 1.0f - d);
    };
    t.button = t.accent;
    if (t.accent.s < 0.12f) {
        t.led = t.dark() ? Color::lerp(t.text, Color(255, 255, 255), 0.6f) : Color::lerp(t.text, Color(0, 0, 0), 0.4f);
        t.slider = t.accent;
    } else {
        float lh = 0.115f;
        for (const float h : {0.115f, 0.155f, 0.36f, 0.52f})
            if (hueGap(h, t.accent.h) >= 0.1f) { lh = h; break; }
        t.led = Color::fromHSB(lh, t.dark() ? 0.78f : 0.92f, t.dark() ? 0.98f : 0.60f);
        const float h1 = std::fmod(t.accent.h + 0.04f, 1.0f), h2 = std::fmod(t.accent.h + 0.96f, 1.0f);
        const float sh = hueGap(h1, lh) >= hueGap(h2, lh) ? h1 : h2;
        t.slider = Color::fromHSB(sh, t.accent.s * (t.dark() ? 0.55f : 0.75f),
                                  t.dark() ? std::max(t.accent.v, 0.92f) : std::min(t.accent.v, 0.62f));
    }
    if (t.accent.s < 0.12f) {
        t.graph = Color::lerp(t.accent, t.text, 0.35f);
        t.wave = Color::lerp(t.accent, t.textDim, 0.35f);
        t.playhead = t.text;
    } else {
        const float gh = (t.accent.h > 0.48f && t.accent.h < 0.70f) ? 0.73f : 0.55f;
        const float gs = std::min(std::max(t.accent.s, 0.45f), t.dark() ? 0.62f : 0.72f);
        const float gb = t.dark() ? 0.90f : 0.72f;
        t.graph = Color::fromHSB(gh, gs, gb);
        const float wh = (t.accent.h > 0.45f && t.accent.h < 0.72f) ? 0.50f : 0.61f;
        const float ws = std::min(t.accent.s, t.dark() ? 0.55f : 0.65f);
        const float wb = t.dark() ? 0.88f : 0.74f;
        t.wave = Color::fromHSB(wh, ws, wb);
        t.playhead = t.dark() ? Color::fromHex("#5CE8F5") : Color::fromHex("#0097B2");
    }
    if (t.rec.s < 0.12f) {
        t.rechead = t.text;
    } else {
        t.rechead = Color::fromHSB(std::fmod(t.rec.h + 0.03f, 1.0f), std::min(1.0f, std::max(t.rec.s, 0.70f)),
                                   t.dark() ? 0.98f : 0.84f);
    }
    if (t.play.s < 0.12f) {
        t.vu = Color::lerp(t.play, t.textDim, 0.30f);
    } else {
        t.vu = Color::fromHSB(std::fmod(t.play.h + 0.04f, 1.0f), t.play.s * 0.78f, t.play.v * 0.92f);
    }
    t.ledOn = t.play;
    if (t.play.s < 0.12f) {
        t.ledOff = Color::lerp(t.ledOn, t.surface2, 0.62f);
    } else {
        const float lv = t.dark() ? std::clamp(t.ledOn.v * 0.50f, 0.28f, 0.46f)
                                  : std::clamp(t.ledOn.v + (1.0f - t.ledOn.v) * 0.40f, 0.55f, 0.76f);
        t.ledOff = Color::fromHSB(t.ledOn.h, t.ledOn.s * 0.42f, lv);
    }
}

inline Theme make(const char* name, bool background, const char* surface, const char* well, const char* accent,
                  const char* border, const char* text, const char* play, const char* pause, const char* rec) {
    Theme t;
    t.name = name;
    t.background = background;
    t.surface = Color::fromHex(surface);
    t.well = Color::fromHex(well);
    t.accent = Color::fromHex(accent);
    t.border = Color::fromHex(border);
    t.text = Color::fromHex(text);
    t.play = Color::fromHex(play);
    t.pause = Color::fromHex(pause);
    t.rec = Color::fromHex(rec);
    derive(t);
    return t;
}

// the red of the name: as in the logo, and lighter over dark colors
constexpr uint8_t kBrandRed[3] = {200, 16, 46};
constexpr uint8_t kBrandRedOnDark[3] = {242, 66, 90};

inline Color brandRed(bool onDark) {
    const uint8_t* c = onDark ? kBrandRedOnDark : kBrandRed;
    return Color(c[0], c[1], c[2]);
}

inline Theme withGap(Theme t, const char* hex) {
    t.hasGap = true;
    t.gap = Color::fromHex(hex);
    return t;
}

// A theme whose lit LED keeps a color of its own (the custom theme's ledon) instead of the play color
inline Theme withLedOn(Theme t, const char* hex) {
    t.ledOn = Color::fromHex(hex);
    const float lv = t.dark() ? std::clamp(t.ledOn.v * 0.50f, 0.28f, 0.46f)
                              : std::clamp(t.ledOn.v + (1.0f - t.ledOn.v) * 0.40f, 0.55f, 0.76f);
    t.ledOff = Color::fromHSB(t.ledOn.h, t.ledOn.s * 0.42f, lv);
    return t;
}

inline const std::vector<Theme>& builtins() {
    static const std::vector<Theme> list = {
        //   name          bg     surface    well       accent     border     text       play       pause      rec
        // default: the nord palette with a green lit LED; what objects without a theme use
        withLedOn(make("default", true, "#2E3440", "#3B4252", "#88C0D0", "#4C566A", "#E5E9F0", "#A3BE8C", "#EBCB8B", "#BF616A"),
                  "#89F47E"),
        withGap(make("dark", true, "#2D2F32", "#404347", "#D93636", "#5E6267", "#EFEFEF", "#3CC378", "#E1AF2D", "#E63C46"),
                "#FFFFFF"),
        make("light",      false, "#F2F2F2", "#D9D9D9", "#D93636", "#A6A6A6", "#222222", "#28A55A", "#D79B1E", "#D2323C"),
        make("transport",  true,  "#000000", "#161921", "#3CC378", "#343A48", "#96A0B4", "#3CC378", "#E1AF2D", "#E63C46"),
        make("blue",       true,  "#1E222E", "#2C3244", "#4A9EE0", "#3E465C", "#C8D2E4", "#4CC9A0", "#E8B84A", "#E8606A"),
        withGap(make("amber", true, "#26282C", "#323539", "#F7C948", "#4A4E55", "#ECEEF0", "#8FD16A", "#F59A2F", "#E5484D"),
                "#FFFFFF"),
        withGap(make("amber-light", true, "#F4F5F7", "#E3E5E9", "#EBB000", "#C3C7CD", "#1D1F22", "#2E9E52", "#C98214", "#D2323C"),
                "#FFFFFF"),
        make("mono",       true,  "#111111", "#262626", "#EDEDED", "#484848", "#DCDCDC", "#EDEDED", "#A8A8A8", "#FF6B6B"),
        make("paper",      true,  "#FBF7EE", "#ECE5D6", "#C2410C", "#CCC2AA", "#3C3024", "#4D7C0F", "#B45309", "#B91C1C"),
        make("solar-dark", true,  "#002B36", "#073642", "#268BD2", "#28525C", "#93A1A1", "#859900", "#B58900", "#DC322F"),
        make("solar-light",true,  "#FDF6E3", "#EEE8D5", "#268BD2", "#C9C2AC", "#586E75", "#859900", "#B58900", "#DC322F"),
        make("nord",       true,  "#2E3440", "#3B4252", "#88C0D0", "#4C566A", "#E5E9F0", "#A3BE8C", "#EBCB8B", "#BF616A"),
        withLedOn(make("nord-light", true, "#ECEFF4", "#D8DEE9", "#5E81AC", "#B8C0CC", "#2E3440", "#4F8A5B", "#C98214", "#BF616A"),
                  "#89F47E"),
        make("dracula",    true,  "#282A36", "#383A4A", "#BD93F9", "#565975", "#F8F8F2", "#50FA7B", "#F1FA8C", "#FF5555"),
        make("gruvbox",    true,  "#282828", "#3C3836", "#FE8019", "#665C54", "#EBDBB2", "#B8BB26", "#FABD2F", "#FB4934"),
        make("monokai",    true,  "#272822", "#3A3B33", "#A6E22E", "#5B5C50", "#F8F8F2", "#A6E22E", "#E6DB74", "#F92672"),
        make("forest",     true,  "#14211A", "#203428", "#7FC97F", "#37523F", "#D6E8D5", "#7FC97F", "#DDBB55", "#E0705A"),
        make("ocean",      true,  "#0B1F2A", "#12303F", "#2DD4BF", "#23495C", "#CFEAF2", "#2DD4BF", "#FACC15", "#FB7185"),
        make("sunset",     true,  "#2A1520", "#3F2030", "#FF7A59", "#6A3448", "#FBE3D6", "#9BD770", "#FFC857", "#FF4D6D"),
        make("rose",       true,  "#FFF1F4", "#FBDFE6", "#DB2777", "#E9B8C7", "#4A1D30", "#15803D", "#C2710C", "#BE123C"),
        make("terminal",   true,  "#000000", "#0A1A0A", "#33FF66", "#145A22", "#7CFF9B", "#33FF66", "#FFE14D", "#FF4D4D"),
        make("contrast",   true,  "#000000", "#1A1A1A", "#FFD400", "#FFFFFF", "#FFFFFF", "#00FF66", "#FFD400", "#FF2D2D"),
        make("lavender",   true,  "#F4F1FB", "#E4DDF5", "#7C3AED", "#C5BAE4", "#2E2350", "#15803D", "#B7791F", "#C53030"),
    };
    return list;
}

inline const Theme* builtin(const std::string& name) {
    for (const auto& t : builtins())
        if (t.name == name) return &t;
    return nullptr;
}

// ------------------------------------------------------------------ settings shared by the binaries
//
// Every object is a binary of its own, with its own copy of this code, and all of them share the settings below.
// The first one loaded keeps them, behind a lock, and publishes how to reach them in one environment variable,
// written once, before any of our threads exists. (The settings used to be environment variables themselves:
// changing the environment while another thread reads it is undefined behavior.) Only C types cross the border.
struct SettingsApi {
    int (*get)(const char* key, char* out, int size);      // length of the value, -1 if it was never set
    void (*set)(const char* key, const char* value);
};

struct SettingsStore {
    std::mutex mutex;
    std::map<std::string, std::string> values;
    static SettingsStore& self() {
        static SettingsStore* const store = new SettingsStore;      // never destroyed: other binaries use it
        return *store;
    }
    static int get(const char* key, char* out, int size) {
        SettingsStore& s = self();
        std::lock_guard<std::mutex> lk(s.mutex);
        const auto it = s.values.find(key);
        if (it == s.values.end()) return -1;
        if (out && size > 0) std::snprintf(out, static_cast<size_t>(size), "%s", it->second.c_str());
        return static_cast<int>(it->second.size());
    }
    static void set(const char* key, const char* value) {
        SettingsStore& s = self();
        std::lock_guard<std::mutex> lk(s.mutex);
        s.values[key] = value;
    }
};

// registerClass() calls it first, on Pd's thread
inline const SettingsApi& settingsApi() {
    static const SettingsApi* const api = [] {
        static const SettingsApi own{&SettingsStore::get, &SettingsStore::set};
        constexpr const char* kKey = "GRAMSCI_SETTINGS_API_1";
#ifdef _WIN32
        const long pid = static_cast<long>(_getpid());
#else
        const long pid = static_cast<long>(getpid());
#endif
        // the process number tells an address of this process from one inherited from a parent
        long owner = 0;
        unsigned long long address = 0;
        const char* published = std::getenv(kKey);
        if (published && std::sscanf(published, "%ld:%llx", &owner, &address) == 2 && owner == pid && address)
            return reinterpret_cast<const SettingsApi*>(static_cast<uintptr_t>(address));
        char text[64];
        std::snprintf(text, sizeof text, "%ld:%llx", pid, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&own)));
#ifdef _WIN32
        _putenv_s(kKey, text);
#else
        setenv(kKey, text, 1);
#endif
        return &own;
    }();
    return *api;
}

// A setting; one never set may still come from the environment Pd was started with
inline std::string env(const char* key) {
    std::string value(256, '\0');
    for (;;) {
        const int n = settingsApi().get(key, &value[0], static_cast<int>(value.size()));
        if (n < 0) {
            const char* v = std::getenv(key);
            return v ? v : "";
        }
        if (n < static_cast<int>(value.size())) {
            value.resize(static_cast<size_t>(n));
            return value;
        }
        value.assign(static_cast<size_t>(n) + 1, '\0');
    }
}

inline void setEnv(const char* key, const std::string& value) { settingsApi().set(key, value.c_str()); }

inline std::string envName(const std::string& name) { return "GRAMSCI_THEME_DEF_" + name; }

inline bool find(const std::string& name, Theme& out, t_canvas* cnv, int depth = 0);

// "key value ..." with keys parent, background, surface, surface2, surface3, well, raised, border, grid, text,
// textdim, accent, onaccent, button, slider, led, ledon, ledoff, graph, wave, playhead, rechead, play, pause, rec, vu, gap; colors as #RRGGBB or three numbers h s b.
// Starting from the theme `parent` (dark if omitted), only the given roles are replaced; every role is independent.
inline bool parse(const std::string& name, const std::string& spec, Theme& out, t_canvas* cnv, int depth) {
    std::vector<std::string> words;
    {
        std::istringstream lines(spec);
        for (std::string line; std::getline(lines, line);) {
            const size_t at = line.find_first_not_of(" \t\r");
            if (at == std::string::npos || line[at] == '#' || line.compare(at, 2, "//") == 0) continue;
            std::istringstream in(line);
            for (std::string w; in >> w;) {
                while (!w.empty() && (w.back() == ';' || w.back() == ',')) w.pop_back();
                if (!w.empty()) words.push_back(w);
            }
        }
    }
    Theme t = *builtin("dark");
    for (size_t i = 0; i + 1 < words.size(); ++i)
        if (words[i] == "parent" && words[i + 1] != name) find(words[i + 1], t, cnv, depth + 1);

    std::vector<std::pair<std::string, Color>> given;
    bool background = t.background;
    for (size_t i = 0; i < words.size(); ++i) {
        const std::string key = words[i];
        if (key == "parent") { ++i; continue; }
        if (key == "background") { if (i + 1 < words.size()) background = words[++i] != "0"; continue; }
        if (i + 1 >= words.size()) break;
        Color c;
        if (words[i + 1][0] == '#') {
            c = Color::fromHex(words[++i]);
        } else if (i + 3 < words.size()) {
            c = Color::fromHSB(static_cast<float>(std::atof(words[i + 1].c_str())),
                               static_cast<float>(std::atof(words[i + 2].c_str())),
                               static_cast<float>(std::atof(words[i + 3].c_str())));
            i += 3;
        } else {
            break;
        }
        given.emplace_back(key, c);
    }
    for (const auto& [key, c] : given) {
        Color* slot = nullptr;
        if (key == "surface") slot = &t.surface;
        else if (key == "surface2") slot = &t.surface2;
        else if (key == "surface3") slot = &t.surface3;
        else if (key == "well") slot = &t.well;
        else if (key == "raised") slot = &t.raised;
        else if (key == "border") slot = &t.border;
        else if (key == "grid") slot = &t.grid;
        else if (key == "text") slot = &t.text;
        else if (key == "textdim") slot = &t.textDim;
        else if (key == "accent") slot = &t.accent;
        else if (key == "onaccent") slot = &t.onAccent;
        else if (key == "button") slot = &t.button;
        else if (key == "slider") slot = &t.slider;
        else if (key == "led") slot = &t.led;
        else if (key == "ledon" || key == "led-on") slot = &t.ledOn;
        else if (key == "ledoff" || key == "led-off") slot = &t.ledOff;
        else if (key == "graph") slot = &t.graph;
        else if (key == "wave") slot = &t.wave;
        else if (key == "playhead") slot = &t.playhead;
        else if (key == "rechead") slot = &t.rechead;
        else if (key == "play") slot = &t.play;
        else if (key == "pause") slot = &t.pause;
        else if (key == "rec") slot = &t.rec;
        else if (key == "vu") slot = &t.vu;
        else if (key == "gap") { slot = &t.gap; t.hasGap = true; }
        if (slot) *slot = c;
    }
    t.background = background;
    t.name = name;
    out = t;
    return true;
}

// Definitions made by message, then the built-in themes, then name.grtheme files
inline bool find(const std::string& name, Theme& out, t_canvas* cnv, int depth) {
    if (name.empty() || depth > 4) return false;
    if (const std::string spec = env(envName(name).c_str()); !spec.empty()) return parse(name, spec, out, cnv, depth);
    if (const Theme* t = builtin(name)) {
        out = *t;
        return true;
    }
    const char* dir = cnv ? canvas_getdir(cnv)->s_name : ".";
    for (const std::string& candidate : {name, "themes/" + name}) {
        char dirresult[MAXPDSTRING];
        char* nameresult = nullptr;
        const int fd = open_via_path(dir, candidate.c_str(), ".grtheme", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd < 0) continue;
        sys_close(fd);
        const std::string path = std::string(dirresult) + "/" + nameresult;
        std::string text;
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            char buf[512];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < 16384) text.append(buf, n);
            std::fclose(f);
        }
        return parse(name, text, out, cnv, depth);
    }
    return false;
}

inline void define(const std::string& name, const std::string& spec) { setEnv(envName(name).c_str(), spec); }

inline std::string global() { return env("GRAMSCI_THEME_GLOBAL"); }
inline void setGlobal(const std::string& name) { setEnv("GRAMSCI_THEME_GLOBAL", name); }

// ------------------------------------------------------------------ light and dark

// The theme that stands for `name` in a light or dark scheme: itself if it already is that, else its pair, else the
// default pair of the library, dark and light (also for objects without a theme: empty name).
inline std::string variant(const std::string& name, bool dark, t_canvas* cnv) {
    static const char* const pairs[][2] = {{"dark", "light"}, {"default", "light"}, {"amber", "amber-light"}, {"solar-dark", "solar-light"},
                                           {"nord", "nord-light"}};
    Theme t;
    if (!name.empty() && find(name, t, cnv) && t.dark() == dark) return name;
    for (const auto& p : pairs)
        if (name == p[0] || name == p[1]) return p[dark ? 0 : 1];
    return pairs[0][dark ? 0 : 1];
}

// the global scheme: "light", "dark" or empty
inline std::string scheme() { return env("GRAMSCI_THEME_SCHEME"); }
inline void setScheme(const std::string& s) { setEnv("GRAMSCI_THEME_SCHEME", s); }
// marks that the global toggle of this logical time has been done: every object receives the same message
inline std::string toggleStamp() { return env("GRAMSCI_THEME_TOGGLE"); }
inline void setToggleStamp(const std::string& s) { setEnv("GRAMSCI_THEME_TOGGLE", s); }


// ------------------------------------------------------------------ settings shared by all objects

constexpr const char* kSettings = "gramsci";      // receiver

inline float globalFps() { return static_cast<float>(std::atof(env("GRAMSCI_FPS").c_str())); }       // 0: none
inline void setGlobalFps(float fps) { setEnv("GRAMSCI_FPS", fps > 0.0f ? std::to_string(fps) : ""); }
inline std::string textBoostSetting() { return env("GRAMSCI_TEXT_BOOST"); }                          // "": default
inline void setTextBoostSetting(const std::string& v) { setEnv("GRAMSCI_TEXT_BOOST", v); }

// captions (@caption) of every object: "": default
inline std::string captionSizeSetting() { return env("GRAMSCI_CAPTION_SIZE"); }
inline void setCaptionSizeSetting(const std::string& v) { setEnv("GRAMSCI_CAPTION_SIZE", v); }
inline std::string captionPosSetting() { return env("GRAMSCI_CAPTION_POS"); }
inline void setCaptionPosSetting(const std::string& v) { setEnv("GRAMSCI_CAPTION_POS", v); }

// ------------------------------------------------------------------ balloons of [gr.text]

// Their colors do not depend on the theme: one per kind, over a light box tinted with it. The user may
// change the color of each kind (receiver gramsci, [gr.config], settings file).
constexpr const char* kColorPaper = "#FFFFFF";
constexpr const char* kColorInk = "#1D1F22";
constexpr const char* kColorNote = "#2563EB";
constexpr const char* kColorTip = "#7C3AED";
constexpr const char* kColorWarning = "#F2B01E";
constexpr const char* kColorError = "#D32F3F";
constexpr const char* kColorFixed = "#1F9D55";

constexpr int kBalloonKinds = 5;
inline const char* balloonKindName(int i) {
    static const char* const names[kBalloonKinds] = {"note", "tip", "warning", "error", "fixed"};
    return names[i];
}
inline int balloonKindIndex(const std::string& name) {
    for (int i = 0; i < kBalloonKinds; ++i)
        if (name == balloonKindName(i)) return i;
    return -1;
}
inline std::string balloonEnvName(int i) { return std::string("GRAMSCI_BALLOON_") + balloonKindName(i); }
// the color chosen by the user, as #RRGGBB; empty: the default one
inline std::string balloonSetting(int i) { return env(balloonEnvName(i).c_str()); }
inline Color balloonColor(int i) {
    static const char* const defaults[kBalloonKinds] = {kColorNote, kColorTip, kColorWarning, kColorError, kColorFixed};
    const std::string chosen = balloonSetting(i);
    return Color::fromHex(chosen.empty() ? std::string(defaults[i]) : chosen);
}
// value: #RRGGBB, or reset (auto, none) for the default. False: unknown kind or value
inline bool setBalloonSetting(const std::string& kind, const std::string& value) {
    const int i = balloonKindIndex(kind);
    if (i < 0) return false;
    const bool back = value == "reset" || value == "auto" || value == "none";
    if (!back && (value.size() != 7 || value[0] != '#' ||
                  value.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)) return false;
    setEnv(balloonEnvName(i).c_str(), back ? std::string() : value);
    return true;
}

// GRAMSCI_SETTINGS=<file> overrides; else gramsci/settings in the user's configuration folder
inline std::string settingsPath() {
    const std::string given = env("GRAMSCI_SETTINGS");
    if (!given.empty()) return given;
#ifdef _WIN32
    const std::string base = env("APPDATA");
    return base.empty() ? "" : base + "/gramsci/settings";
#else
    const std::string xdg = env("XDG_CONFIG_HOME"), home = env("HOME");
    if (!xdg.empty()) return xdg + "/gramsci/settings";
    return home.empty() ? "" : home + "/.config/gramsci/settings";
#endif
}

// Lines "theme <name>", "scheme <light|dark>", "fps <n>", "textsize <n>", "balloon <kind> <#RRGGBB>" and
// "define <name> <key value ...>".
// What was already chosen in this session wins.
inline void loadSettings() {
    if (!env("GRAMSCI_SETTINGS_LOADED").empty()) return;
    setEnv("GRAMSCI_SETTINGS_LOADED", "1");
    const std::string path = settingsPath();
    FILE* f = path.empty() ? nullptr : std::fopen(path.c_str(), "r");
    if (!f) return;
    std::string text;
    char buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < 16384) text.append(buf, n);
    std::fclose(f);
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        std::istringstream in(line);
        std::string key, value;
        if (!(in >> key >> value) || key[0] == '#') continue;
        if (key == "theme" && global().empty()) setGlobal(value);
        else if (key == "scheme" && scheme().empty() && (value == "light" || value == "dark")) setScheme(value);
        else if (key == "fps" && globalFps() <= 0.0f) setGlobalFps(static_cast<float>(std::atof(value.c_str())));
        else if (key == "textsize" && textBoostSetting().empty()) setTextBoostSetting(value);
        else if (key == "captionsize" && captionSizeSetting().empty()) setCaptionSizeSetting(value);
        else if (key == "captionpos" && captionPosSetting().empty()) setCaptionPosSetting(value);
        else if (key == "balloon") {
            std::string color;
            const int kind = balloonKindIndex(value);
            if (in >> color && kind >= 0 && balloonSetting(kind).empty()) setBalloonSetting(value, color);
        }
        else if (key == "define") {
            std::string rest;
            std::getline(in, rest);
            if (env(envName(value).c_str()).empty()) define(value, rest);
        }
    }
}

}  // namespace theme
}  // namespace gramsci

#endif
