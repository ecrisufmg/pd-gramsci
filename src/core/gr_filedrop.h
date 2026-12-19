// gr_filedrop.h - files dragged from the system and dropped on an object
//
//   Pd Vanilla   Tcl library tkdnd (folder tkdnd/ next to the externals): the canvas becomes a drop
//                target and the image item of the object under the pointer, tagged gramsci_dnd_*,
//                tells who receives. The path arrives with the `filedrop` message, in hexadecimal.
//   PlugData     graphical externals do not receive the drag: the editor creates a message box with the
//                path where it was dropped. The object watches the end of the canvas list, undoes the
//                creation of that box and keeps the path (PlugDataDropWatcher).

#pragma once

#include <sys/stat.h>

#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#endif

extern "C" {
#include "m_pd.h"
#include "g_canvas.h"
#include "m_imp.h"
int glist_getindex(t_glist* x, t_gobj* y);   // g_editor.c; not in g_canvas.h
}

#include "gr_host.hpp"

namespace gramsci {
namespace filedrop {

// extensions: lowercase, without the dot; an empty list accepts any file
inline bool hasExtension(const std::string& path, const std::vector<std::string>& extensions) {
    if (extensions.empty()) return true;
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const auto& e : extensions)
        if (e == ext) return true;
    return false;
}

// ------------------------------------------------------------------ Pd Vanilla (Tcl)

// "x68656c6c6f" "x..." -> bytes (the x prefix keeps Pd from reading a chunk as a number)
inline std::string decodeHex(int argc, const t_atom* argv) {
    std::string out;
    int high = -1;
    for (int i = 0; i < argc; ++i) {
        if (argv[i].a_type != A_SYMBOL) return {};
        const char* s = argv[i].a_w.w_symbol->s_name;
        if (*s != 'x') return {};
        for (++s; *s; ++s) {
            const char c = *s;
            const int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
            if (v < 0) return {};
            if (high < 0) high = v;
            else { out += static_cast<char>(high * 16 + v); high = -1; }
        }
    }
    return high < 0 ? out : std::string();
}

inline const char* tkdndLibrary() {
#if defined(__APPLE__)
    return "libtkdnd2.9.5.dylib";
#elif defined(_WIN64)
    return "libtkdnd2.9.5-x64.dll";
#elif defined(_WIN32)
    return "libtkdnd2.9.5-x86.dll";
#elif defined(__aarch64__) || defined(__arm__)
    return "libtkdnd2.9.5-arm.so";
#else
    return "libtkdnd2.9.5-x64.so";
#endif
}

// Installs (once) the Tcl procedures. gramsci_dnd_attach registers a canvas as a drop target. If
// tkdnd does not load, the feature stays off, with a warning in the Pd window.
// What is dropped outside a gr.* object is passed on to the window bindings (e.g. ELSE's [dropzone]).
inline void initTk() {
    static bool done = false;
    if (done) return;
    done = true;
    pdgui_vmess("eval", "r",
        "{"
        "proc gramsci_dnd_load {dir lib} {"
          "if {[info exists ::gramsci_dnd_ok]} {return $::gramsci_dnd_ok};"
          "if {[catch {package present tkdnd}] && [package versions tkdnd] eq {}} {"
            "package ifneeded tkdnd 2.9.5 \"source [list [file join $dir tkdnd tkdnd.tcl]];"
              " tkdnd::initialise [list [file join $dir tkdnd]] [list $lib] tkdnd\"};"
          "set ::gramsci_dnd_ok [expr {![catch {package require tkdnd} err]}];"
          "if {!$::gramsci_dnd_ok} "
            "{::pdwindow::post \"gramsci: file drag and drop unavailable (tkdnd: $err)\\n\"};"
          "return $::gramsci_dnd_ok};"
        "proc gramsci_dnd_attach {c dir lib} {"
          "if {![gramsci_dnd_load $dir $lib]} return;"
          "if {[catch {::tkdnd::drop_target register $c DND_Files} err]} "
            "{::pdwindow::post \"gramsci: file drag and drop unavailable ($err)\\n\"; return};"
          "bind $c <<DropEnter>> {gramsci_dnd_over %W %X %Y <<DropEnter>> %D};"
          "bind $c <<DropPosition>> {gramsci_dnd_over %W %X %Y <<DropPosition>> %D};"
          "bind $c <<DropLeave>> {gramsci_dnd_leave %W %X %Y};"
          "bind $c <<Drop:DND_Files>> {gramsci_dnd_drop %W %X %Y %D}};"
        // topmost object under the pointer: {item tag x y}, in canvas coordinates
        "proc gramsci_dnd_target {w X Y} {"
          "set x [$w canvasx [expr {$X - [winfo rootx $w]}]];"
          "set y [$w canvasy [expr {$Y - [winfo rooty $w]}]];"
          "set hit {};"
          "foreach i [$w find overlapping $x $y $x $y] {"
            "foreach t [$w gettags $i] {"
              "if {[string match gramsci_dnd_* $t]} {set hit [list $i $t $x $y]}}};"
          "return $hit};"
        "proc gramsci_dnd_forward {w ev X Y data} {"
          "set top [winfo toplevel $w];"
          "if {$top eq $w} {return refuse_drop};"
          "set cmd [bind $top $ev];"
          "if {$cmd eq {}} {return refuse_drop};"
          "catch {uplevel #0 [string map [list %W $top %X $X %Y $Y %D [list $data]] $cmd]};"
          "return copy};"
        "proc gramsci_dnd_over {w X Y ev data} {"
          "$w delete gramsci_dndmark;"
          "set hit [gramsci_dnd_target $w $X $Y];"
          "if {$hit eq {}} {return [gramsci_dnd_forward $w $ev $X $Y $data]};"
          "lassign [$w bbox [lindex $hit 0]] x1 y1 x2 y2;"
          "$w create rectangle [expr {$x1+1}] [expr {$y1+1}] [expr {$x2-2}] [expr {$y2-2}] "
            "-outline #2f81f7 -width 3 -tags gramsci_dndmark;"
          "return copy};"
        "proc gramsci_dnd_leave {w X Y} {"
          "$w delete gramsci_dndmark;"
          "gramsci_dnd_forward $w <<DropLeave>> $X $Y {}};"
        "proc gramsci_dnd_drop {w X Y files} {"
          "$w delete gramsci_dndmark;"
          "set hit [gramsci_dnd_target $w $X $Y];"
          "if {$hit eq {}} {return [gramsci_dnd_forward $w <<Drop:DND_Files>> $X $Y $files]};"
          "lassign $hit item tag x y;"
          "set name [string map {gramsci_dnd_ __gramsci_} $tag];"
          "set n [llength $files]; set i 0;"
          "foreach f $files {"
            "set h [binary encode hex [encoding convertto utf-8 [file normalize $f]]];"
            "set parts {};"
            "for {set k 0} {$k < [string length $h]} {incr k 400} "
              "{lappend parts x[string range $h $k [expr {$k+399}]]};"
            "pdsend \"$name filedrop $x $y $i $n [join $parts]\";"
            "incr i};"
          "return copy}"
        "}");
}

// ------------------------------------------------------------------ PlugData

class PlugDataDropWatcher {
public:
    static constexpr double kPeriodMs = 150.0;

