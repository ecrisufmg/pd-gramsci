/**
 * @file preset.cpp
 * @brief gr.preset - stores and recalls the state of the gr.* objects of a patch
 *
 * Views:
 *  - tiles (default): a grid of squares, one per preset (empty, stored, active), with the name on hover
 *  - list: numbered and named rows with scrolling
 * Click recalls, Shift+click stores, Option(Alt)+click clears.
 * Presets are numbered from 0, as are the other indices used here (automatic keys, positions of objects
 * and subpatches).
 *
 * Outlets, left to right:
 *  0 include: never sends; connected objects (or subpatches and abstractions) restrict the presets to them
 *  1 number of the recalled preset
 *  2 number of the stored preset
 *  3 exclude: never sends; connected objects are left out
 * Without connections to outlet 0, every object of the same canvas takes part, except those wired to the
 * inlet or to outlets 1 and 2 (they select or show presets).
 *
 * Objects are reached with the Pd message `gr-preset` (see gramsci.hpp), so any external can take part.
 * Unlike the other gr.* objects, gr.preset has "keep" on by default: saving the patch writes every preset
 * (number, name and values) into the .pd file; @keep 0 leaves them out. Presets can also be written to
 * and read from text files. Each stored value is kept as the message that sets it, which leaves room for
 * interpolation.
 */

#include "gramsci.hpp"
#include "gr_keymon.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

class GrPreset : public gramsci::Object<GrPreset> {
public:
    using Color = gramsci::Color;
    using Message = std::vector<t_atom>;          // atoms[0] is the selector
    struct Entry {
        std::string cls, key;                     // class and identity of the object
        int ordinal = 0;                          // position among the objects of that class when stored
        std::vector<Message> messages;
    };
    struct Preset {
        std::string name;
        std::vector<Entry> entries;
        bool has_color = false;
        Color color{};
    };
    // an object of the patch that provides the method `gr-preset`
    struct Target {
        t_gobj* object = nullptr;
        std::string cls, path, key;               // path: subpatches down to it ("" in our own canvas)
        int ordinal = 0;
        bool automatic = false;                   // key given by a gr.preset (not a user name)
        bool in_scope = false;
        std::string positional() const { return path + cls + ":" + std::to_string(ordinal); }
    };
    struct Wiring {
        std::set<t_gobj*> include, exclude, wired;
        bool restricted = false;
    };

    static constexpr int kReplyInlet = 50, kKeyInlet = 51, kKeynameInlet = 52;
    static constexpr int kInclude = 0, kRecalled = 1, kStored = 2, kExclude = 3;
    static constexpr int kNone = -1;              // no preset
    static constexpr int kMaxPreset = 99999;      // the highest preset number
    static constexpr float kPad = 6.0f, kListPad = 3.0f, kScrollW = 7.0f;
    static constexpr float kHeaderH = 17.0f;
    static constexpr int kMinPickerW = 176, kMinPickerH = 148;
    static constexpr double kHoverMs = 2500.0;
    static constexpr double kDblClickMs = 400.0;

    std::map<int, Preset> presets;
    int active = kNone;                           // last recalled or stored preset
    bool list_view = false;
    bool show_header = true;
    bool expanded = true;
    int expanded_h = 0;
    float tile_size = 20.0f, row_h = 18.0f;
    std::string file;
    bool dark = false;

    // exchange with the objects
    std::string reply_name;
    std::vector<Message> collected;
    std::string reply_key;
    bool reply_automatic = false, collecting = false;
    bool recalling = false;

    // interface
    int hover = kNone;                            // preset under the mouse
    int scroll = 0;                               // list view: first visible row, from 0
    int press_n = kNone, press_mods = 0, press_scroll = 0;
    float press_y = 0.0f;
    bool scrolling = false, thumb_drag = false;
    t_clock* hover_clock = nullptr;
    double last_press_t = -1e9;
    int last_press_n = kNone;

    // inline rename (list view)
    int editing_n = kNone;
    std::string edit_text;
    size_t caret = 0;
    bool keymon_on = false;
    t_clock* key_clock = nullptr;

    // per-preset color picker (Cmd/Ctrl+click)
    enum class PickerDrag { None, SvBox, HueBar };
    int picker_n = kNone;
    int picker_saved_w = 0, picker_saved_h = 0;
    float picker_hue = 0.0f, picker_sat = 0.7f, picker_val = 0.85f;
    PickerDrag picker_drag = PickerDrag::None;

    // interpolation and ramp
    bool interp_mode = false;
    float ramp_ms = 0.0f;
    t_clock* ramp_clock = nullptr;
    bool ramping = false;
    double ramp_start_t = 0.0;
    double ramp_dur_ms = 0.0;
    int ramp_target_n = kNone;
    Preset ramp_from, ramp_to, current_state;

    Color c_bg, c_header, c_empty, c_stored, c_active, c_text, c_on_active, c_border;

    ~GrPreset() {
        stopRenderWorker();     // before the members it draws from are destroyed
        if (keymon_on) gr_keymon::stop();
        if (ramp_clock) clock_free(ramp_clock);
        if (key_clock) clock_free(key_clock);
        if (hover_clock) clock_free(hover_clock);
    }

    // the presets go with the patch (core "keep" mechanism, on unless turned off)
    static constexpr bool keepsByDefault() { return true; }
    static constexpr bool storesPresets() { return true; }

    // ------------------------------------------------------------------ setup
    void setTheme(bool isDark) {
        dark = isDark;
        c_bg        = dark ? Color(30, 34, 44)     : Color(240, 242, 246);
        c_header    = dark ? Color(24, 27, 35)     : Color(228, 231, 238);
        c_empty     = dark ? Color(0x34, 0x37, 0x3D) : Color(0xDA, 0xDA, 0xDA);
        c_stored    = dark ? Color(0x7C, 0x83, 0x8E) : Color(0x8A, 0x8F, 0x96);
        c_active    = dark ? Color(0x4F, 0xA3, 0xE8) : Color(0x2F, 0x7E, 0xD0);
        c_text      = dark ? Color(0xEC, 0xEC, 0xEC) : Color(0x22, 0x22, 0x22);
        c_on_active = Color(0xFF, 0xFF, 0xFF);
        c_border    = dark ? Color(55, 62, 78)     : Color(195, 200, 210);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark        = t.dark();
        c_bg        = t.well;
        c_header    = t.surface;
        c_empty     = Color::lerp(t.well, t.border, 0.45f);
        c_stored    = Color::lerp(t.well, t.textDim, 0.75f);
        c_active    = t.accent;
        c_text      = t.text;
        c_on_active = t.onAccent;
        c_border    = t.border;
    }

