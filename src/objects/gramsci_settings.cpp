/**
 * @file gramsci_settings.cpp
 * @brief gr.config (alias gr.amsci): settings, paths, theme editor and gr.agent preferences
 *
 * A badge (`gr.config`) that opens a tabbed panel on click (clicking the top-left badge closes it again).
 * Tabs:
 *  - theme: light/dark scheme, global theme and per-role HSB color editor (creates/updates "custom"),
 *    plus one color per kind of [gr.text] balloon, the same in every theme
 *  - paths: resolved settings, themes, gr.agent, Ambisonics HRIR and library folders with Finder/file-manager open
 *  - config: redraw fps and interface text size adjustment
 *  - prefs: defaults for [gr.agent] stored in ~/.config/gr.agent/config.json (or $GR_AGENT_HOME/config.json)
 *
 * The top-right `about` link opens about_gramsci.pd. With @keep 1 the patch stores global theme/scheme/fps/
 * textsize settings and reapplies them on load.
 */

#include "gramsci.hpp"
#include "../third_party/nlohmann/json.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#else
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
extern char** environ;
#endif

class PxSettings : public gramsci::Object<PxSettings> {
public:
    using Color = gramsci::Color;
    using Theme = gramsci::theme::Theme;
    using json = nlohmann::json;

    struct Rect {
        float x = 0, y = 0, w = 0, h = 0;
        bool has(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
    };

    static constexpr float kWidth = 396.0f, kClosedW = 112.0f, kClosedH = 28.0f;
    static constexpr int kRoles = 25, kThemeColumns = 4, kTabs = 4;
    static constexpr int kBalloons = gramsci::theme::kBalloonKinds;     // role_ >= kRoles: a balloon color

    static const char* tabName(int i) {
        static const char* const names[kTabs] = {"theme", "paths", "config", "prefs"};
        return names[std::clamp(i, 0, kTabs - 1)];
    }
    static int tabIndex(const std::string& name) {
        for (int i = 0; i < kTabs; ++i)
            if (name == tabName(i)) return i;
        return -1;
    }

    static const char* roleName(int i) {
        static const char* const names[kRoles] = {"surface", "surface2", "surface3", "well", "raised", "border", "grid",
                                                  "text", "textdim", "accent", "onaccent", "button", "slider", "led",
                                                  "ledon", "ledoff", "graph", "wave", "playhead", "rechead", "play",
                                                  "pause", "rec", "vu", "gap"};
        return names[i];
    }
    static const char* roleHint(int i) {
        static const char* const hints[kRoles] = {
            "main bg", "panel bg 2", "card / bg 3", "track, cell, plane", "button, knob", "outlines", "guides, dividers",
            "main text", "labels, scales", "theme color, chosen", "ink on accent", "button fill", "handles, knobs",
            "lit values (text)", "lit power LED", "unlit power LED",
            "curves, plots", "waveform", "play ruler", "rec ruler", "play button", "pause, warn", "rec, stop, clip",
            "vu normal", "matrix gap"};
        return hints[i];
    }
    static Color roleColor(const Theme& t, int i) {
        const Color all[kRoles] = {t.surface, t.surface2, t.surface3, t.well, t.raised, t.border, t.grid,
                                   t.text, t.textDim, t.accent, t.onAccent, t.button, t.slider, t.led,
                                   t.ledOn, t.ledOff, t.graph, t.wave, t.playhead, t.rechead, t.play,
                                   t.pause, t.rec, t.vu, t.hasGap ? t.gap : t.surface};
        return all[i];
    }

    Theme look_;
    bool expanded_ = false;
    int tab_ = 0;                                // 0: theme, 1: paths, 2: config, 3: prefs
    std::string theme_, scheme_, textsize_, captionsize_, captionpos_;      // chosen in this object; empty: none
    float fps_ = -1.0f;                          // chosen here; negative: none, 0: own
    std::map<std::string, std::string> colors_;  // edited roles of the theme "custom"
    std::string custom_base_;
    bool custom_active_ = false;
    int role_ = 9;                               // selected in the editor (accent)
    std::map<std::string, std::string> balloons_;    // balloon colors chosen in this object
    Color balloon_look_[kBalloons];
    float hsb_[3] = {0.0f, 0.0f, 0.0f};
    int drag_ = -1;                              // 0..2 color sliders, 3 fps
    std::string note_;
    std::string lib_dir_;                        // cached library directory from open_via_path

    // gr.agent defaults (~/.config/gr.agent/config.json or $GR_AGENT_HOME/config.json)
    std::string agent_backend_ = "claude";
    std::string agent_target_ = "auto";
    std::string agent_lang_ = "auto";
    std::string agent_libs_ = "default";
    std::string agent_workbench_ = "on";
    bool agent_dirty_ = false;
    bool agent_loaded_ = false;

    std::vector<std::pair<std::string, std::string>> queue_;   // dispatched on Pd thread outside stateMutex
    t_clock* send_clock_ = nullptr;

    ~PxSettings() {
        if (send_clock_) clock_free(send_clock_);
    }

    static constexpr bool ownsThemeMessages() { return true; }

    void onBalloonColors() {
        for (int i = 0; i < kBalloons; ++i) balloon_look_[i] = gramsci::theme::balloonColor(i);
        syncSliders(false);
    }
    Color selectedColor() const { return role_ < kRoles ? roleColor(look_, role_) : balloon_look_[role_ - kRoles]; }

    void hydrateCustom() {
        const std::string spec = gramsci::theme::env(gramsci::theme::envName("custom").c_str());
        if (spec.empty()) return;
        std::istringstream in(spec);
        std::string key, val;
        colors_.clear();
        while (in >> key >> val) {
            if (key == "parent") custom_base_ = val;
            else colors_[key] = val;
        }
    }

    void onTheme(const Theme& t) {
        look_ = t;
        if (t.name != "custom") {
            custom_active_ = false;
        } else {
            custom_active_ = true;
            if (colors_.empty()) hydrateCustom();
        }
        syncSliders(false);
    }

    static std::string parentDir(const std::string& p) {
        const size_t slash = p.find_last_of('/');
        return slash == std::string::npos ? std::string() : p.substr(0, slash);
    }

    static std::string userHomeDir() {
#ifdef _WIN32
        std::string h = gramsci::theme::env("USERPROFILE");
        for (char& c : h) if (c == '\\') c = '/';
        return h;
#else
        return gramsci::theme::env("HOME");
#endif
    }

    static std::string agentConfigDir() {
        std::string h = gramsci::theme::env("GR_AGENT_HOME");
#ifdef _WIN32
        for (char& c : h) if (c == '\\') c = '/';
        if (!h.empty()) return h;
        std::string app = gramsci::theme::env("APPDATA");
        for (char& c : app) if (c == '\\') c = '/';
        if (!app.empty()) return app + "/gr.agent";
#endif
        if (!h.empty()) return h;
        const std::string xdg = gramsci::theme::env("XDG_CONFIG_HOME");
        if (!xdg.empty()) return xdg + "/gr.agent";
        const std::string home = userHomeDir();
        return home.empty() ? std::string() : home + "/.config/gr.agent";
    }

    static void ensureDirs(const std::string& dir) {
        if (dir.empty()) return;
        for (size_t i = 1; i <= dir.size(); ++i) {
            if (i < dir.size() && dir[i] != '/') continue;
            const std::string sub = dir.substr(0, i);
            if (sub.empty() || (sub.size() == 2 && sub[1] == ':')) continue;
#ifdef _WIN32
            _mkdir(sub.c_str());
#else
            mkdir(sub.c_str(), 0755);
#endif
        }
    }

    void findLibDir() {
        if (!lib_dir_.empty()) return;
        const char* dir = hdr.canvas ? canvas_getdir(hdr.canvas)->s_name : ".";
        char dirresult[MAXPDSTRING];
        char* nameresult = nullptr;
        const int fd = open_via_path(dir, "about_gramsci", ".pd", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            lib_dir_ = dirresult;
        }
    }

