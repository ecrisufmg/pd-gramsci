/**
 * @file gr_scope.h
 * @brief Finds the gr.* objects of a canvas and of everything inside it (subpatches and abstractions).
 *
 * Objects are reached through the `gr-preset` message (see gramsci.hpp), so no object needs to know that it
 * is being looked at. The t_gobj pointers returned by scan() are only good until user code runs again (an
 * outlet, a message to a receiver): callers keep no pointer between two calls, they scan again.
 */
#ifndef GR_SCOPE_H
#define GR_SCOPE_H

#include "m_pd.h"
#include "g_canvas.h"

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace gramsci {
namespace scope {

inline bool isCanvas(const t_gobj* g) { return std::strcmp(class_getname(g->g_pd), "canvas") == 0; }

// one segment of an address: no character that has a meaning in Open Sound Control
inline std::string addressPart(const std::string& in) {
    std::string out;
    for (const char c : in) {
        const auto u = static_cast<unsigned char>(c);
        out += (u <= 32 || u == 127 || std::strchr("#*,/?[]{}\"", c)) ? '_' : c;
    }
    return out.empty() ? "_" : out;
}

// "concerto.pd" -> "concerto"
inline std::string canvasName(const t_canvas* c) {
    std::string name = c && c->gl_name ? c->gl_name->s_name : "";
    if (name.size() > 3 && name.compare(name.size() - 3, 3, ".pd") == 0) name.resize(name.size() - 3);
    return addressPart(name);
}

inline bool isAbstraction(const t_canvas* c) { return c && c->gl_owner && canvas_isabstraction(c); }

// the canvas of the file that `c` belongs to (subpatches are climbed, an abstraction is a file of its own)
inline t_canvas* fileCanvas(t_canvas* c) {
    while (c && c->gl_owner && !isAbstraction(c)) c = c->gl_owner;
    return c;
}

// true when what is changed in this canvas is saved with a patch of its own (not with an abstraction, whose
// instances share one file)
inline bool savedWithPatch(const t_canvas* c) {
    for (; c; c = c->gl_owner)
        if (isAbstraction(c)) return false;
    return true;
}

struct Found {
    t_gobj* object = nullptr;
    std::string cls;            // class name, "gr.slider"
    std::string path;           // canvases below the starting one: "" or "name/" or "name/0/name2/"
    bool keyable = false;       // an automatic key given now is saved
    int ordinal = 0;            // position among the objects of that class in its canvas
    int dx = 0, dy = 0;         // what turns its position into one of the starting canvas (graph-on-parent)
};

// Every object below `c` whose class passes `wanted` and that takes the `gr-preset` message, in patch order.
template <class Wanted>
void walk(t_canvas* c, const std::string& path, int dx, int dy, const Wanted& wanted, std::vector<Found>& out) {
    if (!c) return;
    std::map<std::string, int> ordinals, abstractions, subpatches;
    t_symbol* method = gensym("gr-preset");
    const bool keyable = savedWithPatch(c);
    for (t_gobj* g = c->gl_list; g; g = g->g_next) {
        if (isCanvas(g)) {
            t_canvas* sub = reinterpret_cast<t_canvas*>(g);
            const std::string name = canvasName(sub);
            std::string segment = name;
            if (isAbstraction(sub)) {
                segment += "/" + std::to_string(abstractions[name]++);
            } else {
                const int n = subpatches[name]++;
                if (n) segment += "-" + std::to_string(n);
            }
            // graph-on-parent: the contents show inside the box of the parent; a closed subpatch has its own
            // coordinates
            const int sx = sub->gl_isgraph ? dx + sub->gl_obj.te_xpix - sub->gl_xmargin : 0;
            const int sy = sub->gl_isgraph ? dy + sub->gl_obj.te_ypix - sub->gl_ymargin : 0;
            walk(sub, path + segment + "/", sx, sy, wanted, out);
            continue;
        }
        const char* cls = class_getname(g->g_pd);
        if (!wanted(cls) || !zgetfn(&g->g_pd, method)) continue;
        Found f;
        f.object = g;
        f.cls = cls;
        f.path = path;
        f.keyable = keyable;
        f.ordinal = ordinals[f.cls]++;
        f.dx = dx;
        f.dy = dy;
        out.push_back(std::move(f));
    }
}

template <class Wanted>
std::vector<Found> scan(t_canvas* c, const Wanted& wanted) {
    std::vector<Found> out;
    walk(c, "", 0, 0, wanted, out);
    return out;
}

// gr-preset <verb> [<argument>...]
inline void call(t_gobj* to, const char* verb, const t_atom* args = nullptr, int n = 0) {
    std::vector<t_atom> a(static_cast<size_t>(n) + 1);
    SETSYMBOL(&a[0], gensym(verb));
    for (int i = 0; i < n; ++i) a[static_cast<size_t>(i) + 1] = args[i];
    pd_typedmess(&to->g_pd, gensym("gr-preset"), n + 1, a.data());
}

inline void call(t_gobj* to, const char* verb, t_symbol* word) {
    t_atom a;
    SETSYMBOL(&a, word);
    call(to, verb, &a, 1);
}

}  // namespace scope
}  // namespace gramsci

#endif