    void setup(const gramsci::ArgParser& p) {
        list_view = p.getString("view", "tiles") == "list";
        show_header = p.getBool("header", true);
        expanded = !p.getBool("collapsed", false);
        tile_size = std::clamp(p.getFloat("tilesize", 20.0f), 8.0f, 100.0f);
        row_h = std::clamp(p.getFloat("rowheight", 18.0f), 12.0f, 60.0f);
        interp_mode = p.getBool("interp", false);
        ramp_ms = std::max(0.0f, p.getFloat("ramp", 0.0f));
        file = p.getText("file", "");

        const float hdrH = show_header ? kHeaderH : 0.0f;
        const float defW = list_view ? 180.0f : 200.0f;
        const float defH = (list_view ? 132.0f : 56.0f) + hdrH;
        const float initH = p.getFloat("height h", defH);
        expanded_h = static_cast<int>(std::max(initH, hdrH + 24.0f));
        setSize(p.getFloat("width w", defW), (show_header && !expanded) ? kHeaderH : initH);
        setResizable(true, 48, static_cast<int>(kHeaderH), false);

        setTheme(p.getBool("dark", false));
        useTheme(p);
        c_bg     = colorArg(p, "bg bgcolor", c_bg);
        c_empty  = colorArg(p, "empty emptycolor", c_empty);
        c_stored = colorArg(p, "stored storedcolor", c_stored);
        c_active = colorArg(p, "active activecolor accent", c_active);
        c_text   = colorArg(p, "textcolor fg", c_text);

        createInlets(1);
        createOutlets(4);
        char name[64];
        std::snprintf(name, sizeof name, "gr-preset-reply-%p", static_cast<void*>(this));
        reply_name = name;
        bindExtra(reply_name.c_str(), kReplyInlet);
        bindExtra("#key", kKeyInlet);
        bindExtra("#keyname", kKeynameInlet);
        hover_clock = clock_new(this, reinterpret_cast<t_method>(&GrPreset::onHoverTimeout));
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrPreset::onKeyPoll));
        ramp_clock = clock_new(this, reinterpret_cast<t_method>(&GrPreset::onRampTick));
        if (!file.empty()) readFile(file, true);    // a file that does not exist yet is not an error
    }

    // ------------------------------------------------------------------ the objects of the patch
    static bool isCanvas(t_gobj* g) { return std::string(class_getname(g->g_pd)) == "canvas"; }

    // objects connected to one outlet
    static void destinations(t_object* from, int outlet, std::set<t_gobj*>& into) {
        t_outlet* op = nullptr;
        t_outconnect* oc = obj_starttraverseoutlet(from, &op, outlet);
        while (oc) {
            t_object* dest = nullptr;
            t_inlet* in = nullptr;
            int which = 0;
            oc = obj_nexttraverseoutlet(oc, &dest, &in, &which);
            if (dest) into.insert(&dest->te_g);
        }
    }

    Wiring wiring() {
        Wiring w;
        t_canvas* c = canvas();
        if (!c) return w;
        destinations(&hdr.pd, kInclude, w.include);
        destinations(&hdr.pd, kExclude, w.exclude);
        destinations(&hdr.pd, kRecalled, w.wired);
        destinations(&hdr.pd, kStored, w.wired);
        for (t_gobj* g = c->gl_list; g; g = g->g_next) {
            t_object* o = pd_checkobject(&g->g_pd);
            if (!o || o == &hdr.pd) continue;
            for (int k = 0, n = obj_noutlets(o); k < n; ++k) {
                std::set<t_gobj*> to;
                destinations(o, k, to);
                if (to.count(&hdr.pd.te_g)) w.wired.insert(g);
            }
        }
        w.restricted = !w.include.empty();
        return w;
    }

    // every participating object of the canvas and of its subpatches, flagged when the wiring selects it
    void walk(t_canvas* c, const std::string& path, bool selected, bool excluded, const Wiring& w,
              std::vector<Target>& out) {
        std::map<std::string, int> ordinals, canvases;
        t_symbol* method = gensym("gr-preset");
        for (t_gobj* g = c->gl_list; g; g = g->g_next) {
            if (g == &hdr.pd.te_g) continue;
            const bool top = path.empty();
            const bool out_here = excluded || (top && w.exclude.count(g));
            const bool in_here = selected || (top && w.include.count(g));
            if (isCanvas(g)) {
                t_canvas* sub = reinterpret_cast<t_canvas*>(g);
                const std::string name = sub->gl_name ? sub->gl_name->s_name : "canvas";
                const int n = canvases[name]++;
                walk(sub, path + name + ":" + std::to_string(n) + "/", in_here, out_here, w, out);
            } else if (zgetfn(&g->g_pd, method)) {
                Target t;
                t.object = g;
                t.cls = class_getname(g->g_pd);
                t.path = path;
                t.ordinal = ordinals[t.cls]++;
                t.in_scope = !out_here && (w.restricted ? in_here : (top && !w.wired.count(g)));
                out.push_back(std::move(t));
            }
        }
    }

    std::vector<Target> scan() {
        std::vector<Target> out;
        if (canvas()) walk(canvas(), "", false, false, wiring(), out);
        return out;
    }

    // an object may have been deleted by what an output did
    static bool inCanvas(t_canvas* c, const t_gobj* wanted) {
        for (t_gobj* g = c->gl_list; g; g = g->g_next)
            if (g == wanted || (isCanvas(g) && inCanvas(reinterpret_cast<t_canvas*>(g), wanted))) return true;
        return false;
    }
    bool alive(const t_gobj* g) const { return canvas() && inCanvas(canvas(), g); }

    void send(t_gobj* to, const char* what, const t_atom* args = nullptr, int n = 0) {
        std::vector<t_atom> a(static_cast<size_t>(n) + 1);
        SETSYMBOL(&a[0], gensym(what));
        for (int i = 0; i < n; ++i) a[static_cast<size_t>(i) + 1] = args[i];
        pd_typedmess(&to->g_pd, gensym("gr-preset"), n + 1, a.data());
    }

    void sendSymbol(t_gobj* to, const char* what, const std::string& value) {
        t_atom a;
        SETSYMBOL(&a, gensym(value.c_str()));
        send(to, what, &a, 1);
    }

    std::vector<Message> query(t_gobj* o) {
        collected.clear();
        collecting = true;
        sendSymbol(o, "get", reply_name);
        collecting = false;
        std::vector<Message> out;
        out.swap(collected);
        return out;
    }

    void queryKey(Target& t) {
        reply_key.clear();
        sendSymbol(t.object, "key", reply_name);
        t.key.clear();
        t.automatic = false;
        if (t.path.empty()) {
            t.key = reply_key;
            t.automatic = reply_automatic && !reply_key.empty();
        } else {            // inside a subpatch or abstraction only user names are kept; else the position
            t.key = reply_key.empty() || reply_automatic ? t.positional() : t.path + reply_key;
        }
    }

    // classes that changed name: stored entries follow the new one, objects keep the keys saved with them
    static constexpr const char* kRenamed[][2] = {
        {"gr.amsci", "gr.config"},
        {"gr.pan2d_ctl", "gr.spat.2d"},
        {"gr.spat.amb.enc~", "gr.amb.enc~"},
        {"gr.spat.amb.dec~", "gr.amb.dec~"},
        {"gr.spat.amb.dec.binaural~", "gr.amb.binaural~"},
        {"gr.spat.amb.binaural~", "gr.amb.binaural~"},
        {"gr.amb.dec.binaural~", "gr.amb.binaural~"},
        {"gr.spat.amb.rot~", "gr.amb.rot~"},
        {"gr.spat.amb.mic~", "gr.amb.mic~"},
        {"gr.spat.amb.fx~", "gr.amb.manipulate~"},
        {"gr.amb.fx~", "gr.amb.manipulate~"},
        {"gr.spat.amb.toFX~", "gr.amb.tofx~"},
        {"gr.amb.toFX~", "gr.amb.tofx~"},
        {"gr.spat.amb.fromFX~", "gr.amb.fromfx~"},
        {"gr.amb.fromFX~", "gr.amb.fromfx~"},
        {"gr.spat.amb.conv~", "gr.amb.conv~"},
        {"gr.spat.amb.spectral~", "gr.amb.spectral~"},
        {"gr.spat.fdn.reverb~", "gr.amb.fdnreverb~"},
        {"gr.fdn.reverb~", "gr.amb.fdnreverb~"},
        {"gr.spat.amb.enc.sustain~", "gr.amb.sustain~"},
        {"gr.sustenc~", "gr.amb.sustain~"},
        {"gr.spat.bufgrain~", "gr.amb.bufgrain~"},
    };

    static bool isAutoKey(const Entry& e) {
        auto automatic = [&](const std::string& cls) {
            const std::string prefix = cls + "-";
            if (e.key.size() <= prefix.size() || e.key.compare(0, prefix.size(), prefix) != 0) return false;
            return e.key.find_first_not_of("0123456789", prefix.size()) == std::string::npos;
        };
        if (automatic(e.cls)) return true;
        for (const auto& r : kRenamed)
            if (e.cls == r[1] && automatic(r[0])) return true;
        return false;
    }

    void assignKey(Target& t, const std::string& key) {
        sendSymbol(t.object, "assign", key);
        queryKey(t);
    }

    // Objects without keys of a class in which none has one (patch not saved after storing, box typed again,
    // preset file brought from another patch) take the stored keys by their position.
    void adopt(std::vector<Target>& targets, int first) {
        std::set<std::string> keyed_classes, used;
        for (const auto& t : targets)
            if (t.path.empty() && !t.key.empty()) {
                keyed_classes.insert(t.cls);
                used.insert(t.key);
            }
        auto from = [&](const Preset& p) {
            for (const auto& e : p.entries) {
                if (keyed_classes.count(e.cls) || used.count(e.key) || !isAutoKey(e)) continue;
                for (auto& t : targets) {
                    if (!t.path.empty() || !t.key.empty() || t.cls != e.cls || t.ordinal != e.ordinal) continue;
                    assignKey(t, e.key);
                    if (!t.key.empty()) used.insert(t.key);
                    break;
                }
            }
        };
        const auto it = presets.find(first);
        if (it != presets.end()) from(it->second);
        for (const auto& [n, p] : presets) from(p);
    }

    std::vector<Target> identified(int first) {
        std::vector<Target> targets = scan();
        for (auto& t : targets) queryKey(t);
        adopt(targets, first);
        return targets;
    }

    static bool matches(const Target& t, const Entry& e) {
        if (t.cls != e.cls) return false;
        return t.key.empty() ? e.key == t.positional() : e.key == t.key;
    }

    // ------------------------------------------------------------------ store, recall, clear
    int firstEmpty() const {
        int n = 0;
        while (presets.count(n)) ++n;
        return n;
    }

    int findName(const std::string& name) const {
        for (const auto& [n, p] : presets)
            if (p.name == name) return n;
        return kNone;
    }

    // keys held by objects or by any preset, so that a new one is never reused
    std::string newKey(const std::string& cls, const std::vector<Target>& targets) const {
        std::set<std::string> used;
        for (const auto& t : targets) used.insert(t.key);
        for (const auto& [n, p] : presets)
            for (const auto& e : p.entries) used.insert(e.key);
        int i = 0;
        while (used.count(cls + "-" + std::to_string(i))) ++i;
        return cls + "-" + std::to_string(i);
    }

    // a number sent as a float: the fraction is dropped
    static int toNumber(float f) {
        return f > -1.0e9f && f < 1.0e9f ? static_cast<int>(std::floor(f)) : kNone;
    }

    // n = kNone: the first empty preset
    void store(int n, const std::string& name) {
        if (n < 0) n = firstEmpty();
        if (n > kMaxPreset) {
            pd_error(this, "gr.preset: preset numbers go up to %d", kMaxPreset);
            return;
        }
        std::vector<Target> targets = identified(n);
        Preset p;
        const auto old = presets.find(n);
        p.name = !name.empty() || old == presets.end() ? name : old->second.name;
        std::set<std::string> seen, stored;
        for (auto& t : targets) {
            // a copy of an object carries the same automatic key: it gets one of its own
            const bool copy = t.automatic && !seen.insert(t.key).second;
            if (!t.in_scope) continue;
            Entry e;
            e.messages = query(t.object);
            if (e.messages.empty()) continue;
            if (t.path.empty() && (t.key.empty() || copy)) {
                const std::string key = newKey(t.cls, targets);
                assignKey(t, key);
                if (t.automatic) seen.insert(t.key);
            }
            e.cls = t.cls;
            e.ordinal = t.ordinal;
            e.key = t.key.empty() ? t.positional() : t.key;     // without `assign`: by position
            if (!stored.insert(e.cls + " " + e.key).second) continue;     // same user name: the first one
            p.entries.push_back(std::move(e));
        }
        if (p.entries.empty()) {
            pd_error(this, "gr.preset: nothing to store (no object with a state in the scope of this preset)");
            return;
        }
        presets[n] = std::move(p);
        current_state = presets[n];
        active = n;
        showRow(n);
        changed();
        outletFloat(kStored, static_cast<float>(n));
    }

    static bool isDiscreteClass(const std::string& cls) {
        return cls == "gr.toggle" || cls == "gr.tgl" || cls == "gr.radio" || cls == "gr.tab" ||
               cls == "gr.ddmenu" || cls == "gr.button" || cls == "gr.checkbox" ||
               cls == "gr.piano" || cls == "gr.mtx.step";
    }

    Preset captureState(int first) {
        Preset p;
        std::vector<Target> targets = identified(first);
        std::set<std::string> seen, stored;
        for (auto& t : targets) {
            const bool copy = t.automatic && !seen.insert(t.key).second;
            if (!t.in_scope) continue;
            Entry e;
            e.messages = query(t.object);
            if (e.messages.empty()) continue;
            if (t.path.empty() && (t.key.empty() || copy)) {
                const std::string key = newKey(t.cls, targets);
                assignKey(t, key);
                if (t.automatic) seen.insert(t.key);
            }
            e.cls = t.cls;
            e.ordinal = t.ordinal;
            e.key = t.key.empty() ? t.positional() : t.key;
            if (!stored.insert(e.cls + " " + e.key).second) continue;
            p.entries.push_back(std::move(e));
        }
        return p;
    }

    void stopRamp() {
        if (ramping) {
            ramping = false;
            if (ramp_clock) clock_unset(ramp_clock);
        }
    }

    void applyInterpolated(const Preset& a, const Preset& b, float t) {
        if (recalling) return;
        t = std::clamp(t, 0.0f, 1.0f);
        recalling = true;
        std::vector<Target> targets = identified(active >= 0 ? active : 0);
        Preset blended;
        std::vector<std::pair<t_gobj*, Entry>> hits;
        for (const auto& tg : targets) {
            if (!tg.in_scope) continue;
            const Entry* eA = nullptr;
            const Entry* eB = nullptr;
            for (const auto& e : a.entries) if (matches(tg, e)) { eA = &e; break; }
            for (const auto& e : b.entries) if (matches(tg, e)) { eB = &e; break; }
            if (!eA && !eB) continue;
            Entry out;
            out.cls = tg.cls;
            out.ordinal = tg.ordinal;
            out.key = tg.key.empty() ? tg.positional() : tg.key;
            if (eA && eB) {
                const bool discrete = isDiscreteClass(tg.cls);
                const bool sameCount = eA->messages.size() == eB->messages.size();
                if (sameCount) {
                    for (size_t mi = 0; mi < eA->messages.size(); ++mi) {
                        const auto& mA = eA->messages[mi];
                        const auto& mB = eB->messages[mi];
                        if (!discrete && mA.size() == mB.size() && !mA.empty() &&
                            mA[0].a_type == A_SYMBOL && mB[0].a_type == A_SYMBOL &&
                            atom_getsymbol(const_cast<t_atom*>(&mA[0])) == atom_getsymbol(const_cast<t_atom*>(&mB[0]))) {
                            std::vector<t_atom> msg(mA.size());
                            msg[0] = mA[0];
                            for (size_t k = 1; k < mA.size(); ++k) {
                                if (mA[k].a_type == A_FLOAT && mB[k].a_type == A_FLOAT) {
                                    const float va = atom_getfloat(const_cast<t_atom*>(&mA[k]));
                                    const float vb = atom_getfloat(const_cast<t_atom*>(&mB[k]));
                                    SETFLOAT(&msg[k], va + t * (vb - va));
                                } else {
                                    msg[k] = (t < 0.5f) ? mA[k] : mB[k];
                                }
                            }
                            out.messages.push_back(std::move(msg));
                        } else {
                            out.messages.push_back(t < 0.5f ? mA : mB);
                        }
                    }
                } else {
                    out.messages = (t < 0.5f) ? eA->messages : eB->messages;
                }
            } else if (eA && t < 0.5f) {
                out.messages = eA->messages;
            } else if (eB && t >= 0.5f) {
                out.messages = eB->messages;
            } else {
                continue;
            }
            blended.entries.push_back(out);
            hits.push_back({tg.object, std::move(out)});
        }
        for (const auto& [object, entry] : hits) {
            if (!alive(object)) continue;
            send(object, "begin");
            for (const auto& m : entry.messages) send(object, "set", m.data(), static_cast<int>(m.size()));
            send(object, "end");
        }
        for (const auto& [object, entry] : hits)
            if (alive(object)) send(object, "output");
        current_state = std::move(blended);
        recalling = false;
    }

    void startRamp(int n, float ms) {
        if (ms <= 0.0f) {
            stopRamp();
            recall(n);
            return;
        }
        const auto it = presets.find(n);
        if (it == presets.end()) {
            pd_error(this, "gr.preset: there is no preset %d", n);
            return;
        }
        stopRamp();
        if (!current_state.entries.empty()) {
            ramp_from = current_state;
        } else if (active >= 0 && presets.count(active)) {
            ramp_from = presets[active];
        } else {
            ramp_from = captureState(n);
        }
        ramp_to = it->second;
        ramp_target_n = n;
        ramp_dur_ms = static_cast<double>(ms);
        ramp_start_t = clock_getlogicaltime();
        ramping = true;
        clock_delay(ramp_clock, 0.0);
    }

    static void onRampTick(GrPreset* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->ramping) return;
        const double elapsed = clock_gettimesince(self->ramp_start_t);
        const double t = self->ramp_dur_ms > 0.0 ? (elapsed / self->ramp_dur_ms) : 1.0;
        if (t >= 1.0) {
            self->ramping = false;
            self->recall(self->ramp_target_n);
            return;
        }
        self->applyInterpolated(self->ramp_from, self->ramp_to, static_cast<float>(t));
        clock_delay(self->ramp_clock, 16.0);
    }

    void interpPair(int a, int b, float t) {
        stopRamp();
        const auto itA = presets.find(a);
        const auto itB = presets.find(b);
        if (itA == presets.end()) { pd_error(this, "gr.preset: there is no preset %d", a); return; }
        if (itB == presets.end()) { pd_error(this, "gr.preset: there is no preset %d", b); return; }
        if (t <= 0.0f) { recall(a); return; }
        if (t >= 1.0f) { recall(b); return; }
        applyInterpolated(itA->second, itB->second, t);
    }

    void recall(int n) {
        // what a recall sends may come back here (a menu or a number box wired to the inlet)
        if (recalling) return;
        const auto it = presets.find(n);
        if (it == presets.end()) {
            pd_error(this, "gr.preset: there is no preset %d", n);
            return;
        }
        const Preset p = it->second;         // outputs may store or clear presets
        recalling = true;
        std::vector<Target> targets = identified(n);
        std::vector<std::pair<t_gobj*, const Entry*>> hits;
        for (const auto& t : targets) {
            if (!t.in_scope) continue;
            for (const auto& e : p.entries)
                if (matches(t, e)) {
                    hits.push_back({t.object, &e});
                    break;
                }
        }
        // every object first takes its state, then all of them send, so that none reads an old value
        for (const auto& [object, entry] : hits) {
            if (!alive(object)) continue;
            send(object, "begin");
            for (const auto& m : entry->messages) send(object, "set", m.data(), static_cast<int>(m.size()));
            send(object, "end");
        }
        current_state = p;
        active = n;
        showRow(n);
        repaint(gramsci::LAYER_MAIN);
        for (const auto& [object, entry] : hits)
            if (alive(object)) send(object, "output");
        outletFloat(kRecalled, static_cast<float>(n));
        recalling = false;
    }

    void recallName(const std::string& name) {
        const int n = findName(name);
        if (n >= 0) recall(n);
        else pd_error(this, "gr.preset: there is no preset named \"%s\"", name.c_str());
    }

    // a preset given by number or by name; kNone (with an error) when there is none
    int presetArgument(int argc, const t_atom* argv) {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) {
            const int n = toNumber(atom_getfloat(const_cast<t_atom*>(argv)));
            if (presets.count(n)) return n;
            pd_error(this, "gr.preset: there is no preset %d", n);
        } else if (argc >= 1) {
            const std::string name = gramsci::atomsToText(argc, argv);
            const int n = findName(name);
            if (n >= 0) return n;
            pd_error(this, "gr.preset: there is no preset named \"%s\"", name.c_str());
        } else {
            pd_error(this, "gr.preset: a preset number or name is missing");
        }
        return kNone;
    }

    void clearPreset(int n) {
        if (!presets.erase(n)) return;
        if (active == n) active = kNone;
        changed();
    }

    void clearAll() {
        if (presets.empty()) return;
        presets.clear();
        active = kNone;
        scroll = 0;
        changed();
    }

    // the presets changed: redraw and, when they are saved with the patch, mark it as modified
    void changed() {
        clampScroll();
        repaint(gramsci::LAYER_MAIN);
        if (keepsState() && !restoringState() && canvas()) canvas_dirty(canvas(), 1);
    }

    // [objects(: what takes part, in the Pd window
    void listObjects() {
        std::vector<Target> targets = scan();
        int shown = 0;
        for (auto& t : targets) {
            if (!t.in_scope) continue;
            const std::vector<Message> state = query(t.object);
            if (state.empty()) continue;
            queryKey(t);
            post("gr.preset: %s  key %s  (%d message%s)", t.cls.c_str(),
                 (t.key.empty() ? t.positional() : t.key).c_str(), static_cast<int>(state.size()),
                 state.size() == 1 ? "" : "s");
            ++shown;
        }
        post("gr.preset: %d object%s in scope", shown, shown == 1 ? "" : "s");
    }

    // ------------------------------------------------------------------ saved with the patch and in files
    // The same messages in both places:
    //   preset <number> [name];   state <number> <class> <key> <ordinal> <selector> <arguments>;
    template <typename Emit>
    void serialize(Emit&& emit) const {
        for (const auto& [n, p] : presets) {
            Atoms head{static_cast<float>(n)};
            if (!p.name.empty()) head.s(p.name);
            emit("preset", head);
            if (p.has_color) {
                Atoms col{static_cast<float>(n)};
                col.s(p.color.toHex());
                emit("preset_color", col);
            }
            for (const auto& e : p.entries)
                for (const auto& m : e.messages) {
                    Atoms a{static_cast<float>(n)};
                    a.s(e.cls).s(e.key).f(static_cast<float>(e.ordinal));
                    a.v.insert(a.v.end(), m.begin(), m.end());
                    emit("state", a);
                }
        }
    }

    // one `preset`, `preset_color` or `state` message into `into`; false when it is not one of them
    static bool parse(const std::string& sel, int argc, const t_atom* argv, std::map<int, Preset>& into) {
        if (argc < 1 || argv[0].a_type != A_FLOAT) return false;
        const int n = toNumber(atom_getfloat(const_cast<t_atom*>(argv)));
        if (n < 0 || n > kMaxPreset) return false;
        if (sel == "preset") {
            into[n] = Preset{gramsci::atomsToText(argc - 1, argv + 1), {}, false, Color{}};
            return true;
        }
        if (sel == "preset_color" && argc >= 2) {
            Color c = Color::fromParam(argc - 1, argv + 1, Color{});
            into[n].has_color = true;
            into[n].color = c;
            return true;
        }
        if (sel != "state" || argc < 5 || argv[3].a_type != A_FLOAT) return false;
        std::string cls = gramsci::atomsToText(1, argv + 1), key = gramsci::atomsToText(1, argv + 2);
        for (const auto& r : kRenamed) {
            if (cls != r[0]) continue;
            cls = r[1];
            const size_t at = key.rfind(std::string(r[0]) + ":");      // a key given by position
            if (at != std::string::npos) key.replace(at, std::string(r[0]).size(), r[1]);
        }
        auto& entries = into[n].entries;
        if (entries.empty() || entries.back().cls != cls || entries.back().key != key) {
            Entry e;
            e.cls = cls;
            e.key = key;
            e.ordinal = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[3])));
            entries.push_back(std::move(e));
        }
        Message m;
        for (int i = 4; i < argc; ++i) {
            t_atom a = argv[i];
            if (a.a_type != A_FLOAT && a.a_type != A_SYMBOL) {      // "$1" and the like typed in a file
                char text[MAXPDSTRING];
                atom_string(&argv[i], text, sizeof text);
                SETSYMBOL(&a, gensym(text));
            }
            m.push_back(a);
        }
        if (m[0].a_type != A_SYMBOL) return false;
        entries.back().messages.push_back(std::move(m));
        return true;
    }

    // written by the core when "keep" is on
    void saveState(StateWriter& w) {
        serialize([&](const char* sel, const Atoms& a) { w.msg(sel, a); });
    }
    void restoreState(const char* s, int argc, t_atom* argv) {
        parse(s, argc, argv, presets);
        repaint(gramsci::LAYER_MAIN);
    }

    // the file named in a message, or the one of the "file" setting
    std::string fileArgument(int argc, const t_atom* argv, const char* what) {
        const std::string name = argc >= 1 ? gramsci::atomsToText(argc, argv) : file;
        if (name.empty()) pd_error(this, "gr.preset: %s needs a file name (in the message or in the file setting)", what);
        return name;
    }

    void writeFile(const std::string& name) {
        t_binbuf* b = binbuf_new();
        auto line = [&](const char* sel, const Atoms& a) {
            binbuf_addv(b, "s", gensym(sel));
            if (!a.v.empty()) binbuf_add(b, static_cast<int>(a.v.size()), const_cast<t_atom*>(a.v.data()));
            binbuf_addsemi(b);
        };
        line("gr-preset-file", {1.0f});
        serialize(line);
        char path[MAXPDSTRING];
        canvas_makefilename(canvas(), name.c_str(), path, MAXPDSTRING);
        if (binbuf_write(b, path, "", 0)) pd_error(this, "gr.preset: cannot write %s", path);
        else post("gr.preset: wrote %s", path);
        binbuf_free(b);
    }

    // replaces all presets with those of the file; nothing changes when it cannot be read
    void readFile(const std::string& name, bool optional) {
        if (optional) {
            char dir[MAXPDSTRING], *base = nullptr;
            const int fd = canvas_open(canvas(), name.c_str(), "", dir, &base, MAXPDSTRING, 0);
            if (fd < 0) return;
            sys_close(fd);
        }
        t_binbuf* b = binbuf_new();
        if (binbuf_read_via_canvas(b, name.c_str(), canvas(), 0)) {
            pd_error(this, "gr.preset: cannot read %s", name.c_str());
            binbuf_free(b);
            return;
        }
        std::map<int, Preset> loaded;
        const t_atom* v = binbuf_getvec(b);
        const int n = binbuf_getnatom(b);
        bool header = false;
        int skipped = 0;
        for (int i = 0, start = 0; i < n; ++i) {
            if (v[i].a_type != A_SEMI) continue;
            if (i > start) {
                const std::string sel = gramsci::atomsToText(1, v + start);
                if (!header) {
                    if (sel != "gr-preset-file") break;
                    header = true;
                } else if (!parse(sel, i - start - 1, v + start + 1, loaded)) {
                    ++skipped;
                }
            }
            start = i + 1;
        }
        binbuf_free(b);
        if (!header) {
            pd_error(this, "gr.preset: %s is not a preset file", name.c_str());
            return;
        }
        if (skipped) pd_error(this, "gr.preset: %d line(s) of %s were not understood", skipped, name.c_str());
        presets.swap(loaded);
        if (!presets.count(active)) active = kNone;
        scroll = 0;
        changed();
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) {
        if (active >= 0) recall(active);
    }

    void onFloat(int, float f) {
        if (interp_mode) {
            const int a = toNumber(f);
            const float frac = f - static_cast<float>(a);
            if (frac > 1e-5f && presets.count(a) && presets.count(a + 1)) {
                interpPair(a, a + 1, frac);
                return;
            }
        }
        startRamp(toNumber(f), ramp_ms);
    }

    void onSymbol(int, t_symbol* s) { recallName(s->s_name); }

    // a list of one element, as [list] objects send it
    void onList(int, int argc, t_atom* argv) {
        if (argc < 1) return;
        if (argv[0].a_type == A_FLOAT) onFloat(0, atom_getfloat(argv));
        else if (argv[0].a_type == A_SYMBOL) onSymbol(0, atom_getsymbol(argv));
    }

    void onInlet(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (idx == kKeyInlet && editing_n >= 0 && !keymon_on) {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const int code = static_cast<int>(atom_getfloat(&argv[0]));
                if (code >= 32) handleRenameKey(code);
            }
            return;
        }
        if (idx == kKeynameInlet && editing_n >= 0 && !keymon_on) {
            if (argc >= 2 && argv[0].a_type == A_FLOAT && atom_getfloat(&argv[0]) != 0.0f && argv[1].a_type == A_SYMBOL) {
                const std::string kn = atom_getsymbol(&argv[1])->s_name;
                if (kn == "Return" || kn == "Enter" || kn == "KP_Enter") stopRenaming(true);
                else if (kn == "Escape") stopRenaming(false);
                else if (kn == "BackSpace") handleRenameKey(8);
                else if (kn == "Left") handleRenameKey(gr_keymon::Left);
                else if (kn == "Right") handleRenameKey(gr_keymon::Right);
                else if (kn == "Home") handleRenameKey(gr_keymon::Home);
                else if (kn == "End") handleRenameKey(gr_keymon::End);
                else if (kn == "Delete") handleRenameKey(gr_keymon::ForwardDelete);
            }
            return;
        }
        if (idx != kReplyInlet) return;
        const std::string sel = s ? s->s_name : "";
        if (sel == "data" && collecting && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            collected.emplace_back(argv, argv + argc);
        } else if (sel == "key" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            reply_key = atom_getsymbol(argv)->s_name;
            reply_automatic = argc >= 2 && atom_getfloat(argv + 1) != 0.0f;
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        const bool number = argc >= 1 && argv[0].a_type == A_FLOAT;
        const int n = number ? toNumber(atom_getfloat(argv)) : 0;
        if (sel == "recall") {
            const int which = presetArgument(std::min(argc, 1), argv);
            if (which >= 0) {
                const float ms = (argc >= 2 && argv[1].a_type == A_FLOAT) ? std::max(0.0f, atom_getfloat(argv + 1)) : ramp_ms;
                startRamp(which, ms);
            }
        } else if (sel == "interp" || sel == "mix") {
            if (argc >= 3 && argv[2].a_type == A_FLOAT) {
                const int a = presetArgument(1, argv);
                const int b = presetArgument(1, argv + 1);
                if (a >= 0 && b >= 0) interpPair(a, b, atom_getfloat(argv + 2));
            } else if (argc >= 1 && number) {
                interp_mode = atom_getfloat(argv) != 0.0f;
            } else {
                pd_error(this, "gr.preset: use %s <0|1> or %s <a> <b> <t>", sel.c_str(), sel.c_str());
            }
        } else if (sel == "store") {
            if (argc >= 1 && (!number || n < 0))
                pd_error(this, "gr.preset: use store <number from 0> [name], or store alone");
            else store(argc >= 1 ? n : kNone, argc >= 2 ? gramsci::atomsToText(argc - 1, argv + 1) : "");
        } else if (sel == "setname") {
            const int which = presetArgument(std::min(argc, 1), argv);
            if (which >= 0) {
                presets[which].name = gramsci::atomsToText(argc - 1, argv + 1);
                changed();
            }
        } else if (sel == "getname") {      // from the second outlet: name <number> [name]
            const int wanted = argc >= 1 ? presetArgument(argc, argv) : kNone;
            if (argc >= 1 && wanted < 0) return;
            const std::map<int, Preset> now = presets;      // the output may change them
            for (const auto& [k, p] : now) {
                if (wanted >= 0 && k != wanted) continue;
                t_atom a[2];
                SETFLOAT(&a[0], static_cast<float>(k));
                SETSYMBOL(&a[1], gensym(p.name.c_str()));
                outletAnything(kRecalled, gensym("name"), p.name.empty() ? 1 : 2, a);
            }
        } else if (sel == "color" && argc >= 2 && number && n >= 0) {
            if (presets.count(n)) {
                if (argv[1].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[1])->s_name) == "none") {
                    presets[n].has_color = false;
                } else {
                    presets[n].color = Color::fromParam(argc - 1, argv + 1, c_stored);
                    presets[n].has_color = true;
                }
                changed();
            }
        } else if (sel == "clear") {
            const int which = presetArgument(argc, argv);
            if (which >= 0) clearPreset(which);
        } else if (sel == "clearall") {
            clearAll();
        } else if (sel == "read") {
            const std::string name = fileArgument(argc, argv, "read");
            if (!name.empty()) readFile(name, false);
        } else if (sel == "write") {
            const std::string name = fileArgument(argc, argv, "write");
            if (!name.empty()) writeFile(name);
        } else if (sel == "objects") {
            listObjects();
        } else if (sel == "scroll") {       // list view: the preset shown in the first row
            scroll = n;
            clampScroll();
            repaint(gramsci::LAYER_MAIN);
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        } else {
            pd_error(this, "gr.preset: no method for '%s'", sel.c_str());
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "file") { file = gramsci::atomsToText(argc, argv); return true; }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "view") {
            list_view = gramsci::choiceIndex(argc, argv, {"tiles", "list"}, list_view) == 1;
            hover = kNone;
            if (list_view) showRow(active);
        } else if (sel == "header") {
            show_header = v != 0.0f;
            if (!show_header && !expanded) setExpanded(true);
            clampScroll();
        } else if (sel == "collapsed") {
            setExpanded(v == 0.0f);
        } else if (sel == "expanded") {
            setExpanded(v != 0.0f);
        } else if (sel == "tilesize") tile_size = std::clamp(v, 8.0f, 100.0f);
        else if (sel == "rowheight") { row_h = std::clamp(v, 12.0f, 60.0f); clampScroll(); }
        else if (sel == "interp") interp_mode = (v != 0.0f);
        else if (sel == "ramp") ramp_ms = std::max(0.0f, v);
        else if (sel == "dark") { setTheme(v != 0.0f); clearThemeName(); }
        else if (sel == "bg" || sel == "bgcolor") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "empty" || sel == "emptycolor") c_empty = Color::fromParam(argc, argv, c_empty);
        else if (sel == "stored" || sel == "storedcolor") c_stored = Color::fromParam(argc, argv, c_stored);
        else if (sel == "active" || sel == "activecolor" || sel == "accent") c_active = Color::fromParam(argc, argv, c_active);
        else if (sel == "textcolor" || sel == "fg") c_text = Color::fromParam(argc, argv, c_text);
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addCombo("View", "view", list_view ? 1 : 0, {"tiles", "list"});
        b.addBool("Header", "header", show_header);
        b.addBool("Collapsed", "collapsed", !expanded);
        b.addInt("Tile size", "tilesize", static_cast<int>(tile_size), 8, 100);
        b.addInt("List row height", "rowheight", static_cast<int>(row_h), 12, 60);
        b.addBool("Interpolate floats", "interp", interp_mode);
        b.addFloat("Ramp (ms)", "ramp", ramp_ms, 0.0f, 60000.0f);
        b.addText("Preset file", "file", file.c_str());

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bg", c_bg.toHex().c_str());
        b.addColor("Empty", "empty", c_empty.toHex().c_str());
        b.addColor("Stored", "stored", c_stored.toHex().c_str());
        b.addColor("Active", "active", c_active.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ geometry
    float topPad() const { return show_header ? kHeaderH : 0.0f; }

    void setExpanded(bool exp) {
        if (!show_header) exp = true;
        if (expanded == exp) return;
        if (!exp && picker_n >= 0) closePicker();
        if (!exp && editing_n >= 0) stopRenaming(true);
        if (!exp) expanded_h = std::max(height(), static_cast<int>(kHeaderH + 24.0f));
        expanded = exp;
        const int target_h = expanded ? std::max(expanded_h, static_cast<int>(kHeaderH + 24.0f))
                                      : static_cast<int>(kHeaderH);
        setSize(width(), target_h);
        clampScroll();
        repaint(gramsci::LAYER_ALL);
    }

    float gap() const { return std::max(2.0f, std::floor(tile_size / 5.0f)); }
    int columns() const {
        return std::max(1, static_cast<int>((static_cast<float>(width()) - 2.0f * kPad + gap()) / (tile_size + gap())));
    }
    int tileRows() const {
        const float body_h = std::max(1.0f, static_cast<float>(height()) - topPad());
        return std::max(1, static_cast<int>((body_h - 2.0f * kPad + gap()) / (tile_size + gap())));
    }
    void tileRect(int n, float& x, float& y) const {
        const int cols = columns();
        x = kPad + static_cast<float>(n % cols) * (tile_size + gap());
        y = topPad() + kPad + static_cast<float>(n / cols) * (tile_size + gap());
    }

    int visibleRows() const {
        const float body_h = std::max(1.0f, static_cast<float>(height()) - topPad());
        return std::max(1, static_cast<int>((body_h - 2.0f * kListPad) / row_h));
    }
    int addRow() const { return presets.empty() ? 0 : presets.rbegin()->first + 1; }
    // the list reaches one row past the last preset, where a new one can be stored
    int totalRows() const {
        return std::max(visibleRows(), addRow() + 1);
    }
    int maxScroll() const { return std::max(0, totalRows() - visibleRows()); }
    void clampScroll() { scroll = std::clamp(scroll, 0, maxScroll()); }
    void showRow(int n) {
        if (n >= 0 && n < scroll) scroll = n;
        else if (n >= 0 && n >= scroll + visibleRows()) scroll = n - visibleRows() + 1;
        clampScroll();
    }

    // preset under a point
    int presetAt(float x, float y) const {
        if (show_header && !expanded) return kNone;
        const float tp = topPad();
        if (x < 0.0f || y < tp || x >= static_cast<float>(width()) || y >= static_cast<float>(height())) return kNone;
        if (list_view) {
            if (y < tp + kListPad || (maxScroll() > 0 && x >= static_cast<float>(width()) - kScrollW - kListPad))
                return kNone;
            const int row = static_cast<int>((y - tp - kListPad) / row_h);
            return row < visibleRows() ? scroll + row : kNone;
        }
        for (int n = 0, tiles = columns() * tileRows(); n < tiles; ++n) {
            float tx, ty;
            tileRect(n, tx, ty);
            if (x >= tx && x < tx + tile_size && y >= ty && y < ty + tile_size) return n;
        }
        return kNone;
    }

    void onResized(int, int h) {
        if (expanded && picker_n < 0 && h > static_cast<int>(kHeaderH) + 8) expanded_h = h;
        clampScroll();
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ inline rename (list view)
    static size_t utf8PrevChar(const std::string& s, size_t pos) {
        if (pos == 0) return 0;
        size_t i = pos - 1;
        while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
        return i;
    }

    static size_t utf8NextChar(const std::string& s, size_t pos) {
        if (pos >= s.size()) return s.size();
        size_t i = pos + 1;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
        return i;
    }

    static void appendUtf8(std::string& dst, int cp) {
        if (cp < 0x80) {
            dst.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            dst.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            dst.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            dst.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    void startRenaming(int n) {
        if (!presets.count(n)) return;
        if (picker_n >= 0) closePicker();
        editing_n = n;
        edit_text = presets[n].name;
        caret = edit_text.size();
        if (gr_keymon::start(true)) keymon_on = true;
        if (key_clock) clock_delay(key_clock, 15.0);
        repaint(gramsci::LAYER_MAIN);
    }

    void stopRenaming(bool commit) {
        if (editing_n < 0) return;
        const int n = editing_n;
        editing_n = kNone;
        if (keymon_on) { gr_keymon::stop(); keymon_on = false; }
        if (commit && presets.count(n) && presets[n].name != edit_text) {
            presets[n].name = edit_text;
            changed();
            return;
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void handleRenameKey(int code) {
        if (editing_n < 0) return;
        if (code == 10 || code == 13) { stopRenaming(true); return; }
        if (code == 27) { stopRenaming(false); return; }
        if (code == gr_keymon::Click) { stopRenaming(true); return; }
        if (code == gr_keymon::Left) { caret = utf8PrevChar(edit_text, caret); }
        else if (code == gr_keymon::Right) { caret = utf8NextChar(edit_text, caret); }
        else if (code == gr_keymon::Home) { caret = 0; }
        else if (code == gr_keymon::End) { caret = edit_text.size(); }
        else if (code == gr_keymon::ClearLine) { edit_text.clear(); caret = 0; }
        else if (code == 8 || code == 127) {
            if (caret > 0) {
                const size_t prev = utf8PrevChar(edit_text, caret);
                edit_text.erase(prev, caret - prev);
                caret = prev;
            }
        } else if (code == gr_keymon::ForwardDelete) {
            if (caret < edit_text.size()) {
                const size_t next = utf8NextChar(edit_text, caret);
                edit_text.erase(caret, next - caret);
            }
        } else if (code >= 32) {
            std::string utf8;
            appendUtf8(utf8, code);
            edit_text.insert(caret, utf8);
            caret += utf8.size();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    static void onKeyPoll(GrPreset* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->editing_n < 0) return;
        int code = 0;
        while (self->editing_n >= 0 && gr_keymon::pop(code)) self->handleRenameKey(code);
        if (self->editing_n >= 0 && self->key_clock) clock_delay(self->key_clock, 15.0);
    }

    // ------------------------------------------------------------------ per-preset color picker
    static void rgbToHSB(const Color& c, float& h, float& s, float& v) {
        const float r = c.r / 255.0f, g = c.g / 255.0f, b = c.b / 255.0f;
        const float mx = std::max({r, g, b}), mn = std::min({r, g, b});
        const float d = mx - mn;
        v = mx;
        s = mx > 0.0f ? d / mx : 0.0f;
        if (d <= 0.0f) { h = 0.0f; return; }
        if (mx == r) h = std::fmod((g - b) / d + 6.0f, 6.0f) / 6.0f;
        else if (mx == g) h = ((b - r) / d + 2.0f) / 6.0f;
        else h = ((r - g) / d + 4.0f) / 6.0f;
    }

    struct PickerLayout {
        float px, py, pw, ph;
        float sv_x, sv_y, sv_w, sv_h;
        float h_x, h_y, h_w, h_h;
        float sw_x, sw_y, sw_w, sw_h;
        float clr_x, clr_y, clr_w, clr_h;
        float ok_x, ok_y, ok_w, ok_h;
    };

    PickerLayout pickerLayout() const {
        PickerLayout L{};
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float tp = topPad();
        const float pad = 6.0f;
        L.px = pad;
        L.py = tp + pad;
        L.pw = std::max(80.0f, W - 2.0f * pad);
        L.ph = std::max(60.0f, H - tp - 2.0f * pad);

        const float inner = 6.0f, bar_h = 18.0f, hue_w = 14.0f;
        L.sv_x = L.px + inner;
        L.sv_y = L.py + inner;
        L.sv_w = std::max(24.0f, L.pw - 2.0f * inner - hue_w - 6.0f);
        L.sv_h = std::max(24.0f, L.ph - 2.0f * inner - bar_h - 6.0f);

        L.h_x = L.sv_x + L.sv_w + 6.0f;
        L.h_y = L.sv_y;
        L.h_w = hue_w;
        L.h_h = L.sv_h;

        const float by = L.sv_y + L.sv_h + 6.0f;
        L.sw_x = L.sv_x;
        L.sw_y = by;
        L.sw_w = 20.0f;
        L.sw_h = bar_h;

        L.ok_w = 30.0f;
        L.ok_h = bar_h;
        L.ok_x = L.px + L.pw - inner - L.ok_w;
        L.ok_y = by;

        L.clr_w = 38.0f;
        L.clr_h = bar_h;
        L.clr_x = L.ok_x - 4.0f - L.clr_w;
        L.clr_y = by;
        return L;
    }

    void openPicker(int n) {
        if (!presets.count(n)) return;
        if (editing_n >= 0) stopRenaming(true);
        picker_n = n;
        picker_drag = PickerDrag::None;
        const Color cur = presets[n].has_color ? presets[n].color : c_stored;
        rgbToHSB(cur, picker_hue, picker_sat, picker_val);
        picker_saved_w = width();
        picker_saved_h = height();
        if (width() < kMinPickerW || height() < kMinPickerH) {
            setSize(std::max(width(), kMinPickerW), std::max(height(), kMinPickerH));
        }
        repaint(gramsci::LAYER_ALL);
    }

    void closePicker() {
        if (picker_n < 0) return;
        picker_n = kNone;
        picker_drag = PickerDrag::None;
        if (picker_saved_w > 0 && picker_saved_h > 0 &&
            (width() != picker_saved_w || height() != picker_saved_h)) {
            setSize(picker_saved_w, picker_saved_h);
        }
        picker_saved_w = picker_saved_h = 0;
        repaint(gramsci::LAYER_ALL);
    }

    void applyPickerColor() {
        if (picker_n < 0 || !presets.count(picker_n)) return;
        presets[picker_n].color = Color::fromHSB(picker_hue, picker_sat, picker_val);
        presets[picker_n].has_color = true;
        changed();
    }

    bool pickerPressed(float x, float y) {
        if (picker_n < 0) return false;
        const PickerLayout L = pickerLayout();
        if (x < L.px || x >= L.px + L.pw || y < L.py || y >= L.py + L.ph) {
            closePicker();
            return true;
        }
        if (x >= L.ok_x && x < L.ok_x + L.ok_w && y >= L.ok_y && y < L.ok_y + L.ok_h) {
            closePicker();
            return true;
        }
        if (x >= L.clr_x && x < L.clr_x + L.clr_w && y >= L.clr_y && y < L.clr_y + L.clr_h) {
            if (presets.count(picker_n)) {
                presets[picker_n].has_color = false;
                changed();
            }
            closePicker();
            return true;
        }
        if (x >= L.sv_x && x <= L.sv_x + L.sv_w && y >= L.sv_y && y <= L.sv_y + L.sv_h) {
            picker_drag = PickerDrag::SvBox;
            picker_sat = std::clamp((x - L.sv_x) / L.sv_w, 0.0f, 1.0f);
            picker_val = std::clamp(1.0f - (y - L.sv_y) / L.sv_h, 0.0f, 1.0f);
            applyPickerColor();
            return true;
        }
        if (x >= L.h_x && x <= L.h_x + L.h_w && y >= L.h_y && y <= L.h_y + L.h_h) {
            picker_drag = PickerDrag::HueBar;
            picker_hue = std::clamp((y - L.h_y) / L.h_h, 0.0f, 1.0f);
            applyPickerColor();
            return true;
        }
        return true;
    }

    void pickerDragged(float x, float y) {
        if (picker_n < 0 || picker_drag == PickerDrag::None) return;
        const PickerLayout L = pickerLayout();
        if (picker_drag == PickerDrag::SvBox) {
            picker_sat = std::clamp((x - L.sv_x) / L.sv_w, 0.0f, 1.0f);
            picker_val = std::clamp(1.0f - (y - L.sv_y) / L.sv_h, 0.0f, 1.0f);
            applyPickerColor();
        } else if (picker_drag == PickerDrag::HueBar) {
            picker_hue = std::clamp((y - L.h_y) / L.h_h, 0.0f, 1.0f);
            applyPickerColor();
        }
    }

    // ------------------------------------------------------------------ mouse
    bool usesShiftAltClick() const { return true; }

    // click recalls (or adds slot on "+" row in list mode), Shift+click stores, Alt+click clears, Cmd/Ctrl+click picks color
    void act(int n, int mods) {
        const bool shift = (mods & 1) != 0;
        const bool cmd = isPlugDataBackend() ? ((mods & 2) != 0) : false;
        const bool option = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;
        if (option) clearPreset(n);
        else if (cmd) { if (presets.count(n)) openPicker(n); }
        else if (shift || (list_view && n == addRow())) store(n, "");
        else if (presets.count(n)) startRamp(n, ramp_ms);
    }

    void scrollFromThumb(float y) {
        const float tp = topPad();
        const float h = std::max(1.0f, static_cast<float>(height()) - tp - 2.0f * kListPad);
        const float at = (y - tp - kListPad) / h * static_cast<float>(totalRows());
        scroll = static_cast<int>(std::lround(at - 0.5f * static_cast<float>(visibleRows())));
        clampScroll();
        repaint(gramsci::LAYER_MAIN);
    }

    void pressBar(float x) {
        const float W = static_cast<float>(width());
        if (x >= W - 20.0f) {
            setExpanded(!expanded);
            return;
        }
        const char* mode_lbl = list_view ? "list" : "tiles";
        if (x >= W - textWidth(mode_lbl, 7.5f) - 28.0f) {
            if (picker_n >= 0) closePicker();
            if (editing_n >= 0) stopRenaming(true);
            list_view = !list_view;
            hover = kNone;
            if (list_view) showRow(active);
            clampScroll();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (!expanded) setExpanded(true);
    }

    void mousePressed(float x, float y, int, int mods) {
        press_n = kNone;
        scrolling = thumb_drag = false;
        if (show_header && y < kHeaderH) {
            pressBar(x);
            return;
        }
        if (show_header && !expanded) {
            setExpanded(true);
            return;
        }
        if (picker_n >= 0) {
            pickerPressed(x, y);
            return;
        }
        if (list_view && maxScroll() > 0 && x >= static_cast<float>(width()) - kScrollW - kListPad) {
            if (editing_n >= 0) stopRenaming(true);
            thumb_drag = true;
            scrollFromThumb(y);
            return;
        }
        const int n = presetAt(x, y);
        setHover(n);
        if (editing_n >= 0) {
            if (n == editing_n && x >= kListPad + 14.0f) return;
            stopRenaming(true);
        }
        if (n < 0) return;

        const double now = clock_getlogicaltime();
        const bool dbl = (n == last_press_n) && (clock_gettimesince(last_press_t) < kDblClickMs);
        last_press_t = now;
        last_press_n = n;

        if (list_view && dbl && mods == 0 && presets.count(n) && x >= kListPad + 14.0f) {
            startRenaming(n);
            return;
        }

        if (list_view) {          // acts on release: the drag that scrolls starts on a row
            press_n = n;
            press_mods = mods;
            press_y = y;
            press_scroll = scroll;
        } else {
            act(n, mods);
        }
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (picker_n >= 0 && picker_drag != PickerDrag::None) {
            pickerDragged(x, y);
            return;
        }
        if (thumb_drag) { scrollFromThumb(y); return; }
        if (!list_view || press_n < 0) return;
        if (!scrolling && std::fabs(y - press_y) > 4.0f) scrolling = maxScroll() > 0;
        if (scrolling) {
            scroll = press_scroll - static_cast<int>(std::lround((y - press_y) / row_h));
            clampScroll();
            hover = kNone;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void mouseReleased(float x, float y, int) {
        if (picker_n >= 0) {
            picker_drag = PickerDrag::None;
            return;
        }
        const int n = press_n;
        press_n = kNone;
        thumb_drag = false;
        if (n >= 0 && !scrolling && presetAt(x, y) == n) act(n, press_mods);
        scrolling = false;
    }

    void mouseMoved(float x, float y, int) {
        if (picker_n >= 0 || (show_header && !expanded)) return;
        setHover(presetAt(x, y));
    }

    // Pd does not tell when the mouse leaves an object: the name goes away after a while
    void setHover(int n) {
        if (n >= 0) clock_delay(hover_clock, kHoverMs);
        if (n == hover) return;
        hover = n;
        repaint(gramsci::LAYER_MAIN);
    }

    static void onHoverTimeout(GrPreset* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->setHover(kNone);
    }

    // ------------------------------------------------------------------ drawing
    // cut with "..." to fit a width; whole UTF-8 characters are removed
    std::string fitted(std::string text, float fs, float room) const {
        if (textWidth(text, fs) <= room) return text;
        while (!text.empty()) {
            while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) text.pop_back();
            if (!text.empty()) text.pop_back();
            if (textWidth(text + "...", fs) <= room) break;
        }
        return text + "...";
    }

    void drawHeader(gramsci::Graphics& g) {
        const float W = static_cast<float>(width());
        const float cy = kHeaderH * 0.5f;
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeaderH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, kHeaderH, W - 1.0f, kHeaderH, 1.0f);
        }
        const char* mode_lbl = list_view ? "list" : "tiles";
        const float mw = textWidth(mode_lbl, 7.5f);
        std::string title = "gr.preset";
        while (title.size() > 1 && textWidth(title, 8.5f) > W - mw - 44.0f) title.pop_back();
        drawObjectName(g, title, 8.0f, cy, 8.5f, c_text, c_header);
        g.setColor(c_text.withAlpha(0.8f));
        drawTextCY(g, mode_lbl, W - mw - 24.0f, cy, mw + 4.0f, 7.5f);

        // collapse / expand chevron (spat.2d style)
        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
        g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);
    }

    void drawTiles(gramsci::Graphics& g) {
        const float r = std::min(4.0f, tile_size * 0.2f);
        for (int n = 0, tiles = columns() * tileRows(); n < tiles; ++n) {
            float x, y;
            tileRect(n, x, y);
            const auto it = presets.find(n);
            const bool stored = it != presets.end();
            const bool custom = stored && it->second.has_color;
            const bool on = n == active && stored;
            Color fill = c_empty;
            if (stored) fill = custom ? it->second.color : (on ? c_active : c_stored);
            g.setColor(fill);
            g.fillRoundedRect(x, y, tile_size, tile_size, r);
            if (on && custom) {
                g.setColor(c_active);
                g.strokeRoundedRect(x + 0.5f, y + 0.5f, tile_size - 1.0f, tile_size - 1.0f, r, 2.0f);
            }
            if (n == hover) {
                g.setColor(c_text);
                g.strokeRoundedRect(x - 0.5f, y - 0.5f, tile_size + 1.0f, tile_size + 1.0f, r, 1.2f);
            }
        }
    }

    // number and name of the preset under the mouse, beside its tile and inside the object
    void drawBubble(gramsci::Graphics& g) {
        if (hover < 0 || hover >= columns() * tileRows()) return;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float tp = topPad();
        const auto it = presets.find(hover);
        std::string text = std::to_string(hover);
        if (it == presets.end()) text += " (empty)";
        else if (!it->second.name.empty()) text += "  " + it->second.name;
        const float fs = 9.0f, bh = 15.0f;
        float x, y;
        tileRect(hover, x, y);
        const bool below = y + tile_size + 2.0f + bh <= H, above = y - 2.0f - bh >= tp;
        // no room above or below (a single row): to the wider side, leaving the tile in sight
        const float right_room = W - (x + tile_size + 3.0f) - 1.0f, left_room = x - 4.0f;
        const float room = below || above ? W - 2.0f : std::max(30.0f, std::max(right_room, left_room));
        text = fitted(text, fs, room - 8.0f);
        const float bw = std::min(room, textWidth(text, fs) + 8.0f);
        float bx = std::clamp(x + (tile_size - bw) * 0.5f, 1.0f, std::max(1.0f, W - bw - 1.0f));
        float by;
        if (below) by = y + tile_size + 2.0f;
        else if (above) by = y - 2.0f - bh;
        else {
            by = std::max(tp, tp + (H - tp - bh) * 0.5f);
            bx = right_room >= bw || right_room >= left_room ? x + tile_size + 3.0f : x - 3.0f - bw;
            bx = std::clamp(bx, 1.0f, std::max(1.0f, W - bw - 1.0f));
        }
        g.setColor(c_bg);
        g.fillRoundedRect(bx, by, bw, bh, 3.0f);
        g.setColor(c_text.withAlpha(0.55f));
        g.strokeRoundedRect(bx, by, bw, bh, 3.0f, 1.0f);
        g.setColor(c_text);
        drawTextCY(g, text, bx + 4.0f, by + bh * 0.5f, bw - 4.0f, fs);
    }

    void drawList(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float tp = topPad();
        const bool bar = maxScroll() > 0;
        const float right = W - kListPad - (bar ? kScrollW + 1.0f : 0.0f);
        const float fs = std::clamp(row_h * 0.52f, 8.0f, 14.0f);
        const float num_w = textWidth("000", fs) + 6.0f;
        for (int row = 0; row < visibleRows(); ++row) {
            const int n = scroll + row;
            const float y = tp + kListPad + static_cast<float>(row) * row_h;
            if (y + row_h > H + 0.5f) break;
            const auto it = presets.find(n);
            const bool stored = it != presets.end(), on = n == active && stored;
            const bool custom = stored && it->second.has_color;
            if (on || n == hover) {
                g.setColor(on ? c_active : c_empty);
                g.fillRoundedRect(kListPad, y + 0.5f, right - kListPad, row_h - 1.0f, 3.0f);
            }
            // a square with the preset's color (custom or default)
            const float side = std::min(9.0f, row_h - 6.0f);
            const float sx = kListPad + 4.0f, sy = y + (row_h - side) * 0.5f;
            const bool is_add = !stored && n == addRow();
            if (is_add) {
                const float mid_x = sx + side * 0.5f, mid_y = sy + side * 0.5f, arm = side * 0.36f;
                g.setColor(c_text.withAlpha(n == hover ? 0.95f : 0.65f));
                g.drawLine(mid_x - arm, mid_y, mid_x + arm, mid_y, 1.4f);
                g.drawLine(mid_x, mid_y - arm, mid_x, mid_y + arm, 1.4f);
            } else {
                if (custom) g.setColor(it->second.color);
                else {
                    g.setColor(on ? c_on_active : stored ? c_stored : c_empty);
                    if (!stored && n == hover) g.setColor(c_stored.withAlpha(0.45f));
                }
                g.fillRoundedRect(sx, sy, side, side, 2.0f);
                if (on && custom) {
                    g.setColor(c_on_active.withAlpha(0.85f));
                    g.strokeRoundedRect(sx, sy, side, side, 2.0f, 1.0f);
                }
            }

            const float xn = kListPad + side + 9.0f;
            g.setColor(on ? c_on_active : stored ? c_text : c_text.withAlpha(is_add && n == hover ? 0.85f : 0.45f));
            drawTextCY(g, std::to_string(n), xn, y + row_h * 0.5f, num_w, fs);

            const float tx = xn + num_w;
            const float room = right - tx - 2.0f;
            if (n == editing_n && room > 12.0f) {
                g.setColor(c_bg);
                g.fillRoundedRect(tx - 2.0f, y + 1.5f, room + 2.0f, row_h - 3.0f, 2.5f);
                g.setColor(c_active);
                g.strokeRoundedRect(tx - 2.0f, y + 1.5f, room + 2.0f, row_h - 3.0f, 2.5f, 1.2f);
                g.setColor(c_text);
                drawTextCY(g, edit_text, tx + 1.0f, y + row_h * 0.5f, room - 2.0f, fs);
                const float cx = std::min(tx + 1.0f + textWidth(edit_text.substr(0, caret), fs), tx + room - 2.0f);
                g.setColor(c_active);
                g.drawLine(cx, y + 3.5f, cx, y + row_h - 3.5f, 1.2f);
            } else if (is_add && room > 12.0f) {
                drawTextCY(g, fitted("add slot", fs, room), tx, y + row_h * 0.5f, room + 4.0f, fs);
            } else if (stored && !it->second.name.empty() && room > 12.0f) {
                drawTextCY(g, fitted(it->second.name, fs, room), tx, y + row_h * 0.5f, room + 4.0f, fs);
            }
        }
        if (bar) {
            const float h = std::max(1.0f, H - tp - 2.0f * kListPad), x = W - kListPad - kScrollW;
            const float total = static_cast<float>(totalRows());
            const float thumb = std::max(12.0f, h * static_cast<float>(visibleRows()) / total);
            const float ty = tp + kListPad + (h - thumb) * static_cast<float>(scroll) / static_cast<float>(maxScroll());
            g.setColor(c_empty);
            g.fillRoundedRect(x, tp + kListPad, kScrollW, h, 3.0f);
            g.setColor(c_stored);
            g.fillRoundedRect(x, ty, kScrollW, thumb, 3.0f);
        }
    }

    void drawPicker(gramsci::Graphics& g) {
        if (picker_n < 0) return;
        const PickerLayout L = pickerLayout();
        g.setColor(c_bg);
        g.fillRoundedRect(L.px, L.py, L.pw, L.ph, 4.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(L.px, L.py, L.pw, L.ph, 4.0f, 1.0f);

        // 1. 2D Saturation-Value plane (same gradient model as gr.colorpicker)
        const int x0 = static_cast<int>(std::round(L.sv_x)), y0 = static_cast<int>(std::round(L.sv_y));
        const int wi = std::max(2, static_cast<int>(std::round(L.sv_w)));
        const int hi = std::max(2, static_cast<int>(std::round(L.sv_h)));
        const float dx = 1.0f / static_cast<float>(wi - 1), dy = 1.0f / static_cast<float>(hi - 1);
        if (g.isRaster()) {
            std::vector<uint8_t> px(static_cast<size_t>(wi) * static_cast<size_t>(hi) * 4u);
            for (int j = 0; j < hi; ++j) {
                for (int i = 0; i < wi; ++i) {
                    uint8_t* d = &px[(static_cast<size_t>(j) * static_cast<size_t>(wi) + static_cast<size_t>(i)) * 4u];
                    const Color c = Color::fromHSB(picker_hue, i * dx, 1.0f - j * dy);
                    d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = 255;
                }
            }
            g.blitRGBA(px.data(), wi, hi, static_cast<float>(x0), static_cast<float>(y0));
        } else {
            for (int i = 0; i < wi; ++i) {
                g.setColor(Color::fromHSB(picker_hue, i * dx, 1.0f));
                g.fillRect(static_cast<float>(x0 + i), static_cast<float>(y0),
                           i + 1 < wi ? 1.5f : 1.0f, static_cast<float>(hi));
            }
            for (int j = 1; j < hi; ++j) {
                g.setColor(Color(0, 0, 0, static_cast<uint8_t>(j * dy * 255.0f + 0.5f)));
                g.fillRect(static_cast<float>(x0), static_cast<float>(y0 + j), static_cast<float>(wi), 1.0f);
            }
        }
        g.setColor(c_border);
        g.strokeRect(L.sv_x, L.sv_y, L.sv_w, L.sv_h, 1.0f);

        const float tx = L.sv_x + picker_sat * L.sv_w;
        const float ty = L.sv_y + (1.0f - picker_val) * L.sv_h;
        g.setColor(Color(0, 0, 0, 200));
        g.strokeEllipse(tx - 4.0f, ty - 4.0f, 8.0f, 8.0f, 2.0f);
        g.setColor(Color(255, 255, 255, 255));
        g.strokeEllipse(tx - 3.0f, ty - 3.0f, 6.0f, 6.0f, 1.2f);

        // 2. 1D Hue bar
        const int hx0 = static_cast<int>(std::round(L.h_x)), hy0 = static_cast<int>(std::round(L.h_y));
        const int hhi = std::max(2, static_cast<int>(std::round(L.h_h)));
        const float hdy = 1.0f / static_cast<float>(hhi - 1);
        for (int j = 0; j < hhi; ++j) {
            g.setColor(Color::fromHSB(j * hdy, 1.0f, 1.0f));
            g.fillRect(static_cast<float>(hx0), static_cast<float>(hy0 + j), L.h_w,
                       !g.isRaster() && j + 1 < hhi ? 1.5f : 1.0f);
        }
        g.setColor(c_border);
        g.strokeRect(L.h_x, L.h_y, L.h_w, L.h_h, 1.0f);
        const float cy = L.h_y + picker_hue * L.h_h;
        g.setColor(Color(255, 255, 255, 240));
        g.strokeRoundedRect(L.h_x - 1.0f, cy - 2.0f, L.h_w + 2.0f, 4.0f, 1.5f, 1.5f);

        // 3. Swatch, hex readout, Reset & OK buttons
        const Color cur = Color::fromHSB(picker_hue, picker_sat, picker_val);
        g.setColor(cur);
        g.fillRoundedRect(L.sw_x, L.sw_y, L.sw_w, L.sw_h, 3.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(L.sw_x, L.sw_y, L.sw_w, L.sw_h, 3.0f, 1.0f);

        const float hex_x = L.sw_x + L.sw_w + 5.0f;
        const float hex_room = L.clr_x - hex_x - 4.0f;
        if (hex_room > 26.0f) {
            g.setColor(c_text);
            drawTextCY(g, cur.toHex(), hex_x, L.sw_y + L.sw_h * 0.5f, hex_room, 8.5f);
        }

        g.setColor(c_empty);
        g.fillRoundedRect(L.clr_x, L.clr_y, L.clr_w, L.clr_h, 3.0f);
        g.setColor(c_text);
        drawTextCY(g, "Reset", L.clr_x + 4.0f, L.clr_y + L.clr_h * 0.5f, L.clr_w - 6.0f, 8.5f);

        g.setColor(c_active);
        g.fillRoundedRect(L.ok_x, L.ok_y, L.ok_w, L.ok_h, 3.0f);
        g.setColor(c_on_active);
        drawTextCY(g, "OK", L.ok_x + 7.0f, L.ok_y + L.ok_h * 0.5f, L.ok_w - 8.0f, 8.5f);
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 5.0f);
        if (show_header) drawHeader(g);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 5.0f, 1.0f);
        if (show_header && !expanded) return;
        if (picker_n >= 0) {
            drawPicker(g);
            return;
        }
        if (list_view) {
            drawList(g);
        } else {
            drawTiles(g);
            drawBubble(g);
        }
    }
};

extern "C" void setup_gr0x2epreset(void) {
    GrPreset::registerClass("gr.preset");
}