    static std::string normalizeLibs(const std::string& raw) {
        if (raw == "default" || raw == "vanilla" || raw == "gramsci" || raw == "else" || raw == "gramsci+else")
            return raw;
        if (raw.find("gramsci") != std::string::npos && raw.find("else") != std::string::npos) return "gramsci+else";
        if (raw.find("gramsci") != std::string::npos) return "gramsci";
        if (raw.find("else") != std::string::npos) return "else";
        if (raw.find("vanilla") != std::string::npos) return "vanilla";
        return "default";
    }

    void loadAgentPrefs(bool force = false) {
        if (agent_dirty_ && !force) return;
        const std::string dir = agentConfigDir();
        agent_backend_ = "claude";
        agent_target_ = "auto";
        agent_lang_ = "auto";
        agent_libs_ = "default";
        agent_workbench_ = "on";
        agent_loaded_ = true;
        if (dir.empty()) return;
        std::ifstream f((dir + "/config.json").c_str(), std::ios::binary);
        if (!f) return;
        std::ostringstream ss;
        ss << f.rdbuf();
        json c = json::parse(ss.str(), nullptr, false, true);
        if (!c.is_object()) return;
        auto getStr = [&](const char* key, const std::string& def) {
            if (!c.contains(key) || !c[key].is_string()) return def;
            const std::string s = c[key].get<std::string>();
            return s.empty() ? def : s;
        };
        agent_backend_ = getStr("backend", "claude");
        agent_target_ = getStr("target", "auto");
        agent_lang_ = getStr("lang", "auto");
        agent_libs_ = normalizeLibs(getStr("libs", "default"));
        if (c.contains("workbench")) {
            if (c["workbench"].is_boolean()) agent_workbench_ = c["workbench"].get<bool>() ? "on" : "off";
            else if (c["workbench"].is_string()) agent_workbench_ = c["workbench"].get<std::string>() == "off" ? "off" : "on";
        }
    }

    bool saveAgentPrefs() {
        const std::string dir = agentConfigDir();
        if (dir.empty()) {
            note_ = "no folder for gr.agent config";
            return false;
        }
        ensureDirs(dir);
        const std::string path = dir + "/config.json";
        json c = json::object();
        {
            std::ifstream f(path.c_str(), std::ios::binary);
            if (f) {
                std::ostringstream ss;
                ss << f.rdbuf();
                json parsed = json::parse(ss.str(), nullptr, false, true);
                if (parsed.is_object()) c = std::move(parsed);
            }
        }
        c["backend"] = agent_backend_;
        c["target"] = agent_target_;
        c["lang"] = agent_lang_;
        c["libs"] = agent_libs_;
        c["workbench"] = agent_workbench_;
        const std::string tmp = path + ".tmp";
        {
            std::ofstream out(tmp.c_str(), std::ios::binary | std::ios::trunc);
            if (!out) {
                note_ = "could not write config.json";
                return false;
            }
            out << c.dump(2) << "\n";
            if (!out.good()) {
                note_ = "could not write config.json";
                return false;
            }
        }
        if (std::rename(tmp.c_str(), path.c_str()) != 0) {
            std::remove(path.c_str());
            if (std::rename(tmp.c_str(), path.c_str()) != 0) {
                note_ = "could not write config.json";
                return false;
            }
        }
        agent_dirty_ = false;
        post("gr.config: gr.agent preferences saved in %s", path.c_str());
        note_ = "gr.agent preferences saved";
        return true;
    }

    void setup(const gramsci::ArgParser& p) {
        send_clock_ = clock_new(this, reinterpret_cast<t_method>(&PxSettings::onSend));
        if (const Theme* t = gramsci::theme::builtin(
                p.getBool("light", false) ? "light" : gramsci::theme::kDefaultTheme)) {
            look_ = *t;
            noteDarkLook(t->dark());
        }
        useTheme(p);
        onBalloonColors();
        custom_active_ = themeName() == "custom";
        if (custom_active_) hydrateCustom();
        syncSliders(true);
        findLibDir();
        loadAgentPrefs(true);

        theme_ = p.getText("theme", "");
        scheme_ = p.getText("scheme", "");
        textsize_ = p.getText("textsize", "");
        if (p.has("fps")) fps_ = std::clamp(p.getFloat("fps", 0.0f), 0.0f, 120.0f);
        expanded_ = p.getBool("expanded open", false);
        if (p.has("tab")) {
            const int ti = tabIndex(p.getString("tab", "theme"));
            tab_ = ti >= 0 ? ti : std::clamp(static_cast<int>(p.getFloat("tab", 0.0f)), 0, kTabs - 1);
        }

        keepWithPatch(p, false);
        setResizable(false, 16, 16);
        createInlets(1);
        createOutlets(1);
        applySize();
    }

    float openHeight() const { return 552.0f; }
    void applySize() { setSize(expanded_ ? kWidth : kClosedW, expanded_ ? openHeight() : kClosedH); }

