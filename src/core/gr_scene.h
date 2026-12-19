/**
 * @file gr_scene.h
 * @brief Shared named spatialization scene across external binaries using pure Pd messages.
 *
 * Each external in pd-gramsci compiles as its own shared library, so scene hubs and member proxies live in
 * Pd's symbol table (`#gr.scene:<name>` and `#gr.sm:<ptr>`) and talk strictly via `t_atom` messages. No C++
 * structs or static registries are shared across binaries.
 *
 * Protocol version: 1
 */
#ifndef GR_SCENE_H
#define GR_SCENE_H

#include "m_pd.h"
#include "g_canvas.h"
#include "gr_spk.h"
#include "gr_connections.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <new>
#include <set>
#include <string>
#include <vector>

namespace gramsci {
namespace scene {

constexpr int kProtoVersion = 1;
constexpr int kMaxParticles = 64;
constexpr int kMaxSources = 1024;   // sources a scene carries (gr.amb.enc~, gr.spat.2d/3d)
constexpr const char* kEmptyName = "-";

// A grain seen from outside: where it is, how loud, how fast, how long, and where it reads in the buffer
struct Particle {
    float az = 0.0f, el = 0.0f, r = 1.0f, alpha = 1.0f;
    float db = 0.0f;       // level of the grain, dB
    float st = 0.0f;       // speed in semitones (|rate|), 0 = original
    float dur = 100.0f;    // duration, ms
    float pos = 0.0f;      // start in the buffer, 0..1
    int src = -1;          // associated source/layer index (-1 = unassociated)
};

// What a view can map to the colour or the size of a particle
enum class PAttr { None = 0, Amp, Rate, Dur, Pos, Azi, El, Rho };
inline const char* const* particleAttrNames() {
    static const char* const n[] = {"none", "amp", "rate", "dur", "pos", "azi", "el", "rho"};
    return n;
}
// the attribute as 0..1 (amp -60..0 dB, rate -24..24 semitones, dur 5..1000 ms on a log scale)
inline float particleNorm(const Particle& p, PAttr a) {
    auto c = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    switch (a) {
        case PAttr::Amp:  return c((p.db + 60.0f) / 60.0f);
        case PAttr::Rate: return c((p.st + 24.0f) / 48.0f);
        case PAttr::Dur:  return c(std::log(std::max(p.dur, 5.0f) / 5.0f) / std::log(200.0f));
        case PAttr::Pos:  return c(p.pos);
        case PAttr::Azi:  return c((p.az + 180.0f) / 360.0f);
        case PAttr::El:   return c((p.el + 90.0f) / 180.0f);
        case PAttr::Rho:  return c(p.r / 2.0f);
        default:          return 0.5f;
    }
}
// blue (low) to red (high) through green and yellow
inline void particleRamp(float t, float& r, float& g, float& b) {
    const float h = (1.0f - t) * 4.0f;        // 4 = blue .. 0 = red
    const float x = 1.0f - std::fabs(std::fmod(h, 2.0f) - 1.0f);
    if (h < 1.0f)      { r = 1.0f; g = x; b = 0.0f; }
    else if (h < 2.0f) { r = x;    g = 1.0f; b = 0.0f; }
    else if (h < 3.0f) { r = 0.0f; g = 1.0f; b = x; }
    else               { r = 0.0f; g = x;    b = 1.0f; }
}

enum class Role { Speakers = 0, View2D = 1, View3D = 2, Pan = 3, Enc = 4, Dec = 5 };
enum Priority { PrioNone = 0, PrioDefault = 1, PrioExplicit = 2, PrioKeep = 3 };

inline const char* roleName(Role r) {
    switch (r) {
        case Role::Speakers: return "speakers";
        case Role::View2D:   return "view2d";
        case Role::View3D:   return "view3d";
        case Role::Pan:      return "pan";
        case Role::Enc:      return "enc";
        case Role::Dec:      return "dec";
    }
    return "view3d";
}

inline Role parseRole(const char* s) {
    if (!s) return Role::View3D;
    if (!std::strcmp(s, "speakers")) return Role::Speakers;
    if (!std::strcmp(s, "view2d")) return Role::View2D;
    if (!std::strcmp(s, "pan")) return Role::Pan;
    if (!std::strcmp(s, "enc")) return Role::Enc;
    if (!std::strcmp(s, "dec")) return Role::Dec;
    return Role::View3D;
}

inline bool approx(float a, float b, float eps = 1e-4f) { return std::abs(a - b) <= eps; }

inline bool speakersEqual(const std::vector<spk::Speaker>& a, float unitA, int subA,
                          const std::vector<spk::Speaker>& b, float unitB, int subB) {
    if (!approx(unitA, unitB) || subA != subB || a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto& x = a[i];
        const auto& y = b[i];
        if (!approx(x.az, y.az, 1e-3f) || !approx(x.el, y.el, 1e-3f) || !approx(x.r, y.r, 1e-4f) ||
            x.imaginary != y.imaginary || !approx(x.gain, y.gain, 1e-4f) || x.channel != y.channel ||
            !approx(x.weight, y.weight, 1e-4f) || x.name != y.name)
            return false;
    }
    return true;
}

inline bool sourcesEqual(const std::vector<spk::Source>& a, const std::vector<spk::Source>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto& x = a[i];
        const auto& y = b[i];
        if (!approx(x.az, y.az, 1e-3f) || !approx(x.el, y.el, 1e-3f) || !approx(x.r, y.r, 1e-4f) ||
            !approx(x.spread, y.spread, 1e-4f) || x.active != y.active || x.name != y.name)
            return false;
    }
    return true;
}

inline void encodeSpkFull(t_symbol* sender, float unit, int subCh, const std::vector<spk::Speaker>& list,
                          std::vector<t_atom>& out) {
    out.clear();
    t_atom a;
    if (sender) { SETSYMBOL(&a, sender); out.push_back(a); }
    SETFLOAT(&a, unit); out.push_back(a);
    SETFLOAT(&a, static_cast<t_float>(subCh)); out.push_back(a);
    SETFLOAT(&a, static_cast<t_float>(list.size())); out.push_back(a);
    for (const auto& s : list) {
        SETFLOAT(&a, s.az); out.push_back(a);
        SETFLOAT(&a, s.el); out.push_back(a);
        SETFLOAT(&a, s.r); out.push_back(a);
        SETFLOAT(&a, s.imaginary ? 1.0f : 0.0f); out.push_back(a);
        SETFLOAT(&a, s.gain); out.push_back(a);
        SETFLOAT(&a, static_cast<t_float>(s.channel)); out.push_back(a);
        SETFLOAT(&a, s.weight); out.push_back(a);
        SETSYMBOL(&a, gensym(s.name.empty() ? kEmptyName : s.name.c_str())); out.push_back(a);
    }
}

inline bool decodeSpkFull(int argc, const t_atom* argv, float& unit, int& subCh, std::vector<spk::Speaker>& out) {
    if (argc < 3 || argv[0].a_type != A_FLOAT || argv[1].a_type != A_FLOAT || argv[2].a_type != A_FLOAT) return false;
    unit = std::max(0.001f, atom_getfloat(const_cast<t_atom*>(&argv[0])));
    subCh = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[1])));
    const int n = std::clamp(static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[2]))), 0, 256);
    if (argc < 3 + n * 8) return false;
    out.clear();
    out.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const int base = 3 + i * 8;
        spk::Speaker s;
        s.az = spk::wrap180(atom_getfloat(const_cast<t_atom*>(&argv[base + 0])));
        s.el = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[base + 1])), -90.0f, 90.0f);
        s.r = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[base + 2])), 0.05f, spk::kMaxRadius);
        s.imaginary = atom_getfloat(const_cast<t_atom*>(&argv[base + 3])) != 0.0f;
        s.gain = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[base + 4])), 0.0f, 1.0f);
        s.channel = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[base + 5])));
        s.weight = std::max(0.0f, atom_getfloat(const_cast<t_atom*>(&argv[base + 6])));
        if (argv[base + 7].a_type == A_SYMBOL) {
            const char* nm = atom_getsymbol(const_cast<t_atom*>(&argv[base + 7]))->s_name;
            if (std::strcmp(nm, kEmptyName) != 0) s.name = nm;
        }
        out.push_back(std::move(s));
    }
    return true;
}