    // false when PlugData does not export what is needed (the feature stays off)
    static bool supported() { return api().ok; }

    // asks PlugData's editor to redraw a canvas changed by an external (only when supported())
    static void redraw(t_canvas* canvas) { sync(canvas); }

    // Call periodically, on the Pd thread. Returns true when it consumed message boxes dropped on the
    // object, with the paths in the order they arrived.
    bool poll(t_canvas* canvas, t_object* self, int width, int height,
              const std::vector<std::string>& extensions, std::vector<std::string>& paths) {
        if (!canvas || !self || !api().ok) return false;
        std::vector<Dropped> run;   // candidate boxes at the end of the list
        t_gobj* tail = nullptr;
        const int x1 = text_xpix(self, canvas), y1 = text_ypix(self, canvas);
        for (t_gobj* g = canvas->gl_list; g; g = g->g_next) {
            tail = g;
            Dropped d;
            if (candidate(canvas, g, x1, y1, width, height, extensions, d)) run.push_back(d);
            else run.clear();
        }
        const bool first = !started_;
        const bool changed = tail != last_tail_;
        started_ = true;
        last_tail_ = tail;
        if (first) return false;   // what was already in the patch does not count

        if (!pending_.empty()) {
            // only consumes after a quiet interval: the editor is still building the component of the box
            // right after creating it and may be creating others (several files)
            if (!sameObjects(run)) { pending_ = run; return false; }
            pending_.clear();
            return consume(canvas, run, paths);
        }
        if (changed && !run.empty() && lastActionCreated(canvas, run.back().obj)) pending_ = run;
        return false;
    }

private:
    struct Dropped { t_gobj* obj = nullptr; std::string path; };

    // same layout as g_undo.h (Pd 0.51+ and the PlugData fork)
    struct UndoAction { t_canvas* x; int type; void* data; char* name; UndoAction* prev; UndoAction* next; };
    struct Undo { UndoAction* queue; UndoAction* last; void* cleanstate; int doing; };
    struct UndoCreate { int index; };            // start of t_undo_create (g_editor.c)
    static constexpr int kUndoCreate = 9;        // t_undo_type
    static constexpr int kUndoSequenceStart = 12;

    struct Api {
        void* forward = nullptr;   // plugdata_forward_message: the signature changes between versions, see sync()
        Undo* (*undoGet)(t_canvas*) = nullptr;
        void (*undo)(t_canvas*) = nullptr;
        void (*rebranch)(t_canvas*) = nullptr;
        void (*editmode)(t_canvas*, t_floatarg) = nullptr;
        bool ok = false;
    };