    void setExpanded(bool on) {
        if (on == expanded_) return;
        expanded_ = on;
        if (on) {
            findLibDir();
            loadAgentPrefs(false);
        }
        applySize();
        if (on) raiseSelf();
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------- sending & Pd thread actions
    void queue(const std::string& key, const std::string& words) {
        const auto kind = [](const std::string& w) { return w.substr(0, w.find(' ')); };
        for (auto& m : queue_)
            if (m.first == key && (key != "balloon" || kind(m.second) == kind(words))) { m.second = words; clock_delay(send_clock_, 0.0); return; }
        queue_.push_back({key, words});
        clock_delay(send_clock_, 0.0);
    }

    static std::vector<t_atom> atomsOf(const std::string& words) {
        std::vector<t_atom> out;
        std::istringstream in(words);
        for (std::string w; in >> w;) {
            t_atom a;
            char* end = nullptr;
            const float v = std::strtof(w.c_str(), &end);
            if (w[0] != '#' && end != w.c_str() && *end == '\0') SETFLOAT(&a, v);
            else SETSYMBOL(&a, gensym(w.c_str()));
            out.push_back(a);
        }
        return out;
    }

    void openAboutOnPdThread() {
        t_symbol* existing = gensym("pd-about_gramsci.pd");
        if (existing && existing->s_thing) {
            t_atom a;
            SETFLOAT(&a, 1.0f);
            pd_typedmess(existing->s_thing, gensym("vis"), 1, &a);
            return;
        }
        const char* dir = hdr.canvas ? canvas_getdir(hdr.canvas)->s_name : ".";
        char dirresult[MAXPDSTRING];
        char* nameresult = nullptr;
        int fd = open_via_path(dir, "about_gramsci", ".pd", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd < 0 && !lib_dir_.empty())
            fd = open_via_path(lib_dir_.c_str(), "about_gramsci", ".pd", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            lib_dir_ = dirresult;
            t_symbol* pdSym = gensym("pd");
            if (pdSym && pdSym->s_thing) {
                t_atom args[2];
                SETSYMBOL(&args[0], gensym(nameresult));
                SETSYMBOL(&args[1], gensym(dirresult));
                pd_typedmess(pdSym->s_thing, gensym("open"), 2, args);
                return;
            }
        }
        note_ = "about_gramsci.pd not found";
    }

    static void openFolderInOS(const std::string& dir) {
        if (dir.empty()) return;
        ensureDirs(dir);
#ifdef _WIN32
        std::string winPath = dir;
        for (char& c : winPath) if (c == '/') c = '\\';
        _spawnlp(_P_NOWAIT, "explorer.exe", "explorer.exe", winPath.c_str(), nullptr);
#else
#ifdef __APPLE__
        const char* program = "/usr/bin/open";
#else
        const char* program = "xdg-open";
#endif
        const char* argv[] = {program, dir.c_str(), nullptr};
        pid_t pid = 0;
        if (posix_spawnp(&pid, program, nullptr, nullptr, const_cast<char**>(argv), environ) == 0)
            std::thread([pid] { int status = 0; waitpid(pid, &status, 0); }).detach();
#endif
    }

    static void onSend(PxSettings* x) {
        std::vector<std::pair<std::string, std::string>> out;
        {
            gramsci::StateLock lk(x->stateMutex());
            out.swap(x->queue_);
        }
        for (auto& m : out) {
            if (m.first == "_about") {
                x->openAboutOnPdThread();
                continue;
            }
            if (m.first == "_openpath") {
                openFolderInOS(m.second);
                continue;
            }
            std::vector<t_atom> a = atomsOf(m.second);
            t_symbol* all = gensym(gramsci::theme::kSettings);
            if (all->s_thing)
                pd_typedmess(all->s_thing, gensym(m.first.c_str()), static_cast<int>(a.size()), a.data());
            x->outletAnything(0, gensym(m.first.c_str()), static_cast<int>(a.size()), a.data());
        }
        gramsci::StateLock lk(x->stateMutex());
        x->repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------- settings
    void chooseTheme(const std::string& name) {
        if (name == "none") {
            theme_.clear();
            custom_active_ = false;
        } else {
            Theme t;
            if (!gramsci::theme::find(name, t, hdr.canvas)) {
                pd_error(this, "gr.config: unknown theme '%s'", name.c_str());
                return;
            }
            theme_ = name;
            custom_active_ = (name == "custom");
        }
        scheme_.clear();
        queue("theme", name);
    }

    void chooseScheme(const std::string& s) {
        if (s != "light" && s != "dark" && s != "toggle" && s != "none") {
            pd_error(this, "gr.config: scheme takes light, dark, toggle or none");
            return;
        }
        scheme_ = s == "light" || s == "dark" ? s : "";
        queue("scheme", s);
    }

    void chooseFps(float fps) {
        fps_ = std::clamp(fps, 0.0f, 120.0f);
        if (fps_ > 0.0f) fps_ = std::max(1.0f, std::round(fps_));
        queue("fps", fps_ > 0.0f ? number(fps_) : "none");
    }

    void chooseTextSize(const std::string& v) {
        if (v == "none") textsize_.clear();
        else textsize_ = number(std::clamp(std::round(std::strtof(v.c_str(), nullptr)), -2.0f, 6.0f));
        queue("textsize", textsize_.empty() ? "none" : textsize_);
    }

    void chooseCaptionSize(const std::string& v) {
        captionsize_ = v == "none" ? "" : number(std::clamp(std::round(std::strtof(v.c_str(), nullptr)), 6.0f, 24.0f));
        queue("captionsize", captionsize_.empty() ? "none" : captionsize_);
    }

    void chooseCaptionPos(const std::string& v) {
        captionpos_ = captionSideIndex(v) ? v : "";
        queue("captionpos", captionpos_.empty() ? "none" : captionpos_);
    }

    static std::string number(float v) {
        char b[24];
        std::snprintf(b, sizeof b, "%g", static_cast<double>(v));
        return b;
    }

    std::string customSpec() const {
        std::string out = "parent " + (custom_base_.empty() ? std::string(gramsci::theme::kDefaultTheme) : custom_base_);
        for (const auto& c : colors_) out += " " + c.first + " " + c.second;
        return out;
    }

    void resetRole(const std::string& role) {
        if (!colors_.erase(role)) return;
        if (colors_.empty()) {
            const std::string base = custom_base_.empty() ? std::string(gramsci::theme::kDefaultTheme) : custom_base_;
            chooseTheme(base);
            return;
        }
        custom_active_ = true;
        theme_ = "custom";
        scheme_.clear();
        queue("define", "custom " + customSpec());
        queue("theme", "custom");
    }

    void editColor(const std::string& role, const std::string& hex) {
        bool known = false;
        for (int i = 0; i < kRoles; ++i) known = known || role == roleName(i);
        if (!known) {
            pd_error(this, "gr.config: color takes a role (surface ... gap) and #RRGGBB");
            return;
        }
        if (hex == "reset" || hex == "auto") {
            resetRole(role);
            return;
        }
        if (hex.size() != 7 || hex[0] != '#') {
            pd_error(this, "gr.config: color takes a role (surface ... gap) and #RRGGBB");
            return;
        }
        if (!custom_active_) {
            custom_base_ = themeName().empty() ? (look_.dark() ? "dark" : "light") : themeName();
            colors_.clear();
        }
        custom_active_ = true;
        colors_[role] = hex;
        theme_ = "custom";
        scheme_.clear();
        queue("define", "custom " + customSpec());
        queue("theme", "custom");
    }

    // value: #RRGGBB, or reset (auto) for the default color
    void editBalloon(const std::string& kind, const std::string& value) {
        if (!gramsci::theme::setBalloonSetting(kind, value)) {
            pd_error(this, "gr.config: balloon takes note, tip, warning, error or fixed and #RRGGBB or reset");
            return;
        }
        const bool chosen = !gramsci::theme::balloonSetting(gramsci::theme::balloonKindIndex(kind)).empty();
        if (chosen) balloons_[kind] = value;
        else balloons_.erase(kind);
        onBalloonColors();
        queue("balloon", kind + " " + (chosen ? value : std::string("reset")));
    }

    void reset() {
        for (int i = 0; i < kBalloons; ++i) editBalloon(gramsci::theme::balloonKindName(i), "reset");
        theme_.clear();
        scheme_.clear();
        textsize_.clear();
        captionsize_.clear();
        captionpos_.clear();
        queue("captionsize", "none");
        queue("captionpos", "none");
        fps_ = -1.0f;
        colors_.clear();
        custom_active_ = false;
        queue("theme", "none");
        queue("fps", "none");
        queue("textsize", "none");
        note_ = "objects created from now on use their own looks";
    }

    void saveDefault() {
        if (agent_dirty_) saveAgentPrefs();
        const std::string path = gramsci::theme::settingsPath();
        if (path.empty()) {
            pd_error(this, "gr.config: no folder to save the settings");
            return;
        }
        ensureDirs(parentDir(path));
        FILE* f = std::fopen(path.c_str(), "w");
        if (!f) {
            pd_error(this, "gr.config: cannot write %s", path.c_str());
            note_ = "could not write the settings file";
            return;
        }
        std::fputs("# gr.config settings, read when Pure Data starts\n", f);
        const std::string global = gramsci::theme::global(), scheme = gramsci::theme::scheme(),
                          size = gramsci::theme::textBoostSetting();
        if (global == "custom") std::fprintf(f, "define custom %s\n", customSpec().c_str());
        if (!global.empty()) std::fprintf(f, "theme %s\n", global.c_str());
        if (!scheme.empty()) std::fprintf(f, "scheme %s\n", scheme.c_str());
        if (gramsci::theme::globalFps() > 0.0f) std::fprintf(f, "fps %g\n", static_cast<double>(gramsci::theme::globalFps()));
        if (!size.empty()) std::fprintf(f, "textsize %g\n", std::atof(size.c_str()));
        const std::string csize = gramsci::theme::captionSizeSetting(), cpos = gramsci::theme::captionPosSetting();
        if (!csize.empty()) std::fprintf(f, "captionsize %g\n", std::atof(csize.c_str()));
        if (!cpos.empty()) std::fprintf(f, "captionpos %s\n", cpos.c_str());
        for (int i = 0; i < kBalloons; ++i) {
            const std::string color = gramsci::theme::balloonSetting(i);
            if (!color.empty())
                std::fprintf(f, "balloon %s %s\n", gramsci::theme::balloonKindName(i), color.c_str());
        }
        std::fclose(f);
        post("gr.config: settings saved in %s", path.c_str());
        note_ = "saved: used the next time Pure Data starts";
    }

    // ------------------------------------------------------------- paths info
    struct PathEntry {
        const char* label;
        std::string displayPath;
        std::string openDir;
    };

    std::vector<PathEntry> pathEntries() const {
        const std::string settings = gramsci::theme::settingsPath();
        const std::string settingsParent = parentDir(settings);
        const std::string themes = settingsParent.empty() ? std::string() : settingsParent + "/themes";
        const std::string agentDir = agentConfigDir();
        const std::string hrir = lib_dir_.empty() ? std::string() : lib_dir_ + "/gr_amb";
        return {
            {"settings file", settings.empty() ? "(not set)" : settings, settingsParent},
            {"user themes", themes.empty() ? "(not set)" : themes, themes},
            {"gr.agent config", agentDir.empty() ? "(not set)" : agentDir + "/config.json", agentDir},
            {"ambisonics hrir", hrir.empty() ? "(library not in path)" : hrir, hrir},
            {"library folder", lib_dir_.empty() ? "(library not in path)" : lib_dir_, lib_dir_},
        };
    }

    // ------------------------------------------------------------- layout
    struct Layout {
        Rect close, tabs[kTabs], about;
        Rect schemes[3], roleBar, roleReset;
        std::vector<Rect> themes, roles, balloons;
        Rect sliders[3];
        Rect pathOpen[5];
        Rect fps, fpsPresets[5], minus, plus, sizeDefault;
        Rect backends[6], targets[3], langs[4], libs[4], workbench[2], agentSave, agentAbout;
        Rect save, reset;
        float schemeY = 0, themeY = 0, colorY = 0, balloonY = 0, footY = 0;
        float fpsY = 0, sizeY = 0, summaryY = 0, capY = 0;
        Rect capMinus, capPlus, capPos[4];
        float backendY = 0, targetY = 0, langY = 0, libsY = 0, wbY = 0;
    };

    static std::vector<std::string> themeNames() {
        std::vector<std::string> out;
        for (const auto& t : gramsci::theme::builtins()) out.push_back(t.name);
        return out;
    }

    static const char* const* backendChoices() {
        static const char* const list[6] = {"claude", "opencode", "agy", "codex", "ollama", "openai"};
        return list;
    }
    static const char* const* targetChoices() {
        static const char* const list[3] = {"auto", "subpatch", "abstraction"};
        return list;
    }
    static const char* const* langChoices() {
        static const char* const list[4] = {"auto", "en", "pt-BR", "es"};
        return list;
    }
    static const char* const* libChoices() {
        static const char* const list[4] = {"default", "vanilla", "gramsci", "else"};
        return list;
    }

    Layout layout() const {
        Layout L;
        const float m = 12.0f, inner = kWidth - 2.0f * m;
        // Top-left close button shares the exact closed badge footprint (0, 0, kClosedW, kClosedH)
        L.close = {0.0f, 0.0f, kClosedW, kClosedH};
        for (int i = 0; i < kTabs; ++i)
            L.tabs[i] = {kClosedW + 6.0f + 54.0f * static_cast<float>(i), 4.0f, 51.0f, 20.0f};
        L.about = {kWidth - 52.0f, 4.0f, 44.0f, 20.0f};

        // Tab 0: theme
        L.schemeY = 38.0f;
        for (int i = 0; i < 3; ++i) L.schemes[i] = {88.0f + 62.0f * static_cast<float>(i), L.schemeY, 58.0f, 20.0f};
        L.themeY = 66.0f;
        const std::vector<std::string> names = themeNames();
        const float cw = inner / kThemeColumns;
        for (size_t i = 0; i < names.size() + 1; ++i)
            L.themes.push_back({m + cw * static_cast<float>(i % kThemeColumns),
                                L.themeY + 14.0f + 20.0f * static_cast<float>(i / kThemeColumns), cw - 4.0f, 17.0f});
        L.colorY = L.themes.back().y + 26.0f;
        for (int i = 0; i < kRoles; ++i)
            L.roles.push_back({m + cw * static_cast<float>(i % kThemeColumns),
                               L.colorY + 14.0f + 20.0f * static_cast<float>(i / kThemeColumns), cw - 4.0f, 17.0f});
        L.balloonY = L.roles.back().y + 24.0f;
        const float bcw = inner / kBalloons;
        for (int i = 0; i < kBalloons; ++i)
            L.balloons.push_back({m + bcw * static_cast<float>(i), L.balloonY + 14.0f, bcw - 4.0f, 17.0f});
        const float barY = L.balloons.back().y + 24.0f;
        L.roleBar = {m, barY, inner, 22.0f};
        L.roleReset = {m + inner - 44.0f, barY + 3.0f, 44.0f, 16.0f};
        for (int i = 0; i < 3; ++i)
            L.sliders[i] = {88.0f, barY + 28.0f + 20.0f * static_cast<float>(i), inner - 76.0f, 16.0f};

        // Tab 1: paths
        for (int i = 0; i < 5; ++i)
            L.pathOpen[i] = {kWidth - m - 52.0f, 48.0f + 68.0f * static_cast<float>(i) + 10.0f, 46.0f, 22.0f};

        // Tab 2: config
        L.fpsY = 46.0f;
        L.fps = {92.0f, L.fpsY, inner - 118.0f, 18.0f};
        for (int i = 0; i < 5; ++i)
            L.fpsPresets[i] = {92.0f + 56.0f * static_cast<float>(i), L.fpsY + 26.0f, 52.0f, 18.0f};
        L.sizeY = L.fpsY + 62.0f;
        L.minus = {92.0f, L.sizeY, 26.0f, 18.0f};
        L.plus = {158.0f, L.sizeY, 26.0f, 18.0f};
        L.sizeDefault = {196.0f, L.sizeY, 56.0f, 18.0f};
        L.capY = L.sizeY + 30.0f;
        L.capMinus = {92.0f, L.capY, 26.0f, 18.0f};
        L.capPlus = {158.0f, L.capY, 26.0f, 18.0f};
        for (int i = 0; i < 4; ++i) L.capPos[i] = {196.0f + 47.0f * static_cast<float>(i), L.capY, 45.0f, 18.0f};
        L.summaryY = L.capY + 34.0f;

        // Tab 3: prefs (gr.agent)
        const float bx = 86.0f, bw = (kWidth - m - bx);
        L.backendY = 48.0f;
        const float b3 = (bw - 8.0f) / 3.0f;
        for (int i = 0; i < 6; ++i)
            L.backends[i] = {bx + (b3 + 4.0f) * static_cast<float>(i % 3),
                             L.backendY + 24.0f * static_cast<float>(i / 3), b3, 20.0f};
        L.targetY = L.backendY + 56.0f;
        for (int i = 0; i < 3; ++i)
            L.targets[i] = {bx + (b3 + 4.0f) * static_cast<float>(i), L.targetY, b3, 20.0f};
        L.langY = L.targetY + 32.0f;
        const float b4 = (bw - 12.0f) / 4.0f;
        for (int i = 0; i < 4; ++i)
            L.langs[i] = {bx + (b4 + 4.0f) * static_cast<float>(i), L.langY, b4, 20.0f};
        L.libsY = L.langY + 32.0f;
        for (int i = 0; i < 4; ++i)
            L.libs[i] = {bx + (b4 + 4.0f) * static_cast<float>(i), L.libsY, b4, 20.0f};
        L.wbY = L.libsY + 32.0f;
        for (int i = 0; i < 2; ++i)
            L.workbench[i] = {bx + 68.0f * static_cast<float>(i), L.wbY, 62.0f, 20.0f};
        L.agentSave = {m, L.wbY + 38.0f, 134.0f, 22.0f};
        L.agentAbout = {kWidth - m - 122.0f, L.wbY + 38.0f, 122.0f, 22.0f};

        // Footer
        L.footY = openHeight() - 32.0f;
        L.save = {m, L.footY, 112.0f, 22.0f};
        L.reset = {m + 120.0f, L.footY, 56.0f, 22.0f};
        return L;
    }

    // ------------------------------------------------------------- drawing
    void text(gramsci::Graphics& g, const std::string& s, float x, float cy, float size, const Color& c) {
        g.setColor(c);
        drawTextCY(g, s, x, cy, textWidth(s, size) + 4.0f, size);
    }
    void centered(gramsci::Graphics& g, const std::string& s, const Rect& r, float size, const Color& c) {
        text(g, s, r.x + std::max(1.0f, (r.w - textWidth(s, size)) * 0.5f), r.y + r.h * 0.5f, size, c);
    }
    void button(gramsci::Graphics& g, const Rect& r, const std::string& label, bool on, float size = 9.0f) {
        g.setColor(on ? look_.button : look_.raised);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
        centered(g, label, r, size, on ? gramsci::theme::contrastInk(look_.button) : look_.text);
    }
    void slider(gramsci::Graphics& g, const Rect& r, float at, const Color& fill) {
        g.setColor(look_.well);
        g.fillRoundedRect(r.x, r.y + r.h * 0.5f - 3.0f, r.w, 6.0f, 3.0f);
        g.setColor(fill);
        g.fillRoundedRect(r.x, r.y + r.h * 0.5f - 3.0f, std::max(6.0f, r.w * at), 6.0f, 3.0f);
        g.setColor(look_.text);
        g.fillEllipse(r.x + r.w * at - 6.0f, r.y + r.h * 0.5f - 6.0f, 12.0f, 12.0f);
    }
    void colorSlider(gramsci::Graphics& g, const Rect& r, float at, int channel) {
        const float ty = r.y + r.h * 0.5f - 3.0f;
        const int steps = 28;
        const float sw = r.w / static_cast<float>(steps);
        for (int s = 0; s < steps; ++s) {
            const float t = (static_cast<float>(s) + 0.5f) / static_cast<float>(steps);
            Color col;
            if (channel == 0) col = Color::fromHSB(t, 1.0f, 1.0f);
            else if (channel == 1) col = Color::fromHSB(hsb_[0], t, std::max(0.20f, hsb_[2]));
            else col = Color::fromHSB(hsb_[0], hsb_[1], t);
            g.setColor(col);
            g.fillRect(r.x + sw * static_cast<float>(s), ty, sw + 0.6f, 6.0f);
        }
        g.setColor(look_.border);
        g.strokeRoundedRect(r.x, ty, r.w, 6.0f, 3.0f, 1.0f);
        const Color cur = Color::fromHSB(hsb_[0], hsb_[1], hsb_[2]);
        const float cx = r.x + r.w * at;
        const float cy = r.y + r.h * 0.5f;
        g.setColor(cur);
        g.fillEllipse(cx - 6.0f, cy - 6.0f, 12.0f, 12.0f);
        const float luma = 0.299f * cur.r + 0.587f * cur.g + 0.114f * cur.b;
        g.setColor(luma > 150.0f ? Color(24, 24, 28) : Color(248, 248, 250));
        g.strokeEllipse(cx - 6.0f, cy - 6.0f, 12.0f, 12.0f, 1.5f);
    }
    void wordmark(gramsci::Graphics& g, float x, float cy, float size) {
        const float prefix = textWidth("gr.", size);
        text(g, "gr.", x, cy, size, gramsci::theme::brandRed(look_.dark()));
        text(g, "config", x + prefix, cy, size, look_.text);
    }
    static std::string clipPath(const std::string& p, size_t maxLen = 46) {
        if (p.size() <= maxLen) return p;
        return "..." + p.substr(p.size() - (maxLen - 3));
    }

    // a swatch with its name; the dot marks a color chosen by the user
    void colorChip(gramsci::Graphics& g, const Rect& r, const char* name, const Color& color, bool sel, bool edited) {
        g.setColor(sel ? look_.raised : look_.well);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 3.0f);
        g.setColor(color);
        g.fillRoundedRect(r.x + 4.0f, r.y + 3.5f, 10.0f, 10.0f, 2.0f);
        g.setColor(look_.border);
        g.strokeRoundedRect(r.x + 4.0f, r.y + 3.5f, 10.0f, 10.0f, 2.0f, 1.0f);
        text(g, name, r.x + 17.0f, r.y + r.h * 0.5f, 8.5f, sel ? look_.text : look_.textDim);
        if (edited) {
            g.setColor(look_.accent);
            g.fillEllipse(r.x + r.w - 7.5f, r.y + r.h * 0.5f - 2.0f, 4.0f, 4.0f);
        }
        g.setColor(sel ? look_.accent : look_.border);
        g.strokeRoundedRect(r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, 3.0f, sel ? 2.0f : 1.0f);
    }

    void drawThemeTab(gramsci::Graphics& g, const Layout& L) {
        const std::string scheme = gramsci::theme::scheme(), global = gramsci::theme::global();
        text(g, "scheme", 12.0f, L.schemeY + 10.0f, 10.0f, look_.textDim);
        const char* const labels[3] = {"theme", "light", "dark"};
        for (int i = 0; i < 3; ++i)
            button(g, L.schemes[i], labels[i], i == 0 ? scheme.empty() : scheme == labels[i]);

        text(g, "theme", 12.0f, L.themeY + 5.0f, 10.0f, look_.textDim);
        const std::vector<std::string> names = themeNames();
        for (size_t i = 0; i < L.themes.size(); ++i) {
            const std::string name = i < names.size() ? names[i] : "custom";
            Theme t;
            const bool known = gramsci::theme::find(name, t, hdr.canvas);
            const Rect& r = L.themes[i];
            g.setColor(known ? t.surface : look_.well);
            g.fillRoundedRect(r.x, r.y, r.w, r.h, 3.0f);
            if (known) {
                g.setColor(t.accent);
                g.fillEllipse(r.x + 5.0f, r.y + r.h * 0.5f - 4.0f, 8.0f, 8.0f);
            }
            text(g, name, r.x + 17.0f, r.y + r.h * 0.5f, 8.5f, known ? t.text : look_.textDim);
            const bool chosen = global == name;
            g.setColor(chosen ? look_.accent : look_.border);
            g.strokeRoundedRect(r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f, 3.0f, chosen ? 2.0f : 1.0f);
        }

        text(g, "colors", 12.0f, L.colorY + 5.0f, 10.0f, look_.textDim);
        for (int i = 0; i < kRoles; ++i)
            colorChip(g, L.roles[static_cast<size_t>(i)], roleName(i), roleColor(look_, i), i == role_,
                      custom_active_ && colors_.count(roleName(i)) > 0);
        text(g, "balloons (same in every theme)", 12.0f, L.balloonY + 5.0f, 10.0f, look_.textDim);
        for (int i = 0; i < kBalloons; ++i)
            colorChip(g, L.balloons[static_cast<size_t>(i)], gramsci::theme::balloonKindName(i), balloon_look_[i],
                      kRoles + i == role_, !gramsci::theme::balloonSetting(i).empty());

        const Color current = selectedColor();
        const float barCy = L.roleBar.y + L.roleBar.h * 0.5f;
        g.setColor(current);
        g.fillRoundedRect(L.roleBar.x + 2.0f, L.roleBar.y + 3.0f, 16.0f, 16.0f, 3.0f);
        g.setColor(look_.border);
        g.strokeRoundedRect(L.roleBar.x + 2.0f, L.roleBar.y + 3.0f, 16.0f, 16.0f, 3.0f, 1.0f);
        const std::string selected = role_ < kRoles
            ? std::string(roleName(role_)) + " - " + roleHint(role_)
            : std::string(gramsci::theme::balloonKindName(role_ - kRoles)) + " - balloon";
        text(g, selected, L.roleBar.x + 24.0f, barCy, 9.0f, look_.text);
        text(g, current.toHex(), L.roleReset.x - 56.0f, barCy, 9.0f, look_.textDim);
        const bool canResetRole = role_ < kRoles ? custom_active_ && colors_.count(roleName(role_)) > 0
                                                 : !gramsci::theme::balloonSetting(role_ - kRoles).empty();
        g.setColor(canResetRole ? look_.raised : look_.well);
        g.fillRoundedRect(L.roleReset.x, L.roleReset.y, L.roleReset.w, L.roleReset.h, 3.0f);
        centered(g, "auto", L.roleReset, 8.5f, canResetRole ? look_.text : look_.textDim);

        const char* const hsb[3] = {"hue", "saturation", "brightness"};
        for (int i = 0; i < 3; ++i) {
            const Rect& r = L.sliders[i];
            text(g, hsb[i], 12.0f, r.y + r.h * 0.5f, 9.0f, look_.textDim);
            colorSlider(g, r, hsb_[i], i);
        }
    }

    void drawPathsTab(gramsci::Graphics& g, const Layout& L) {
        const auto entries = pathEntries();
        const float m = 12.0f, inner = kWidth - 2.0f * m;
        for (size_t i = 0; i < entries.size(); ++i) {
            const float y = 42.0f + 68.0f * static_cast<float>(i);
            g.setColor(look_.surface2);
            g.fillRoundedRect(m, y, inner, 58.0f, 5.0f);
            g.setColor(look_.border);
            g.strokeRoundedRect(m, y, inner, 58.0f, 5.0f, 1.0f);
            text(g, entries[i].label, m + 10.0f, y + 17.0f, 10.0f, look_.text);
            text(g, clipPath(entries[i].displayPath, 44), m + 10.0f, y + 39.0f, 8.5f, look_.textDim);
            button(g, L.pathOpen[i], "open", false, 8.5f);
        }
        text(g, "Env overrides: GRAMSCI_SETTINGS and GR_AGENT_HOME", m, 404.0f, 8.5f, look_.textDim);
    }

    void drawConfigTab(gramsci::Graphics& g, const Layout& L) {
        const float fps = gramsci::theme::globalFps();
        text(g, "redraw fps", 12.0f, L.fpsY + 9.0f, 10.0f, look_.textDim);
        slider(g, L.fps, std::clamp(fps / 60.0f, 0.0f, 1.0f), look_.slider);
        text(g, fps > 0.0f ? number(fps) : "own", L.fps.x + L.fps.w + 14.0f, L.fpsY + 9.0f, 10.0f, look_.text);
        const char* const fpsLabels[5] = {"own", "15", "24", "30", "60"};
        const float fpsVals[5] = {0.0f, 15.0f, 24.0f, 30.0f, 60.0f};
        for (int i = 0; i < 5; ++i) {
            const bool on = (i == 0 && fps <= 0.0f) || (i > 0 && std::fabs(fps - fpsVals[i]) < 0.5f);
            button(g, L.fpsPresets[i], fpsLabels[i], on, 8.5f);
        }

        text(g, "text size", 12.0f, L.sizeY + 9.0f, 10.0f, look_.textDim);
        button(g, L.minus, "-", false);
        button(g, L.plus, "+", false);
        const std::string size = number(std::round(gramsci::uiTextBoost()));
        centered(g, (gramsci::uiTextBoost() >= 0.0f ? "+" : "") + size, {118.0f, L.sizeY, 40.0f, 18.0f}, 10.0f, look_.text);
        button(g, L.sizeDefault, "default", gramsci::theme::textBoostSetting().empty(), 8.5f);

        text(g, "captions", 12.0f, L.capY + 9.0f, 10.0f, look_.textDim);
        button(g, L.capMinus, "-", false);
        button(g, L.capPlus, "+", false);
        centered(g, number(captionSize()), {118.0f, L.capY, 40.0f, 18.0f}, 10.0f, look_.text);
        const int side = std::max(1, captionSideIndex(gramsci::theme::captionPosSetting()));
        for (int i = 0; i < 4; ++i) button(g, L.capPos[i], captionSide(i + 1), side == i + 1, 8.5f);

        const float m = 12.0f, inner = kWidth - 2.0f * m;
        g.setColor(look_.surface2);
        g.fillRoundedRect(m, L.summaryY, inner, 132.0f, 6.0f);
        g.setColor(look_.border);
        g.strokeRoundedRect(m, L.summaryY, inner, 132.0f, 6.0f, 1.0f);
        text(g, "active global settings", m + 10.0f, L.summaryY + 18.0f, 10.0f, look_.text);
        const std::string gt = gramsci::theme::global(), gs = gramsci::theme::scheme();
        text(g, "theme:   " + (gt.empty() ? std::string("own") : gt), m + 10.0f, L.summaryY + 42.0f, 9.0f, look_.textDim);
        text(g, "scheme:  " + (gs.empty() ? std::string("theme") : gs), m + 10.0f, L.summaryY + 62.0f, 9.0f, look_.textDim);
        text(g, "fps:     " + (fps > 0.0f ? number(fps) : std::string("own")), m + 10.0f, L.summaryY + 82.0f, 9.0f, look_.textDim);
        text(g, "file:    " + clipPath(gramsci::theme::settingsPath(), 42), m + 10.0f, L.summaryY + 106.0f, 8.5f, look_.textDim);
    }

    void drawPrefsTab(gramsci::Graphics& g, const Layout& L) {
        const float m = 12.0f;
        text(g, "gr.agent defaults (config.json)", m, 36.0f, 9.5f, look_.text);

        text(g, "backend", m, L.backendY + 10.0f, 10.0f, look_.textDim);
        for (int i = 0; i < 6; ++i)
            button(g, L.backends[i], backendChoices()[i], agent_backend_ == backendChoices()[i], 8.5f);

        text(g, "target", m, L.targetY + 10.0f, 10.0f, look_.textDim);
        for (int i = 0; i < 3; ++i)
            button(g, L.targets[i], targetChoices()[i], agent_target_ == targetChoices()[i], 8.5f);

        text(g, "language", m, L.langY + 10.0f, 10.0f, look_.textDim);
        for (int i = 0; i < 4; ++i)
            button(g, L.langs[i], langChoices()[i], agent_lang_ == langChoices()[i], 8.5f);

        text(g, "libraries", m, L.libsY + 10.0f, 10.0f, look_.textDim);
        const bool hasGramsci = agent_libs_ == "default" || agent_libs_ == "gramsci" || agent_libs_ == "gramsci+else";
        const bool hasElse = agent_libs_ == "default" || agent_libs_ == "else" || agent_libs_ == "gramsci+else";
        const bool libOn[4] = {agent_libs_ == "default", agent_libs_ == "vanilla", hasGramsci, hasElse};
        for (int i = 0; i < 4; ++i)
            button(g, L.libs[i], libChoices()[i], libOn[i], 8.5f);

        text(g, "workbench", m, L.wbY + 10.0f, 10.0f, look_.textDim);
        button(g, L.workbench[0], "on", agent_workbench_ != "off", 8.5f);
        button(g, L.workbench[1], "off", agent_workbench_ == "off", 8.5f);

        button(g, L.agentSave, agent_dirty_ ? "save agent prefs *" : "save agent prefs", agent_dirty_, 9.0f);
        button(g, L.agentAbout, "about GRAMSCI", false, 9.0f);
        text(g, clipPath(agentConfigDir() + "/config.json", 50), m, L.wbY + 76.0f, 8.5f, look_.textDim);
    }

    void draw(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        g.setColor(expanded_ ? look_.surface : look_.well);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 6.0f);
        g.setColor(look_.border);
        g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 6.0f, 1.0f);
        if (!expanded_) {
            g.setColor(look_.text);
            g.drawLucideIcon("settings", 10.0f, h * 0.5f - 8.0f, 16.0f, 1.5f);
            wordmark(g, 34.0f, h * 0.5f, 12.0f);
            return;
        }
        const Layout L = layout();
        // Top-left close toggle shares exact rect of the closed badge
        g.setColor(look_.well);
        g.fillRoundedRect(L.close.x + 0.5f, L.close.y + 0.5f, L.close.w - 1.0f, L.close.h - 1.0f, 6.0f);
        g.setColor(look_.border);
        g.strokeRoundedRect(L.close.x + 0.5f, L.close.y + 0.5f, L.close.w - 1.0f, L.close.h - 1.0f, 6.0f, 1.0f);
        g.setColor(look_.text);
        g.drawLucideIcon("settings", 10.0f, kClosedH * 0.5f - 8.0f, 16.0f, 1.5f);
        wordmark(g, 34.0f, kClosedH * 0.5f, 12.0f);

