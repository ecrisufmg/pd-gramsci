/**
 * @file cue.cpp
 * @brief gr.cue - interactive YAML cue sequencer and live event editor for Pure Data and PlugData
 *
 * Compatible with the yamlseq YAML score format (piece, targets, events, sequence):
 *  - Named targets (one message per parameter, supporting jumps, 2/3-arg ramps for [line]/[line~],
 *    symbols, and uniform {random: [min, max]}) and positional list targets (persistent state + defaults)
 *  - Delayed actions (at: <ms>) scheduled on Pd's logical clock and cancellable via stop/reset
 *  - Raw messages ({to: <receive>, msg: [...]}) and $0 expansion in receive names
 *  - Three views: split (upcoming sequence + inline event/target inspector), list, and stage (teleprompter)
 *  - Full inline editing with undo/redo, drag-to-reorder, number scrubbing, file drop, and YAML save
 *  - The score file is watched and reloaded when saved by another program (@watch 0 turns it off)
 *  - 0-based indexing in all positions, action indices, and info outputs
 *
 * Outlets:
 *  0: symbol <id> of fired event
 *  1: bang when next/bang advances past the end of the sequence
 *  2: info messages (pos, next, pending, loaded, saved)
 */

#include "gramsci.hpp"
#include "gr_cue_core.h"
#include "gr_keymon.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

class GrCue : public gramsci::Object<GrCue> {
public:
    using Color = gramsci::Color;
    using Score = gramsci::cue::Score;
    using Target = gramsci::cue::Target;
    using Action = gramsci::cue::Action;
    using Event = gramsci::cue::Event;
    using Value = gramsci::cue::Value;
    using Atom = gramsci::cue::Atom;

    enum class ViewMode { Split, List, Stage };
    enum class FollowMode { Next, Current, Off };
    enum class InspectorTab { EventTab, TargetsTab };

    struct PendingMsg {
        double due = 0.0;
        gramsci::cue::OutMsg msg;
    };

    struct Rect {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool contains(float px, float py) const {
            return w > 0.0f && h > 0.0f && px >= x && px < x + w && py >= y && py < y + h;
        }
    };

    enum class HitKind {
        None,
        PrevBtn,
        GoBtn,
        StopBtn,
        ResetBtn,
        PieceTitle,
        ViewBtn,
        OpenExtBtn,
        SaveBtn,
        // Sequence pane
        SeqRow,
        SeqGrip,
        SeqFire,
        SeqScrollTrack,
        AddEventBtn,
        DupEventBtn,
        MoveUpBtn,
        MoveDownBtn,
        DelEventBtn,
        // Inspector tabs & controls
        TabEvent,
        TabTargets,
        TestEventBtn,
        UndoBtn,
        AddFirstEventBtn,
        EvIdField,
        EvDescField,
        AddActionBtn,
        InspScrollTrack,
        // Action card fields
        ActAtField,
        ActTargetCycle,
        ActAddParamBtn,
        ActDelBtn,
        ActParamField,
        ActValueField,
        ActDelParamBtn,
        ActRawToField,
        ActRawMsgField,
        // Target card fields
        AddTargetBtn,
        TgtNameField,
        TgtRecvField,
        TgtFormatToggle,
        TgtPrefixField,
        TgtParamsField,
        TgtDefaultsField,
        TgtDelBtn,
        // Stage & diagnostics
        StageNextCard,
        DiagStrip
    };

    struct HitZone {
        HitKind kind = HitKind::None;
        Rect rect;
        int a = -1;  // sequence position, event index, action index, or target index
        int b = -1;  // event index or param index inside action
        std::string tooltip;
    };

    enum class EditKind {
        None,
        Piece,
        EvId,
        EvDesc,
        ActAt,
        ActParam,
        ActValue,
        ActRawTo,
        ActRawMsg,
        TgtName,
        TgtRecv,
        TgtPrefix,
        TgtParams,
        TgtDefaults
    };

    enum { kKeyInlet = 100, kKeyNameInlet = 101, kLuaKeysInlet = 102 };
    static constexpr float kTopH = 28.0f;
    static constexpr float kFooterH = 22.0f;
    static constexpr float kDiagH = 18.0f;
    static constexpr float kScrollW = 6.0f;
    static constexpr size_t kMaxUndo = 64;

    // Score & engine state
    Score score;
    gramsci::cue::Engine engine;
    std::vector<PendingMsg> pending;
    std::set<std::string> warned_missing_recv;
    bool verbose = false;
    bool dirty = false;
    std::string file_path;      // path as configured or passed to load/save
    std::string resolved_path;  // resolved filesystem path when loaded/saved
    std::string editor_cmd;     // optional override for external editor
    std::string inline_err;     // transient inline validation error message

    // Score file watching
    struct FileStamp {
        long long size = -1, mtime = 0;  // size < 0: no such file
        bool operator==(const FileStamp& o) const { return size == o.size && mtime == o.mtime; }
    };
    static constexpr double kWatchMs = 300.0;
    bool watch = true;
    FileStamp seen_stamp;       // file as last handled
    FileStamp polled_stamp;     // file at the previous poll: a change must hold still for one period
    std::string disk_hash;      // contents last read from or written to the score file
    std::string saved_yaml;     // score as last loaded or saved, to tell unsaved edits apart
    std::string restore_hash;   // disk_hash saved with the patch
    t_clock* watch_clock = nullptr;

    // Undo / redo history
    std::vector<Score> undo_stack;
    std::vector<Score> redo_stack;

    // Selection & navigation state
    int selected_event = -1;    // index into score.events
    int seq_scroll = 0;         // pixel scroll offset in sequence list
    int insp_scroll = 0;        // pixel scroll offset in inspector/targets pane
    double last_fire_time = 0.0;

    // Appearance & config
    ViewMode view_mode = ViewMode::Split;
    FollowMode follow_mode = FollowMode::Next;
    InspectorTab insp_tab = InspectorTab::EventTab;
    float row_h = 24.0f;
    float font_size = 11.0f;
    bool show_timer = true;
    bool dark = true;

    Color c_bg, c_well, c_raised, c_border, c_grid, c_text, c_dim, c_accent, c_on_accent, c_play, c_pause, c_rec;

    // Interaction state
    std::vector<HitZone> hit_zones;
    Rect seq_pane_rect{}, insp_pane_rect{};
    int seq_content_h = 0, insp_content_h = 0;
    int hover_zone = -1;

    // Drag states
    enum class DragKind { None, SeqScrollThumb, SeqRowScroll, SeqReorder, InspScrollThumb, InspScroll, ScrubValue };
    DragKind drag_kind = DragKind::None;
    float drag_start_x = 0.0f, drag_start_y = 0.0f;
    int drag_start_scroll = 0;
    int drag_seq_from = -1, drag_seq_to = -1;
    int drag_ev_idx = -1, drag_act_idx = -1, drag_param_idx = -1;
    double scrub_start_val = 0.0;
    bool scrub_undo_pushed = false;

    // Inline editor state
    EditKind edit_kind = EditKind::None;
    int edit_a = -1, edit_b = -1, edit_c = -1;
    Rect edit_rect{};
    std::string edit_buf;
    size_t edit_caret = 0;
    bool edit_select_all = false;
    double edit_start_time = 0.0;
    bool keymon_on = false;
    int last_key_code = 0;
    double last_key_time = 0.0;

    // Clocks
    t_clock* fire_clock = nullptr;
    t_clock* pending_ui_clock = nullptr;
    t_clock* key_clock = nullptr;

    ~GrCue() {
        stopEditing(false);
        stopRenderWorker();
        if (fire_clock) clock_free(fire_clock);
        if (pending_ui_clock) clock_free(pending_ui_clock);
        if (key_clock) clock_free(key_clock);
        if (watch_clock) clock_free(watch_clock);
    }

    // ------------------------------------------------------------------ theme & setup

    void setTheme(bool isDark) {
        dark = isDark;
        c_bg        = dark ? Color(0x1D, 0x20, 0x26) : Color(0xF5, 0xF5, 0xF7);
        c_well      = dark ? Color(0x15, 0x17, 0x1C) : Color(0xE8, 0xEA, 0xEE);
        c_raised    = dark ? Color(0x28, 0x2C, 0x35) : Color(0xFF, 0xFF, 0xFF);
        c_border    = dark ? Color(0x38, 0x3E, 0x4A) : Color(0xC2, 0xC6, 0xD0);
        c_grid      = dark ? Color(0x2A, 0x2F, 0x39) : Color(0xD8, 0xDC, 0xE2);
        c_text      = dark ? Color(0xEB, 0xEE, 0xF5) : Color(0x1E, 0x21, 0x28);
        c_dim       = dark ? Color(0x8E, 0x96, 0xA6) : Color(0x68, 0x70, 0x80);
        c_accent    = dark ? Color(0x4F, 0xA3, 0xE8) : Color(0x25, 0x6D, 0xC8);
        c_on_accent = Color(0xFF, 0xFF, 0xFF);
        c_play      = dark ? Color(0x3C, 0xC3, 0x78) : Color(0x1F, 0x99, 0x55);
        c_pause     = dark ? Color(0xE1, 0xAF, 0x2D) : Color(0xC9, 0x85, 0x0C);
        c_rec       = dark ? Color(0xE6, 0x45, 0x4F) : Color(0xCB, 0x2E, 0x38);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark        = t.dark();
        c_bg        = t.surface;
        c_well      = t.well;
        c_raised    = t.raised;
        c_border    = t.border;
        c_grid      = t.grid;
        c_text      = t.text;
        c_dim       = t.textDim;
        c_accent    = t.accent;
        c_on_accent = t.onAccent;
        c_play      = t.play;
        c_pause     = t.pause;
        c_rec       = t.rec;
    }

    void setup(const gramsci::ArgParser& p) {
        std::string vstr = p.getString("view", "split");
        view_mode = (vstr == "list") ? ViewMode::List : (vstr == "stage") ? ViewMode::Stage : ViewMode::Split;
        std::string fstr = p.getString("follow", "next");
        follow_mode = (fstr == "current") ? FollowMode::Current : (fstr == "off") ? FollowMode::Off : FollowMode::Next;
        row_h = std::clamp(p.getFloat("rowheight rowh", 24.0f), 14.0f, 48.0f);
        font_size = std::clamp(p.getFloat("fontsize fs", 11.0f), 8.0f, 24.0f);
        show_timer = p.getBool("timer", true);
        verbose = p.getBool("verbose", false);
        watch = p.getBool("watch", true);

        std::string argFile = p.getText("file", "");
        bool fileFromPositional = false;
        if (argFile.empty() && !p.positional().empty()) {
            argFile = p.positional()[0].raw;
            fileFromPositional = true;
        }
        file_path = argFile;

        setSize(p.getFloat("width w", 500.0f), p.getFloat("height h", 270.0f));
        setResizable(true, 220, 110, false);

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);
        c_bg     = colorArg(p, "bg bgcolor", c_bg);
        c_well   = colorArg(p, "well", c_well);
        c_accent = colorArg(p, "accent color", c_accent);
        c_play   = colorArg(p, "playcolor play", c_play);
        c_border = colorArg(p, "border bordercolor", c_border);
        c_text   = colorArg(p, "textcolor fg", c_text);

        createInlets(1);
        createOutlets(3);
        bindExtra("#key", kKeyInlet);
        bindExtra("#keyname", kKeyNameInlet);
        bindExtra("luakeys", kLuaKeysInlet);

