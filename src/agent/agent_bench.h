// The workbench: a subpatch holding what was made together with graphical controls, a test source, a
// muted output and a short guide. The AI only describes it ("controls", "test_source", "guide"); the
// boxes, cables and positions are decided here. gr_agent_host.py has the same logic.
#pragma once

#include <cmath>

#include "../core/gr_balloon.h"
#include "agent_patch.h"

namespace gragent {

constexpr size_t kMaxControls = 12, kMaxGuide = 12;
constexpr int kCell = 150, kPerRow = 3, kNoteWidth = 270, kNoteColumn = 490;

// the texts gr.agent writes in the workbench, in the user's language
struct BenchTexts {
    std::string mutedTitle = "Sound starts muted";
    std::string muted = "Click the speaker button of gr.dac~ to hear it, and raise the level with care. Do not also send the "
                        "outlets of this subpatch to a dac~: the sound would be doubled.";
    std::string mutedVanilla = "Switch on the toggle above dac~ to hear it. Do not also send the outlets of this subpatch to a "
                               "dac~: the sound would be doubled.";
    std::string source = "A test source feeds the signal inputs: switch it off to use your own sound.";
    std::string sourceLabel = "test source";
    std::string soundLabel = "sound";

    static BenchTexts of(const json& locale) {
        BenchTexts t;
        const auto it = locale.find("bench");
        if (it == locale.end()) return t;
        t.mutedTitle = str(*it, "mutedTitle", t.mutedTitle);
        t.muted = str(*it, "muted", t.muted);
        t.mutedVanilla = str(*it, "mutedVanilla", t.mutedVanilla);
        t.source = str(*it, "source", t.source);
        t.sourceLabel = str(*it, "sourceLabel", t.sourceLabel);
        t.soundLabel = str(*it, "soundLabel", t.soundLabel);
        return t;
    }
};

// the inlets and outlets of a patch, in order; true: signal
inline void benchPorts(const json& core, std::vector<bool>& inlets, std::vector<bool>& outlets) {
    for (const auto& box : core["objects"]) {
        if (box["type"] != "obj") continue;
        const std::string w = firstWord(box["text"].get<std::string>());
        if (w == "inlet" || w == "inlet~") inlets.push_back(w == "inlet~");
        if (w == "outlet" || w == "outlet~") outlets.push_back(w == "outlet~");
    }
}

// at most n bytes, never inside a UTF-8 sequence
inline std::string benchClip(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

// a word usable as an argument: no spaces nor characters Pd reads as syntax
inline std::string benchWord(const std::string& text) {
    std::string out;
    for (const char c : text)
        if (c == ' ') { if (!out.empty()) out += '_'; }
        else if (c != ',' && c != ';' && c != '$' && c != '\\' && c != '\n' && c != '\t' && c != '\r') out += c;
    return benchClip(out, 40);
}

inline std::string benchNumber(double v) {
    char text[32];
    std::snprintf(text, sizeof text, "%g", v);
    return text;
}

// Checks and normalizes the description of a workbench for a core patch; throws SpecError
inline json checkBench(const json& spec, const json& core) {
    std::vector<bool> inlets, outlets;
    benchPorts(core, inlets, outlets);
    json out = {{"controls", json::array()}, {"guide", json::array()}, {"test_source", "auto"}};
    const auto controls = spec.find("controls");
    if (controls != spec.end() && !controls->is_null()) {
        if (!controls->is_array()) throw SpecError("'controls' must be a list");
        for (const auto& c : *controls) {
            if (out["controls"].size() >= kMaxControls) break;
            if (!c.is_object()) throw SpecError("a control must be an object: " + c.dump());
            const auto to = c.find("to");
            if (to == c.end() || !to->is_number_integer() || to->get<int>() < 0 || to->get<int>() >= static_cast<int>(inlets.size()))
                throw SpecError("control " + c.dump() + ": \"to\" must be an inlet of the patch, from 0 to " +
                                std::to_string(static_cast<int>(inlets.size()) - 1));
            const std::string widget = str(c, "widget", "knob");
            if (widget != "knob" && widget != "slider" && widget != "toggle" && widget != "button" && widget != "number" &&
                widget != "menu")
                throw SpecError("unknown widget '" + widget + "' (knob, slider, toggle, button, number or menu)");
            auto number = [&](const char* key, double fallback) {
                const auto it = c.find(key);
                if (it == c.end() || it->is_null()) return fallback;
                if (!it->is_number()) throw SpecError("control " + c.dump() + ": '" + key + "' must be a number");
                return it->get<double>();
            };
            const double low = number("min", 0), high = number("max", 1);
            if ((widget == "knob" || widget == "slider" || widget == "number") && !(low < high))
                throw SpecError("control " + c.dump() + ": 'min' must be below 'max'");
            const std::string message = str(c, "message");
            if (message.find(';') != std::string::npos || (!message.empty() && message.find("$1") == std::string::npos &&
                                                           widget != "button"))
                throw SpecError("control " + c.dump() + ": 'message' is a message with $1 and without semicolons");
            json options = json::array();
            if (widget == "menu") {
                const auto it = c.find("options");
                if (it != c.end() && it->is_array())
                    for (const auto& o : *it)
                        if (o.is_string() && !benchWord(o.get<std::string>()).empty() && options.size() < 12)
                            options.push_back(benchWord(o.get<std::string>()));
                if (options.size() < 2) throw SpecError("control " + c.dump() + ": a menu needs at least two 'options'");
            }
            out["controls"].push_back({{"to", to->get<int>()}, {"widget", widget}, {"label", benchClip(str(c, "label"), 40)},
                                       {"min", low}, {"max", high}, {"init", number("init", widget == "button" ? 0 : low)},
                                       {"log", str(c, "curve") == "log" && low > 0}, {"message", message}, {"options", options}});
        }
    }
    const std::string source = str(spec, "test_source", "auto");
    if (source != "auto" && source != "noise" && source != "tone" && source != "pulse" && source != "mic" && source != "none")
        throw SpecError("unknown test_source '" + source + "' (pulse, noise, tone, mic or none)");
    out["test_source"] = source;
    const auto guide = spec.find("guide");
    if (guide != spec.end() && guide->is_array())
        for (const auto& g : *guide) {
            if (!g.is_object() || str(g, "text").empty() || out["guide"].size() >= kMaxGuide) continue;
            std::string kind = str(g, "kind", "note");
            if (kind != "tip" && kind != "warning") kind = "note";
            out["guide"].push_back({{"kind", kind}, {"title", benchClip(str(g, "title"), 80)}, {"text", benchClip(str(g, "text"), 700)}});
        }
    return out;
}

// ---------------------------------------------------------------- building

class BenchCanvas {
public:
    explicit BenchCanvas(bool vanilla) : vanilla_(vanilla) {}

    int obj(int x, int y, const std::string& text) { return box("obj", x, y, escapePd(text)); }
    int msg(int x, int y, const std::string& text) { return box("msg", x, y, escapePd(text)); }
    int raw(const std::string& record) {   // a box already written, e.g. a whole subpatch
        records_ += record;
        return count_++;
    }
    void comment(int x, int y, const std::string& text, int columns) {
        box("text", x, y, escapePd(text) + ", f " + std::to_string(columns));
    }
    void connect(int from, int outlet, int to, int inlet) {
        wires_ += "#X connect " + std::to_string(from) + " " + std::to_string(outlet) + " " + std::to_string(to) + " " +
                  std::to_string(inlet) + ";\n";
    }

    // a note of the guide; returns its approximate height
    int note(int x, int y, const std::string& kind, const std::string& title, const std::string& text) {
        const int columns = (kNoteWidth - 24) / 7;
        int lines = 1, line = 0;
        for (const std::string& word : gramsci::balloon::splitText(text)) {
            if (word == gramsci::balloon::kBreak) { ++lines; line = 0; continue; }
            const int length = static_cast<int>(word.size());
            if (line && line + 1 + length > columns) { ++lines; line = length; }
            else line += length + (line ? 1 : 0);
        }
        if (vanilla_) {
            std::string flat = (title.empty() ? "" : title + ": ") + text;
            std::replace(flat.begin(), flat.end(), '\n', ' ');
            comment(x, y, flat, columns);
            return (lines + 1) * 16 + 12;
        }
        obj(x, y, "gr.text @balloon " + kind + " @width " + std::to_string(kNoteWidth) + " @tail none @collapsed 0");
        records_ += "#A gr-keep 1;\n";
        auto data = [&](const char* selector, const std::string& value) {
            records_ += std::string("#A gr-data ") + selector;
            for (const auto& word : gramsci::balloon::encode(value)) records_ += " " + word;
            records_ += ";\n";
        };
        data("balloontext", text);
        if (!title.empty()) data("balloontitle", title);
        return 22 + lines * 17 + 22;
    }

    std::string body() const { return records_ + wires_; }
    bool vanilla() const { return vanilla_; }

private:
    int box(const char* type, int x, int y, const std::string& escaped) {
        records_ += std::string("#X ") + type + " " + std::to_string(x) + " " + std::to_string(y) + " " + escaped + ";\n";
        return count_++;
    }

    bool vanilla_;
    std::string records_, wires_;
    int count_ = 0;
};

struct Bench {
    std::string body;
    int width = 520, height = 300;
};

inline int wrappedLines(const std::string& text, int columns) {
    int lines = 1, line = 0;
    for (const auto& word : splitWords(text)) {
        const int length = static_cast<int>(word.size());
        if (line && line + 1 + length > columns) { ++lines; line = length; }
        else line += length + (line ? 1 : 0);
        for (; line > columns; line -= columns) ++lines;
    }
    return lines;
}

struct Widget {
    int id, height;
};

inline Widget benchWidget(BenchCanvas& c, int x, int y, const json& control) {
    const std::string kind = control["widget"], low = benchNumber(control["min"].get<double>()),
                      high = benchNumber(control["max"].get<double>()), init = benchNumber(control["init"].get<double>());
    const bool log = control["log"].get<bool>();
    std::string options;
    for (const auto& o : control["options"]) options += " " + o.get<std::string>();
    if (c.vanilla()) {
        if (kind == "knob" || kind == "slider")
            return {c.obj(x, y, "hsl 128 15 " + low + " " + high + (log ? " 1" : " 0") +
                                    " 0 empty empty empty -2 -8 0 10 #fcfcfc #000000 #000000 0 1"), 17};
        if (kind == "toggle") return {c.obj(x, y, "tgl"), 25};
        if (kind == "button") return {c.obj(x, y, "bng"), 25};
        if (kind == "menu") return {c.obj(x, y, "hradio 15 1 0 " + std::to_string(control["options"].size()) +
                                                    " empty empty empty 0 -8 0 10 #fcfcfc #000000 #000000 0"), 17};
        return {c.obj(x, y, "nbx 6 18 " + low + " " + high + " 0 0 empty empty empty 0 -8 0 10 #fcfcfc #000000 #000000 0 256"), 20};
    }
    if (kind == "knob")
        return {c.obj(x, y, "gr.knob @size 70 @min " + low + " @max " + high + " @default " + init + " @showval 1" +
                                (log ? " @curve log" : "")), 90};
    if (kind == "slider")
        return {c.obj(x, y, "gr.slider @width 130 @height 22 @mode " + std::string(log ? "log" : "lin") + " @min " + low +
                                " @max " + high), 24};
    if (kind == "toggle") return {c.obj(x, y, "gr.toggle"), 24};
    if (kind == "button") {
        std::string label = benchWord(control["label"].get<std::string>());
        return {c.obj(x, y, "gr.button @text " + (label.empty() ? std::string("go") : label)), 28};
    }
    if (kind == "menu") return {c.obj(x, y, "gr.tab" + options + " @width 135 @height 26"), 28};
    return {c.obj(x, y, "gr.numbox @min " + low + " @max " + high + " @width 70 @height 22"), 24};
}

// a short name for the send and receive of a control, unique among `used`
inline std::string benchName(const std::string& label, std::set<std::string>& used) {
    std::string base = sanitizeName(label, "ctl").substr(0, 8);
    while (!base.empty() && (base.back() == '-' || base.back() == '~')) base.pop_back();
    std::string name = base;
    for (int n = 2; !used.insert(name).second; ++n) name = base + std::to_string(n);
    return "$0-" + name;
}

// The workbench of a core patch. `instance` is the name of an abstraction, "" for a [pd core] made of
// the patch. The panel holds only labels and controls: what connects them to the core (and the test
// source) is in [pd wiring], reached by send and receive, so that no cable crosses the controls.
inline Bench buildBench(const json& core, const std::string& instance, const std::string& title, const json& bench,
                        bool vanilla, const BenchTexts& texts) {
    BenchCanvas c(vanilla), w(vanilla);   // the workbench and its [pd wiring]
    std::vector<bool> inlets, outlets;
    benchPorts(core, inlets, outlets);
    int y = 12;
    c.comment(20, y, title, 62);
    y += commentLines(title) * 16 + 26;

    int bang = -1;
    auto loadbang = [&] {
        if (bang < 0) bang = w.obj(20, 20, "loadbang");
        return bang;
    };
    // what [pd wiring] sends to each inlet of the core
    std::map<int, std::vector<std::pair<int, int>>> feeds;
    std::set<int> controlled;
    std::set<std::string> names;
    const json& controls = bench["controls"];
    int rowHeight = 0, column = 0, wx = 20;
    auto cell = [&] {
        if (column == kPerRow) { column = 0; y += rowHeight; rowHeight = 0; }
        return 20 + column * kCell;
    };
    auto close = [&](int bottom) {
        rowHeight = std::max(rowHeight, bottom - y + 22);
        ++column;
    };
    for (const auto& control : controls) {
        const int x = cell(), to = control["to"];
        std::string label = control["label"];
        if (label.empty()) label = "inlet " + std::to_string(to);
        const std::string name = benchName(label, names), kind = control["widget"], message = control["message"];
        c.comment(x, y, label, 18);
        int cy = y + 20 + 16 * (wrappedLines(label, 18) - 1);
        int receive = -1;
        if (kind != "button") {   // the initial value, sent when the patch opens
            receive = c.obj(x, cy, "r " + name + "-in");
            cy += 28;
            const int init = w.msg(wx, 60, benchNumber(control["init"].get<double>()));
            const int send = w.obj(wx, 90, "s " + name + "-in");
            w.connect(loadbang(), 0, init, 0);
            w.connect(init, 0, send, 0);
        }
        const Widget made = benchWidget(c, x, cy, control);
        cy += made.height + 6;
        if (receive >= 0) c.connect(receive, 0, made.id, 0);
        const int send = c.obj(x, cy, "s " + name);
        // [gr.tab] sends the name first: its index is outlet 1
        c.connect(made.id, kind == "menu" && !vanilla ? 1 : 0, send, 0);
        close(cy + 22);

        int last = w.obj(wx, 140, "r " + name), wy = 170;
        if (!message.empty()) {
            const int m = w.msg(wx, wy, message);
            w.connect(last, 0, m, 0);
            last = m;
            wy += 30;
        } else if (inlets[static_cast<size_t>(to)]) {   // a smooth signal for a signal inlet
            const int pack = w.obj(wx, wy, "pack f 30");
            const int line = w.obj(wx, wy + 30, "line~");
            w.connect(last, 0, pack, 0);
            w.connect(pack, 0, line, 0);
            last = line;
        }
        feeds[to].push_back({last, 0});
        controlled.insert(to);
        wx += 150;
    }

    // a test source for the signal inlets that no control feeds
    std::vector<int> free;
    for (size_t i = 0; i < inlets.size(); ++i)
        if (inlets[i] && !controlled.count(static_cast<int>(i))) free.push_back(static_cast<int>(i));
    std::string source = bench["test_source"];
    if (source == "auto") source = "pulse";
    const bool sourced = !free.empty() && source != "none";
    if (sourced) {
        const int x = cell();
        const std::string name = benchName("source", names);
        c.comment(x, y, texts.sourceLabel, 18);
        const int receive = c.obj(x, y + 20, "r " + name + "-in");
        const int toggle = c.obj(x, y + 48, vanilla ? "tgl" : "gr.toggle");
        const int send = c.obj(x, y + 78, "s " + name);
        c.connect(receive, 0, toggle, 0);
        c.connect(toggle, 0, send, 0);
        close(y + 100);

        const int one = w.msg(wx, 60, "1"), initial = w.obj(wx, 90, "s " + name + "-in");
        w.connect(loadbang(), 0, one, 0);
        w.connect(one, 0, initial, 0);
        const int on = w.obj(wx, 140, "r " + name), pack = w.obj(wx, 170, "pack f 30"), line = w.obj(wx, 200, "line~");
        int signal;
        if (source == "pulse") {
            const int run = w.msg(wx + 240, 140, "1"), metro = w.obj(wx + 240, 170, "metro 600"),
                      hit = w.msg(wx + 240, 200, "1 5, 0 160 5"), env = w.obj(wx + 240, 230, "vline~"),
                      osc = w.obj(wx + 120, 230, "osc~ 330");
            signal = w.obj(wx + 120, 260, "*~");
            w.connect(loadbang(), 0, run, 0);
            w.connect(run, 0, metro, 0);
            w.connect(metro, 0, hit, 0);
            w.connect(hit, 0, env, 0);
            w.connect(osc, 0, signal, 0);
            w.connect(env, 0, signal, 1);
        } else if (source == "noise") signal = w.obj(wx + 120, 260, "noise~");
        else if (source == "tone") signal = w.obj(wx + 120, 260, "osc~ 220");
        else signal = w.obj(wx + 120, 230, vanilla ? "adc~ 1" : "gr.adc~ 1 @mute 1");
        const int level = w.obj(wx + 120, 350, "*~ 0.2"), gain = w.obj(wx + 60, 380, "*~");
        w.connect(on, 0, pack, 0);
        w.connect(pack, 0, line, 0);
        w.connect(signal, 0, level, 0);
        w.connect(level, 0, gain, 0);
        w.connect(line, 0, gain, 1);
        for (const int i : free) feeds[i].push_back({gain, 0});
        wx += 360;
    }
    if (column) y += rowHeight;

    // [pd wiring] and the inlets of the workbench, side by side just above the core
    int wiring = -1;
    if (!feeds.empty() || bang >= 0) {
        int index = 0;
        for (const auto& feed : feeds) {   // in the order of the inlets of the core
            const int out = w.obj(20 + index++ * 110, 430, inlets[static_cast<size_t>(feed.first)] ? "outlet~" : "outlet");
            for (const auto& from : feed.second) w.connect(from.first, from.second, out, 0);
        }
        wiring = c.raw("#N canvas 80 80 " + std::to_string(std::min(wx + 60, 1200)) + " 480 wiring 0;\n" + w.body() +
                       "#X restore 20 " + std::to_string(y) + " pd wiring;\n");
    }
    std::vector<int> in;
    for (size_t i = 0; i < inlets.size(); ++i)
        in.push_back(c.obj(130 + static_cast<int>(i) * 70, y, inlets[i] ? "inlet~" : "inlet"));
    if (wiring >= 0 || !in.empty()) y += 46;

    // the core
    int made;
    if (instance.empty()) {
        const Layout lay = layoutPatch(core);
        std::string sub = "#N canvas 140 140 " + std::to_string(lay.width) + " " + std::to_string(lay.height) + " core 0;\n";
        emitPatch(core, sub);
        sub += "#X restore 20 " + std::to_string(y) + " pd core;\n";
        made = c.raw(sub);
    } else {
        made = c.obj(20, y, instance);
    }
    for (size_t i = 0; i < in.size(); ++i) c.connect(in[i], 0, made, static_cast<int>(i));
    int index = 0;
    for (const auto& feed : feeds) c.connect(wiring, index++, made, feed.first);
    y += 50;

    // a muted output with its note
    std::vector<int> signals;
    for (size_t i = 0; i < outlets.size(); ++i)
        if (outlets[i]) signals.push_back(static_cast<int>(i));
    if (!signals.empty()) {
        const int channels = std::max(2, std::min(static_cast<int>(signals.size()), 8));
        std::string list;
        for (int n = 1; n <= channels; ++n) list += " " + std::to_string(n);
        // one outlet feeds both sides of a stereo pair
        auto from = [&](int n) { return signals[signals.size() == 1 ? 0 : static_cast<size_t>(n) % signals.size()]; };
        const std::string note = (vanilla ? texts.mutedVanilla : texts.muted) + (sourced ? " " + texts.source : "");
        int height;
        if (vanilla) {
            c.comment(20, y, texts.soundLabel, 10);
            const int tgl = c.obj(20, y + 20, "tgl");
            const int pack = c.obj(60, y + 20, "pack f 50");
            const int line = c.obj(60, y + 48, "line~");
            c.connect(tgl, 0, pack, 0);
            c.connect(pack, 0, line, 0);
            std::vector<int> amps;
            for (int n = 0; n < channels; ++n) {
                amps.push_back(c.obj(20 + n * 40, y + 82, "*~"));
                c.connect(made, from(n), amps.back(), 0);
                c.connect(line, 0, amps.back(), 1);
            }
            const int dac = c.obj(20, y + 114, "dac~" + list);
            for (int n = 0; n < channels; ++n) c.connect(amps[static_cast<size_t>(n)], 0, dac, n);
            height = std::max(150, c.note(std::max(190, 40 + channels * 40), y, "warning", texts.mutedTitle, note));
        } else {
            const int dac = c.obj(20, y, "gr.dac~" + list + " @mute 1");
            for (int n = 0; n < channels; ++n) c.connect(made, from(n), dac, n);
            height = std::max(150, c.note(190, y, "warning", texts.mutedTitle, note));
        }
        y += height + 10;
    }

    // the outlets of the workbench, with a number box on the control ones
    for (size_t i = 0; i < outlets.size(); ++i) {
        const int x = 20 + static_cast<int>(i) * 70;
        const int out = c.obj(x, y + (outlets[i] ? 0 : 30), outlets[i] ? "outlet~" : "outlet");
        c.connect(made, static_cast<int>(i), out, 0);
        if (!outlets[i]) {
            const int show = c.raw("#X floatatom " + std::to_string(x) + " " + std::to_string(y) + " 6 0 0 0 - - - 0;\n");
            c.connect(made, static_cast<int>(i), show, 0);
        }
    }
    if (!outlets.empty()) y += 70;

    // the guide, in its own column
    int gy = 12, number = 0;
    for (const auto& g : bench["guide"]) {
        const std::string head = std::to_string(++number) + " " + g["title"].get<std::string>();
        gy += c.note(kNoteColumn, gy, g["kind"], head, g["text"]) + 8;
    }
    Bench out;
    out.body = c.body();
    out.width = bench["guide"].empty() ? kNoteColumn + 10 : kNoteColumn + kNoteWidth + 40;
    out.height = std::min(std::max({y + 30, gy + 20, 300}), 900);
    return out;
}

inline std::string benchSubpatch(const Bench& b, const std::string& name) {
    return "#N canvas 60 60 " + std::to_string(b.width) + " " + std::to_string(b.height) + " " + name + " 0;\n" + b.body +
           "#X restore 0 0 pd " + name + ";\n";
}

inline std::string benchFile(const Bench& b) {
    return "#N canvas 60 60 " + std::to_string(b.width) + " " + std::to_string(b.height) + " 12;\n" + b.body;
}

} // namespace gragent