        for (int i = 0; i < kTabs; ++i)
            button(g, L.tabs[i], tabName(i), tab_ == i, 8.5f);

        g.setColor(look_.surface2);
        g.fillRoundedRect(L.about.x, L.about.y, L.about.w, L.about.h, 4.0f);
        centered(g, "about", L.about, 8.5f, look_.accent);

        g.setColor(look_.grid);
        g.drawLine(1.0f, kClosedH, w - 1.0f, kClosedH, 1.0f);

        if (tab_ == 0) drawThemeTab(g, L);
        else if (tab_ == 1) drawPathsTab(g, L);
        else if (tab_ == 2) drawConfigTab(g, L);
        else drawPrefsTab(g, L);

        g.setColor(look_.grid);
        g.drawLine(1.0f, L.footY - 6.0f, w - 1.0f, L.footY - 6.0f, 1.0f);
        button(g, L.save, "save as default", false);
        button(g, L.reset, "reset", false);
        if (!note_.empty()) text(g, note_, L.reset.x + L.reset.w + 10.0f, L.footY + 11.0f, 8.0f, look_.textDim);
    }

    void syncSliders(bool roleChanged = false) {
        if (drag_ >= 0 && drag_ < 3) return;
        const Color c = selectedColor();
        if (roleChanged || c.s > 0.01f) hsb_[0] = c.h;
        hsb_[1] = c.s;
        hsb_[2] = c.v;
    }