inline void encodeSrcFull(t_symbol* sender, const std::vector<spk::Source>& list, std::vector<t_atom>& out) {
    out.clear();
    t_atom a;
    if (sender) { SETSYMBOL(&a, sender); out.push_back(a); }
    SETFLOAT(&a, static_cast<t_float>(list.size())); out.push_back(a);
    for (const auto& s : list) {
        SETFLOAT(&a, s.az); out.push_back(a);
        SETFLOAT(&a, s.el); out.push_back(a);
        SETFLOAT(&a, s.r); out.push_back(a);
        SETFLOAT(&a, s.spread); out.push_back(a);
        SETFLOAT(&a, s.active ? 1.0f : 0.0f); out.push_back(a);
        SETSYMBOL(&a, gensym(s.name.empty() ? kEmptyName : s.name.c_str())); out.push_back(a);
    }
}

inline bool decodeSrcFull(int argc, const t_atom* argv, std::vector<spk::Source>& out) {
    if (argc < 1 || argv[0].a_type != A_FLOAT) return false;
    const int n = std::clamp(static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0]))), 0, kMaxSources);
    if (argc < 1 + n * 6) return false;
    out.clear();
    out.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const int base = 1 + i * 6;
        spk::Source s;
        s.az = spk::wrap180(atom_getfloat(const_cast<t_atom*>(&argv[base + 0])));
        s.el = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[base + 1])), -90.0f, 90.0f);
        s.r = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[base + 2])), 0.0f, spk::kMaxRadius);
        s.spread = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[base + 3])), 0.0f, 1.0f);
        s.active = atom_getfloat(const_cast<t_atom*>(&argv[base + 4])) != 0.0f;
        if (argv[base + 5].a_type == A_SYMBOL) {
            const char* nm = atom_getsymbol(const_cast<t_atom*>(&argv[base + 5]))->s_name;
            if (std::strcmp(nm, kEmptyName) != 0) s.name = nm;
        }
        out.push_back(std::move(s));
    }
    return true;
}

// ------------------------------------------------------------------ hidden scene hub

namespace detail {

struct HubMember {
    t_symbol* rcv = nullptr;
    Role role = Role::View3D;
    int prio = 0;
    bool rejected_warned = false;
};

struct QueuedMsg {
    t_symbol* sel = nullptr;
    std::vector<t_atom> args;
};

struct SceneHubState {
    t_symbol* bind_sym = nullptr;
    std::string name;
    std::vector<HubMember> members;

    bool elected = false;
    bool delivering = false;
    bool warned_multi_editor = false;
    bool had_editor_spk = false;

    bool has_speakers = false;
    int best_spk_score = -1;
    t_symbol* best_spk_sender = nullptr;
    std::vector<spk::Speaker> speakers;
    float unit = 1.0f;
    int sub_ch = -1;

    bool has_sources = false;
    int best_src_score = -1;
    t_symbol* best_src_sender = nullptr;
    std::vector<spk::Source> sources;