    static const Api& api() {
        static const Api a = [] {
            Api r;
#ifndef _WIN32
            auto load = [](auto& fn, const char* name) {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(RTLD_DEFAULT, name));
            };
            load(r.forward, "plugdata_forward_message");
            load(r.undoGet, "canvas_undo_get");
            load(r.undo, "canvas_undo_undo");
            load(r.rebranch, "canvas_undo_rebranch");
            load(r.editmode, "canvas_editmode");
            r.ok = r.forward && r.undoGet && r.undo && r.rebranch && r.editmode;
#endif
            return r;
        }();
        return a;
    }

    // asks the editor to redraw the canvas
    static void sync(t_canvas* canvas) {
        using Fn094 = void (*)(int type, void*, t_symbol*, int, t_atom*);
        using Fn093 = void (*)(void*, t_symbol*, int, t_atom*);
        if (isPlugDataLuaHost())
            reinterpret_cast<Fn094>(api().forward)(0, canvas, gensym("sync"), 0, nullptr);
        else
            reinterpret_cast<Fn093>(api().forward)(canvas, gensym("sync"), 0, nullptr);
    }

    // message box inside the object whose only atom is the absolute path of an accepted file
    static bool candidate(t_canvas* canvas, t_gobj* g, int x, int y, int w, int h,
                          const std::vector<std::string>& extensions, Dropped& out) {
        if (std::strcmp(class_getname(pd_class(&g->g_pd)), "message") != 0) return false;
        t_object* o = pd_checkobject(&g->g_pd);
        if (!o || !o->te_binbuf || binbuf_getnatom(o->te_binbuf) != 1) return false;
        const int ox = text_xpix(o, canvas), oy = text_ypix(o, canvas);
        if (ox < x || oy < y || ox >= x + w || oy >= y + h) return false;
        const t_atom* a = binbuf_getvec(o->te_binbuf);
        if (a->a_type != A_SYMBOL && a->a_type != A_DOLLSYM) return false;
        std::string path = a->a_w.w_symbol->s_name;
        for (size_t p = path.find("\\ "); p != std::string::npos; p = path.find("\\ ", p + 1)) path.erase(p, 1);
        const bool absolute = !path.empty() && (path[0] == '/' || (path.size() > 2 && path[1] == ':'));
        if (!absolute || !hasExtension(path, extensions)) return false;
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return false;
        out.obj = g;
        out.path = path;
        return true;
    }

    static t_gobj* lastObject(t_canvas* canvas) {
        t_gobj* g = canvas->gl_list;
        while (g && g->g_next) g = g->g_next;
        return g;
    }

    // the last action on the undo stack is the creation of this object
    static bool lastActionCreated(t_canvas* canvas, t_gobj* obj) {
        const Undo* u = api().undoGet(canvas);
        if (!u || u->doing || !u->last || !u->last->name || std::strcmp(u->last->name, "create") != 0) return false;
        for (const UndoAction* a = u->last; a; a = a->prev) {
            if (a->type == kUndoCreate)
                return a->data && static_cast<const UndoCreate*>(a->data)->index == glist_getindex(canvas, obj);
            if (a->type == kUndoSequenceStart) break;
        }
        return false;
    }

    bool sameObjects(const std::vector<Dropped>& run) const {
        if (run.size() != pending_.size()) return false;
        for (size_t i = 0; i < run.size(); ++i)
            if (run[i].obj != pending_[i].obj) return false;
        return true;
    }

    // Undoes the creations (from the last to the first). Deleting the box any other way would leave the
    // undo stack pointing at the wrong object.
    bool consume(t_canvas* canvas, const std::vector<Dropped>& run, std::vector<std::string>& paths) {
        if (!canvas->gl_editor) return false;   // undoing a creation uses the canvas editor
        const int wasEdit = canvas->gl_edit;
        std::vector<std::string> taken;
        for (size_t i = run.size(); i-- > 0;) {
            if (lastObject(canvas) != run[i].obj || !lastActionCreated(canvas, run[i].obj)) break;
            api().undo(canvas);
            if (lastObject(canvas) == run[i].obj) break;
            taken.push_back(run[i].path);
        }
        if (!taken.empty()) api().rebranch(canvas);   // no "redo": it would bring the box back
        if (static_cast<int>(canvas->gl_edit) != wasEdit) api().editmode(canvas, static_cast<t_floatarg>(wasEdit));
        last_tail_ = lastObject(canvas);
        if (taken.empty()) return false;
        sync(canvas);
        paths.assign(taken.rbegin(), taken.rend());
        return true;
    }

    std::vector<Dropped> pending_;
    t_gobj* last_tail_ = nullptr;
    bool started_ = false;
};

}  // namespace filedrop
}  // namespace gramsci