    // ------------------------------------------------------------- mouse
    void dragTo(float x) {
        const Layout L = layout();
        if (drag_ == 3) {
            const float at = std::clamp((x - L.fps.x) / L.fps.w, 0.0f, 1.0f);
            chooseFps(std::round(at * 60.0f));
        } else if (drag_ >= 0) {
            const Rect& r = L.sliders[drag_];
            hsb_[drag_] = std::clamp((x - r.x) / r.w, 0.0f, 1.0f);
            const Color c = Color::fromHSB(hsb_[0], hsb_[1], hsb_[2]);
            if (role_ < kRoles) editColor(roleName(role_), c.toHex());
            else editBalloon(gramsci::theme::balloonKindName(role_ - kRoles), c.toHex());
        }
        repaint(gramsci::LAYER_ALL);
    }

    void mousePressed(float x, float y, int, int) {
        drag_ = -1;
        if (!expanded_) { setExpanded(true); return; }
        const Layout L = layout();
        note_.clear();
        if (L.close.has(x, y)) { setExpanded(false); return; }
        for (int i = 0; i < kTabs; ++i) {
            if (L.tabs[i].has(x, y)) {
                tab_ = i;
                if (tab_ == 1) findLibDir();
                if (tab_ == 3) loadAgentPrefs(false);
                repaint(gramsci::LAYER_ALL);
                return;
            }
        }
        if (L.about.has(x, y)) { queue("_about", "1"); return; }

        if (tab_ == 0) {
            for (int i = 0; i < 3; ++i)
                if (L.schemes[i].has(x, y)) chooseScheme(i == 0 ? "none" : i == 1 ? "light" : "dark");
            const std::vector<std::string> names = themeNames();
            for (size_t i = 0; i < L.themes.size(); ++i) {
                if (!L.themes[i].has(x, y)) continue;
                if (i < names.size()) chooseTheme(names[i]);
                else if (!colors_.empty()) chooseTheme("custom");
                else note_ = "pick a color below to start a custom theme";
            }
            for (int i = 0; i < kRoles; ++i)
                if (L.roles[static_cast<size_t>(i)].has(x, y)) { role_ = i; syncSliders(true); }
            for (int i = 0; i < kBalloons; ++i)
                if (L.balloons[static_cast<size_t>(i)].has(x, y)) { role_ = kRoles + i; syncSliders(true); }
            if (L.roleReset.has(x, y)) {
                if (role_ < kRoles) resetRole(roleName(role_));
                else editBalloon(gramsci::theme::balloonKindName(role_ - kRoles), "reset");
            }
            for (int i = 0; i < 3; ++i) {
                const Rect r = {L.sliders[i].x - 8.0f, L.sliders[i].y - 2.0f, L.sliders[i].w + 16.0f, L.sliders[i].h + 4.0f};
                if (r.has(x, y)) drag_ = i;
            }
            if (drag_ >= 0) dragTo(x);
        } else if (tab_ == 1) {
            const auto entries = pathEntries();
            for (size_t i = 0; i < entries.size(); ++i) {
                if (L.pathOpen[i].has(x, y)) {
                    if (entries[i].openDir.empty()) note_ = "folder not available";
                    else queue("_openpath", entries[i].openDir);
                }
            }
        } else if (tab_ == 2) {
            const float boost = std::round(gramsci::uiTextBoost());
            if (L.minus.has(x, y)) chooseTextSize(number(boost - 1.0f));
            if (L.plus.has(x, y)) chooseTextSize(number(boost + 1.0f));
            if (L.sizeDefault.has(x, y)) chooseTextSize("none");
            if (L.capMinus.has(x, y)) chooseCaptionSize(number(captionSize() - 1.0f));
            if (L.capPlus.has(x, y)) chooseCaptionSize(number(captionSize() + 1.0f));
            for (int i = 0; i < 4; ++i)
                if (L.capPos[i].has(x, y)) chooseCaptionPos(captionSide(i + 1));
            const float fpsVals[5] = {0.0f, 15.0f, 24.0f, 30.0f, 60.0f};
            for (int i = 0; i < 5; ++i)
                if (L.fpsPresets[i].has(x, y)) chooseFps(fpsVals[i]);
            const Rect fps = {L.fps.x - 8.0f, L.fps.y, L.fps.w + 16.0f, L.fps.h};
            if (fps.has(x, y)) { drag_ = 3; dragTo(x); }
        } else if (tab_ == 3) {
            for (int i = 0; i < 6; ++i)
                if (L.backends[i].has(x, y)) { agent_backend_ = backendChoices()[i]; agent_dirty_ = true; }
            for (int i = 0; i < 3; ++i)
                if (L.targets[i].has(x, y)) { agent_target_ = targetChoices()[i]; agent_dirty_ = true; }
            for (int i = 0; i < 4; ++i)
                if (L.langs[i].has(x, y)) { agent_lang_ = langChoices()[i]; agent_dirty_ = true; }
            for (int i = 0; i < 4; ++i) {
                if (!L.libs[i].has(x, y)) continue;
                if (i < 2) {
                    agent_libs_ = libChoices()[i];
                } else {
                    bool gOn = agent_libs_ == "default" || agent_libs_ == "gramsci" || agent_libs_ == "gramsci+else";
                    bool eOn = agent_libs_ == "default" || agent_libs_ == "else" || agent_libs_ == "gramsci+else";
                    if (i == 2) gOn = !gOn;
                    else eOn = !eOn;
                    agent_libs_ = (gOn && eOn) ? "default" : gOn ? "gramsci" : eOn ? "else" : "vanilla";
                }
                agent_dirty_ = true;
            }
            if (L.workbench[0].has(x, y)) { agent_workbench_ = "on"; agent_dirty_ = true; }
            if (L.workbench[1].has(x, y)) { agent_workbench_ = "off"; agent_dirty_ = true; }
            if (L.agentSave.has(x, y)) saveAgentPrefs();
            if (L.agentAbout.has(x, y)) queue("_about", "1");
        }

        if (L.save.has(x, y)) saveDefault();
        if (L.reset.has(x, y)) reset();
        repaint(gramsci::LAYER_ALL);
    }