    std::deque<QueuedMsg> pending;
    t_clock* election_clock = nullptr;
    t_clock* free_clock = nullptr;
};

struct SceneHub {
    t_object obj;
    SceneHubState st;
};

inline t_class* hubClass();

inline int editorCount(const SceneHubState& st) {
    int n = 0;
    for (const auto& m : st.members)
        if (m.role == Role::Speakers) ++n;
    return n;
}

inline HubMember* findMember(SceneHubState& st, t_symbol* rcv) {
    for (auto& m : st.members)
        if (m.rcv == rcv) return &m;
    return nullptr;
}

inline void sendToMember(t_symbol* rcv, t_symbol* sel, int argc, t_atom* argv) {
    if (rcv && rcv->s_thing) pd_typedmess(rcv->s_thing, sel, argc, argv);
}

inline void broadcastOthers(SceneHubState& st, t_symbol* exceptRcv, const char* selName, int argc, t_atom* argv) {
    t_symbol* sel = gensym(selName);
    const auto copy = st.members;
    for (const auto& m : copy) {
        if (m.rcv != exceptRcv) sendToMember(m.rcv, sel, argc, argv);
    }
}

inline void broadcastViews(SceneHubState& st, t_symbol* exceptRcv, const char* selName, int argc, t_atom* argv) {
    t_symbol* sel = gensym(selName);
    const auto copy = st.members;
    for (const auto& m : copy) {
        if (m.rcv != exceptRcv && (m.role == Role::View2D || m.role == Role::View3D))
            sendToMember(m.rcv, sel, argc, argv);
    }
}

inline void broadcastHasEditor(SceneHubState& st) {
    t_atom a;
    SETFLOAT(&a, editorCount(st) > 0 ? 1.0f : 0.0f);
    broadcastOthers(st, nullptr, "sc_has_editor", 1, &a);
}

inline void onHubElection(SceneHub* hub) {
    SceneHubState& st = hub->st;
    st.elected = true;
    const bool prev = st.delivering;
    st.delivering = true;
    broadcastHasEditor(st);
    if (st.has_speakers) {
        std::vector<t_atom> buf;
        encodeSpkFull(nullptr, st.unit, st.sub_ch, st.speakers, buf);
        broadcastOthers(st, st.best_spk_sender, "sc_spk_full", static_cast<int>(buf.size()), buf.data());
    }
    if (st.has_sources) {
        std::vector<t_atom> buf;
        encodeSrcFull(nullptr, st.sources, buf);
        broadcastOthers(st, st.best_src_sender, "sc_src_full", static_cast<int>(buf.size()), buf.data());
    }
    st.delivering = prev;
}

inline void onHubFree(SceneHub* hub) {
    SceneHubState& st = hub->st;
    if (!st.members.empty()) return;
    if (st.bind_sym) pd_unbind(&hub->obj.te_g.g_pd, st.bind_sym);
    pd_free(&hub->obj.te_g.g_pd);
}

inline void dispatchHubMessage(SceneHub* hub, t_symbol* s, int argc, t_atom* argv);

inline void drainPending(SceneHub* hub) {
    SceneHubState& st = hub->st;
    if (st.delivering) return;
    st.delivering = true;
    while (!st.pending.empty()) {
        QueuedMsg q = std::move(st.pending.front());
        st.pending.pop_front();
        dispatchHubMessage(hub, q.sel, static_cast<int>(q.args.size()), q.args.data());
    }
    st.delivering = false;
}

inline void dispatchHubMessage(SceneHub* hub, t_symbol* s, int argc, t_atom* argv) {
    SceneHubState& st = hub->st;
    const char* sel = s ? s->s_name : "";

    if (!std::strcmp(sel, "join")) {
        if (argc < 4 || argv[0].a_type != A_FLOAT || argv[1].a_type != A_SYMBOL || argv[2].a_type != A_SYMBOL ||
            argv[3].a_type != A_FLOAT)
            return;
        const int ver = static_cast<int>(atom_getfloat(&argv[0]));
        if (ver != kProtoVersion) {
            pd_error(hub, "gr.scene '%s': protocol version mismatch (%d != %d)", st.name.c_str(), ver, kProtoVersion);
            return;
        }
        t_symbol* rcv = atom_getsymbol(&argv[1]);
        const Role role = parseRole(atom_getsymbol(&argv[2])->s_name);
        const int prio = static_cast<int>(atom_getfloat(&argv[3]));
        clock_unset(st.free_clock);
        if (!findMember(st, rcv)) {
            st.members.push_back({rcv, role, prio, false});
            if (role == Role::Speakers && editorCount(st) > 1 && !st.warned_multi_editor) {
                st.warned_multi_editor = true;
                pd_error(hub, "gr.scene '%s': multiple gr.spat.speakers in the same scene; last edit wins",
                         st.name.c_str());
            }
        }
        if (st.elected) {
            const bool prev = st.delivering;
            st.delivering = true;
            broadcastHasEditor(st);
            if (st.has_speakers && !(role == Role::Speakers && !st.had_editor_spk)) {
                std::vector<t_atom> buf;
                encodeSpkFull(nullptr, st.unit, st.sub_ch, st.speakers, buf);
                sendToMember(rcv, gensym("sc_spk_full"), static_cast<int>(buf.size()), buf.data());
            }
            if (st.has_sources) {
                std::vector<t_atom> buf;
                encodeSrcFull(nullptr, st.sources, buf);
                sendToMember(rcv, gensym("sc_src_full"), static_cast<int>(buf.size()), buf.data());
            }
            st.delivering = prev;
        }
        return;
    }

    if (!std::strcmp(sel, "leave")) {
        if (argc < 1 || argv[0].a_type != A_SYMBOL) return;
        t_symbol* rcv = atom_getsymbol(&argv[0]);
        st.members.erase(std::remove_if(st.members.begin(), st.members.end(),
                                        [rcv](const HubMember& m) { return m.rcv == rcv; }),
                         st.members.end());
        if (st.best_spk_sender == rcv) st.best_spk_sender = nullptr;
        if (st.best_src_sender == rcv) st.best_src_sender = nullptr;
        if (editorCount(st) == 0) {
            st.had_editor_spk = false;
            st.warned_multi_editor = false;
        }
        if (st.members.empty()) {
            clock_unset(st.election_clock);
            clock_delay(st.free_clock, 0.0);
        } else {
            const bool prev = st.delivering;
            st.delivering = true;
            t_atom cl[2];
            SETSYMBOL(&cl[0], rcv);
            SETFLOAT(&cl[1], 0.0f);
            broadcastViews(st, rcv, "sc_particles", 2, cl);
            broadcastHasEditor(st);
            st.delivering = prev;
        }
        return;
    }

    if (argc < 1 || argv[0].a_type != A_SYMBOL) return;
    t_symbol* sender = atom_getsymbol(&argv[0]);
    HubMember* senderMember = findMember(st, sender);
    const Role senderRole = senderMember ? senderMember->role : Role::View3D;

    if (!std::strcmp(sel, "seed_spk")) {
        if (argc < 5 || argv[1].a_type != A_FLOAT) return;
        const int prio = static_cast<int>(atom_getfloat(&argv[1]));
        if (prio <= 0) return;
        const bool isEd = (senderRole == Role::Speakers);
        if (st.elected && (!isEd || st.had_editor_spk)) return;
        const int score = prio + (isEd ? 10 : 0);
        float unit = 1.0f;
        int subCh = -1;
        std::vector<spk::Speaker> list;
        if (!decodeSpkFull(argc - 2, argv + 2, unit, subCh, list)) return;
        if (score > st.best_spk_score || (isEd && !st.had_editor_spk)) {
            st.best_spk_score = score;
            st.best_spk_sender = sender;
            if (isEd) st.had_editor_spk = true;
            st.unit = unit;
            st.sub_ch = subCh;
            st.speakers = std::move(list);
            st.has_speakers = true;
            if (st.elected) {
                std::vector<t_atom> buf;
                encodeSpkFull(nullptr, st.unit, st.sub_ch, st.speakers, buf);
                broadcastOthers(st, sender, "sc_spk_full", static_cast<int>(buf.size()), buf.data());
            }
        }
        return;
    }

    if (!std::strcmp(sel, "seed_src")) {
        if (argc < 3 || argv[1].a_type != A_FLOAT) return;
        if (st.elected && st.has_sources) return;
        const int prio = static_cast<int>(atom_getfloat(&argv[1]));
        if (prio <= 0) return;
        std::vector<spk::Source> list;
        if (!decodeSrcFull(argc - 2, argv + 2, list)) return;
        if (prio > st.best_src_score) {
            st.best_src_score = prio;
            st.best_src_sender = sender;
            st.sources = std::move(list);
            st.has_sources = true;
            if (st.elected) {
                std::vector<t_atom> buf;
                encodeSrcFull(nullptr, st.sources, buf);
                broadcastOthers(st, sender, "sc_src_full", static_cast<int>(buf.size()), buf.data());
            }
        }
        return;
    }

    // Speaker edits after election: ignored if a speakers editor exists and sender is not one
    if (!std::strcmp(sel, "spk_full") || !std::strcmp(sel, "spk_one")) {
        if (editorCount(st) > 0 && senderRole != Role::Speakers) {
            if (senderMember && !senderMember->rejected_warned) {
                senderMember->rejected_warned = true;
                pd_error(hub, "gr.scene '%s': speakers are owned by gr.spat.speakers; ignoring edit from %s",
                         st.name.c_str(), roleName(senderRole));
            }
            return;
        }
        if (!std::strcmp(sel, "spk_full")) {
            float unit = 1.0f;
            int subCh = -1;
            std::vector<spk::Speaker> list;
            if (!decodeSpkFull(argc - 1, argv + 1, unit, subCh, list)) return;
            if (st.has_speakers && speakersEqual(st.speakers, st.unit, st.sub_ch, list, unit, subCh)) return;
            st.unit = unit;
            st.sub_ch = subCh;
            st.speakers = std::move(list);
            st.has_speakers = true;
            if (st.elected) broadcastOthers(st, sender, "sc_spk_full", argc - 1, argv + 1);
            return;
        }
        // spk_one <sender> <i> <az> <el> <r> <imag> <gain> <ch> <weight> <name>
        if (argc < 10) return;
        const int i = static_cast<int>(atom_getfloat(&argv[1]));
        if (i < 0 || i >= static_cast<int>(st.speakers.size())) return;
        spk::Speaker sp;
        sp.az = spk::wrap180(atom_getfloat(&argv[2]));
        sp.el = std::clamp(atom_getfloat(&argv[3]), -90.0f, 90.0f);
        sp.r = std::clamp(atom_getfloat(&argv[4]), 0.05f, spk::kMaxRadius);
        sp.imaginary = atom_getfloat(&argv[5]) != 0.0f;
        sp.gain = std::clamp(atom_getfloat(&argv[6]), 0.0f, 1.0f);
        sp.channel = static_cast<int>(atom_getfloat(&argv[7]));
        sp.weight = std::max(0.0f, atom_getfloat(&argv[8]));
        if (argv[9].a_type == A_SYMBOL) {
            const char* nm = atom_getsymbol(&argv[9])->s_name;
            if (std::strcmp(nm, kEmptyName) != 0) sp.name = nm;
        }
        const spk::Speaker& cur = st.speakers[static_cast<size_t>(i)];
        if (approx(cur.az, sp.az, 1e-3f) && approx(cur.el, sp.el, 1e-3f) && approx(cur.r, sp.r, 1e-4f) &&
            cur.imaginary == sp.imaginary && approx(cur.gain, sp.gain, 1e-4f) && cur.channel == sp.channel &&
            approx(cur.weight, sp.weight, 1e-4f) && cur.name == sp.name)
            return;
        st.speakers[static_cast<size_t>(i)] = std::move(sp);
        st.has_speakers = true;
        if (st.elected) broadcastOthers(st, sender, "sc_spk_one", argc - 1, argv + 1);
        return;
    }

    if (!std::strcmp(sel, "src_full")) {
        std::vector<spk::Source> list;
        if (!decodeSrcFull(argc - 1, argv + 1, list)) return;
        if (st.has_sources && sourcesEqual(st.sources, list)) return;
        st.sources = std::move(list);
        st.has_sources = true;
        if (st.elected) broadcastOthers(st, sender, "sc_src_full", argc - 1, argv + 1);
        return;
    }

    if (!std::strcmp(sel, "src_one")) {
        // <sender> <i> <az> <el> <r> <spread> <active> [<ms> [<curve>]]
        if (argc < 7) return;
        const int i = static_cast<int>(atom_getfloat(&argv[1]));
        if (i < 0 || i >= kMaxSources) return;
        if (i >= static_cast<int>(st.sources.size())) st.sources.resize(static_cast<size_t>(i + 1));
        spk::Source& dst = st.sources[static_cast<size_t>(i)];
        const float az = spk::wrap180(atom_getfloat(&argv[2]));
        const float el = std::clamp(atom_getfloat(&argv[3]), -90.0f, 90.0f);
        const float r = std::clamp(atom_getfloat(&argv[4]), 0.0f, spk::kMaxRadius);
        const float spr = std::clamp(atom_getfloat(&argv[5]), 0.0f, 1.0f);
        const bool act = atom_getfloat(&argv[6]) != 0.0f;
        const float ms = argc >= 8 && argv[7].a_type == A_FLOAT ? atom_getfloat(&argv[7]) : 0.0f;
        if (ms <= 0.0f && st.has_sources && approx(dst.az, az, 1e-3f) && approx(dst.el, el, 1e-3f) &&
            approx(dst.r, r, 1e-4f) && approx(dst.spread, spr, 1e-4f) && dst.active == act)
            return;
        dst.az = az;
        dst.el = el;
        dst.r = r;
        dst.spread = spr;
        dst.active = act;
        st.has_sources = true;
        if (st.elected) broadcastOthers(st, sender, "sc_src_one", argc - 1, argv + 1);
        return;
    }

    if (!std::strcmp(sel, "src_active")) {
        if (argc < 3) return;
        const int i = static_cast<int>(atom_getfloat(&argv[1]));
        const bool act = atom_getfloat(&argv[2]) != 0.0f;
        if (i < 0 || i >= static_cast<int>(st.sources.size())) return;
        if (st.sources[static_cast<size_t>(i)].active == act) return;
        st.sources[static_cast<size_t>(i)].active = act;
        st.has_sources = true;
        if (st.elected) broadcastOthers(st, sender, "sc_src_active", argc - 1, argv + 1);
        return;
    }

    if (!std::strcmp(sel, "src_count")) {
        if (argc < 2) return;
        const int n = std::clamp(static_cast<int>(atom_getfloat(&argv[1])), 1, kMaxSources);
        if (st.has_sources && static_cast<int>(st.sources.size()) == n) return;
        st.sources.resize(static_cast<size_t>(n));
        st.has_sources = true;
        if (st.elected) broadcastOthers(st, sender, "sc_src_count", argc - 1, argv + 1);
        return;
    }

    if (!std::strcmp(sel, "particles")) {
        if (argc < 2 || argv[1].a_type != A_FLOAT) return;
        const int n = std::clamp(static_cast<int>(atom_getfloat(&argv[1])), 0, kMaxParticles);
        if (argc < 2 + n * 4) return;
        broadcastViews(st, sender, "sc_particles", argc, argv);
        return;
    }
}

inline void hubAnything(SceneHub* hub, t_symbol* s, int argc, t_atom* argv) {
    if (hub->st.delivering) {
        QueuedMsg q;
        q.sel = s;
        q.args.assign(argv, argv + argc);
        hub->st.pending.push_back(std::move(q));
        return;
    }
    hub->st.delivering = true;
    dispatchHubMessage(hub, s, argc, argv);
    hub->st.delivering = false;
    drainPending(hub);
}

inline void hubFree(SceneHub* hub) {
    if (hub->st.election_clock) clock_free(hub->st.election_clock);
    if (hub->st.free_clock) clock_free(hub->st.free_clock);
    hub->st.~SceneHubState();
}

inline t_class* hubClass() {
    static t_class* c = nullptr;
    if (!c) {
        c = class_new(gensym("_gramsci_scene_hub"), nullptr, reinterpret_cast<t_method>(hubFree),
                      sizeof(SceneHub), CLASS_PD, A_NULL);
        class_addanything(c, reinterpret_cast<t_method>(hubAnything));
    }
    return c;
}

inline t_symbol* ensureHub(const std::string& name) {
    const std::string key = "#gr.scene:" + name;
    t_symbol* sym = gensym(key.c_str());
    if (!sym->s_thing) {
        SceneHub* hub = reinterpret_cast<SceneHub*>(pd_new(hubClass()));
        new (&hub->st) SceneHubState();
        hub->st.bind_sym = sym;
        hub->st.name = name;
        hub->st.election_clock = clock_new(hub, reinterpret_cast<t_method>(onHubElection));
        hub->st.free_clock = clock_new(hub, reinterpret_cast<t_method>(onHubFree));
        pd_bind(&hub->obj.te_g.g_pd, sym);
        clock_delay(hub->st.election_clock, 0.0);
    }
    return sym;
}

}  // namespace detail