        fire_clock = clock_new(this, reinterpret_cast<t_method>(&GrCue::onFireTick));
        pending_ui_clock = clock_new(this, reinterpret_cast<t_method>(&GrCue::onUiTick));
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrCue::onKeyPoll));

        watch_clock = clock_new(this, reinterpret_cast<t_method>(&GrCue::onWatchTick));
        acceptFileDrops({"yaml", "yml"});

        if (p.has("seed")) engine.seed(static_cast<unsigned>(p.getFloat("seed", 0.0f)));
        if (!file_path.empty()) {
            loadFileInternal(file_path, !fileFromPositional);
        } else {
            syncEngine(false);
        }
        if (watch) clock_delay(watch_clock, kWatchMs);
    }

    // ------------------------------------------------------------------ path & score helpers

    static bool isAbsolutePath(const std::string& p) {
        if (p.empty()) return false;
        if (p[0] == '/') return true;
        return p.size() > 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':';
    }

    std::string patchDir() const {
        t_canvas* c = canvas();
        if (!c) return ".";
        t_symbol* d = canvas_getdir(c);
        return (d && d->s_name) ? std::string(d->s_name) : std::string(".");
    }

    std::string resolveReadPath(const std::string& raw) const {
        if (raw.empty()) return "";
        if (isAbsolutePath(raw)) return raw;
        const std::string direct = patchDir() + "/" + raw;
        if (FILE* f = std::fopen(direct.c_str(), "rb")) {
            std::fclose(f);
            return direct;
        }
        char dirres[MAXPDSTRING];
        char* nameres = nullptr;
        const int fd = open_via_path(patchDir().c_str(), raw.c_str(), "", dirres, &nameres, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            return std::string(dirres) + "/" + nameres;
        }
        return direct;
    }

    std::string resolveWritePath(const std::string& raw) const {
        if (raw.empty()) return "";
        if (isAbsolutePath(raw)) return raw;
        return patchDir() + "/" + raw;
    }

    void syncEngine(bool preserveCursor) {
        auto sc = std::make_shared<Score>(score);
        if (preserveCursor) {
            int cur = engine.cursor();
            if (cur >= static_cast<int>(score.sequence.size()))
                cur = static_cast<int>(score.sequence.size()) - 1;
            engine.updateScorePreserveCursor(sc, cur);
        } else {
            engine.setScore(sc);
        }
        if (selected_event >= static_cast<int>(score.events.size())) {
            selected_event = score.events.empty() ? -1 : static_cast<int>(score.events.size()) - 1;
        }
        if (selected_event < 0 && !score.events.empty()) {
            selected_event = !score.sequence.empty() ? score.sequence[0] : 0;
        }
    }

    void pushUndo() {
        undo_stack.push_back(score);
        if (undo_stack.size() > kMaxUndo) undo_stack.erase(undo_stack.begin());
        redo_stack.clear();
    }

    void finishEdit(bool markPatchDirty = true) {
        gramsci::cue::validateScore(score);
        dirty = true;
        inline_err.clear();
        syncEngine(true);
        if (markPatchDirty) beginEdit();
        repaint(gramsci::LAYER_MAIN);
    }

    bool doUndo() {
        if (undo_stack.empty()) return false;
        stopEditing(false);
        redo_stack.push_back(score);
        score = std::move(undo_stack.back());
        undo_stack.pop_back();
        gramsci::cue::validateScore(score);
        dirty = true;
        inline_err.clear();
        syncEngine(true);
        beginEdit();
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    bool doRedo() {
        if (redo_stack.empty()) return false;
        stopEditing(false);
        undo_stack.push_back(score);
        score = std::move(redo_stack.back());
        redo_stack.pop_back();
        gramsci::cue::validateScore(score);
        dirty = true;
        inline_err.clear();
        syncEngine(true);
        beginEdit();
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void printDiagnostics() {
        for (const auto& d : score.diagnostics) {
            if (d.error) pd_error(this, "gr.cue: %s", d.text.c_str());
            else post("gr.cue: warning: %s", d.text.c_str());
        }
    }

    void emitInfoLoaded(const std::string& p) {
        if (restoringState()) return;
        t_atom a;
        SETSYMBOL(&a, gensym(p.c_str()));
        outletAnything(2, gensym("loaded"), 1, &a);
    }

    void emitInfoSaved(const std::string& p) {
        if (restoringState()) return;
        t_atom a;
        SETSYMBOL(&a, gensym(p.c_str()));
        outletAnything(2, gensym("saved"), 1, &a);
    }

    void emitInfoPos() {
        if (restoringState()) return;
        const int cur = engine.cursor();
        const int total = static_cast<int>(score.sequence.size());
        t_atom pa[2];
        SETFLOAT(&pa[0], static_cast<t_float>(cur));
        SETFLOAT(&pa[1], static_cast<t_float>(total));
        outletAnything(2, gensym("pos"), 2, pa);

        const int nextEi = engine.eventAt(cur + 1);
        if (nextEi >= 0 && nextEi < static_cast<int>(score.events.size())) {
            t_atom na;
            SETSYMBOL(&na, gensym(score.events[static_cast<size_t>(nextEi)].id.c_str()));
            outletAnything(2, gensym("next"), 1, &na);
        }
        t_atom pendA;
        SETFLOAT(&pendA, static_cast<t_float>(pending.size()));
        outletAnything(2, gensym("pending"), 1, &pendA);
    }

    // ------------------------------------------------------------------ score file watching

    static FileStamp stampOf(const std::string& path) {
        FileStamp s;
        struct stat st;
        if (path.empty() || stat(path.c_str(), &st) != 0) return s;
        s.size = static_cast<long long>(st.st_size);
#if defined(__APPLE__)
        s.mtime = st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#elif defined(__linux__)
        s.mtime = st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#else
        s.mtime = static_cast<long long>(st.st_mtime);
#endif
        return s;
    }

    static bool readText(const std::string& path, std::string& out) {
        std::ifstream f(path, std::ios::in | std::ios::binary);
        if (!f.good()) return false;
        std::ostringstream ss;
        ss << f.rdbuf();
        out = ss.str();
        return true;
    }

    // FNV-1a: stable across platforms, since it is saved with the patch
    static std::string hashText(const std::string& s) {
        unsigned long long h = 1469598103934665603ULL;
        for (unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
        char buf[24];
        std::snprintf(buf, sizeof buf, "x%016llx", h);
        return buf;
    }

    std::string watchedPath() const {
        if (file_path.empty()) return "";
        return !resolved_path.empty() ? resolved_path : resolveReadPath(file_path);
    }

    // take the file as it is now for already seen
    void markSeen(const std::string& path) {
        std::string text;
        seen_stamp = polled_stamp = stampOf(path);
        disk_hash = readText(path, text) ? hashText(text) : std::string();
    }

    bool hasUnsavedEdits() const { return dirty && gramsci::cue::serializeScore(score) != saved_yaml; }

    static void onWatchTick(GrCue* x) {
        gramsci::StateLock lk(x->stateMutex());
        if (!x->watch) return;
        clock_delay(x->watch_clock, kWatchMs);
        x->pollFile();
    }

    void pollFile() {
        const std::string path = watchedPath();
        const FileStamp now = stampOf(path);
        if (now.size < 0 || now == seen_stamp) return;
        if (!(now == polled_stamp)) {  // still being written
            polled_stamp = now;
            return;
        }
        std::string text;
        if (!readText(path, text) || text.empty()) return;
        seen_stamp = now;
        const std::string h = hashText(text);
        if (h == disk_hash) return;
        disk_hash = h;
        applyFileChange(path, text);
    }

    // The file was saved by another program: take it without interrupting the playback
    void applyFileChange(const std::string& path, const std::string& text) {
        auto sc = gramsci::cue::loadScoreText(text);
        if (!sc->ok()) {
            for (const auto& d : sc->diagnostics)
                if (d.error) pd_error(this, "gr.cue: %s", d.text.c_str());
            pd_error(this, "gr.cue: '%s' has errors, previous score kept", path.c_str());
            inline_err = sc->diagnostics.empty() ? "load error" : sc->diagnostics.front().text;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        const std::string incoming = gramsci::cue::serializeScore(*sc);
        if (incoming == gramsci::cue::serializeScore(score)) {  // e.g. only comments changed
            saved_yaml = incoming;
            dirty = false;
            inline_err.clear();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (hasUnsavedEdits()) {
            pd_error(this, "gr.cue: '%s' changed on disk, but there are unsaved edits: "
                           "send 'reload' to take the file or 'save' to overwrite it", path.c_str());
            inline_err = "file changed: unsaved edits kept (reload / save)";
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        stopEditing(false);
        drag_kind = DragKind::None;

        auto idOf = [this](int ei) {
            return (ei >= 0 && ei < static_cast<int>(score.events.size())) ? score.events[static_cast<size_t>(ei)].id
                                                                           : std::string();
        };
        const int oldCursor = engine.cursor();
        const std::string cursorId = idOf(engine.eventAt(oldCursor));
        const std::string selectedId = idOf(selected_event);

        if (!score.events.empty() || !score.targets.empty()) pushUndo();
        score = *sc;
        resolved_path = path;
        saved_yaml = incoming;
        dirty = false;
        inline_err.clear();
        warned_missing_recv.clear();

        // the cursor stays on the same event (the closest occurrence, if it appears more than once)
        int cursor = std::min(oldCursor, static_cast<int>(score.sequence.size()) - 1);
        const int wanted = cursorId.empty() ? -1 : score.findEvent(cursorId);
        int best = -1;
        for (int i = 0; wanted >= 0 && i < static_cast<int>(score.sequence.size()); ++i)
            if (score.sequence[static_cast<size_t>(i)] == wanted &&
                (best < 0 || std::abs(i - oldCursor) < std::abs(best - oldCursor)))
                best = i;
        if (best >= 0) cursor = best;
        engine.updateScorePreserveCursor(std::make_shared<Score>(score), cursor);

        selected_event = selectedId.empty() ? -1 : score.findEvent(selectedId);
        if (selected_event < 0 && !score.events.empty())
            selected_event = !score.sequence.empty() ? score.sequence[0] : 0;
        clampScrolls();
        printDiagnostics();
        post("gr.cue: '%s' changed, reloaded", path.c_str());
        emitInfoLoaded(path);
        emitInfoPos();
        repaint(gramsci::LAYER_MAIN);
    }

    void setWatch(bool on) {
        watch = on;
        if (!watch_clock) return;
        if (watch) clock_delay(watch_clock, kWatchMs);
        else clock_unset(watch_clock);
    }

    bool loadFileInternal(const std::string& pathArg, bool quietIfMissing = false) {
        const std::string full = resolveReadPath(pathArg);
        if (quietIfMissing) {
            FILE* f = std::fopen(full.c_str(), "rb");
            if (!f) {
                syncEngine(false);
                return false;
            }
            std::fclose(f);
        }
        auto sc = gramsci::cue::loadScoreFile(full);
        file_path = pathArg;
        resolved_path = full;
        markSeen(full);
        if (sc->ok()) {
            stopPending();
            stopEditing(false);
            score = *sc;
            saved_yaml = gramsci::cue::serializeScore(score);
            undo_stack.clear();
            redo_stack.clear();
            dirty = false;
            inline_err.clear();
            warned_missing_recv.clear();
            selected_event = !score.sequence.empty() ? score.sequence[0] : (score.events.empty() ? -1 : 0);
            seq_scroll = 0;
            insp_scroll = 0;
            last_fire_time = 0.0;
            syncEngine(false);
            printDiagnostics();
            if (!restoringState()) {
                post("gr.cue: '%s' loaded: %d targets, %d events, %d in sequence",
                     score.piece.empty() ? full.c_str() : score.piece.c_str(),
                     static_cast<int>(score.targets.size()),
                     static_cast<int>(score.events.size()),
                     static_cast<int>(score.sequence.size()));
                emitInfoLoaded(full);
            }
            repaint(gramsci::LAYER_MAIN);
            return true;
        }
        for (const auto& d : sc->diagnostics) {
            if (d.error) pd_error(this, "gr.cue: %s", d.text.c_str());
            else post("gr.cue: warning: %s", d.text.c_str());
        }
        pd_error(this, "gr.cue: score has errors, not loaded");
        inline_err = sc->diagnostics.empty() ? "load error" : sc->diagnostics.front().text;
        repaint(gramsci::LAYER_MAIN);
        return false;
    }

    bool saveFileInternal(const std::string& pathArg) {
        std::string target = pathArg.empty() ? (!resolved_path.empty() ? resolved_path : file_path) : pathArg;
        if (target.empty()) {
            pd_error(this, "gr.cue: no file path set (send 'save <file.yaml>')");
            inline_err = "no file path: send 'save <file.yaml>'";
            repaint(gramsci::LAYER_MAIN);
            return false;
        }
        const std::string full = resolveWritePath(target);
        std::string err;
        if (!gramsci::cue::saveScoreFile(full, score, err)) {
            pd_error(this, "gr.cue: %s", err.c_str());
            inline_err = err;
            repaint(gramsci::LAYER_MAIN);
            return false;
        }
        if (!pathArg.empty()) file_path = pathArg;
        resolved_path = full;
        dirty = false;
        markSeen(full);
        saved_yaml = gramsci::cue::serializeScore(score);
        inline_err.clear();
        post("gr.cue: saved '%s'", full.c_str());
        emitInfoSaved(full);
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    // ------------------------------------------------------------------ playback & clocks

    void deliver(const gramsci::cue::OutMsg& m) {
        t_symbol* name = gensym(m.recv.c_str());
        if (m.recv.find('$') != std::string::npos && canvas())
            name = canvas_realizedollar(canvas(), name);
        if (!name->s_thing) {
            if (warned_missing_recv.insert(m.recv).second)
                pd_error(this, "gr.cue: no [receive %s] found", m.recv.c_str());
            return;
        }
        std::vector<t_atom> av(m.msg.size());
        for (size_t i = 0; i < m.msg.size(); ++i) {
            if (m.msg[i].isSymbol) SETSYMBOL(&av[i], gensym(m.msg[i].s.c_str()));
            else SETFLOAT(&av[i], static_cast<t_float>(m.msg[i].f));
        }
        if (av.empty()) {
            pd_bang(name->s_thing);
        } else if (av[0].a_type == A_FLOAT) {
            pd_typedmess(name->s_thing, &s_list, static_cast<int>(av.size()), av.data());
        } else {
            pd_typedmess(name->s_thing, av[0].a_w.w_symbol, static_cast<int>(av.size()) - 1, av.data() + 1);
        }
        if (verbose) {
            std::string line = "gr.cue -> " + std::string(name->s_name);
            for (const auto& a : m.msg) line += " " + (a.isSymbol ? a.s : gramsci::cue::formatNum(a.f));
            post("%s", line.c_str());
        }
    }

    void rearmFireClock() {
        if (pending.empty()) {
            clock_unset(fire_clock);
        } else {
            clock_set(fire_clock, pending.front().due);
        }
        armUiClock();
    }

    void armUiClock() {
        if (!pending_ui_clock) return;
        if (!pending.empty()) {
            clock_delay(pending_ui_clock, 50.0);
        } else if (show_timer && last_fire_time > 0.0 && engine.cursor() >= 0) {
            clock_delay(pending_ui_clock, 200.0);
        } else {
            clock_unset(pending_ui_clock);
        }
    }

    static void onFireTick(GrCue* x) {
        gramsci::StateLock lk(x->stateMutex());
        const double now = clock_getlogicaltime();
        while (!x->pending.empty() && x->pending.front().due <= now) {
            PendingMsg p = std::move(x->pending.front());
            x->pending.erase(x->pending.begin());
            x->deliver(p.msg);
        }
        x->rearmFireClock();
        x->emitInfoPos();
        x->repaint(gramsci::LAYER_MAIN);
    }

    static void onUiTick(GrCue* x) {
        gramsci::StateLock lk(x->stateMutex());
        x->armUiClock();
        x->repaint(gramsci::LAYER_MAIN);
    }

    void stopPending() {
        pending.clear();
        if (fire_clock) clock_unset(fire_clock);
        armUiClock();
    }

    void resetPlayback() {
        stopPending();
        engine.reset();
        last_fire_time = 0.0;
        updateFollowScroll();
        emitInfoPos();
        repaint(gramsci::LAYER_MAIN);
    }

    void updateFollowScroll() {
        if (follow_mode == FollowMode::Off) return;
        int targetPos = (follow_mode == FollowMode::Next) ? (engine.cursor() + 1) : engine.cursor();
        if (targetPos < 0 && !score.sequence.empty()) targetPos = 0;
        if (targetPos >= static_cast<int>(score.sequence.size()))
            targetPos = static_cast<int>(score.sequence.size()) - 1;
        ensureSeqPosVisible(targetPos);
    }

    void ensureSeqPosVisible(int pos) {
        if (pos < 0 || seq_pane_rect.h <= 0.0f) return;
        const int yTop = static_cast<int>(std::floor(pos * row_h));
        const int yBot = yTop + static_cast<int>(std::ceil(row_h));
        const int viewH = static_cast<int>(seq_pane_rect.h);
        if (yTop < seq_scroll) seq_scroll = yTop;
        else if (yBot > seq_scroll + viewH) seq_scroll = std::max(0, yBot - viewH);
        clampScrolls();
    }

    void runEvent(int eventIndex) {
        if (eventIndex < 0 || eventIndex >= static_cast<int>(score.events.size())) {
            pd_error(this, "gr.cue: invalid event index");
            return;
        }
        const Event& ev = score.events[static_cast<size_t>(eventIndex)];
        selected_event = eventIndex;
        last_fire_time = clock_getlogicaltime();
        outletSymbol(0, gensym(ev.id.c_str()));
        if (verbose) {
            post("gr.cue: event %s%s%s", ev.id.c_str(), ev.desc.empty() ? "" : " - ", ev.desc.c_str());
        }
        for (auto& m : engine.fire(eventIndex)) {
            if (m.at_ms <= 0.0) {
                deliver(m);
            } else {
                PendingMsg p{clock_getsystimeafter(m.at_ms), std::move(m)};
                auto pos = std::upper_bound(pending.begin(), pending.end(), p,
                                            [](const PendingMsg& a, const PendingMsg& b) { return a.due < b.due; });
                pending.insert(pos, std::move(p));
            }
        }
        rearmFireClock();
        updateFollowScroll();
        emitInfoPos();
        repaint(gramsci::LAYER_MAIN);
    }

    void cmdNext() {
        const int pos = engine.cursor() + 1;
        const int ei = engine.eventAt(pos);
        if (ei < 0) {
            outletBang(1);
            emitInfoPos();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        engine.setCursor(pos);
        runEvent(ei);
    }

    void cmdPrev() {
        const int pos = engine.cursor() - 1;
        const int ei = engine.eventAt(pos);
        if (ei < 0) {
            pd_error(this, "gr.cue: no previous event");
            return;
        }
        engine.setCursor(pos);
        runEvent(ei);
    }

    int findEventByAtom(const t_atom* a, std::string& shown) const {
        if (!a) return -1;
        if (a->a_type == A_SYMBOL) {
            shown = a->a_w.w_symbol->s_name;
            return score.findEvent(shown);
        }
        const double f = static_cast<double>(atom_getfloat(const_cast<t_atom*>(a)));
        shown = gramsci::cue::formatNum(f);
        int ei = score.findEvent(shown);
        if (ei >= 0) return ei;
        for (size_t i = 0; i < score.events.size(); ++i) {
            double v = 0.0;
            if (gramsci::cue::parseStrictDouble(score.events[i].id, v) && v == f) return static_cast<int>(i);
        }
        return -1;
    }

    int findEventByTextOrIndex(const std::string& tok) const {
        int ei = score.findEvent(tok);
        if (ei >= 0) return ei;
        double f = 0.0;
        if (gramsci::cue::parseStrictDouble(tok, f)) {
            const int idx = static_cast<int>(std::floor(f));
            if (idx >= 0 && idx < static_cast<int>(score.sequence.size()) && static_cast<double>(idx) == f)
                return score.sequence[static_cast<size_t>(idx)];
        }
        return -1;
    }

    // ------------------------------------------------------------------ score mutations

    std::string makeUniqueEventId(const std::string& base = "E") const {
        int n = static_cast<int>(score.events.size()) + 1;
        while (n < 100000) {
            std::string cand = base + std::to_string(n);
            if (score.findEvent(cand) < 0) return cand;
            ++n;
        }
        return "E";
    }

    std::string makeUniqueTargetName(const std::string& base = "target") const {
        int n = static_cast<int>(score.targets.size()) + 1;
        while (n < 100000) {
            std::string cand = base + std::to_string(n);
            if (score.findTarget(cand) < 0) return cand;
            ++n;
        }
        return "target";
    }

    int addEventAt(int seqInsertPos, const std::string& id, const std::string& desc) {
        std::string eid = id.empty() ? makeUniqueEventId("E") : id;
        if (score.findEvent(eid) >= 0) {
            int k = 2;
            while (score.findEvent(eid + "_" + std::to_string(k)) >= 0) ++k;
            eid += "_" + std::to_string(k);
        }
        pushUndo();
        Event ev;
        ev.id = eid;
        ev.desc = desc;
        if (!score.targets.empty()) {
            Action act;
            act.kind = Action::Kind::Set;
            act.target = 0;
            const Target& tg = score.targets[0];
            if (!tg.params.empty()) {
                Value v;
                v.kind = Value::Kind::Jump;
                auto it = tg.defaults.find(tg.params[0]);
                v.n = {gramsci::cue::Num{false, it != tg.defaults.end() ? it->second : 0.0, 0.0}};
                act.sets.emplace_back(tg.params[0], std::move(v));
            }
            ev.actions.push_back(std::move(act));
        }
        const int newIdx = static_cast<int>(score.events.size());
        score.events.push_back(std::move(ev));
        if (seqInsertPos < 0 || seqInsertPos > static_cast<int>(score.sequence.size())) {
            score.sequence.push_back(newIdx);
        } else {
            score.sequence.insert(score.sequence.begin() + seqInsertPos, newIdx);
            if (engine.cursor() >= seqInsertPos) engine.setCursor(engine.cursor() + 1);
        }
        selected_event = newIdx;
        insp_tab = InspectorTab::EventTab;
        insp_scroll = 0;
        finishEdit();
        return newIdx;
    }

    int duplicateEvent(int evIdx) {
        if (evIdx < 0 || evIdx >= static_cast<int>(score.events.size())) return -1;
        pushUndo();
        Event copy = score.events[static_cast<size_t>(evIdx)];
        std::string base = copy.id + "_copy";
        std::string nid = base;
        int k = 2;
        while (score.findEvent(nid) >= 0) nid = base + std::to_string(k++);
        copy.id = nid;

        const int newIdx = static_cast<int>(score.events.size());
        score.events.push_back(std::move(copy));
        const int pos = engine.positionOf(evIdx);
        if (pos >= 0) {
            score.sequence.insert(score.sequence.begin() + pos + 1, newIdx);
            if (engine.cursor() > pos) engine.setCursor(engine.cursor() + 1);
        } else {
            score.sequence.push_back(newIdx);
        }
        selected_event = newIdx;
        finishEdit();
        return newIdx;
    }

    bool removeEvent(int evIdx) {
        if (evIdx < 0 || evIdx >= static_cast<int>(score.events.size())) return false;
        pushUndo();
        int cur = engine.cursor();
        std::vector<int> newSeq;
        for (int i = 0; i < static_cast<int>(score.sequence.size()); ++i) {
            int s = score.sequence[static_cast<size_t>(i)];
            if (s == evIdx) {
                if (i <= cur && cur >= 0) --cur;
                continue;
            }
            if (s > evIdx) --s;
            newSeq.push_back(s);
        }
        score.events.erase(score.events.begin() + evIdx);
        score.sequence = std::move(newSeq);
        engine.setCursor(cur);
        if (score.events.empty()) selected_event = -1;
        else if (selected_event >= static_cast<int>(score.events.size()))
            selected_event = static_cast<int>(score.events.size()) - 1;
        finishEdit();
        return true;
    }

    bool moveSequencePos(int fromPos, int toPos) {
        const int n = static_cast<int>(score.sequence.size());
        if (fromPos < 0 || fromPos >= n || toPos < 0 || toPos >= n || fromPos == toPos) return false;
        pushUndo();
        const int val = score.sequence[static_cast<size_t>(fromPos)];
        score.sequence.erase(score.sequence.begin() + fromPos);
        score.sequence.insert(score.sequence.begin() + toPos, val);
        int cur = engine.cursor();
        if (cur == fromPos) cur = toPos;
        else if (fromPos < cur && cur <= toPos) --cur;
        else if (toPos <= cur && cur < fromPos) ++cur;
        engine.setCursor(cur);
        finishEdit();
        return true;
    }

    void addActionToEvent(int evIdx) {
        if (evIdx < 0 || evIdx >= static_cast<int>(score.events.size())) return;
        pushUndo();
        Action act;
        if (!score.targets.empty()) {
            act.kind = Action::Kind::Set;
            act.target = 0;
            const Target& tg = score.targets[0];
            std::string pname = tg.params.empty() ? "param" : tg.params[0];
            Value v;
            v.kind = Value::Kind::Jump;
            auto it = tg.defaults.find(pname);
            v.n = {gramsci::cue::Num{false, it != tg.defaults.end() ? it->second : 0.0, 0.0}};
            act.sets.emplace_back(pname, std::move(v));
        } else {
            act.kind = Action::Kind::Raw;
            act.rawRecv = "ctl";
            act.rawMsg = {Atom::symbol("bang")};
        }
        score.events[static_cast<size_t>(evIdx)].actions.push_back(std::move(act));
        finishEdit();
    }

    void cycleActionTarget(int evIdx, int actIdx) {
        if (evIdx < 0 || evIdx >= static_cast<int>(score.events.size())) return;
        auto& acts = score.events[static_cast<size_t>(evIdx)].actions;
        if (actIdx < 0 || actIdx >= static_cast<int>(acts.size())) return;
        pushUndo();
        Action& act = acts[static_cast<size_t>(actIdx)];
        const int nt = static_cast<int>(score.targets.size());
        if (nt == 0) {
            act.kind = Action::Kind::Raw;
            if (act.rawRecv.empty()) act.rawRecv = "ctl";
        } else if (act.kind == Action::Kind::Raw) {
            act.kind = Action::Kind::Set;
            act.target = 0;
        } else {
            const int next = act.target + 1;
            if (next < nt) {
                act.target = next;
            } else {
                act.kind = Action::Kind::Raw;
                if (act.rawRecv.empty()) act.rawRecv = "ctl";
                if (act.rawMsg.empty()) act.rawMsg = {Atom::symbol("bang")};
            }
        }
        if (act.kind == Action::Kind::Set && act.target >= 0 && act.target < nt) {
            const Target& tg = score.targets[static_cast<size_t>(act.target)];
            if (act.sets.empty()) {
                Value v;
                v.kind = Value::Kind::Jump;
                v.n = {gramsci::cue::Num{false, 0.0, 0.0}};
                act.sets.emplace_back(tg.params.empty() ? "param" : tg.params[0], std::move(v));
            } else if (!tg.params.empty()) {
                // Keep valid params or map first param cleanly
                for (size_t i = 0; i < act.sets.size(); ++i) {
                    if (std::find(tg.params.begin(), tg.params.end(), act.sets[i].first) == tg.params.end()) {
                        act.sets[i].first = tg.params[std::min(i, tg.params.size() - 1)];
                    }
                }
            }
            if (tg.format == gramsci::cue::Format::List) {
                for (auto& kv : act.sets) {
                    if (kv.second.kind != Value::Kind::Jump) {
                        double num = kv.second.n.empty() ? 0.0 : kv.second.n[0].a;
                        kv.second.kind = Value::Kind::Jump;
                        kv.second.n = {gramsci::cue::Num{false, num, 0.0}};
                    }
                }
            }
        }
        finishEdit();
    }

    void addParamToAction(int evIdx, int actIdx) {
        if (evIdx < 0 || evIdx >= static_cast<int>(score.events.size())) return;
        auto& acts = score.events[static_cast<size_t>(evIdx)].actions;
        if (actIdx < 0 || actIdx >= static_cast<int>(acts.size())) return;
        Action& act = acts[static_cast<size_t>(actIdx)];
        if (act.kind != Action::Kind::Set || act.target < 0 || act.target >= static_cast<int>(score.targets.size()))
            return;
        const Target& tg = score.targets[static_cast<size_t>(act.target)];
        std::string chosen;
        for (const auto& p : tg.params) {
            bool used = false;
            for (const auto& kv : act.sets)
                if (kv.first == p) used = true;
            if (!used) {
                chosen = p;
                break;
            }
        }
        if (chosen.empty()) {
            chosen = tg.params.empty() ? ("p" + std::to_string(act.sets.size())) : tg.params[0];
        }
        pushUndo();
        Value v;
        v.kind = Value::Kind::Jump;
        auto dit = tg.defaults.find(chosen);
        v.n = {gramsci::cue::Num{false, dit != tg.defaults.end() ? dit->second : 0.0, 0.0}};
        act.sets.emplace_back(chosen, std::move(v));
        finishEdit();
    }

    void addNewTarget() {
        pushUndo();
        Target tg;
        tg.name = makeUniqueTargetName("target");
        tg.recv = tg.name;
        tg.format = gramsci::cue::Format::Named;
        tg.params = {"val"};
        score.targets.push_back(std::move(tg));
        insp_tab = InspectorTab::TargetsTab;
        finishEdit();
    }

    bool removeTargetAt(int ti) {
        if (ti < 0 || ti >= static_cast<int>(score.targets.size())) return false;
        pushUndo();
        for (auto& ev : score.events) {
            std::vector<Action> kept;
            for (auto& act : ev.actions) {
                if (act.kind == Action::Kind::Set) {
                    if (act.target == ti) continue;
                    if (act.target > ti) --act.target;
                }
                kept.push_back(std::move(act));
            }
            ev.actions = std::move(kept);
        }
        score.targets.erase(score.targets.begin() + ti);
        finishEdit();
        return true;
    }

    // ------------------------------------------------------------------ inline text editing

    static size_t prevUtf8(const std::string& s, size_t pos) {
        if (pos == 0) return 0;
        pos = std::min(pos, s.size());
        do { --pos; } while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80);
        return pos;
    }

    static size_t nextUtf8(const std::string& s, size_t pos) {
        if (pos >= s.size()) return s.size();
        do { ++pos; } while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80);
        return pos;
    }

    static void appendUtf8(std::string& out, int cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    void startInlineEdit(EditKind k, const Rect& r, const std::string& initial, int a = -1, int b = -1, int c = -1) {
        if (edit_kind != EditKind::None) stopEditing(true);
        edit_kind = k;
        edit_rect = r;
        edit_a = a;
        edit_b = b;
        edit_c = c;
        edit_buf = initial;
        edit_caret = edit_buf.size();
        edit_select_all = !edit_buf.empty();
        edit_start_time = clock_getlogicaltime();
        inline_err.clear();
        if (needsKeyCapture() && gr_keymon::start(true)) keymon_on = true;
        clock_delay(key_clock, 15.0);
        repaint(gramsci::LAYER_MAIN);
    }

    void stopEditing(bool commit) {
        if (edit_kind == EditKind::None) return;
        const EditKind k = edit_kind;
        const int a = edit_a, b = edit_b, c = edit_c;
        const std::string buf = edit_buf;
        edit_kind = EditKind::None;
        edit_select_all = false;
        if (keymon_on) {
            gr_keymon::stop();
            keymon_on = false;
        }
        if (key_clock) clock_unset(key_clock);
        if (commit) applyInlineEdit(k, a, b, c, buf);
        repaint(gramsci::LAYER_MAIN);
    }

    void applyInlineEdit(EditKind k, int a, int b, int c, const std::string& rawText) {
        const std::string t = gramsci::cue::detail::trimCopy(rawText);
        switch (k) {
            case EditKind::None: break;
            case EditKind::Piece: {
                if (t == score.piece) return;
                pushUndo();
                score.piece = t;
                finishEdit();
                break;
            }
            case EditKind::EvId: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                if (t.empty()) { inline_err = "event id cannot be empty"; return; }
                if (t == score.events[static_cast<size_t>(a)].id) return;
                if (score.findEvent(t) >= 0) {
                    inline_err = "duplicate event id '" + t + "'";
                    pd_error(this, "gr.cue: %s", inline_err.c_str());
                    return;
                }
                pushUndo();
                score.events[static_cast<size_t>(a)].id = t;
                finishEdit();
                break;
            }
            case EditKind::EvDesc: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                if (t == score.events[static_cast<size_t>(a)].desc) return;
                pushUndo();
                score.events[static_cast<size_t>(a)].desc = t;
                finishEdit();
                break;
            }
            case EditKind::ActAt: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                auto& acts = score.events[static_cast<size_t>(a)].actions;
                if (b < 0 || b >= static_cast<int>(acts.size())) return;
                std::string numStr = t;
                if (!numStr.empty() && numStr[0] == '+') numStr.erase(0, 1);
                if (numStr.size() >= 2 && numStr.substr(numStr.size() - 2) == "ms")
                    numStr = gramsci::cue::detail::trimCopy(numStr.substr(0, numStr.size() - 2));
                double v = 0.0;
                if (!gramsci::cue::parseStrictDouble(numStr, v) || v < 0.0) {
                    inline_err = "'at' must be >= 0 ms";
                    return;
                }
                if (acts[static_cast<size_t>(b)].at_ms == v) return;
                pushUndo();
                acts[static_cast<size_t>(b)].at_ms = v;
                finishEdit();
                break;
            }
            case EditKind::ActParam: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                auto& acts = score.events[static_cast<size_t>(a)].actions;
                if (b < 0 || b >= static_cast<int>(acts.size())) return;
                auto& sets = acts[static_cast<size_t>(b)].sets;
                if (c < 0 || c >= static_cast<int>(sets.size()) || t.empty()) return;
                if (sets[static_cast<size_t>(c)].first == t) return;
                pushUndo();
                sets[static_cast<size_t>(c)].first = t;
                finishEdit();
                break;
            }
            case EditKind::ActValue: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                auto& acts = score.events[static_cast<size_t>(a)].actions;
                if (b < 0 || b >= static_cast<int>(acts.size())) return;
                auto& act = acts[static_cast<size_t>(b)];
                if (c < 0 || c >= static_cast<int>(act.sets.size())) return;
                Value val;
                std::string err;
                if (!gramsci::cue::parseInlineValue(t, val, err)) {
                    inline_err = err;
                    pd_error(this, "gr.cue: %s", err.c_str());
                    return;
                }
                if (act.target >= 0 && act.target < static_cast<int>(score.targets.size()) &&
                    score.targets[static_cast<size_t>(act.target)].format == gramsci::cue::Format::List &&
                    val.kind != Value::Kind::Jump) {
                    inline_err = "list target accepts only numbers";
                    pd_error(this, "gr.cue: %s", inline_err.c_str());
                    return;
                }
                pushUndo();
                act.sets[static_cast<size_t>(c)].second = std::move(val);
                finishEdit();
                break;
            }
            case EditKind::ActRawTo: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                auto& acts = score.events[static_cast<size_t>(a)].actions;
                if (b < 0 || b >= static_cast<int>(acts.size()) || t.empty()) return;
                if (acts[static_cast<size_t>(b)].rawRecv == t) return;
                pushUndo();
                acts[static_cast<size_t>(b)].rawRecv = t;
                finishEdit();
                break;
            }
            case EditKind::ActRawMsg: {
                if (a < 0 || a >= static_cast<int>(score.events.size())) return;
                auto& acts = score.events[static_cast<size_t>(a)].actions;
                if (b < 0 || b >= static_cast<int>(acts.size())) return;
                pushUndo();
                acts[static_cast<size_t>(b)].rawMsg = gramsci::cue::parseAtomsLine(t);
                finishEdit();
                break;
            }
            case EditKind::TgtName: {
                if (a < 0 || a >= static_cast<int>(score.targets.size()) || t.empty()) return;
                if (t == score.targets[static_cast<size_t>(a)].name) return;
                if (score.findTarget(t) >= 0) { inline_err = "duplicate target name"; return; }
                pushUndo();
                score.targets[static_cast<size_t>(a)].name = t;
                finishEdit();
                break;
            }
            case EditKind::TgtRecv: {
                if (a < 0 || a >= static_cast<int>(score.targets.size()) || t.empty()) return;
                if (t == score.targets[static_cast<size_t>(a)].recv) return;
                pushUndo();
                score.targets[static_cast<size_t>(a)].recv = t;
                finishEdit();
                break;
            }
            case EditKind::TgtPrefix: {
                if (a < 0 || a >= static_cast<int>(score.targets.size())) return;
                pushUndo();
                score.targets[static_cast<size_t>(a)].prefix = gramsci::cue::parseAtomsLine(t);
                finishEdit();
                break;
            }
            case EditKind::TgtParams: {
                if (a < 0 || a >= static_cast<int>(score.targets.size())) return;
                std::string cleaned = t;
                for (char& ch : cleaned)
                    if (ch == ',' || ch == '[' || ch == ']') ch = ' ';
                std::istringstream in(cleaned);
                std::vector<std::string> params;
                std::set<std::string> seen;
                std::string tok;
                while (in >> tok) {
                    if (seen.insert(tok).second) params.push_back(tok);
                }
                pushUndo();
                score.targets[static_cast<size_t>(a)].params = std::move(params);
                finishEdit();
                break;
            }
            case EditKind::TgtDefaults: {
                if (a < 0 || a >= static_cast<int>(score.targets.size())) return;
                std::string cleaned = t;
                for (char& ch : cleaned)
                    if (ch == '{' || ch == '}') ch = ' ';
                std::map<std::string, double> defs;
                std::istringstream in(cleaned);
                std::string part;
                while (std::getline(in, part, ',')) {
                    const size_t col = part.find(':');
                    if (col == std::string::npos) continue;
                    const std::string k = gramsci::cue::detail::trimCopy(part.substr(0, col));
                    const std::string vs = gramsci::cue::detail::trimCopy(part.substr(col + 1));
                    double dv = 0.0;
                    if (!k.empty() && gramsci::cue::parseStrictDouble(vs, dv)) defs[k] = dv;
                }
                pushUndo();
                score.targets[static_cast<size_t>(a)].defaults = std::move(defs);
                finishEdit();
                break;
            }
        }
    }

    void handleEditKey(int code) {
        if (edit_kind == EditKind::None) return;
        if (code == 27) {
            stopEditing(false);
            return;
        }
        if (code == 10 || code == 13) {
            stopEditing(true);
            return;
        }
        if (code == gr_keymon::Left) {
            edit_select_all = false;
            edit_caret = prevUtf8(edit_buf, edit_caret);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == gr_keymon::Right) {
            edit_select_all = false;
            edit_caret = nextUtf8(edit_buf, edit_caret);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == gr_keymon::Home) {
            edit_select_all = false;
            edit_caret = 0;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == gr_keymon::End) {
            edit_select_all = false;
            edit_caret = edit_buf.size();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == gr_keymon::SelectAll) {
            edit_select_all = !edit_buf.empty();
            edit_caret = edit_buf.size();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == gr_keymon::ClearLine) {
            edit_buf.clear();
            edit_caret = 0;
            edit_select_all = false;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == 8) {
            if (edit_select_all) {
                edit_buf.clear();
                edit_caret = 0;
                edit_select_all = false;
            } else if (edit_caret > 0) {
                const size_t p = prevUtf8(edit_buf, edit_caret);
                edit_buf.erase(p, edit_caret - p);
                edit_caret = p;
            }
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code == gr_keymon::ForwardDelete) {
            if (edit_select_all) {
                edit_buf.clear();
                edit_caret = 0;
                edit_select_all = false;
            } else if (edit_caret < edit_buf.size()) {
                const size_t nx = nextUtf8(edit_buf, edit_caret);
                edit_buf.erase(edit_caret, nx - edit_caret);
            }
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (code >= 32) {
            if (edit_select_all) {
                edit_buf.clear();
                edit_caret = 0;
                edit_select_all = false;
            }
            std::string bytes;
            appendUtf8(bytes, code);
            edit_buf.insert(edit_caret, bytes);
            edit_caret += bytes.size();
            repaint(gramsci::LAYER_MAIN);
        }
    }

    static void onKeyPoll(GrCue* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->edit_kind == EditKind::None) return;
        int code = 0;
        while (self->edit_kind != EditKind::None && gr_keymon::pop(code)) {
            if (code == gr_keymon::Click) {
                if (clock_gettimesince(self->edit_start_time) > 120.0) {
                    self->stopEditing(true);
                    return;
                }
                continue;
            }
            self->handleEditKey(code);
        }
        if (self->edit_kind != EditKind::None) clock_delay(self->key_clock, 15.0);
    }

    static std::string atomText(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char b[48];
        std::snprintf(b, sizeof(b), "%g", static_cast<double>(a.a_w.w_float));
        return b;
    }

    static int keyNameToCode(const std::string& n) {
        static const std::map<std::string, int> names = {
            {"Return", 10}, {"Enter", 10}, {"KP_Enter", 10}, {"Escape", 27}, {"BackSpace", 8},
            {"Delete", gr_keymon::ForwardDelete}, {"Left", gr_keymon::Left}, {"Right", gr_keymon::Right},
            {"Home", gr_keymon::Home}, {"End", gr_keymon::End}, {"space", 32}, {"period", '.'},
            {"comma", ','}, {"minus", '-'}, {"plus", '+'}, {"equal", '='}, {"apostrophe", '\''},
            {"quotedbl", '"'}, {"slash", '/'}, {"backslash", '\\'}, {"bar", '|'}, {"semicolon", ';'},
            {"colon", ':'}, {"less", '<'}, {"greater", '>'}, {"question", '?'}, {"exclam", '!'},
            {"at", '@'}, {"numbersign", '#'}, {"dollar", '$'}, {"percent", '%'}, {"ampersand", '&'},
            {"asterisk", '*'}, {"parenleft", '('}, {"parenright", ')'}, {"bracketleft", '['},
            {"bracketright", ']'}, {"braceleft", '{'}, {"braceright", '}'}, {"underscore", '_'},
            {"asciitilde", '~'}, {"grave", '`'}, {"asciicircum", '^'}
        };
        auto it = names.find(n);
        if (it != names.end()) return it->second;
        if (n.size() == 1) return static_cast<unsigned char>(n[0]);
        if (n.size() == 4 && n.rfind("KP_", 0) == 0) return static_cast<unsigned char>(n[3]);
        return 0;
    }

    void handleKeyOnce(int code) {
        if (code == last_key_code && last_key_time > 0.0 && clock_gettimesince(last_key_time) < 40.0) return;
        last_key_code = code;
        last_key_time = clock_getlogicaltime();
        handleEditKey(code);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (edit_kind == EditKind::None || keymon_on) return;
        if (id == kKeyInlet) {
            if (argc < 1 || argv[0].a_type != A_FLOAT) return;
            const int code = static_cast<int>(atom_getfloat(&argv[0]));
            if (code >= 32) handleKeyOnce(code);
        } else if (id == kKeyNameInlet || id == kLuaKeysInlet) {
            if (argc < 2 || argv[0].a_type != A_FLOAT) return;
            if (atom_getfloat(&argv[0]) == 0.0f) {
                last_key_code = 0;  // reset dedup on key-up so fast repeated chars work
                return;
            }
            const int code = keyNameToCode(atomText(argv[1]));
            if (code) handleKeyOnce(code);
        }
    }

    // ------------------------------------------------------------------ layout & drawing helpers

    std::string fitText(std::string text, float fs, float room) const {
        if (room <= 4.0f) return "";
        if (textWidth(text, fs) <= room) return text;
        while (!text.empty()) {
            text.erase(prevUtf8(text, text.size()));
            if (text.empty()) break;
            if (textWidth(text + "...", fs) <= room) return text + "...";
        }
        return "";
    }

    static std::string formatElapsed(double ms) {
        const int sec = std::max(0, static_cast<int>(std::floor(ms / 1000.0)));
        const int m = sec / 60;
        const int s = sec % 60;
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%d:%02d", m, s);
        return std::string(buf);
    }

    std::string actionSummaryLine(const Action& act) const {
        std::string prefix = act.at_ms > 0.0 ? ("+" + gramsci::cue::formatNumCompact(act.at_ms) + "ms  ") : "";
        if (act.kind == Action::Kind::Raw) {
            return prefix + "raw -> " + act.rawRecv + " " + gramsci::cue::formatAtoms(act.rawMsg);
        }
        if (act.target < 0 || act.target >= static_cast<int>(score.targets.size())) return prefix + "?";
        std::string s = prefix + score.targets[static_cast<size_t>(act.target)].name + ": ";
        for (size_t i = 0; i < act.sets.size(); ++i) {
            if (i) s += ", ";
            s += act.sets[i].first + " " + gramsci::cue::formatValueCompact(act.sets[i].second);
        }
        return s;
    }

    void addHit(HitKind k, Rect r, int a = -1, int b = -1) {
        hit_zones.push_back({k, r, a, b, {}});
    }

    int maxSeqScroll() const {
        return std::max(0, seq_content_h - static_cast<int>(seq_pane_rect.h));
    }

    int maxInspScroll() const {
        return std::max(0, insp_content_h - static_cast<int>(insp_pane_rect.h));
    }

    void clampScrolls() {
        seq_scroll = std::clamp(seq_scroll, 0, maxSeqScroll());
        insp_scroll = std::clamp(insp_scroll, 0, maxInspScroll());
    }

    ViewMode effectiveView() const {
        if (view_mode == ViewMode::Split && width() < 320) return ViewMode::List;
        return view_mode;
    }

    float maxPendingRemainingMs() const {
        if (pending.empty()) return 0.0f;
        const double now = clock_getlogicaltime();
        double maxDue = now;
        for (const auto& p : pending)
            if (p.due > maxDue) maxDue = p.due;
        return static_cast<float>(std::max(0.0, maxDue - now));
    }

    // ------------------------------------------------------------------ drawing

    static Color inkOn(const Color& bg) { return gramsci::theme::contrastInk(bg); }

    void drawIconBtn(gramsci::Graphics& g, const Rect& r, const char* icon, bool active, bool accentFill,
                     const Color& iconCol, int zoneIdx) {
        const bool hov = (zoneIdx >= 0 && zoneIdx == hover_zone);
        g.setColor(accentFill ? c_play : active ? c_accent.withAlpha(0.22f) : hov ? c_raised : c_well);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
        g.setColor(accentFill ? c_play : active ? c_accent : c_border);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 4.0f, 1.0f);
        g.setColor(accentFill ? inkOn(c_play) : iconCol);
        const float isz = std::min(12.0f, std::min(r.w, r.h) - 6.0f);
        g.drawLucideIcon(icon, r.x + (r.w - isz) * 0.5f, r.y + (r.h - isz) * 0.5f, isz, 1.6f, accentFill);
    }

    void drawSmallBtn(gramsci::Graphics& g, const Rect& r, const std::string& label, bool active, bool accentFill,
                      int zoneIdx, float fs = 9.5f) {
        const bool hov = (zoneIdx >= 0 && zoneIdx == hover_zone);
        g.setColor(accentFill ? c_accent : active ? c_accent.withAlpha(0.22f) : hov ? c_raised : c_well);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 3.5f);
        g.setColor(accentFill ? c_accent : active ? c_accent : c_border);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 3.5f, 1.0f);
        g.setColor(accentFill ? inkOn(c_accent) : c_text);
        const float tw = textWidth(label, fs);
        drawTextCY(g, label, r.x + std::max(2.0f, (r.w - tw) * 0.5f), r.y + r.h * 0.5f, r.w - 2.0f, fs);
    }

    void drawInlineOverlay(gramsci::Graphics& g) {
        if (edit_kind == EditKind::None) return;
        const Rect& r = edit_rect;
        g.setColor(c_surfaceFallback());
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 3.0f);
        g.setColor(c_accent);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 3.0f, 1.5f);

        const float fs = std::clamp(font_size - 0.5f, 9.0f, 13.0f);
        const float pad = 4.0f;
        const float room = std::max(8.0f, r.w - pad * 2.0f);
        const float cy = r.y + r.h * 0.5f;

        const size_t cur = std::min(edit_caret, edit_buf.size());
        size_t start = 0;
        while (start < cur && textWidth(edit_buf.substr(start, cur - start), fs) > room - 4.0f)
            start = nextUtf8(edit_buf, start);
        size_t end = cur;
        while (end < edit_buf.size()) {
            const size_t nx = nextUtf8(edit_buf, end);
            if (textWidth(edit_buf.substr(start, nx - start), fs) > room) break;
            end = nx;
        }
        const std::string vis = edit_buf.substr(start, end - start);
        const float visW = textWidth(vis, fs);

        if (edit_select_all && !vis.empty()) {
            g.setColor(c_accent.withAlpha(0.28f));
            g.fillRoundedRect(r.x + pad - 1.0f, r.y + 2.0f, std::min(room + 2.0f, visW + 2.0f), r.h - 4.0f, 2.0f);
        }
        if (!vis.empty()) {
            g.setColor(c_text);
            drawTextCY(g, vis, r.x + pad, cy, room + 2.0f, fs);
        }
        const float cx = r.x + pad + textWidth(edit_buf.substr(start, cur - start), fs);
        g.setColor(c_accent);
        g.drawLine(cx, r.y + 3.0f, cx, r.y + r.h - 3.0f, 1.5f);
    }

    Color c_surfaceFallback() const { return dark ? Color(0x11, 0x13, 0x18) : Color(0xFF, 0xFF, 0xFF); }

    void drawScrollbar(gramsci::Graphics& g, const Rect& track, int contentH, int scroll) {
        if (contentH <= static_cast<int>(track.h) || track.h < 12.0f) return;
        g.setColor(c_well);
        g.fillRoundedRect(track.x, track.y, track.w, track.h, 3.0f);
        const float ratio = track.h / static_cast<float>(contentH);
        const float thumbH = std::max(14.0f, track.h * ratio);
        const float maxS = static_cast<float>(std::max(1, contentH - static_cast<int>(track.h)));
        const float ty = track.y + (track.h - thumbH) * (static_cast<float>(scroll) / maxS);
        g.setColor(c_dim.withAlpha(0.65f));
        g.fillRoundedRect(track.x, ty, track.w, thumbH, 3.0f);
    }

    void draw(gramsci::Graphics& g) {
        hit_zones.clear();
        const float W = static_cast<float>(width());
        const float H = static_cast<float>(height());
        const ViewMode evView = effectiveView();

        // Outer frame
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 5.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 5.0f, 1.0f);

        // Top bar background
        g.setColor(c_well);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kTopH - 1.0f, 4.0f);
        g.setColor(c_grid);
        g.drawLine(1.0f, kTopH, W - 1.0f, kTopH, 1.0f);

        // Top bar transport buttons
        float bx = 6.0f;
        const float by = 4.0f, bh = 20.0f;
        const bool hasGoRoom = W >= 330.0f;
        const float prevW = 22.0f;
        const float goW = hasGoRoom ? 44.0f : 26.0f;
        const float stopW = 22.0f;
        const float rstW = 22.0f;

        Rect rPrev{bx, by, prevW, bh};
        bx += prevW + 3.0f;
        Rect rGo{bx, by, goW, bh};
        bx += goW + 3.0f;
        Rect rStop{bx, by, stopW, bh};
        bx += stopW + 3.0f;
        Rect rRst{bx, by, rstW, bh};
        bx += rstW + (W < 300.0f ? 4.0f : 8.0f);

        const int zPrev = static_cast<int>(hit_zones.size());
        addHit(HitKind::PrevBtn, rPrev);
        const int zGo = static_cast<int>(hit_zones.size());
        addHit(HitKind::GoBtn, rGo);
        const int zStop = static_cast<int>(hit_zones.size());
        addHit(HitKind::StopBtn, rStop);
        const int zRst = static_cast<int>(hit_zones.size());
        addHit(HitKind::ResetBtn, rRst);

        drawIconBtn(g, rPrev, "skip-back", false, false, c_text, zPrev);

        // GO button
        const bool goHov = (zGo == hover_zone);
        const Color goBg = goHov ? Color::lerp(c_play, c_text, 0.15f) : c_play;
        g.setColor(goBg);
        g.fillRoundedRect(rGo.x, rGo.y, rGo.w, rGo.h, 4.0f);
        g.setColor(inkOn(goBg));
        g.drawLucideIcon("play", rGo.x + 5.0f, rGo.y + 4.5f, 11.0f, 1.5f, true);
        if (hasGoRoom) {
            drawTextCY(g, "GO", rGo.x + 19.0f, rGo.y + rGo.h * 0.5f, 22.0f, 9.5f);
        }

        const bool hasPending = !pending.empty();
        drawIconBtn(g, rStop, "square", hasPending, false, hasPending ? c_pause : c_dim, zStop);
        drawIconBtn(g, rRst, "rotate-ccw", false, false, c_dim, zRst);

        // Top-right utility buttons
        float rx = W - 6.0f;
        const float utilW = 20.0f;
        Rect rSave{rx - utilW, by, utilW, bh};
        rx -= utilW + 3.0f;
        const bool hasFile = !file_path.empty() || !resolved_path.empty();
        Rect rExt{};
        int zExt = -1;
        if (hasFile) {
            rExt = {rx - utilW, by, utilW, bh};
            rx -= utilW + 3.0f;
            zExt = static_cast<int>(hit_zones.size());
            addHit(HitKind::OpenExtBtn, rExt);
        }
        const float viewW = W >= 380.0f ? 42.0f : 22.0f;
        Rect rView{rx - viewW, by, viewW, bh};
        rx -= viewW + 6.0f;

        const int zSave = static_cast<int>(hit_zones.size());
        addHit(HitKind::SaveBtn, rSave);
        const int zView = static_cast<int>(hit_zones.size());
        addHit(HitKind::ViewBtn, rView);

        drawIconBtn(g, rSave, "save", dirty, false, dirty ? c_accent : c_dim, zSave);
        if (zExt >= 0) drawIconBtn(g, rExt, "external-link", false, false, c_dim, zExt);

        const char* viewLabel = (view_mode == ViewMode::Split) ? "Split"
                                : (view_mode == ViewMode::List) ? "List"
                                                                : "Stage";
        if (viewW > 26.0f) {
            drawSmallBtn(g, rView, viewLabel, false, false, zView, 8.5f);
        } else {
            drawIconBtn(g, rView, view_mode == ViewMode::Stage ? "focus" : "rows-3", false, false, c_dim, zView);
        }

        // Center status: piece title + cursor position + pending/timer badge
        float statusRight = rx;
        std::string badge;
        Color badgeCol = c_dim;
        if (hasPending) {
            char bbuf[32];
            std::snprintf(bbuf, sizeof(bbuf), "%d · %.1fs", static_cast<int>(pending.size()),
                          maxPendingRemainingMs() / 1000.0f);
            badge = bbuf;
            badgeCol = c_pause;
        } else if (show_timer && last_fire_time > 0.0 && engine.cursor() >= 0) {
            badge = formatElapsed(clock_gettimesince(last_fire_time));
            badgeCol = c_dim;
        }
        if (!badge.empty() && statusRight - bx > 90.0f) {
            const float bw = textWidth(badge, 9.0f) + 10.0f;
            Rect rBadge{statusRight - bw, by + 2.0f, bw, bh - 4.0f};
            statusRight -= bw + 6.0f;
            g.setColor(badgeCol.withAlpha(0.18f));
            g.fillRoundedRect(rBadge.x, rBadge.y, rBadge.w, rBadge.h, 3.0f);
            g.setColor(badgeCol);
            drawTextCY(g, badge, rBadge.x + 5.0f, rBadge.y + rBadge.h * 0.5f, bw - 6.0f, 9.0f);
        }

        const int seqLen = static_cast<int>(score.sequence.size());
        const int cur = engine.cursor();
        std::string posStr = (cur >= 0 ? std::to_string(cur) : "-") + "/" + std::to_string(seqLen);
        const float posW = textWidth(posStr, 9.5f) + 8.0f;
        if (statusRight - bx > posW + 24.0f) {
            statusRight -= posW;
            g.setColor(c_dim);
            drawTextCY(g, posStr, statusRight + 2.0f, by + bh * 0.5f, posW, 9.5f);
        }

        const float titleRoom = statusRight - bx - 4.0f;
        if (titleRoom > 24.0f) {
            Rect rPiece{bx, by + 1.0f, titleRoom, bh - 2.0f};
            addHit(HitKind::PieceTitle, rPiece);
            std::string title = score.piece;
            if (title.empty()) title = file_path.empty() ? "Untitled" : file_path;
            if (dirty) title = "* " + title;
            g.setColor(score.piece.empty() ? c_dim : c_text);
            drawTextCY(g, fitText(title, 10.0f, titleRoom - 4.0f), rPiece.x + 2.0f, rPiece.y + rPiece.h * 0.5f,
                       titleRoom, 10.0f);
        }

        // Bottom diagnostics strip if needed
        const bool showDiag = !score.diagnostics.empty() || !inline_err.empty();
        const float diagH = showDiag ? kDiagH : 0.0f;
        const float bodyY = kTopH + 1.0f;
        const float bodyH = std::max(20.0f, H - bodyY - diagH - 1.0f);

        if (evView == ViewMode::Stage) {
            drawStageView(g, 1.0f, bodyY, W - 2.0f, bodyH);
        } else if (evView == ViewMode::List) {
            drawSequencePane(g, 1.0f, bodyY, W - 2.0f, bodyH);
        } else {
            const float seqW = std::clamp(std::floor(W * 0.41f), 132.0f, 236.0f);
            drawSequencePane(g, 1.0f, bodyY, seqW, bodyH);
            g.setColor(c_grid);
            g.drawLine(1.0f + seqW, bodyY, 1.0f + seqW, bodyY + bodyH, 1.0f);
            drawInspectorPane(g, 2.0f + seqW, bodyY, W - 3.0f - seqW, bodyH);
        }

        if (showDiag) {
            drawDiagnosticsStrip(g, 1.0f, H - diagH - 1.0f, W - 2.0f, diagH);
        }

        drawInlineOverlay(g);
    }

    void drawDiagnosticsStrip(gramsci::Graphics& g, float x, float y, float w, float h) {
        int errs = 0, warns = 0;
        std::string firstMsg = inline_err;
        for (const auto& d : score.diagnostics) {
            if (d.error) {
                ++errs;
                if (firstMsg.empty()) firstMsg = d.text;
            } else {
                ++warns;
                if (firstMsg.empty()) firstMsg = d.text;
            }
        }
        const bool isErr = errs > 0 || !inline_err.empty();
        const Color col = isErr ? c_rec : c_pause;
        Rect r{x, y, w, h};
        addHit(HitKind::DiagStrip, r);
        g.setColor(col.withAlpha(0.16f));
        g.fillRect(x, y, w, h);
        g.setColor(c_grid);
        g.drawLine(x, y, x + w, y, 1.0f);

        std::string summary;
        if (!inline_err.empty()) {
            summary = inline_err;
        } else {
            if (errs > 0) summary += std::to_string(errs) + (errs == 1 ? " error" : " errors");
            if (warns > 0) {
                if (!summary.empty()) summary += ", ";
                summary += std::to_string(warns) + (warns == 1 ? " warning" : " warnings");
            }
            if (!firstMsg.empty()) summary += ": " + firstMsg;
        }
        g.setColor(col);
        drawTextCY(g, fitText(summary, 9.0f, w - 12.0f), x + 6.0f, y + h * 0.5f, w - 8.0f, 9.0f);
    }

    void drawSequencePane(gramsci::Graphics& g, float x, float y, float w, float h) {
        const float listH = std::max(10.0f, h - kFooterH);
        seq_pane_rect = {x, y, w, listH};

        // Compute ordered display items: sequence entries first, then unsequenced events
        struct RowEntry {
            bool inSeq = true;
            int seqPos = -1;
            int evIdx = -1;
        };
        std::vector<RowEntry> rows;
        std::set<int> inSeqSet;
        for (int i = 0; i < static_cast<int>(score.sequence.size()); ++i) {
            const int ei = score.sequence[static_cast<size_t>(i)];
            rows.push_back({true, i, ei});
            inSeqSet.insert(ei);
        }
        std::vector<int> offSeq;
        for (int i = 0; i < static_cast<int>(score.events.size()); ++i) {
            if (!inSeqSet.count(i)) offSeq.push_back(i);
        }
        const int divH = offSeq.empty() ? 0 : 18;
        for (int ei : offSeq) rows.push_back({false, -1, ei});

        seq_content_h = static_cast<int>(rows.size()) * static_cast<int>(std::ceil(row_h)) + divH + 4;
        clampScrolls();

        const bool hasScroll = seq_content_h > static_cast<int>(listH);
        const float rowW = w - (hasScroll ? kScrollW + 4.0f : 2.0f);
        const int curPos = engine.cursor();
        const int nextPos = curPos + 1;

        float ry = y + 2.0f - static_cast<float>(seq_scroll);
        bool drewDivider = false;

        for (size_t i = 0; i < rows.size(); ++i) {
            const RowEntry& re = rows[i];
            if (!re.inSeq && !drewDivider) {
                drewDivider = true;
                if (ry + 16.0f >= y && ry <= y + listH) {
                    g.setColor(c_dim.withAlpha(0.6f));
                    drawTextCY(g, "off-sequence", x + 8.0f, ry + 9.0f, rowW - 12.0f, 8.5f);
                    g.setColor(c_grid);
                    g.drawLine(x + 76.0f, ry + 9.0f, x + rowW - 6.0f, ry + 9.0f, 1.0f);
                }
                ry += static_cast<float>(divH);
            }

            if (ry + row_h > y && ry < y + listH && re.evIdx >= 0 &&
                re.evIdx < static_cast<int>(score.events.size())) {
                // Clip strictly inside listH so rows never bleed into top bar or footer
                const float visTop = std::max(ry, y);
                const float visBot = std::min(ry + row_h - 1.0f, y + listH);
                if (visBot - visTop >= 6.0f) {
                    const Event& ev = score.events[static_cast<size_t>(re.evIdx)];
                    const bool isCur = re.inSeq && re.seqPos == curPos;
                    const bool isNext = re.inSeq && re.seqPos == nextPos;
                    const bool isPast = re.inSeq && re.seqPos < curPos;
                    const bool isSel = (re.evIdx == selected_event);

                    Rect rRow{x + 2.0f, visTop, rowW - 2.0f, visBot - visTop};
                    const int zRow = static_cast<int>(hit_zones.size());
                    addHit(HitKind::SeqRow, rRow, re.seqPos, re.evIdx);

                    if (re.inSeq) {
                        Rect rGrip{rRow.x, rRow.y, std::min(22.0f, rRow.w), rRow.h};
                        addHit(HitKind::SeqGrip, rGrip, re.seqPos, re.evIdx);
                    }

                    const float fireW = 20.0f;
                    Rect rFire{rRow.x + rRow.w - fireW - 2.0f, rRow.y + 1.0f, fireW, std::max(8.0f, rRow.h - 2.0f)};
                    const int zFire = static_cast<int>(hit_zones.size());
                    addHit(HitKind::SeqFire, rFire, re.seqPos, re.evIdx);

                    // Row background
                    if (isSel) {
                        g.setColor(c_accent.withAlpha(0.18f));
                        g.fillRoundedRect(rRow.x, rRow.y, rRow.w, rRow.h, 3.0f);
                    } else if (isCur) {
                        g.setColor(c_play.withAlpha(0.12f));
                        g.fillRoundedRect(rRow.x, rRow.y, rRow.w, rRow.h, 3.0f);
                    } else if (zRow == hover_zone || zFire == hover_zone) {
                        g.setColor(c_raised.withAlpha(0.7f));
                        g.fillRoundedRect(rRow.x, rRow.y, rRow.w, rRow.h, 3.0f);
                    }

                    if (isSel) {
                        g.setColor(c_accent.withAlpha(0.7f));
                        g.strokeRoundedRect(rRow.x, rRow.y, rRow.w, rRow.h, 3.0f, 1.0f);
                    }

                    // Left status bar (current = green, next = accent)
                    if (isCur || isNext) {
                        g.setColor(isCur ? c_play : c_accent);
                        g.fillRoundedRect(rRow.x + 1.0f, rRow.y + 2.0f, 3.0f, std::max(2.0f, rRow.h - 4.0f), 1.5f);
                    }

                    const float midY = (visTop + visBot) * 0.5f;
                    const float fs = std::clamp(font_size - 1.0f, 8.5f, 13.0f);
                    float cx = rRow.x + 7.0f;

                    // 0-based index
                    std::string idxTxt = re.inSeq ? std::to_string(re.seqPos) : "-";
                    const float idxW = 16.0f;
                    g.setColor(isCur ? c_play : isNext ? c_accent : c_dim.withAlpha(isPast ? 0.6f : 0.85f));
                    drawTextCY(g, idxTxt, cx, midY, idxW, 9.0f);
                    cx += idxW + 2.0f;

                    // Optional NEXT pill
                    float rightRoom = rFire.x - 3.0f;
                    if (isNext && rightRoom - cx > 72.0f) {
                        const float nw = 30.0f;
                        Rect rNext{rightRoom - nw, midY - 6.5f, nw, 13.0f};
                        rightRoom -= nw + 4.0f;
                        g.setColor(c_accent.withAlpha(0.24f));
                        g.fillRoundedRect(rNext.x, rNext.y, rNext.w, rNext.h, 3.0f);
                        g.setColor(c_accent);
                        drawTextCY(g, "NEXT", rNext.x + 4.0f, midY, nw - 4.0f, 7.5f);
                    }

                    // Event ID
                    const float idMax = std::min(76.0f, std::max(24.0f, (rightRoom - cx) * 0.45f));
                    const std::string idFit = fitText(ev.id, fs, idMax);
                    const float idW = std::min(idMax, textWidth(idFit, fs) + 6.0f);
                    g.setColor(isPast && !isSel ? c_dim : c_text);
                    drawTextCY(g, idFit, cx, midY, idW, fs);
                    cx += idW + 2.0f;

                    // Description
                    if (rightRoom - cx > 16.0f && !ev.desc.empty()) {
                        g.setColor(c_dim.withAlpha(isPast ? 0.65f : 0.9f));
                        drawTextCY(g, fitText(ev.desc, 9.0f, rightRoom - cx), cx, midY, rightRoom - cx, 9.0f);
                    }

                    // Row fire button
                    const bool fireHov = (zFire == hover_zone);
                    if (isSel || isNext || isCur || zRow == hover_zone || fireHov) {
                        g.setColor(fireHov ? c_play : c_dim.withAlpha(0.8f));
                        g.drawLucideIcon("play", rFire.x + 5.0f, midY - 4.5f, 9.0f, 1.5f, fireHov);
                    }
                }
            }
            ry += row_h;
        }

        // Drag reorder insertion indicator
        if (drag_kind == DragKind::SeqReorder && drag_seq_to >= 0) {
            const float iy = y + 2.0f - static_cast<float>(seq_scroll) + static_cast<float>(drag_seq_to) * row_h;
            if (iy >= y && iy <= y + listH) {
                g.setColor(c_accent);
                g.drawLine(x + 4.0f, iy, x + rowW - 4.0f, iy, 2.0f);
            }
        }

        if (hasScroll) {
            Rect rScroll{x + w - kScrollW - 2.0f, y + 2.0f, kScrollW, listH - 4.0f};
            addHit(HitKind::SeqScrollTrack, rScroll);
            drawScrollbar(g, rScroll, seq_content_h, seq_scroll);
        }

        // Sequence pane footer
        const float fy = y + listH;
        g.setColor(c_well);
        g.fillRect(x, fy, w, kFooterH);
        g.setColor(c_grid);
        g.drawLine(x, fy, x + w, fy, 1.0f);

        const float bsz = 18.0f, btop = fy + 2.0f;
        float fx = x + 4.0f;
        auto footBtn = [&](HitKind hk, const std::string& lbl, bool enabled) {
            const float bw = std::max(18.0f, textWidth(lbl, 9.0f) + 8.0f);
            if (fx + bw > x + w - 2.0f) return;
            Rect r{fx, btop, bw, bsz};
            fx += bw + 3.0f;
            const int zi = enabled ? static_cast<int>(hit_zones.size()) : -1;
            if (enabled) addHit(hk, r);
            drawSmallBtn(g, r, lbl, false, false, zi, 9.0f);
        };
        const bool hasSel = (selected_event >= 0 && selected_event < static_cast<int>(score.events.size()));
        const int selPos = hasSel ? engine.positionOf(selected_event) : -1;
        footBtn(HitKind::AddEventBtn, "+", true);
        footBtn(HitKind::DupEventBtn, "Dup", hasSel);
        footBtn(HitKind::MoveUpBtn, "Up", selPos > 0);
        footBtn(HitKind::MoveDownBtn, "Dn", selPos >= 0 && selPos + 1 < static_cast<int>(score.sequence.size()));
        footBtn(HitKind::DelEventBtn, "x", hasSel);
    }

    void drawInspectorPane(gramsci::Graphics& g, float x, float y, float w, float h) {
        const float tabH = 22.0f;
        g.setColor(c_well.withAlpha(0.55f));
        g.fillRect(x, y, w, tabH);
        g.setColor(c_grid);
        g.drawLine(x, y + tabH, x + w, y + tabH, 1.0f);

        float tx = x + 6.0f;
        const float ty = y + 2.0f, th = 18.0f;
        Rect rEvTab{tx, ty, 46.0f, th};
        tx += 49.0f;
        const std::string tgtLbl = "Targets (" + std::to_string(score.targets.size()) + ")";
        const float tgtW = std::max(58.0f, textWidth(tgtLbl, 9.0f) + 12.0f);
        Rect rTgtTab{tx, ty, tgtW, th};

        const int zEvTab = static_cast<int>(hit_zones.size());
        addHit(HitKind::TabEvent, rEvTab);
        const int zTgtTab = static_cast<int>(hit_zones.size());
        addHit(HitKind::TabTargets, rTgtTab);

        drawSmallBtn(g, rEvTab, "Event", insp_tab == InspectorTab::EventTab, false, zEvTab, 9.0f);
        drawSmallBtn(g, rTgtTab, tgtLbl, insp_tab == InspectorTab::TargetsTab, false, zTgtTab, 9.0f);

        // Right-aligned Test & Undo buttons
        float rx = x + w - 6.0f;
        if (insp_tab == InspectorTab::EventTab && selected_event >= 0 &&
            selected_event < static_cast<int>(score.events.size())) {
            const float testW = 38.0f;
            Rect rTest{rx - testW, ty, testW, th};
            rx -= testW + 4.0f;
            const int zTest = static_cast<int>(hit_zones.size());
            addHit(HitKind::TestEventBtn, rTest);
            drawSmallBtn(g, rTest, "Test", false, false, zTest, 9.0f);
        }
        if (!undo_stack.empty() && rx - (tx + tgtW) > 42.0f) {
            const float uW = 36.0f;
            Rect rUndo{rx - uW, ty, uW, th};
            const int zUndo = static_cast<int>(hit_zones.size());
            addHit(HitKind::UndoBtn, rUndo);
            drawSmallBtn(g, rUndo, "Undo", false, false, zUndo, 9.0f);
        }

        const float cy = y + tabH + 1.0f;
        const float ch = std::max(10.0f, h - tabH - 1.0f);
        insp_pane_rect = {x, cy, w, ch};

        if (insp_tab == InspectorTab::TargetsTab) {
            drawTargetsInspector(g, x, cy, w, ch);
        } else {
            drawEventInspector(g, x, cy, w, ch);
        }
    }

    void drawEventInspector(gramsci::Graphics& g, float x, float y, float w, float h) {
        if (selected_event < 0 || selected_event >= static_cast<int>(score.events.size())) {
            insp_content_h = static_cast<int>(h);
            const float bw = std::min(140.0f, w - 20.0f);
            Rect rBtn{x + (w - bw) * 0.5f, y + h * 0.5f - 18.0f, bw, 22.0f};
            const int zBtn = static_cast<int>(hit_zones.size());
            addHit(HitKind::AddFirstEventBtn, rBtn);
            drawSmallBtn(g, rBtn, "+ Create first cue", false, true, zBtn, 9.5f);
            g.setColor(c_dim);
            const std::string hint = "or drop a .yaml score here";
            const float hw = textWidth(hint, 9.0f);
            drawTextCY(g, hint, x + std::max(4.0f, (w - hw) * 0.5f), rBtn.y + 34.0f, w - 8.0f, 9.0f);
            return;
        }

        const Event& ev = score.events[static_cast<size_t>(selected_event)];
        const float headH = 26.0f;

        // Event header: ID pill + desc field + "+ Action" button
        const float pad = 6.0f;
        const float addActW = 54.0f;
        Rect rAddAct{x + w - pad - addActW, y + 4.0f, addActW, 18.0f};
        const int zAddAct = static_cast<int>(hit_zones.size());
        addHit(HitKind::AddActionBtn, rAddAct);
        drawSmallBtn(g, rAddAct, "+ Action", false, false, zAddAct, 9.0f);

        const float idW = std::clamp(textWidth(ev.id, 10.0f) + 14.0f, 34.0f, 76.0f);
        Rect rId{x + pad, y + 4.0f, idW, 18.0f};
        const int zId = static_cast<int>(hit_zones.size());
        addHit(HitKind::EvIdField, rId);
        g.setColor(c_accent.withAlpha(0.18f));
        g.fillRoundedRect(rId.x, rId.y, rId.w, rId.h, 3.0f);
        g.setColor(zId == hover_zone ? c_accent : c_accent.withAlpha(0.55f));
        g.strokeRoundedRect(rId.x, rId.y, rId.w, rId.h, 3.0f, 1.0f);
        g.setColor(c_text);
        drawTextCY(g, fitText(ev.id, 10.0f, idW - 8.0f), rId.x + 5.0f, rId.y + rId.h * 0.5f, idW - 6.0f, 10.0f);

        const float descX = rId.x + idW + 4.0f;
        const float descW = std::max(20.0f, rAddAct.x - descX - 4.0f);
        Rect rDesc{descX, y + 4.0f, descW, 18.0f};
        const int zDesc = static_cast<int>(hit_zones.size());
        addHit(HitKind::EvDescField, rDesc);
        g.setColor(zDesc == hover_zone ? c_raised : c_well);
        g.fillRoundedRect(rDesc.x, rDesc.y, rDesc.w, rDesc.h, 3.0f);
        g.setColor(zDesc == hover_zone ? c_accent : c_border);
        g.strokeRoundedRect(rDesc.x, rDesc.y, rDesc.w, rDesc.h, 3.0f, 1.0f);
        g.setColor(ev.desc.empty() ? c_dim : c_text);
        drawTextCY(g, fitText(ev.desc.empty() ? "Add description..." : ev.desc, 9.5f, descW - 8.0f),
                   rDesc.x + 5.0f, rDesc.y + rDesc.h * 0.5f, descW - 6.0f, 9.5f);

        g.setColor(c_grid);
        g.drawLine(x, y + headH, x + w, y + headH, 1.0f);

        // Scrollable actions list below header
        const float listY = y + headH + 1.0f;
        const float listH = std::max(10.0f, h - headH - 1.0f);
        insp_pane_rect = {x, listY, w, listH};

        int totalH = 4;
        for (const auto& act : ev.actions) {
            const int nrows = (act.kind == Action::Kind::Raw) ? 2 : std::max(1, static_cast<int>(act.sets.size()));
            totalH += 22 + nrows * 19 + 8;
        }
        insp_content_h = totalH;
        clampScrolls();

        const bool hasScroll = insp_content_h > static_cast<int>(listH);
        const float cardW = w - pad * 2.0f - (hasScroll ? kScrollW + 4.0f : 0.0f);
        float ay = listY + 4.0f - static_cast<float>(insp_scroll);

        if (ev.actions.empty()) {
            g.setColor(c_dim);
            drawTextCY(g, "No actions yet. Click '+ Action' above.", x + 10.0f, listY + 18.0f, cardW, 9.5f);
        }

        for (size_t ai = 0; ai < ev.actions.size(); ++ai) {
            const Action& act = ev.actions[ai];
            const int nrows = (act.kind == Action::Kind::Raw) ? 2 : std::max(1, static_cast<int>(act.sets.size()));
            const float cardH = static_cast<float>(22 + nrows * 19 + 4);
            const bool visible = (ay + cardH > listY + 2.0f && ay < listY + listH - 2.0f);
            if (visible && ay >= listY - 4.0f && ay + cardH <= listY + listH + 4.0f) {
                g.setColor(c_well);
                g.fillRoundedRect(x + pad, ay, cardW, cardH, 4.0f);
                g.setColor(c_border);
                g.strokeRoundedRect(x + pad, ay, cardW, cardH, 4.0f, 1.0f);

                // Action header row
                const float hx = x + pad + 4.0f, hy = ay + 3.0f, hh = 17.0f;
                const std::string atLbl = (act.at_ms > 0.0) ? ("+" + gramsci::cue::formatNumCompact(act.at_ms) + "ms")
                                                            : "0ms";
                const float atW = std::max(30.0f, textWidth(atLbl, 8.5f) + 10.0f);
                Rect rAt{hx, hy, atW, hh};
                const int zAt = static_cast<int>(hit_zones.size());
                addHit(HitKind::ActAtField, rAt, selected_event, static_cast<int>(ai));
                g.setColor(act.at_ms > 0.0 ? c_pause.withAlpha(0.22f) : c_raised);
                g.fillRoundedRect(rAt.x, rAt.y, rAt.w, rAt.h, 3.0f);
                g.setColor(zAt == hover_zone ? c_accent : (act.at_ms > 0.0 ? c_pause : c_border));
                g.strokeRoundedRect(rAt.x, rAt.y, rAt.w, rAt.h, 3.0f, 1.0f);
                g.setColor(act.at_ms > 0.0 ? c_pause : c_dim);
                drawTextCY(g, atLbl, rAt.x + 4.0f, hy + hh * 0.5f, atW - 4.0f, 8.5f);

                // Right buttons on action header: [x] and [+p]
                float hRight = x + pad + cardW - 4.0f;
                Rect rDel{hRight - 16.0f, hy, 16.0f, hh};
                hRight -= 19.0f;
                const int zDel = static_cast<int>(hit_zones.size());
                addHit(HitKind::ActDelBtn, rDel, selected_event, static_cast<int>(ai));
                drawSmallBtn(g, rDel, "x", false, false, zDel, 8.5f);

                if (act.kind == Action::Kind::Set) {
                    Rect rAddP{hRight - 24.0f, hy, 24.0f, hh};
                    hRight -= 27.0f;
                    const int zAddP = static_cast<int>(hit_zones.size());
                    addHit(HitKind::ActAddParamBtn, rAddP, selected_event, static_cast<int>(ai));
                    drawSmallBtn(g, rAddP, "+p", false, false, zAddP, 8.5f);
                }

                // Target pill
                const std::string tName =
                    (act.kind == Action::Kind::Raw)
                        ? "raw"
                        : ((act.target >= 0 && act.target < static_cast<int>(score.targets.size()))
                               ? score.targets[static_cast<size_t>(act.target)].name
                               : "?");
                const float tW = std::min(hRight - (hx + atW + 6.0f), std::max(36.0f, textWidth(tName, 9.0f) + 12.0f));
                if (tW > 20.0f) {
                    Rect rTgt{hx + atW + 4.0f, hy, tW, hh};
                    const int zTgt = static_cast<int>(hit_zones.size());
                    addHit(HitKind::ActTargetCycle, rTgt, selected_event, static_cast<int>(ai));
                    drawSmallBtn(g, rTgt, fitText(tName, 9.0f, tW - 6.0f), act.kind == Action::Kind::Raw, false, zTgt,
                                 9.0f);

                    const float subX = rTgt.x + tW + 5.0f;
                    if (hRight - subX > 24.0f && act.kind == Action::Kind::Set && act.target >= 0 &&
                        act.target < static_cast<int>(score.targets.size())) {
                        const Target& tg = score.targets[static_cast<size_t>(act.target)];
                        std::string sub = "-> " + tg.recv;
                        if (tg.format == gramsci::cue::Format::List) sub += " · list";
                        g.setColor(c_dim);
                        drawTextCY(g, fitText(sub, 8.5f, hRight - subX), subX, hy + hh * 0.5f, hRight - subX, 8.5f);
                    }
                }

                // Body rows
                float py = ay + 23.0f;
                if (act.kind == Action::Kind::Raw) {
                    auto drawRawRow = [&](const char* lbl, const std::string& val, HitKind hk) {
                        g.setColor(c_dim);
                        drawTextCY(g, lbl, hx + 2.0f, py + 8.5f, 26.0f, 9.0f);
                        Rect rVal{hx + 28.0f, py + 1.0f, std::max(24.0f, cardW - 36.0f), 16.0f};
                        const int zv = static_cast<int>(hit_zones.size());
                        addHit(hk, rVal, selected_event, static_cast<int>(ai));
                        g.setColor(zv == hover_zone ? c_raised : c_bg);
                        g.fillRoundedRect(rVal.x, rVal.y, rVal.w, rVal.h, 2.5f);
                        g.setColor(zv == hover_zone ? c_accent : c_grid);
                        g.strokeRoundedRect(rVal.x, rVal.y, rVal.w, rVal.h, 2.5f, 1.0f);
                        g.setColor(c_text);
                        drawTextCY(g, fitText(val.empty() ? "(empty)" : val, 9.0f, rVal.w - 6.0f), rVal.x + 4.0f,
                                   rVal.y + rVal.h * 0.5f, rVal.w - 6.0f, 9.0f);
                        py += 19.0f;
                    };
                    drawRawRow("to:", act.rawRecv, HitKind::ActRawToField);
                    drawRawRow("msg:", gramsci::cue::formatAtoms(act.rawMsg), HitKind::ActRawMsgField);
                } else {
                    for (size_t pi = 0; pi < act.sets.size(); ++pi) {
                        const auto& kv = act.sets[pi];
                        const float pw = std::clamp(cardW * 0.30f, 38.0f, 84.0f);
                        Rect rParam{hx + 2.0f, py + 1.0f, pw, 16.0f};
                        const int zParam = static_cast<int>(hit_zones.size());
                        HitZone hzP{HitKind::ActParamField, rParam, static_cast<int>(ai), static_cast<int>(pi), {}};
                        hit_zones.push_back(hzP);

                        g.setColor(zParam == hover_zone ? c_raised : c_well);
                        g.fillRoundedRect(rParam.x, rParam.y, rParam.w, rParam.h, 2.5f);
                        g.setColor(zParam == hover_zone ? c_accent : c_grid);
                        g.strokeRoundedRect(rParam.x, rParam.y, rParam.w, rParam.h, 2.5f, 1.0f);
                        g.setColor(c_text);
                        drawTextCY(g, fitText(kv.first, 9.0f, pw - 6.0f), rParam.x + 4.0f, rParam.y + rParam.h * 0.5f,
                                   pw - 6.0f, 9.0f);

                        Rect rDelP{x + pad + cardW - 20.0f, py + 1.0f, 16.0f, 16.0f};
                        const int zDelP = static_cast<int>(hit_zones.size());
                        hit_zones.push_back({HitKind::ActDelParamBtn, rDelP, static_cast<int>(ai), static_cast<int>(pi), {}});
                        drawSmallBtn(g, rDelP, "x", false, false, zDelP, 8.0f);

                        const float vx = rParam.x + pw + 4.0f;
                        const float vw = std::max(24.0f, rDelP.x - vx - 4.0f);
                        Rect rVal{vx, py + 1.0f, vw, 16.0f};
                        const int zVal = static_cast<int>(hit_zones.size());
                        hit_zones.push_back({HitKind::ActValueField, rVal, static_cast<int>(ai), static_cast<int>(pi), {}});

                        const bool isRamp = (kv.second.kind == Value::Kind::Ramp2 || kv.second.kind == Value::Kind::Ramp3);
                        const bool isRand = !kv.second.n.empty() && kv.second.n[0].random;
                        Color valBg = isRamp ? c_accent.withAlpha(0.14f) : isRand ? c_pause.withAlpha(0.14f) : c_bg;
                        g.setColor(zVal == hover_zone ? c_raised : valBg);
                        g.fillRoundedRect(rVal.x, rVal.y, rVal.w, rVal.h, 2.5f);
                        g.setColor(zVal == hover_zone ? c_accent : (isRamp ? c_accent.withAlpha(0.5f) : c_grid));
                        g.strokeRoundedRect(rVal.x, rVal.y, rVal.w, rVal.h, 2.5f, 1.0f);
                        g.setColor(isRamp ? c_accent : isRand ? c_pause : c_text);
                        const std::string valTxt = gramsci::cue::formatValueCompact(kv.second);
                        drawTextCY(g, fitText(valTxt, 9.0f, vw - 6.0f), rVal.x + 4.0f, rVal.y + rVal.h * 0.5f, vw - 6.0f,
                                   9.0f);

                        py += 19.0f;
                    }
                }
            }
            ay += cardH + 6.0f;
        }

        if (hasScroll) {
            Rect rScroll{x + w - kScrollW - 2.0f, listY + 2.0f, kScrollW, listH - 4.0f};
            addHit(HitKind::InspScrollTrack, rScroll);
            drawScrollbar(g, rScroll, insp_content_h, insp_scroll);
        }
    }

    void drawTargetsInspector(gramsci::Graphics& g, float x, float y, float w, float h) {
        const float pad = 6.0f;
        const float headH = 26.0f;

        Rect rAddT{x + pad, y + 4.0f, 72.0f, 18.0f};
        const int zAddT = static_cast<int>(hit_zones.size());
        addHit(HitKind::AddTargetBtn, rAddT);
        drawSmallBtn(g, rAddT, "+ Target", false, false, zAddT, 9.0f);

        g.setColor(c_grid);
        g.drawLine(x, y + headH, x + w, y + headH, 1.0f);

        const float listY = y + headH + 1.0f;
        const float listH = std::max(10.0f, h - headH - 1.0f);
        insp_pane_rect = {x, listY, w, listH};

        int totalH = 4;
        for (const auto& tg : score.targets) {
            const bool showDefs = (tg.format == gramsci::cue::Format::List) || !tg.defaults.empty();
            totalH += (showDefs ? 102 : 83) + 6;
        }
        insp_content_h = totalH;
        clampScrolls();

        const bool hasScroll = insp_content_h > static_cast<int>(listH);
        const float cardW = w - pad * 2.0f - (hasScroll ? kScrollW + 4.0f : 0.0f);
        float ay = listY + 4.0f - static_cast<float>(insp_scroll);

        if (score.targets.empty()) {
            g.setColor(c_dim);
            drawTextCY(g, "No targets declared. Click '+ Target' above.", x + 10.0f, listY + 18.0f, cardW, 9.5f);
        }

        for (size_t ti = 0; ti < score.targets.size(); ++ti) {
            const Target& tg = score.targets[ti];
            const bool showDefs = (tg.format == gramsci::cue::Format::List) || !tg.defaults.empty();
            const float cardH = showDefs ? 102.0f : 83.0f;
            if (ay >= listY - 4.0f && ay + cardH <= listY + listH + 4.0f) {
                g.setColor(c_well);
                g.fillRoundedRect(x + pad, ay, cardW, cardH, 4.0f);
                g.setColor(c_border);
                g.strokeRoundedRect(x + pad, ay, cardW, cardH, 4.0f, 1.0f);

                const float fx = x + pad + 5.0f;
                float ry = ay + 4.0f;

                // Row 0: name + format toggle + delete
                Rect rDel{x + pad + cardW - 21.0f, ry, 16.0f, 17.0f};
                const int zDel = static_cast<int>(hit_zones.size());
                addHit(HitKind::TgtDelBtn, rDel, static_cast<int>(ti));
                drawSmallBtn(g, rDel, "x", false, false, zDel, 8.5f);

                Rect rFmt{rDel.x - 48.0f, ry, 44.0f, 17.0f};
                const int zFmt = static_cast<int>(hit_zones.size());
                addHit(HitKind::TgtFormatToggle, rFmt, static_cast<int>(ti));
                drawSmallBtn(g, rFmt, tg.format == gramsci::cue::Format::List ? "list" : "named",
                             tg.format == gramsci::cue::Format::List, false, zFmt, 8.5f);

                Rect rName{fx, ry, std::max(30.0f, rFmt.x - fx - 4.0f), 17.0f};
                const int zName = static_cast<int>(hit_zones.size());
                addHit(HitKind::TgtNameField, rName, static_cast<int>(ti));
                g.setColor(zName == hover_zone ? c_raised : c_accent.withAlpha(0.14f));
                g.fillRoundedRect(rName.x, rName.y, rName.w, rName.h, 3.0f);
                g.setColor(zName == hover_zone ? c_accent : c_accent.withAlpha(0.45f));
                g.strokeRoundedRect(rName.x, rName.y, rName.w, rName.h, 3.0f, 1.0f);
                g.setColor(c_text);
                drawTextCY(g, fitText(tg.name, 9.5f, rName.w - 6.0f), rName.x + 4.0f, rName.y + rName.h * 0.5f,
                           rName.w - 6.0f, 9.5f);
                ry += 20.0f;

                auto drawTgtField = [&](const char* lbl, const std::string& val, HitKind hk) {
                    const float lw = 42.0f;
                    g.setColor(c_dim);
                    drawTextCY(g, lbl, fx, ry + 8.0f, lw, 8.5f);
                    Rect rf{fx + lw, ry, std::max(24.0f, cardW - lw - 10.0f), 16.0f};
                    const int zf = static_cast<int>(hit_zones.size());
                    addHit(hk, rf, static_cast<int>(ti));
                    g.setColor(zf == hover_zone ? c_raised : c_bg);
                    g.fillRoundedRect(rf.x, rf.y, rf.w, rf.h, 2.5f);
                    g.setColor(zf == hover_zone ? c_accent : c_grid);
                    g.strokeRoundedRect(rf.x, rf.y, rf.w, rf.h, 2.5f, 1.0f);
                    g.setColor(val.empty() ? c_dim : c_text);
                    drawTextCY(g, fitText(val.empty() ? "-" : val, 8.5f, rf.w - 6.0f), rf.x + 4.0f,
                               rf.y + rf.h * 0.5f, rf.w - 6.0f, 8.5f);
                    ry += 19.0f;
                };

                drawTgtField("recv:", tg.recv, HitKind::TgtRecvField);
                drawTgtField("prefix:", gramsci::cue::formatAtoms(tg.prefix), HitKind::TgtPrefixField);
                std::string pStr;
                for (size_t pi = 0; pi < tg.params.size(); ++pi) {
                    if (pi) pStr += ", ";
                    pStr += tg.params[pi];
                }
                drawTgtField("params:", pStr, HitKind::TgtParamsField);
                if (showDefs) {
                    std::string dStr;
                    for (const auto& kv : tg.defaults) {
                        if (!dStr.empty()) dStr += ", ";
                        dStr += kv.first + ": " + gramsci::cue::formatNum(kv.second);
                    }
                    drawTgtField("dflt:", dStr, HitKind::TgtDefaultsField);
                }
            }
            ay += cardH + 6.0f;
        }

        if (hasScroll) {
            Rect rScroll{x + w - kScrollW - 2.0f, listY + 2.0f, kScrollW, listH - 4.0f};
            addHit(HitKind::InspScrollTrack, rScroll);
            drawScrollbar(g, rScroll, insp_content_h, insp_scroll);
        }
    }

    void drawStageView(gramsci::Graphics& g, float x, float y, float w, float h) {
        const float pad = 8.0f;
        const int curPos = engine.cursor();
        const int nextPos = curPos + 1;
        const int curEi = engine.eventAt(curPos);
        const int nextEi = engine.eventAt(nextPos);
        const int total = static_cast<int>(score.sequence.size());

        const float curH = std::max(38.0f, std::floor((h - pad * 3.0f) * 0.34f));
        const float nextY = y + pad + curH + pad;
        const float nextH = std::max(44.0f, h - curH - pad * 3.0f);

        // Current cue card
        Rect rCur{x + pad, y + pad, w - pad * 2.0f, curH};
        g.setColor(c_well);
        g.fillRoundedRect(rCur.x, rCur.y, rCur.w, rCur.h, 5.0f);
        g.setColor(curEi >= 0 ? c_play.withAlpha(0.6f) : c_border);
        g.strokeRoundedRect(rCur.x, rCur.y, rCur.w, rCur.h, 5.0f, 1.0f);

        g.setColor(curEi >= 0 ? c_play : c_dim);
        drawTextCY(g, "CURRENT", rCur.x + 10.0f, rCur.y + 11.0f, 70.0f, 8.5f);
        if (curEi >= 0 && curEi < static_cast<int>(score.events.size())) {
            const Event& ev = score.events[static_cast<size_t>(curEi)];
            const float idFs = std::clamp(curH * 0.28f, 12.0f, 20.0f);
            g.setColor(c_text);
            drawTextCY(g, fitText(ev.id, idFs, rCur.w - 20.0f), rCur.x + 10.0f, rCur.y + curH * 0.52f, rCur.w - 20.0f,
                       idFs);
            if (!ev.desc.empty() && curH >= 48.0f) {
                g.setColor(c_dim);
                drawTextCY(g, fitText(ev.desc, 10.0f, rCur.w - 20.0f), rCur.x + 10.0f, rCur.y + curH - 11.0f,
                           rCur.w - 20.0f, 10.0f);
            }
        } else {
            g.setColor(c_dim);
            drawTextCY(g, "Ready (before first cue)", rCur.x + 10.0f, rCur.y + curH * 0.56f, rCur.w - 20.0f, 11.0f);
        }

        // Next cue card (clickable to trigger GO)
        Rect rNext{x + pad, nextY, w - pad * 2.0f, nextH};
        const int zNext = static_cast<int>(hit_zones.size());
        addHit(HitKind::StageNextCard, rNext);
        g.setColor(zNext == hover_zone ? c_accent.withAlpha(0.16f) : c_raised.withAlpha(0.65f));
        g.fillRoundedRect(rNext.x, rNext.y, rNext.w, rNext.h, 5.0f);
        g.setColor(nextEi >= 0 ? c_accent : c_border);
        g.strokeRoundedRect(rNext.x, rNext.y, rNext.w, rNext.h, 5.0f, nextEi >= 0 ? 1.5f : 1.0f);

        std::string badge = "NEXT UP";
        if (nextEi >= 0) badge += "  (" + std::to_string(nextPos) + "/" + std::to_string(total) + ")";
        g.setColor(nextEi >= 0 ? c_accent : c_dim);
        drawTextCY(g, badge, rNext.x + 10.0f, rNext.y + 12.0f, rNext.w - 20.0f, 9.0f);

        if (nextEi >= 0 && nextEi < static_cast<int>(score.events.size())) {
            const Event& ev = score.events[static_cast<size_t>(nextEi)];
            const float bigFs = std::clamp(nextH * 0.24f, 14.0f, 26.0f);
            g.setColor(c_text);
            drawTextCY(g, fitText(ev.id, bigFs, rNext.w - 20.0f), rNext.x + 10.0f, rNext.y + 32.0f, rNext.w - 20.0f,
                       bigFs);
            float ly = rNext.y + 52.0f;
            if (!ev.desc.empty() && ly + 12.0f < rNext.y + rNext.h) {
                g.setColor(c_text.withAlpha(0.88f));
                drawTextCY(g, fitText(ev.desc, 10.5f, rNext.w - 20.0f), rNext.x + 10.0f, ly, rNext.w - 20.0f, 10.5f);
                ly += 16.0f;
            }
            for (size_t ai = 0; ai < ev.actions.size() && ly + 12.0f < rNext.y + rNext.h - 4.0f; ++ai) {
                g.setColor(c_dim);
                drawTextCY(g, fitText(actionSummaryLine(ev.actions[ai]), 9.0f, rNext.w - 20.0f), rNext.x + 10.0f, ly,
                           rNext.w - 20.0f, 9.0f);
                ly += 14.0f;
            }
        } else {
            g.setColor(c_dim);
            drawTextCY(g, total == 0 ? "No events in sequence" : "End of sequence (click Reset to restart)",
                       rNext.x + 10.0f, rNext.y + nextH * 0.55f, rNext.w - 20.0f, 11.0f);
        }
    }

    // ------------------------------------------------------------------ mouse interaction

    int findTopmostZone(float x, float y) const {
        for (int i = static_cast<int>(hit_zones.size()) - 1; i >= 0; --i) {
            if (hit_zones[static_cast<size_t>(i)].rect.contains(x, y)) return i;
        }
        return -1;
    }

    void scrollSeqFromThumb(float y) {
        const float h = std::max(1.0f, seq_pane_rect.h - 4.0f);
        const float frac = std::clamp((y - (seq_pane_rect.y + 2.0f)) / h, 0.0f, 1.0f);
        seq_scroll = static_cast<int>(std::round(frac * static_cast<float>(maxSeqScroll())));
        clampScrolls();
        repaint(gramsci::LAYER_MAIN);
    }

    void scrollInspFromThumb(float y) {
        const float h = std::max(1.0f, insp_pane_rect.h - 4.0f);
        const float frac = std::clamp((y - (insp_pane_rect.y + 2.0f)) / h, 0.0f, 1.0f);
        insp_scroll = static_cast<int>(std::round(frac * static_cast<float>(maxInspScroll())));
        clampScrolls();
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseMoved(float x, float y, int) {
        const int hz = findTopmostZone(x, y);
        if (hz != hover_zone) {
            hover_zone = hz;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void mousePressed(float x, float y, int /*btn*/, int mods) {
        if (canvas() && canvas()->gl_edit) return;
        if (edit_kind != EditKind::None) {
            if (edit_rect.contains(x, y)) {
                edit_select_all = false;
                edit_caret = edit_buf.size();
                repaint(gramsci::LAYER_MAIN);
                return;
            }
            stopEditing(true);
        }

        drag_kind = DragKind::None;
        drag_start_x = x;
        drag_start_y = y;

        const int zi = findTopmostZone(x, y);
        if (zi < 0) return;
        const HitZone z = hit_zones[static_cast<size_t>(zi)];
        const bool alt = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;
        const bool shift = (mods & 1) != 0;

        switch (z.kind) {
            case HitKind::None: break;
            case HitKind::PrevBtn: cmdPrev(); break;
            case HitKind::GoBtn: cmdNext(); break;
            case HitKind::StopBtn:
                stopPending();
                emitInfoPos();
                repaint(gramsci::LAYER_MAIN);
                break;
            case HitKind::ResetBtn: resetPlayback(); break;
            case HitKind::StageNextCard: cmdNext(); break;
            case HitKind::PieceTitle:
                startInlineEdit(EditKind::Piece, z.rect, score.piece);
                break;
            case HitKind::ViewBtn:
                if (view_mode == ViewMode::Split) view_mode = ViewMode::Stage;
                else if (view_mode == ViewMode::Stage) view_mode = ViewMode::List;
                else view_mode = ViewMode::Split;
                beginEdit();
                repaint(gramsci::LAYER_MAIN);
                break;
            case HitKind::OpenExtBtn: openExternalEditor(); break;
            case HitKind::SaveBtn: saveFileInternal(""); break;
            case HitKind::DiagStrip: printDiagnostics(); break;

            case HitKind::SeqScrollTrack:
                drag_kind = DragKind::SeqScrollThumb;
                scrollSeqFromThumb(y);
                break;
            case HitKind::InspScrollTrack:
                drag_kind = DragKind::InspScrollThumb;
                scrollInspFromThumb(y);
                break;

            case HitKind::SeqFire:
                if (z.a >= 0 && !alt) {
                    engine.setCursor(z.a);
                    runEvent(z.b);
                } else if (z.b >= 0) {
                    runEvent(z.b);
                }
                break;

            case HitKind::SeqGrip:
                selected_event = z.b;
                insp_tab = InspectorTab::EventTab;
                insp_scroll = 0;
                drag_kind = DragKind::SeqReorder;
                drag_seq_from = z.a;
                drag_seq_to = z.a;
                repaint(gramsci::LAYER_MAIN);
                break;

            case HitKind::SeqRow:
                selected_event = z.b;
                insp_tab = InspectorTab::EventTab;
                insp_scroll = 0;
                drag_kind = DragKind::SeqRowScroll;
                drag_start_scroll = seq_scroll;
                repaint(gramsci::LAYER_MAIN);
                break;

            case HitKind::AddEventBtn: {
                int insertPos = (selected_event >= 0) ? engine.positionOf(selected_event) : -1;
                if (insertPos >= 0) ++insertPos;
                addEventAt(insertPos, "", "");
                break;
            }
            case HitKind::AddFirstEventBtn: addEventAt(-1, "E1", ""); break;
            case HitKind::DupEventBtn: duplicateEvent(selected_event); break;
            case HitKind::MoveUpBtn: {
                const int p = engine.positionOf(selected_event);
                if (p > 0) moveSequencePos(p, p - 1);
                break;
            }
            case HitKind::MoveDownBtn: {
                const int p = engine.positionOf(selected_event);
                if (p >= 0 && p + 1 < static_cast<int>(score.sequence.size())) moveSequencePos(p, p + 1);
                break;
            }
            case HitKind::DelEventBtn: removeEvent(selected_event); break;

            case HitKind::TabEvent:
                insp_tab = InspectorTab::EventTab;
                insp_scroll = 0;
                repaint(gramsci::LAYER_MAIN);
                break;
            case HitKind::TabTargets:
                insp_tab = InspectorTab::TargetsTab;
                insp_scroll = 0;
                repaint(gramsci::LAYER_MAIN);
                break;
            case HitKind::TestEventBtn:
                if (selected_event >= 0) runEvent(selected_event);
                break;
            case HitKind::UndoBtn: doUndo(); break;

            case HitKind::EvIdField:
                if (selected_event >= 0 && selected_event < static_cast<int>(score.events.size()))
                    startInlineEdit(EditKind::EvId, z.rect, score.events[static_cast<size_t>(selected_event)].id,
                                    selected_event);
                break;
            case HitKind::EvDescField:
                if (selected_event >= 0 && selected_event < static_cast<int>(score.events.size()))
                    startInlineEdit(EditKind::EvDesc, z.rect, score.events[static_cast<size_t>(selected_event)].desc,
                                    selected_event);
                break;
            case HitKind::AddActionBtn: addActionToEvent(selected_event); break;

            case HitKind::ActAtField:
                if (z.a >= 0 && z.a < static_cast<int>(score.events.size()) && z.b >= 0 &&
                    z.b < static_cast<int>(score.events[static_cast<size_t>(z.a)].actions.size())) {
                    const double ms = score.events[static_cast<size_t>(z.a)].actions[static_cast<size_t>(z.b)].at_ms;
                    startInlineEdit(EditKind::ActAt, z.rect, gramsci::cue::formatNum(ms), z.a, z.b);
                }
                break;
            case HitKind::ActTargetCycle: cycleActionTarget(z.a, z.b); break;
            case HitKind::ActAddParamBtn: addParamToAction(z.a, z.b); break;
            case HitKind::ActDelBtn:
                if (z.a >= 0 && z.a < static_cast<int>(score.events.size()) && z.b >= 0 &&
                    z.b < static_cast<int>(score.events[static_cast<size_t>(z.a)].actions.size())) {
                    pushUndo();
                    auto& acts = score.events[static_cast<size_t>(z.a)].actions;
                    acts.erase(acts.begin() + z.b);
                    finishEdit();
                }
                break;
            case HitKind::ActParamField: {
                if (selected_event < 0 || selected_event >= static_cast<int>(score.events.size())) break;
                auto& acts = score.events[static_cast<size_t>(selected_event)].actions;
                if (z.a < 0 || z.a >= static_cast<int>(acts.size())) break;
                auto& act = acts[static_cast<size_t>(z.a)];
                if (z.b < 0 || z.b >= static_cast<int>(act.sets.size())) break;
                const std::string& curP = act.sets[static_cast<size_t>(z.b)].first;
                if (!shift && act.target >= 0 && act.target < static_cast<int>(score.targets.size()) &&
                    score.targets[static_cast<size_t>(act.target)].params.size() > 1) {
                    const auto& plist = score.targets[static_cast<size_t>(act.target)].params;
                    auto it = std::find(plist.begin(), plist.end(), curP);
                    size_t nextIdx = (it == plist.end()) ? 0 : ((static_cast<size_t>(it - plist.begin()) + 1) % plist.size());
                    pushUndo();
                    act.sets[static_cast<size_t>(z.b)].first = plist[nextIdx];
                    finishEdit();
                } else {
                    startInlineEdit(EditKind::ActParam, z.rect, curP, selected_event, z.a, z.b);
                }
                break;
            }
            case HitKind::ActValueField: {
                if (selected_event < 0 || selected_event >= static_cast<int>(score.events.size())) break;
                const auto& acts = score.events[static_cast<size_t>(selected_event)].actions;
                if (z.a < 0 || z.a >= static_cast<int>(acts.size())) break;
                const auto& act = acts[static_cast<size_t>(z.a)];
                if (z.b < 0 || z.b >= static_cast<int>(act.sets.size())) break;
                const Value& val = act.sets[static_cast<size_t>(z.b)].second;
                if (val.kind == Value::Kind::Jump && !val.n.empty() && !val.n[0].random) {
                    drag_kind = DragKind::ScrubValue;
                    drag_ev_idx = selected_event;
                    drag_act_idx = z.a;
                    drag_param_idx = z.b;
                    scrub_start_val = val.n[0].a;
                    scrub_undo_pushed = false;
                } else {
                    startInlineEdit(EditKind::ActValue, z.rect, gramsci::cue::formatValueYaml(val), selected_event, z.a,
                                    z.b);
                }
                break;
            }
            case HitKind::ActDelParamBtn:
                if (selected_event >= 0 && selected_event < static_cast<int>(score.events.size())) {
                    auto& acts = score.events[static_cast<size_t>(selected_event)].actions;
                    if (z.a >= 0 && z.a < static_cast<int>(acts.size()) && z.b >= 0 &&
                        z.b < static_cast<int>(acts[static_cast<size_t>(z.a)].sets.size())) {
                        pushUndo();
                        auto& sets = acts[static_cast<size_t>(z.a)].sets;
                        sets.erase(sets.begin() + z.b);
                        if (sets.empty()) acts.erase(acts.begin() + z.a);
                        finishEdit();
                    }
                }
                break;
            case HitKind::ActRawToField:
                if (z.a >= 0 && z.a < static_cast<int>(score.events.size()) && z.b >= 0 &&
                    z.b < static_cast<int>(score.events[static_cast<size_t>(z.a)].actions.size())) {
                    startInlineEdit(EditKind::ActRawTo, z.rect,
                                    score.events[static_cast<size_t>(z.a)].actions[static_cast<size_t>(z.b)].rawRecv, z.a,
                                    z.b);
                }
                break;
            case HitKind::ActRawMsgField:
                if (z.a >= 0 && z.a < static_cast<int>(score.events.size()) && z.b >= 0 &&
                    z.b < static_cast<int>(score.events[static_cast<size_t>(z.a)].actions.size())) {
                    startInlineEdit(
                        EditKind::ActRawMsg, z.rect,
                        gramsci::cue::formatAtoms(
                            score.events[static_cast<size_t>(z.a)].actions[static_cast<size_t>(z.b)].rawMsg),
                        z.a, z.b);
                }
                break;

            case HitKind::AddTargetBtn: addNewTarget(); break;
            case HitKind::TgtDelBtn: removeTargetAt(z.a); break;
            case HitKind::TgtFormatToggle:
                if (z.a >= 0 && z.a < static_cast<int>(score.targets.size())) {
                    pushUndo();
                    auto& f = score.targets[static_cast<size_t>(z.a)].format;
                    f = (f == gramsci::cue::Format::Named) ? gramsci::cue::Format::List : gramsci::cue::Format::Named;
                    finishEdit();
                }
                break;
            case HitKind::TgtNameField:
                if (z.a >= 0 && z.a < static_cast<int>(score.targets.size()))
                    startInlineEdit(EditKind::TgtName, z.rect, score.targets[static_cast<size_t>(z.a)].name, z.a);
                break;
            case HitKind::TgtRecvField:
                if (z.a >= 0 && z.a < static_cast<int>(score.targets.size()))
                    startInlineEdit(EditKind::TgtRecv, z.rect, score.targets[static_cast<size_t>(z.a)].recv, z.a);
                break;
            case HitKind::TgtPrefixField:
                if (z.a >= 0 && z.a < static_cast<int>(score.targets.size()))
                    startInlineEdit(EditKind::TgtPrefix, z.rect,
                                    gramsci::cue::formatAtoms(score.targets[static_cast<size_t>(z.a)].prefix), z.a);
                break;
            case HitKind::TgtParamsField:
                if (z.a >= 0 && z.a < static_cast<int>(score.targets.size())) {
                    std::string s;
                    const auto& ps = score.targets[static_cast<size_t>(z.a)].params;
                    for (size_t i = 0; i < ps.size(); ++i) {
                        if (i) s += ", ";
                        s += ps[i];
                    }
                    startInlineEdit(EditKind::TgtParams, z.rect, s, z.a);
                }
                break;
            case HitKind::TgtDefaultsField:
                if (z.a >= 0 && z.a < static_cast<int>(score.targets.size())) {
                    std::string s;
                    for (const auto& kv : score.targets[static_cast<size_t>(z.a)].defaults) {
                        if (!s.empty()) s += ", ";
                        s += kv.first + ": " + gramsci::cue::formatNum(kv.second);
                    }
                    startInlineEdit(EditKind::TgtDefaults, z.rect, s, z.a);
                }
                break;
        }
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        if (drag_kind == DragKind::SeqScrollThumb) {
            scrollSeqFromThumb(y);
            return;
        }
        if (drag_kind == DragKind::InspScrollThumb) {
            scrollInspFromThumb(y);
            return;
        }
        if (drag_kind == DragKind::SeqRowScroll) {
            if (maxSeqScroll() > 0 && std::fabs(y - drag_start_y) > 4.0f) {
                seq_scroll = drag_start_scroll - static_cast<int>(std::lround(y - drag_start_y));
                clampScrolls();
                repaint(gramsci::LAYER_MAIN);
            }
            return;
        }
        if (drag_kind == DragKind::SeqReorder) {
            const int n = static_cast<int>(score.sequence.size());
            if (n > 1) {
                const float rel = (y - seq_pane_rect.y + static_cast<float>(seq_scroll)) / row_h;
                int target = std::clamp(static_cast<int>(std::floor(rel + 0.5f)), 0, n);
                if (target != drag_seq_to) {
                    drag_seq_to = target;
                    repaint(gramsci::LAYER_MAIN);
                }
            }
            return;
        }
        if (drag_kind == DragKind::ScrubValue) {
            const float dx = x - drag_start_x;
            if (!scrub_undo_pushed && std::fabs(dx) <= 4.0f) return;
            if (!scrub_undo_pushed) {
                pushUndo();
                scrub_undo_pushed = true;
            }
            if (drag_ev_idx >= 0 && drag_ev_idx < static_cast<int>(score.events.size())) {
                auto& acts = score.events[static_cast<size_t>(drag_ev_idx)].actions;
                if (drag_act_idx >= 0 && drag_act_idx < static_cast<int>(acts.size())) {
                    auto& sets = acts[static_cast<size_t>(drag_act_idx)].sets;
                    if (drag_param_idx >= 0 && drag_param_idx < static_cast<int>(sets.size())) {
                        const bool shift = (mods & 1) != 0;
                        const double step = shift ? 0.05 : 0.5;
                        const double v = std::round((scrub_start_val + static_cast<double>(dx) * step) * 100.0) / 100.0;
                        sets[static_cast<size_t>(drag_param_idx)].second.n[0].a = v;
                        finishEdit();
                    }
                }
            }
        }
    }

    void mouseReleased(float x, float y, int) {
        if (drag_kind == DragKind::SeqReorder) {
            const int from = drag_seq_from;
            const int n = static_cast<int>(score.sequence.size());
            int to = drag_seq_to;
            if (to > from) --to;
            to = std::clamp(to, 0, std::max(0, n - 1));
            drag_kind = DragKind::None;
            if (from >= 0 && to != from) moveSequencePos(from, to);
            else repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (drag_kind == DragKind::ScrubValue) {
            const bool didScrub = scrub_undo_pushed;
            const int ev = drag_ev_idx, ai = drag_act_idx, pi = drag_param_idx;
            drag_kind = DragKind::None;
            scrub_undo_pushed = false;
            if (!didScrub && ev >= 0 && ev < static_cast<int>(score.events.size())) {
                const auto& acts = score.events[static_cast<size_t>(ev)].actions;
                if (ai >= 0 && ai < static_cast<int>(acts.size()) && pi >= 0 &&
                    pi < static_cast<int>(acts[static_cast<size_t>(ai)].sets.size())) {
                    for (const auto& hz : hit_zones) {
                        if (hz.kind == HitKind::ActValueField && hz.a == ai && hz.b == pi && hz.rect.contains(x, y)) {
                            startInlineEdit(EditKind::ActValue, hz.rect,
                                            gramsci::cue::formatValueYaml(
                                                acts[static_cast<size_t>(ai)].sets[static_cast<size_t>(pi)].second),
                                            ev, ai, pi);
                            break;
                        }
                    }
                }
            }
            return;
        }
        drag_kind = DragKind::None;
    }

    void onResized(int, int) {
        clampScrolls();
        repaint(gramsci::LAYER_MAIN);
    }

    void onFileDrop(const std::vector<std::string>& paths) {
        if (!paths.empty()) loadFileInternal(paths[0], false);
    }

    // ------------------------------------------------------------------ external editor

    void openExternalEditor() {
        const std::string target = !resolved_path.empty() ? resolved_path : resolveReadPath(file_path);
        if (target.empty()) {
            pd_error(this, "gr.cue: no file to open (load or save a .yaml file first)");
            return;
        }
        std::string info;
        const bool ok = gramsci::cue::openInEditor(target, editor_cmd, info);
        if (verbose || !ok) post("gr.cue: %s", info.c_str());
        if (!ok) pd_error(this, "gr.cue: failed to open external editor (see 'config')");
    }

    // ------------------------------------------------------------------ Pd messages

    void onBang(int) { cmdNext(); }

    void onFloat(int, float f) {
        const int pos = static_cast<int>(std::floor(f));
        const int ei = engine.eventAt(pos);
        if (ei < 0) {
            pd_error(this, "gr.cue: sequence position %d out of range", pos);
            return;
        }
        engine.setCursor(pos);
        runEvent(ei);
    }

    void onSymbol(int, t_symbol* s) {
        if (!s || !s->s_name) return;
        const int ei = score.findEvent(s->s_name);
        if (ei < 0) {
            pd_error(this, "gr.cue: event '%s' does not exist", s->s_name);
            return;
        }
        const int pos = engine.positionOf(ei);
        if (pos >= 0) engine.setCursor(pos);
        runEvent(ei);
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc < 1) return;
        if (argv[0].a_type == A_FLOAT) onFloat(0, atom_getfloat(argv));
        else if (argv[0].a_type == A_SYMBOL) onSymbol(0, atom_getsymbol(argv));
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;

        if (sel == "next") { cmdNext(); return; }
        if (sel == "prev") { cmdPrev(); return; }
        if (sel == "stop") { stopPending(); emitInfoPos(); repaint(gramsci::LAYER_MAIN); return; }
        if (sel == "reset") { resetPlayback(); return; }
        if (sel == "undo") { doUndo(); return; }
        if (sel == "redo") { doRedo(); return; }
        if (sel == "tab" && argc >= 1) {
            const std::string t = gramsci::atomsToText(1, argv);
            insp_tab = (t == "targets" || t == "1") ? InspectorTab::TargetsTab : InspectorTab::EventTab;
            insp_scroll = 0;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (sel == "open") { openExternalEditor(); return; }
        if (sel == "reload") {
            if (file_path.empty()) pd_error(this, "gr.cue: no file loaded");
            else loadFileInternal(file_path, false);
            return;
        }
        if (sel == "load" || sel == "read") {
            const std::string path = (argc >= 1) ? gramsci::atomsToText(argc, argv) : file_path;
            if (path.empty()) pd_error(this, "gr.cue: use %s <file.yaml>", sel.c_str());
            else loadFileInternal(path, false);
            return;
        }
        if (sel == "save" || sel == "write") {
            const std::string path = (argc >= 1) ? gramsci::atomsToText(argc, argv) : "";
            saveFileInternal(path);
            return;
        }
        if (sel == "new") {
            pushUndo();
            stopPending();
            stopEditing(false);
            score = Score{};
            score.piece = gramsci::atomsToText(argc, argv);
            file_path.clear();
            resolved_path.clear();
            selected_event = -1;
            engine.setScore(std::make_shared<Score>(score));
            finishEdit();
            return;
        }
        if (sel == "go" || sel == "fire") {
            if (argc < 1) return;
            std::string shown;
            const int ei = findEventByAtom(argv, shown);
            if (ei < 0) {
                pd_error(this, "gr.cue: event '%s' does not exist", shown.c_str());
                return;
            }
            if (sel == "go") {
                const int pos = engine.positionOf(ei);
                if (pos >= 0) engine.setCursor(pos);
                else pd_error(this, "gr.cue: event '%s' is outside 'sequence'; firing without moving cursor",
                              shown.c_str());
            }
            runEvent(ei);
            return;
        }
        if (sel == "cursor" || sel == "seek") {
            if (argc < 1 || argv[0].a_type != A_FLOAT) return;
            const int pos = std::clamp(static_cast<int>(atom_getfloat(argv)), -1,
                                       static_cast<int>(score.sequence.size()) - 1);
            engine.setCursor(pos);
            if (pos >= 0) selected_event = score.sequence[static_cast<size_t>(pos)];
            updateFollowScroll();
            emitInfoPos();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (sel == "select") {
            if (argc < 1) return;
            const int ei = findEventByTextOrIndex(gramsci::cue::detail::trimCopy(gramsci::atomsToText(1, argv)));
            if (ei < 0) {
                pd_error(this, "gr.cue: event not found for select");
                return;
            }
            selected_event = ei;
            const int pos = engine.positionOf(ei);
            if (pos >= 0) ensureSeqPosVisible(pos);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (sel == "check") {
            gramsci::cue::validateScore(score);
            printDiagnostics();
            post("gr.cue: %s", score.ok() ? "score ok" : "score has errors");
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (sel == "show") {
            const int cur = engine.cursor();
            for (size_t i = 0; i < score.sequence.size(); ++i) {
                const Event& ev = score.events[static_cast<size_t>(score.sequence[i])];
                post("%s %2d  %s  %s", static_cast<int>(i) == cur ? ">" : " ", static_cast<int>(i), ev.id.c_str(),
                     ev.desc.c_str());
            }
            return;
        }
        if (sel == "editor") {
            editor_cmd = gramsci::atomsToText(argc, argv);
            post("gr.cue: editor %s", editor_cmd.empty() ? "restored (config/default)" : editor_cmd.c_str());
            return;
        }
        if (sel == "config") {
            std::string src;
            const std::string tmpl = gramsci::cue::resolveEditorCommand(editor_cmd, &src);
            post("gr.cue: editor = %s   (source: %s)", tmpl.c_str(), src.c_str());
            post("gr.cue: config file: %s", gramsci::cue::configFilePath().c_str());
            return;
        }
        if (sel == "seed") {
            if (argc >= 1) engine.seed(static_cast<unsigned>(atom_getfloat(argv)));
            return;
        }
        if (sel == "piece") {
            pushUndo();
            score.piece = gramsci::atomsToText(argc, argv);
            finishEdit(false);
            return;
        }
        if (sel == "add") {
            const std::string id = (argc >= 1) ? gramsci::atomsToText(1, argv) : "";
            const std::string desc = (argc >= 2) ? gramsci::atomsToText(argc - 1, argv + 1) : "";
            addEventAt(-1, id, desc);
            return;
        }
        if (sel == "insert") {
            if (argc < 1 || argv[0].a_type != A_FLOAT) return;
            const int pos = std::clamp(static_cast<int>(atom_getfloat(argv)), 0,
                                       static_cast<int>(score.sequence.size()));
            const std::string id = (argc >= 2) ? gramsci::atomsToText(1, argv + 1) : "";
            const std::string desc = (argc >= 3) ? gramsci::atomsToText(argc - 2, argv + 2) : "";
            addEventAt(pos, id, desc);
            return;
        }
        if (sel == "duplicate") {
            int ei = selected_event;
            if (argc >= 1) ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            if (ei < 0) pd_error(this, "gr.cue: event not found");
            else duplicateEvent(ei);
            return;
        }
        if (sel == "remove" || sel == "delete") {
            if (argc < 1) return;
            const int ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            if (ei < 0) pd_error(this, "gr.cue: event not found");
            else removeEvent(ei);
            return;
        }
        if (sel == "move") {
            if (argc < 2 || argv[0].a_type != A_FLOAT || argv[1].a_type != A_FLOAT) return;
            if (!moveSequencePos(static_cast<int>(atom_getfloat(argv)), static_cast<int>(atom_getfloat(argv + 1))))
                pd_error(this, "gr.cue: invalid move positions");
            return;
        }
        if (sel == "setid") {
            if (argc < 2) return;
            const int ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            const std::string nid = gramsci::atomsToText(1, argv + 1);
            if (ei < 0 || nid.empty() || score.findEvent(nid) >= 0) {
                pd_error(this, "gr.cue: cannot rename event");
                return;
            }
            pushUndo();
            score.events[static_cast<size_t>(ei)].id = nid;
            finishEdit(false);
            return;
        }
        if (sel == "setdesc") {
            if (argc < 1) return;
            const int ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            if (ei < 0) { pd_error(this, "gr.cue: event not found"); return; }
            pushUndo();
            score.events[static_cast<size_t>(ei)].desc = (argc >= 2) ? gramsci::atomsToText(argc - 1, argv + 1) : "";
            finishEdit(false);
            return;
        }
        if (sel == "addtarget") {
            if (argc < 2) { pd_error(this, "gr.cue: addtarget <name> <recv> [named|list] [params...]"); return; }
            const std::string name = gramsci::atomsToText(1, argv);
            const std::string recv = gramsci::atomsToText(1, argv + 1);
            if (score.findTarget(name) >= 0) { pd_error(this, "gr.cue: target '%s' already exists", name.c_str()); return; }
            pushUndo();
            Target tg;
            tg.name = name;
            tg.recv = recv;
            int idx = 2;
            if (idx < argc) {
                const std::string maybeFmt = gramsci::atomsToText(1, argv + idx);
                if (maybeFmt == "list") { tg.format = gramsci::cue::Format::List; ++idx; }
                else if (maybeFmt == "named") { tg.format = gramsci::cue::Format::Named; ++idx; }
            }
            for (; idx < argc; ++idx) tg.params.push_back(gramsci::atomsToText(1, argv + idx));
            score.targets.push_back(std::move(tg));
            finishEdit(false);
            return;
        }
        if (sel == "deltarget") {
            if (argc < 1) return;
            const int ti = score.findTarget(gramsci::atomsToText(1, argv));
            if (ti < 0) pd_error(this, "gr.cue: target not found");
            else removeTargetAt(ti);
            return;
        }
        if (sel == "addaction") {
            // addaction <id> [at <ms>] <target> <param> <value...>
            if (argc < 4) { pd_error(this, "gr.cue: addaction <id> [at <ms>] <target> <param> <value...>"); return; }
            const int ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            if (ei < 0) { pd_error(this, "gr.cue: event not found"); return; }
            int idx = 1;
            double atMs = 0.0;
            if (idx + 1 < argc && gramsci::atomsToText(1, argv + idx) == "at" && argv[idx + 1].a_type == A_FLOAT) {
                atMs = std::max(0.0, static_cast<double>(atom_getfloat(argv + idx + 1)));
                idx += 2;
            }
            if (idx + 2 >= argc) { pd_error(this, "gr.cue: addaction missing target/param/value"); return; }
            const int ti = score.findTarget(gramsci::atomsToText(1, argv + idx));
            if (ti < 0) { pd_error(this, "gr.cue: unknown target"); return; }
            const std::string param = gramsci::atomsToText(1, argv + idx + 1);
            const std::string valStr = gramsci::atomsToText(argc - (idx + 2), argv + idx + 2);
            Value val;
            std::string err;
            if (!gramsci::cue::parseInlineValue(valStr, val, err)) {
                pd_error(this, "gr.cue: %s", err.c_str());
                return;
            }
            pushUndo();
            Action act;
            act.kind = Action::Kind::Set;
            act.at_ms = atMs;
            act.target = ti;
            act.sets.emplace_back(param, std::move(val));
            score.events[static_cast<size_t>(ei)].actions.push_back(std::move(act));
            finishEdit(false);
            return;
        }
        if (sel == "addraw") {
            // addraw <id> [at <ms>] <recv> <msg...>
            if (argc < 2) { pd_error(this, "gr.cue: addraw <id> [at <ms>] <recv> [msg...]"); return; }
            const int ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            if (ei < 0) { pd_error(this, "gr.cue: event not found"); return; }
            int idx = 1;
            double atMs = 0.0;
            if (idx + 1 < argc && gramsci::atomsToText(1, argv + idx) == "at" && argv[idx + 1].a_type == A_FLOAT) {
                atMs = std::max(0.0, static_cast<double>(atom_getfloat(argv + idx + 1)));
                idx += 2;
            }
            if (idx >= argc) return;
            pushUndo();
            Action act;
            act.kind = Action::Kind::Raw;
            act.at_ms = atMs;
            act.rawRecv = gramsci::atomsToText(1, argv + idx);
            for (int k = idx + 1; k < argc; ++k) {
                if (argv[k].a_type == A_FLOAT) act.rawMsg.push_back(Atom::number(atom_getfloat(argv + k)));
                else act.rawMsg.push_back(Atom::symbol(atom_getsymbol(argv + k)->s_name));
            }
            score.events[static_cast<size_t>(ei)].actions.push_back(std::move(act));
            finishEdit(false);
            return;
        }
        if (sel == "delaction") {
            if (argc < 2 || argv[1].a_type != A_FLOAT) return;
            const int ei = findEventByTextOrIndex(gramsci::atomsToText(1, argv));
            const int ai = static_cast<int>(atom_getfloat(argv + 1));
            if (ei < 0 || ai < 0 || ai >= static_cast<int>(score.events[static_cast<size_t>(ei)].actions.size())) {
                pd_error(this, "gr.cue: invalid event or action index");
                return;
            }
            pushUndo();
            auto& acts = score.events[static_cast<size_t>(ei)].actions;
            acts.erase(acts.begin() + ai);
            finishEdit(false);
            return;
        }
        if (sel == "scorefile") {  // saved with the patch, ahead of scorehex
            if (argc >= 1) restore_hash = gramsci::atomsToText(1, argv);
            return;
        }
        if (sel == "watch") {
            if (argc >= 1) setWatch(atom_getfloat(argv) != 0.0f);
            return;
        }
        if (sel == "scorehex") {
            std::string yaml;
            for (int i = 0; i < argc; ++i) {
                if (argv[i].a_type != A_SYMBOL ||
                    !gramsci::cue::decodeHexChunk(argv[i].a_w.w_symbol->s_name, yaml)) {
                    pd_error(this, "gr.cue: corrupted saved score state");
                    return;
                }
            }
            auto sc = gramsci::cue::loadScoreText(yaml);
            if (!sc->ok()) {
                for (const auto& d : sc->diagnostics)
                    if (d.error) pd_error(this, "gr.cue: %s", d.text.c_str());
                return;
            }
            // A score file edited after the patch was saved is newer than the copy in the patch
            const std::string path = watchedPath();
            std::string text;
            const bool hasText = !path.empty() && readText(path, text);
            if (watch && hasText && hashText(text) != restore_hash &&
                gramsci::cue::loadScoreText(text)->ok()) {
                loadFileInternal(file_path, false);
                return;
            }
            stopPending();
            stopEditing(false);
            score = *sc;
            undo_stack.clear();
            redo_stack.clear();
            saved_yaml = gramsci::cue::serializeScore(score);
            dirty = false;
            if (hasText) {
                markSeen(path);
                auto onDisk = gramsci::cue::loadScoreText(text);
                if (onDisk->ok()) {
                    dirty = gramsci::cue::serializeScore(*onDisk) != saved_yaml;
                    saved_yaml = gramsci::cue::serializeScore(*onDisk);
                }
            }
            selected_event = !score.sequence.empty() ? score.sequence[0] : (score.events.empty() ? -1 : 0);
            syncEngine(false);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        pd_error(this, "gr.cue: no method for '%s'", sel.c_str());
    }

    // ------------------------------------------------------------------ properties & state

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "file") {
            const std::string path = gramsci::atomsToText(argc, argv);
            if (path != file_path) {  // a new path is not loaded by itself: only later changes to it are
                file_path = path;
                resolved_path.clear();
                markSeen(watchedPath());
            }
            return true;
        }
        if (argc < 1) return false;
        const float v = (argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : 0.0f;
        if (sel == "view") {
            const int idx = gramsci::choiceIndex(argc, argv, {"split", "list", "stage"}, static_cast<int>(view_mode));
            view_mode = (idx == 1) ? ViewMode::List : (idx == 2) ? ViewMode::Stage : ViewMode::Split;
        } else if (sel == "follow") {
            const int idx = gramsci::choiceIndex(argc, argv, {"next", "current", "off"}, static_cast<int>(follow_mode));
            follow_mode = (idx == 1) ? FollowMode::Current : (idx == 2) ? FollowMode::Off : FollowMode::Next;
            updateFollowScroll();
        } else if (sel == "watch") {
            setWatch(v != 0.0f);
        } else if (sel == "timer") {
            show_timer = (v != 0.0f);
            armUiClock();
        } else if (sel == "rowheight" || sel == "rowh") {
            row_h = std::clamp(v, 14.0f, 48.0f);
            clampScrolls();
        } else if (sel == "fontsize" || sel == "fs") {
            font_size = std::clamp(v, 8.0f, 24.0f);
        } else if (sel == "verbose") {
            verbose = (v != 0.0f);
        } else if (sel == "dark") {
            setTheme(v != 0.0f);
            clearThemeName();
        } else if (sel == "bg" || sel == "bgcolor") {
            c_bg = Color::fromParam(argc, argv, c_bg);
        } else if (sel == "well") {
            c_well = Color::fromParam(argc, argv, c_well);
        } else if (sel == "accent" || sel == "color") {
            c_accent = Color::fromParam(argc, argv, c_accent);
        } else if (sel == "playcolor" || sel == "play") {
            c_play = Color::fromParam(argc, argv, c_play);
        } else if (sel == "border" || sel == "bordercolor") {
            c_border = Color::fromParam(argc, argv, c_border);
        } else if (sel == "textcolor" || sel == "fg") {
            c_text = Color::fromParam(argc, argv, c_text);
        } else {
            return false;
        }
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addText("Score file", "file", file_path.c_str());
        b.addBool("Watch file (auto reload)", "watch", watch);
        b.addCombo("View", "view", static_cast<int>(view_mode), {"split", "list", "stage"});
        b.addCombo("Auto-scroll", "follow", static_cast<int>(follow_mode), {"next", "current", "off"});
        b.addBool("Elapsed timer", "timer", show_timer);
        b.addInt("Row height", "rowheight", static_cast<int>(row_h), 14, 48);
        b.addInt("Font size", "fontsize", static_cast<int>(font_size), 8, 24);
        b.addBool("Verbose console", "verbose", verbose);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bg", c_bg.toHex().c_str());
        b.addColor("Well", "well", c_well.toHex().c_str());
        b.addColor("Accent", "accent", c_accent.toHex().c_str());
        b.addColor("Active / Play", "playcolor", c_play.toHex().c_str());
        b.addColor("Border", "border", c_border.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    void saveState(StateWriter& w) {
        if (score.targets.empty() && score.events.empty() && score.piece.empty()) return;
        const std::string yaml = gramsci::cue::serializeScore(score);
        const auto chunks = gramsci::cue::encodeHexChunks(yaml, 100);
        if (!disk_hash.empty()) {
            Atoms h;
            h.s(disk_hash);
            w.msg("scorefile", h);
        }
        Atoms a;
        for (const auto& ch : chunks) a.s(ch);
        w.msg("scorehex", a);
    }

    void presetOutput() {}
};

extern "C" void setup_gr0x2ecue(void) {
    GrCue::registerClass("gr.cue");
}