    void mouseDragged(float x, float, float, float, int) {
        if (drag_ >= 0) dragTo(x);
    }

    void mouseReleased(float, float, int) {
        drag_ = -1;
        syncSliders(false);
    }

    // ------------------------------------------------------------- messages
    void report() {
        auto out = [&](const char* key, const std::string& words) {
            std::vector<t_atom> a = atomsOf(words);
            outletAnything(0, gensym(key), static_cast<int>(a.size()), a.data());
        };
        const std::string theme = gramsci::theme::global(), scheme = gramsci::theme::scheme(),
                          size = gramsci::theme::textBoostSetting();
        out("textsize", size.empty() ? "none" : number(std::strtof(size.c_str(), nullptr)));
        out("fps", gramsci::theme::globalFps() > 0.0f ? number(gramsci::theme::globalFps()) : "none");
        out("scheme", scheme.empty() ? "none" : scheme);
        out("theme", theme.empty() ? "none" : theme);
        for (int i = 0; i < kBalloons; ++i) {       // only the balloon colors that were changed
            const std::string color = gramsci::theme::balloonSetting(i);
            if (!color.empty()) out("balloon", std::string(gramsci::theme::balloonKindName(i)) + " " + color);
        }
    }

    void onBang(int) { report(); }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        const std::string value = gramsci::atomsToText(argc, argv);
        const float v = argc > 0 && argv[0].a_type == A_FLOAT ? atom_getfloat(argv) : 0.0f;
        if (sel == "expand" || sel == "open" || sel == "expanded") setExpanded(argc == 0 || v != 0.0f);
        else if (sel == "about") queue("_about", "1");
        else if (sel == "save") saveDefault();
        else if (sel == "saveagent") saveAgentPrefs();
        else if (sel == "reset") reset();
        else if (argc < 1) return false;
        else if (sel == "tab") {
            if (argv[0].a_type == A_FLOAT) tab_ = std::clamp(static_cast<int>(v), 0, kTabs - 1);
            else {
                const int idx = tabIndex(value);
                if (idx >= 0) tab_ = idx;
                else { pd_error(this, "gr.config: unknown tab '%s'", value.c_str()); return false; }
            }
            if (tab_ == 1) findLibDir();
            if (tab_ == 3) loadAgentPrefs(false);
        } else if (sel == "theme") chooseTheme(value);
        else if (sel == "scheme") chooseScheme(value);
        else if (sel == "fps") chooseFps(argv[0].a_type == A_FLOAT ? v : 0.0f);
        else if (sel == "textsize") chooseTextSize(value);
        else if (sel == "captionsize") chooseCaptionSize(value);
        else if (sel == "captionpos") chooseCaptionPos(value);
        else if (sel == "color" && argc >= 2) {
            editColor(gramsci::atomsToText(1, argv), gramsci::atomsToText(argc - 1, argv + 1));
        } else if (sel == "balloon" && argc >= 2) {
            editBalloon(gramsci::atomsToText(1, argv), gramsci::atomsToText(argc - 1, argv + 1));
        } else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        if (!setParam(s->s_name, argc, argv)) pd_error(this, "gr.config: no method for '%s'", s->s_name);
    }

    void saveState(StateWriter& w) {
        if (!colors_.empty()) w.msg("set", Atoms().s("define").words(customSpec()));
        if (!theme_.empty()) w.msg("set", Atoms().s("theme").s(theme_));
        if (!scheme_.empty()) w.msg("set", Atoms().s("scheme").s(scheme_));
        if (fps_ >= 0.0f) w.msg("set", Atoms().s("fps").f(fps_));
        if (!textsize_.empty()) w.msg("set", Atoms().s("textsize").words(textsize_));
        if (!captionsize_.empty()) w.msg("set", Atoms().s("captionsize").words(captionsize_));
        if (!captionpos_.empty()) w.msg("set", Atoms().s("captionpos").words(captionpos_));
        for (const auto& c : balloons_) w.msg("set", Atoms().s("balloon").s(c.first).s(c.second));
    }

    void restoreState(const char* selector, int argc, t_atom* argv) {
        if (std::string(selector) != "set" || argc < 2 || argv[0].a_type != A_SYMBOL) return;
        const std::string key = atom_getsymbol(argv)->s_name;
        const std::string value = gramsci::atomsToText(argc - 1, argv + 1);
        if (key == "theme") theme_ = value;
        else if (key == "scheme") scheme_ = value;
        else if (key == "fps") fps_ = atom_getfloat(argv + 1);
        else if (key == "textsize") textsize_ = value;
        else if (key == "captionsize") captionsize_ = value;
        else if (key == "captionpos") captionpos_ = value;
        else if (key == "balloon") {
            std::istringstream in(value);
            std::string kind, color;
            if (in >> kind >> color && gramsci::theme::balloonKindIndex(kind) >= 0) balloons_[kind] = color;
        }
        else if (key == "define") {
            std::istringstream in(value);
            std::string word, v;
            colors_.clear();
            while (in >> word >> v)
                if (word == "parent") custom_base_ = v;
                else colors_[word] = v;
        }
    }

    void applyAll() {
        if (!colors_.empty()) queue("define", "custom " + customSpec());
        if (!theme_.empty()) queue("theme", theme_);
        if (!scheme_.empty()) queue("scheme", scheme_);
        if (fps_ >= 0.0f) queue("fps", fps_ > 0.0f ? number(fps_) : "none");
        if (!textsize_.empty()) queue("textsize", textsize_);
        if (!captionsize_.empty()) queue("captionsize", captionsize_);
        if (!captionpos_.empty()) queue("captionpos", captionpos_);
        for (const auto& c : balloons_) queue("balloon", c.first + " " + c.second);
    }

    static void loadbangMethod(PxSettings* x, t_floatarg action) {
        if (static_cast<int>(action) != 0) return;      // LB_LOAD
        gramsci::StateLock lk(x->stateMutex());
        x->applyAll();
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Settings for all gr.* objects");
        b.addText("Theme (name or none)", "global_theme", theme_.empty() ? "none" : theme_.c_str());
        b.addCombo("Scheme", "global_scheme", scheme_ == "light" ? 1 : scheme_ == "dark" ? 2 : 0, {"theme", "light", "dark"});
        b.addInt("Redraw fps (0 = own)", "global_fps", fps_ < 0.0f ? 0 : static_cast<int>(fps_), 0, 120);
        b.addInt("Text size (points added)", "global_textsize", static_cast<int>(std::round(gramsci::uiTextBoost())), -2, 6);

        b.addInt("Caption size", "global_captionsize", static_cast<int>(captionSize()), 6, 24);
        b.addCombo("Caption position", "global_captionpos",
                   std::max(0, captionSideIndex(gramsci::theme::captionPosSetting()) - 1), {"top", "bottom", "left", "right"});

        b.section("Panel");
        b.addBool("Open", "expanded", expanded_);
        b.addCombo("Tab", "tab", tab_, {"theme", "paths", "config", "prefs"});
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || argc < 1) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        const float v = argv[0].a_type == A_FLOAT ? atom_getfloat(argv) : 0.0f;
        const std::string value = gramsci::atomsToText(argc, argv);
        if (m == "global_captionsize") {
            if (static_cast<int>(v) != static_cast<int>(captionSize())) chooseCaptionSize(value);
        } else if (m == "global_captionpos") {
            const int i = static_cast<int>(v);
            if (i != std::max(0, captionSideIndex(gramsci::theme::captionPosSetting()) - 1)) chooseCaptionPos(captionSide(i + 1));
        } else if (m == "global_theme") {
            if (value != (theme_.empty() ? "none" : theme_)) chooseTheme(value);
        } else if (m == "global_scheme") {
            const int now = scheme_ == "light" ? 1 : scheme_ == "dark" ? 2 : 0;
            if (static_cast<int>(v) != now) chooseScheme(v == 1.0f ? "light" : v == 2.0f ? "dark" : "none");
        } else if (m == "global_fps") {
            if (v != (fps_ < 0.0f ? 0.0f : fps_)) chooseFps(v);
        } else if (m == "global_textsize") {
            if (v != std::round(gramsci::uiTextBoost())) chooseTextSize(number(v));
        } else if (m == "expanded") {
            setExpanded(v != 0.0f);
        } else if (m == "tab") {
            tab_ = std::clamp(static_cast<int>(v), 0, kTabs - 1);
            if (tab_ == 1) findLibDir();
            if (tab_ == 3) loadAgentPrefs(false);
        }
        repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2econfig(void) {
    static bool done = false;
    if (done) return;
    done = true;
    PxSettings::registerClass("gr.config");
    PxSettings::registerAlias("gr.amsci");
    class_addmethod(PxSettings::pdClass(), reinterpret_cast<t_method>(&PxSettings::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}

extern "C" void setup_gr0x2eamsci(void) {
    setup_gr0x2econfig();
}