// ------------------------------------------------------------------ member client

struct Callbacks {
    std::function<void(std::vector<spk::Speaker>&, float& unit, int& subCh)> getSpeakers;
    std::function<int()> getSpeakersPrio;
    std::function<void(std::vector<spk::Source>&)> getSources;
    std::function<int()> getSourcesPrio;
    std::function<void(const std::vector<spk::Speaker>&, float unit, int subCh)> onSpkFull;
    std::function<void(int idx, const spk::Speaker&)> onSpkOne;
    std::function<void(const std::vector<spk::Source>&)> onSrcFull;
    std::function<void(int idx, float az, float el, float r, float spread, bool active, float ms, const std::string& curve)> onSrcOne;
    std::function<void(int idx, bool active)> onSrcActive;
    std::function<void(int n)> onSrcCount;
    std::function<void(bool hasEditor)> onHasEditor;
    std::function<void(const std::string& senderKey, const std::vector<Particle>&)> onParticles;
};

class Client;

namespace detail {

struct MemberProxy {
    t_object obj;
    Client* owner = nullptr;
};

inline void proxyAnything(MemberProxy* p, t_symbol* s, int argc, t_atom* argv);

inline t_class* memberClass() {
    static t_class* c = nullptr;
    if (!c) {
        c = class_new(gensym("_gramsci_scene_member"), nullptr, nullptr, sizeof(MemberProxy), CLASS_PD, A_NULL);
        class_addanything(c, reinterpret_cast<t_method>(proxyAnything));
    }
    return c;
}

}  // namespace detail

class Client {
public:
    Role role = Role::View3D;
    Callbacks cb;
    std::string scene_name;
    bool from_scene = false;

    ~Client() { shutdown(); }

    void init(Role r, Callbacks callbacks) {
        role = r;
        cb = std::move(callbacks);
        join_clock_ = clock_new(this, reinterpret_cast<t_method>(&Client::onJoinTick));
        char buf[64];
        std::snprintf(buf, sizeof buf, "#gr.sm:%p", static_cast<void*>(this));
        rcv_sym_ = gensym(buf);
        proxy_ = reinterpret_cast<detail::MemberProxy*>(pd_new(detail::memberClass()));
        proxy_->owner = this;
        pd_bind(&proxy_->obj.te_g.g_pd, rcv_sym_);
    }

    void shutdown() {
        leave();
        if (join_clock_) { clock_free(join_clock_); join_clock_ = nullptr; }
        if (proxy_) {
            if (rcv_sym_) pd_unbind(&proxy_->obj.te_g.g_pd, rcv_sym_);
            pd_free(&proxy_->obj.te_g.g_pd);
            proxy_ = nullptr;
        }
    }

    bool joined() const { return joined_; }
    bool hasEditor() const { return joined_ && has_editor_; }
    bool active() const { return !scene_name.empty(); }

    static std::string expandName(t_canvas* cnv, const std::string& raw) {
        if (raw.empty() || raw == "none" || raw == "-") return "";
        if (!cnv) return raw;
        return canvas_realizedollar(cnv, gensym(raw.c_str()))->s_name;
    }

    void setScene(const std::string& raw, t_canvas* cnv, bool alreadyExpanded = false) {
        const std::string next = alreadyExpanded
            ? ((raw == "none" || raw == "-") ? std::string() : raw)
            : expandName(cnv, raw);
        if (next == scene_name) return;
        leave();
        scene_name = next;
        if (!scene_name.empty() && join_clock_) clock_delay(join_clock_, 0.0);
    }

    void leave() {
        if (join_clock_) clock_unset(join_clock_);
        if (joined_ && hub_sym_ && hub_sym_->s_thing && rcv_sym_) {
            t_atom a;
            SETSYMBOL(&a, rcv_sym_);
            pd_typedmess(hub_sym_->s_thing, gensym("leave"), 1, &a);
        }
        joined_ = false;
        has_editor_ = false;
        hub_sym_ = nullptr;
    }

    void publishSpeakers(const std::vector<spk::Speaker>& list, float unit = 1.0f, int subCh = -1) {
        if (!joined_ || from_scene || !hub_sym_ || !hub_sym_->s_thing) return;
        std::vector<t_atom> buf;
        encodeSpkFull(rcv_sym_, unit, subCh, list, buf);
        pd_typedmess(hub_sym_->s_thing, gensym("spk_full"), static_cast<int>(buf.size()), buf.data());
    }

    void publishSpeakerOne(int idx, const spk::Speaker& sp) {
        if (!joined_ || from_scene || !hub_sym_ || !hub_sym_->s_thing) return;
        t_atom a[10];
        SETSYMBOL(&a[0], rcv_sym_);
        SETFLOAT(&a[1], static_cast<t_float>(idx));
        SETFLOAT(&a[2], sp.az);
        SETFLOAT(&a[3], sp.el);
        SETFLOAT(&a[4], sp.r);
        SETFLOAT(&a[5], sp.imaginary ? 1.0f : 0.0f);
        SETFLOAT(&a[6], sp.gain);
        SETFLOAT(&a[7], static_cast<t_float>(sp.channel));
        SETFLOAT(&a[8], sp.weight);
        SETSYMBOL(&a[9], gensym(sp.name.empty() ? kEmptyName : sp.name.c_str()));
        pd_typedmess(hub_sym_->s_thing, gensym("spk_one"), 10, a);
    }

    void publishSources(const std::vector<spk::Source>& list) {
        if (!joined_ || from_scene || !hub_sym_ || !hub_sym_->s_thing) return;
        std::vector<t_atom> buf;
        encodeSrcFull(rcv_sym_, list, buf);
        pd_typedmess(hub_sym_->s_thing, gensym("src_full"), static_cast<int>(buf.size()), buf.data());
    }

    void publishSourceOne(int idx, float az, float el, float r, float spread, bool active,
                          float ms = 0.0f, const char* curve = "linear") {
        if (!joined_ || from_scene || !hub_sym_ || !hub_sym_->s_thing) return;
        t_atom a[9];
        SETSYMBOL(&a[0], rcv_sym_);
        SETFLOAT(&a[1], static_cast<t_float>(idx));
        SETFLOAT(&a[2], az);
        SETFLOAT(&a[3], el);
        SETFLOAT(&a[4], r);
        SETFLOAT(&a[5], spread);
        SETFLOAT(&a[6], active ? 1.0f : 0.0f);
        SETFLOAT(&a[7], ms);
        SETSYMBOL(&a[8], gensym(curve && *curve ? curve : "linear"));
        pd_typedmess(hub_sym_->s_thing, gensym("src_one"), 9, a);
    }

    void publishSourceActive(int idx, bool active) {
        if (!joined_ || from_scene || !hub_sym_ || !hub_sym_->s_thing) return;
        t_atom a[3];
        SETSYMBOL(&a[0], rcv_sym_);
        SETFLOAT(&a[1], static_cast<t_float>(idx));
        SETFLOAT(&a[2], active ? 1.0f : 0.0f);
        pd_typedmess(hub_sym_->s_thing, gensym("src_active"), 3, a);
    }

    void publishSourceCount(int n) {
        if (!joined_ || from_scene || !hub_sym_ || !hub_sym_->s_thing) return;
        t_atom a[2];
        SETSYMBOL(&a[0], rcv_sym_);
        SETFLOAT(&a[1], static_cast<t_float>(n));
        pd_typedmess(hub_sym_->s_thing, gensym("src_count"), 2, a);
    }

    void publishParticles(const std::vector<Particle>& list) {
        if (!joined_ || !hub_sym_ || !hub_sym_->s_thing || !rcv_sym_) return;
        const int n = std::min(static_cast<int>(list.size()), kMaxParticles);
        std::vector<t_atom> buf;
        buf.reserve(static_cast<size_t>(2 + n * 9));
        t_atom a;
        SETSYMBOL(&a, rcv_sym_); buf.push_back(a);
        SETFLOAT(&a, static_cast<t_float>(n)); buf.push_back(a);
        for (int i = 0; i < n; ++i) {
            SETFLOAT(&a, list[static_cast<size_t>(i)].az); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].el); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].r); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].alpha); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].db); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].st); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].dur); buf.push_back(a);
            SETFLOAT(&a, list[static_cast<size_t>(i)].pos); buf.push_back(a);
            SETFLOAT(&a, static_cast<t_float>(list[static_cast<size_t>(i)].src)); buf.push_back(a);
        }
        pd_typedmess(hub_sym_->s_thing, gensym("particles"), static_cast<int>(buf.size()), buf.data());
    }

    void handleIncoming(const char* sel, int argc, t_atom* argv) {
        struct Guard {
            bool& flag;
            bool old;
            Guard(bool& f) : flag(f), old(f) { flag = true; }
            ~Guard() { flag = old; }
        } g(from_scene);

        if (!std::strcmp(sel, "sc_has_editor") && argc >= 1) {
            has_editor_ = atom_getfloat(&argv[0]) != 0.0f;
            if (cb.onHasEditor) cb.onHasEditor(has_editor_);
        } else if (!std::strcmp(sel, "sc_spk_full")) {
            float unit = 1.0f;
            int subCh = -1;
            std::vector<spk::Speaker> list;
            if (decodeSpkFull(argc, argv, unit, subCh, list) && cb.onSpkFull) cb.onSpkFull(list, unit, subCh);
        } else if (!std::strcmp(sel, "sc_spk_one") && argc >= 9) {
            const int i = static_cast<int>(atom_getfloat(&argv[0]));
            spk::Speaker sp;
            sp.az = spk::wrap180(atom_getfloat(&argv[1]));
            sp.el = std::clamp(atom_getfloat(&argv[2]), -90.0f, 90.0f);
            sp.r = std::clamp(atom_getfloat(&argv[3]), 0.05f, spk::kMaxRadius);
            sp.imaginary = atom_getfloat(&argv[4]) != 0.0f;
            sp.gain = std::clamp(atom_getfloat(&argv[5]), 0.0f, 1.0f);
            sp.channel = static_cast<int>(atom_getfloat(&argv[6]));
            sp.weight = std::max(0.0f, atom_getfloat(&argv[7]));
            if (argv[8].a_type == A_SYMBOL) {
                const char* nm = atom_getsymbol(&argv[8])->s_name;
                if (std::strcmp(nm, kEmptyName) != 0) sp.name = nm;
            }
            if (cb.onSpkOne) cb.onSpkOne(i, sp);
        } else if (!std::strcmp(sel, "sc_src_full")) {
            std::vector<spk::Source> list;
            if (decodeSrcFull(argc, argv, list) && cb.onSrcFull) cb.onSrcFull(list);
        } else if (!std::strcmp(sel, "sc_src_one") && argc >= 6) {
            const int i = static_cast<int>(atom_getfloat(&argv[0]));
            const float az = spk::wrap180(atom_getfloat(&argv[1]));
            const float el = std::clamp(atom_getfloat(&argv[2]), -90.0f, 90.0f);
            const float r = std::clamp(atom_getfloat(&argv[3]), 0.0f, spk::kMaxRadius);
            const float spr = std::clamp(atom_getfloat(&argv[4]), 0.0f, 1.0f);
            const bool act = atom_getfloat(&argv[5]) != 0.0f;
            const float ms = argc >= 7 && argv[6].a_type == A_FLOAT ? atom_getfloat(&argv[6]) : 0.0f;
            const std::string curve = (argc >= 8 && argv[7].a_type == A_SYMBOL)
                                          ? atom_getsymbol(&argv[7])->s_name
                                          : "linear";
            if (cb.onSrcOne) cb.onSrcOne(i, az, el, r, spr, act, ms, curve);
        } else if (!std::strcmp(sel, "sc_src_active") && argc >= 2) {
            if (cb.onSrcActive) cb.onSrcActive(static_cast<int>(atom_getfloat(&argv[0])), atom_getfloat(&argv[1]) != 0.0f);
        } else if (!std::strcmp(sel, "sc_src_count") && argc >= 1) {
            if (cb.onSrcCount) cb.onSrcCount(static_cast<int>(atom_getfloat(&argv[0])));
        } else if (!std::strcmp(sel, "sc_particles") && argc >= 2 &&
                   argv[0].a_type == A_SYMBOL && argv[1].a_type == A_FLOAT) {
            if (!cb.onParticles) return;
            const std::string senderKey = atom_getsymbol(&argv[0])->s_name;
            const int n = std::clamp(static_cast<int>(atom_getfloat(&argv[1])), 0, kMaxParticles);
            if (n > 0 && argc < 2 + n * 4) return;
            const int stride = n > 0 ? ((argc - 2) / n >= 9 ? 9 : ((argc - 2) / n >= 8 ? 8 : 4)) : 4;
            if (argc < 2 + n * stride) return;
            std::vector<Particle> pts;
            pts.reserve(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                const int b = 2 + i * stride;
                Particle p;
                p.az = spk::wrap180(atom_getfloat(&argv[b + 0]));
                p.el = std::clamp(atom_getfloat(&argv[b + 1]), -90.0f, 90.0f);
                p.r = std::clamp(atom_getfloat(&argv[b + 2]), 0.0f, spk::kMaxRadius);
                p.alpha = std::clamp(atom_getfloat(&argv[b + 3]), 0.0f, 1.0f);
                if (stride >= 8) {
                    p.db = atom_getfloat(&argv[b + 4]);
                    p.st = atom_getfloat(&argv[b + 5]);
                    p.dur = atom_getfloat(&argv[b + 6]);
                    p.pos = atom_getfloat(&argv[b + 7]);
                }
                if (stride >= 9) {
                    p.src = static_cast<int>(std::lround(atom_getfloat(&argv[b + 8])));
                }
                pts.push_back(p);
            }
            cb.onParticles(senderKey, pts);
        }
    }

private:
    static void onJoinTick(Client* c) {
        if (!c || c->scene_name.empty() || !c->rcv_sym_) return;
        c->hub_sym_ = detail::ensureHub(c->scene_name);
        if (!c->hub_sym_ || !c->hub_sym_->s_thing) return;
        c->joined_ = true;

        const int spkPrio = c->cb.getSpeakersPrio ? c->cb.getSpeakersPrio() : PrioNone;
        const int srcPrio = c->cb.getSourcesPrio ? c->cb.getSourcesPrio() : PrioNone;
        const int topPrio = std::max(spkPrio, srcPrio);

        std::vector<spk::Speaker> spkList;
        float unit = 1.0f;
        int subCh = -1;
        if (spkPrio > PrioNone && c->cb.getSpeakers) c->cb.getSpeakers(spkList, unit, subCh);

        std::vector<spk::Source> srcList;
        if (srcPrio > PrioNone && c->cb.getSources) c->cb.getSources(srcList);

        t_atom j[4];
        SETFLOAT(&j[0], static_cast<t_float>(kProtoVersion));
        SETSYMBOL(&j[1], c->rcv_sym_);
        SETSYMBOL(&j[2], gensym(roleName(c->role)));
        SETFLOAT(&j[3], static_cast<t_float>(topPrio));
        pd_typedmess(c->hub_sym_->s_thing, gensym("join"), 4, j);

        if (spkPrio > PrioNone && !spkList.empty()) {
            std::vector<t_atom> buf;
            t_atom sAtom[2];
            SETSYMBOL(&sAtom[0], c->rcv_sym_);
            SETFLOAT(&sAtom[1], static_cast<t_float>(spkPrio));
            buf.push_back(sAtom[0]);
            buf.push_back(sAtom[1]);
            std::vector<t_atom> encoded;
            encodeSpkFull(nullptr, unit, subCh, spkList, encoded);
            buf.insert(buf.end(), encoded.begin(), encoded.end());
            pd_typedmess(c->hub_sym_->s_thing, gensym("seed_spk"), static_cast<int>(buf.size()), buf.data());
        }
        if (srcPrio > PrioNone && !srcList.empty()) {
            std::vector<t_atom> buf;
            t_atom sAtom[2];
            SETSYMBOL(&sAtom[0], c->rcv_sym_);
            SETFLOAT(&sAtom[1], static_cast<t_float>(srcPrio));
            buf.push_back(sAtom[0]);
            buf.push_back(sAtom[1]);
            std::vector<t_atom> encoded;
            encodeSrcFull(nullptr, srcList, encoded);
            buf.insert(buf.end(), encoded.begin(), encoded.end());
            pd_typedmess(c->hub_sym_->s_thing, gensym("seed_src"), static_cast<int>(buf.size()), buf.data());
        }
    }

    t_clock* join_clock_ = nullptr;
    detail::MemberProxy* proxy_ = nullptr;
    t_symbol* rcv_sym_ = nullptr;
    t_symbol* hub_sym_ = nullptr;
    bool joined_ = false;
    bool has_editor_ = false;
};

namespace detail {

inline void proxyAnything(MemberProxy* p, t_symbol* s, int argc, t_atom* argv) {
    if (p && p->owner && s) p->owner->handleIncoming(s->s_name, argc, argv);
}

}  // namespace detail

/**
 * @brief Cable-based automatic scene sharing: watches a rightmost control outlet for outgoing
 *        connections (or scene changes) and emits `scene <name>` so downstream `gr.spat.3d` /
 *        `gr.spat.2d` (rightmost inlet) or other spatial objects join the same scene automatically.
 */
class LinkSync {
public:
    ~LinkSync() { stop(); }

    void start(t_object* obj, t_canvas* cnv, int out_idx, t_outlet* out_ptr, Client* client,
               std::function<void()> on_auto_scene = nullptr) {
        obj_ = obj;
        cnv_ = cnv;
        out_idx_ = out_idx;
        out_ptr_ = out_ptr;
        client_ = client;
        on_auto_scene_ = std::move(on_auto_scene);
        if (!clock_) clock_ = clock_new(this, reinterpret_cast<t_method>(&LinkSync::onTick));
        clock_delay(clock_, 100.0);
    }

    void stop() {
        if (clock_) {
            clock_free(clock_);
            clock_ = nullptr;
        }
    }

    void setCanvas(t_canvas* cnv) { cnv_ = cnv; }
    void setOutlet(int out_idx, t_outlet* out_ptr) {
        out_idx_ = out_idx;
        out_ptr_ = out_ptr;
        last_sig_ = 0;
        last_sent_.clear();
    }

    void pollNow() {
        if (!obj_ || !cnv_ || !out_ptr_ || !client_) return;
        uint64_t sig = 0;
        int count = 0;
        gramsci::Connections conns(cnv_);
        while (const t_linetraverser* tr = conns.next()) {
            if (tr->tr_ob != obj_ || tr->tr_outno != out_idx_) continue;
            ++count;
            const uintptr_t p = reinterpret_cast<uintptr_t>(tr->tr_ob2);
            sig ^= (static_cast<uint64_t>(p) * 0x9e3779b97f4a7c15ULL) ^
                   (static_cast<uint64_t>(tr->tr_inno) << 48) ^
                   (static_cast<uint64_t>(count) * 0xbf58476d1ce4e5b9ULL);
        }
        if (count == 0) {
            last_sig_ = 0;
            last_sent_.clear();
            return;
        }
        if (client_->scene_name.empty()) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "auto-%llx",
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(obj_)));
            client_->setScene(buf, cnv_, false);
            if (on_auto_scene_) on_auto_scene_();
        }
        if (sig != last_sig_ || client_->scene_name != last_sent_) {
            last_sig_ = sig;
            last_sent_ = client_->scene_name;
            t_atom a;
            SETSYMBOL(&a, gensym(client_->scene_name.c_str()));
            outlet_anything(out_ptr_, gensym("scene"), 1, &a);
        }
    }

private:
    static void onTick(LinkSync* self) {
        self->pollNow();
        if (self->clock_) clock_delay(self->clock_, 250.0);
    }

    t_object* obj_ = nullptr;
    t_canvas* cnv_ = nullptr;
    int out_idx_ = 0;
    t_outlet* out_ptr_ = nullptr;
    Client* client_ = nullptr;
    std::function<void()> on_auto_scene_;
    t_clock* clock_ = nullptr;
    uint64_t last_sig_ = 0;
    std::string last_sent_;
};

}  // namespace scene
}  // namespace gramsci

#endif
