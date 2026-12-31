/**
 * @file send_tilde.cpp
 * @brief gr.send~ (alias gr.s~) and gr.receive~ (alias gr.r~)
 *
 * N-to-M multichannel signal routing without a separate bus object in the patch:
 *   - Multiple gr.send~ objects with the same name sum into a shared bus.
 *   - Multiple gr.receive~ objects with the same name read from that bus.
 *   - Channel count adapts automatically to the senders' multichannel signals (or an optional
 *     explicit channel count via 2nd argument / `channels <n>` message; 0 = auto).
 *   - Supports `set [symbol]` to switch (or unset) the bus at runtime.
 *
 * The shared bus registry is bound to the Pd symbol `#gr.send.hub` so separate external binaries
 * share the exact same buses.
 */

#include "m_pd.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

struct Bus;
struct Sender;
struct Receiver;

struct BusHub {
    std::unordered_map<t_symbol*, Bus*> buses;
    t_clock* length_check_clock = nullptr;
    t_clock* dsp_update_clock = nullptr;
    bool dsp_update_pending = false;
};

struct Bus {
    t_symbol* sym = nullptr;
    int refcount = 0;
    int length = 64;
    int nchans = 1;
    std::vector<t_sample> vec;

    std::vector<Sender*> senders;
    std::vector<Receiver*> receivers;

    int dsp_senders = 0;
    // A pass is one round of the senders over a block: the first of them replaces the contents of the bus, the
    // others add to it. It ends when time moves or when a sender comes back (overlap and upsampling run a
    // block several times in the same logical time).
    unsigned pass = 0;
    double last_time = -1.0;
    bool length_warned = false;
};

struct Sender {
    t_object obj;
    t_float f = 0;
    t_symbol* sym = nullptr;
    Bus* bus = nullptr;
    int explicit_chans = 0;  // 0 = auto
    int dsp_chans = 1;
    int dsp_length = 64;
    bool in_dsp = false;
    unsigned last_pass = 0;
};

struct Receiver {
    t_object obj;
    t_symbol* sym = nullptr;
    Bus* bus = nullptr;
    int explicit_chans = 0;  // 0 = auto
    int dsp_chans = 1;
    int dsp_length = 64;
    bool in_dsp = false;
};

struct HubHolder {
    t_pd pd;
    BusHub* hub;
};

void dspUpdateTick(void* /*unused*/) {
    // Recompile DSP outside of the active dsp() traversal when channel counts changed
    t_symbol* s = gensym("#gr.send.hub");
    if (s->s_thing && !std::strcmp(class_getname(*s->s_thing), "gr.send.hub")) {
        auto* hub = reinterpret_cast<HubHolder*>(s->s_thing)->hub;
        hub->dsp_update_pending = false;
    }
    if (pd_getdspstate()) canvas_update_dsp();
}

void lengthCheckTick(void* unused);

BusHub* getHub() {
    t_symbol* s = gensym("#gr.send.hub");
    if (s->s_thing && !std::strcmp(class_getname(*s->s_thing), "gr.send.hub"))
        return reinterpret_cast<HubHolder*>(s->s_thing)->hub;
    static t_class* cls = class_new(gensym("gr.send.hub"), nullptr, nullptr, sizeof(HubHolder), CLASS_PD, A_NULL);
    auto* h = reinterpret_cast<HubHolder*>(pd_new(cls));
    h->hub = new BusHub();
    h->hub->dsp_update_clock = clock_new(nullptr, reinterpret_cast<t_method>(dspUpdateTick));
    h->hub->length_check_clock = clock_new(nullptr, reinterpret_cast<t_method>(lengthCheckTick));
    pd_bind(&h->pd, s);
    return h->hub;
}

void scheduleDspUpdate() {
    BusHub* hub = getHub();
    if (!hub->dsp_update_pending) {
        hub->dsp_update_pending = true;
        clock_delay(hub->dsp_update_clock, 0);
    }
}

// After the DSP graph is built: senders and receivers with other block sizes than the bus are silent
void lengthCheckTick(void* /*unused*/) {
    for (auto& entry : getHub()->buses) {
        Bus* b = entry.second;
        void* owner = nullptr;
        int other = 0;
        for (Sender* s : b->senders)
            if (s->in_dsp && s->dsp_length != b->length) { owner = &s->obj; other = s->dsp_length; }
        if (b->dsp_senders > 0)
            for (Receiver* r : b->receivers)
                if (r->in_dsp && r->dsp_length != b->length) { owner = &r->obj; other = r->dsp_length; }
        if (owner && !b->length_warned)
            pd_error(owner, "gr.send~/gr.receive~ %s: block sizes differ (%d and %d), no signal passes between them",
                     b->sym->s_name, b->length, other);
        b->length_warned = owner != nullptr;
    }
}

void resizeBus(Bus* b, int length, int nchans) {
    if (length < 1) length = 1;
    if (nchans < 1) nchans = 1;
    if (b->length == length && b->nchans == nchans &&
        static_cast<int>(b->vec.size()) == length * nchans)
        return;
    b->length = length;
    b->nchans = nchans;
    b->vec.assign(static_cast<size_t>(length) * static_cast<size_t>(nchans), 0);
    b->last_time = -1.0;
}

int computeBusChans(const Bus* b) {
    int chans = 1;
    for (const Sender* s : b->senders) {
        int c = s->explicit_chans > 0 ? s->explicit_chans : s->dsp_chans;
        if (c > chans) chans = c;
    }
    for (const Receiver* r : b->receivers) {
        if (r->explicit_chans > chans) chans = r->explicit_chans;
    }
    return chans;
}

void syncBusDimensions(Bus* b) {
    if (!b) return;
    int target_chans = computeBusChans(b);
    bool changed = (target_chans != b->nchans);
    if (changed) {
        resizeBus(b, b->length, target_chans);
        for (const Receiver* r : b->receivers) {
            if (r->in_dsp && r->dsp_chans != target_chans) {
                scheduleDspUpdate();
                break;
            }
        }
    }
}

Bus* acquireBus(t_symbol* s) {
    if (!s || !*s->s_name) return nullptr;
    BusHub* hub = getHub();
    auto it = hub->buses.find(s);
    if (it != hub->buses.end()) {
        it->second->refcount++;
        return it->second;
    }
    auto* b = new Bus();
    b->sym = s;
    b->refcount = 1;
    b->length = sys_getblksize();
    if (b->length < 1) b->length = 64;
    b->nchans = 1;
    b->vec.assign(static_cast<size_t>(b->length), 0);
    hub->buses[s] = b;
    return b;
}

void releaseBus(Bus* b) {
    if (!b) return;
    if (--b->refcount <= 0) {
        BusHub* hub = getHub();
        hub->buses.erase(b->sym);
        delete b;
    }
}

// ---------------------------------------------------------------- gr.send~
t_class* send_class = nullptr;
t_class* receive_class = nullptr;

void detachSender(Sender* x) {
    if (!x->bus) return;
    Bus* b = x->bus;
    auto& v = b->senders;
    v.erase(std::remove(v.begin(), v.end(), x), v.end());
    if (x->in_dsp && b->dsp_senders > 0) b->dsp_senders--;
    x->bus = nullptr;
    if (b->refcount > 1) syncBusDimensions(b);
    releaseBus(b);
}

void attachSender(Sender* x, t_symbol* s) {
    if (x->sym == s && x->bus) return;
    detachSender(x);
    x->sym = s;
    if (!s || !*s->s_name) return;
    x->bus = acquireBus(s);
    if (x->bus) {
        x->bus->senders.push_back(x);
        if (x->in_dsp) x->bus->dsp_senders++;
        syncBusDimensions(x->bus);
    }
}

t_int* sendPerform(t_int* w) {
    auto* x = reinterpret_cast<Sender*>(w[1]);
    const auto* in = reinterpret_cast<const t_sample*>(w[2]);
    int in_nchans = static_cast<int>(w[3]);
    int length = static_cast<int>(w[4]);

    Bus* b = x->bus;
    if (!b || b->length != length || b->vec.empty()) return w + 5;

    int bus_chans = b->nchans;
    int use_chans = in_nchans;
    if (x->explicit_chans > 0 && x->explicit_chans < use_chans) use_chans = x->explicit_chans;
    if (bus_chans < use_chans) use_chans = bus_chans;

    const double now = clock_getlogicaltime();
    const bool first_in_block = now != b->last_time || x->last_pass == b->pass;
    if (first_in_block) {
        b->last_time = now;
        if (++b->pass == 0) b->pass = 1;      // 0: a sender that has not run
    }
    x->last_pass = b->pass;

    t_sample* out = b->vec.data();
    int n_copy = use_chans * length;
    if (first_in_block) {
        for (int i = 0; i < n_copy; ++i) {
            t_sample v = in[i];
            out[i] = PD_BIGORSMALL(v) ? 0 : v;
        }
        int total = bus_chans * length;
        if (n_copy < total) std::fill(out + n_copy, out + total, t_sample(0));
    } else {
        for (int i = 0; i < n_copy; ++i) {
            t_sample v = in[i];
            out[i] += PD_BIGORSMALL(v) ? 0 : v;
        }
    }
    return w + 5;
}

void sendDsp(Sender* x, t_signal** sp) {
    x->dsp_length = sp[0]->s_length;
    x->dsp_chans = sp[0]->s_nchans;
    if (!x->in_dsp) {
        x->in_dsp = true;
        if (x->bus) x->bus->dsp_senders++;
    }
    if (x->bus) {
        if (x->bus->length != x->dsp_length) {
            resizeBus(x->bus, x->dsp_length, x->bus->nchans);
        }
        x->bus->last_time = -1.0;
        syncBusDimensions(x->bus);
    }
    clock_delay(getHub()->length_check_clock, 0);
    dsp_add(sendPerform, 4, x, sp[0]->s_vec,
            static_cast<t_int>(sp[0]->s_nchans), static_cast<t_int>(sp[0]->s_length));
}

void sendSet(Sender* x, t_symbol* s) {
    attachSender(x, s);
}

void sendChannels(Sender* x, t_floatarg f) {
    int c = static_cast<int>(f);
    x->explicit_chans = c > 0 ? c : 0;
    if (x->bus) syncBusDimensions(x->bus);
}

void* sendNew(t_symbol* /*s*/, int argc, t_atom* argv) {
    auto* x = reinterpret_cast<Sender*>(pd_new(send_class));
    x->f = 0;
    x->sym = &s_;
    x->bus = nullptr;
    x->explicit_chans = 0;
    x->dsp_chans = 1;
    x->dsp_length = sys_getblksize();
    x->in_dsp = false;
    x->last_pass = 0;

    t_symbol* name = &s_;
    if (argc >= 1 && argv[0].a_type == A_SYMBOL) name = atom_getsymbol(&argv[0]);
    if (argc >= 2 && argv[1].a_type == A_FLOAT) {
        int c = static_cast<int>(atom_getfloat(&argv[1]));
        x->explicit_chans = c > 0 ? c : 0;
    }
    attachSender(x, name);
    return x;
}

void sendFree(Sender* x) {
    detachSender(x);
}

// ---------------------------------------------------------------- gr.receive~
void detachReceiver(Receiver* x) {
    if (!x->bus) return;
    Bus* b = x->bus;
    auto& v = b->receivers;
    v.erase(std::remove(v.begin(), v.end(), x), v.end());
    x->bus = nullptr;
    if (b->refcount > 1) syncBusDimensions(b);
    releaseBus(b);
}

void attachReceiver(Receiver* x, t_symbol* s) {
    if (x->sym == s && x->bus) return;
    detachReceiver(x);
    x->sym = s;
    if (!s || !*s->s_name) {
        if (x->in_dsp && pd_getdspstate() && x->dsp_chans != (x->explicit_chans > 0 ? x->explicit_chans : 1))
            scheduleDspUpdate();
        return;
    }
    x->bus = acquireBus(s);
    if (x->bus) {
        x->bus->receivers.push_back(x);
        syncBusDimensions(x->bus);
        if (x->in_dsp && pd_getdspstate()) {
            int want = x->explicit_chans > 0 ? x->explicit_chans : x->bus->nchans;
            if (x->dsp_chans != want) scheduleDspUpdate();
        }
    }
}

t_int* receivePerform(t_int* w) {
    auto* x = reinterpret_cast<Receiver*>(w[1]);
    auto* out = reinterpret_cast<t_sample*>(w[2]);
    int out_nchans = static_cast<int>(w[3]);
    int length = static_cast<int>(w[4]);

    Bus* b = x->bus;
    // Nobody wrote for longer than a block: every sender is switched off ([switch~]) and what is left in the
    // bus is old. (A receiver that runs before the senders reads the previous block.)
    auto stale = [b, length] {
        if (b->last_time < 0.0) return true;
        const double block = static_cast<double>(std::max(length, sys_getblksize())) * 1000.0 / static_cast<double>(sys_getsr());
        return clock_gettimesince(b->last_time) > block * 1.01;
    };
    if (!b || b->dsp_senders <= 0 || b->length != length || b->vec.empty() || stale()) {
        std::fill(out, out + static_cast<size_t>(out_nchans) * static_cast<size_t>(length), t_sample(0));
        return w + 5;
    }

    int copy_chans = b->nchans < out_nchans ? b->nchans : out_nchans;
    int n_copy = copy_chans * length;
    const t_sample* in = b->vec.data();
    std::copy(in, in + n_copy, out);
    int total = out_nchans * length;
    if (n_copy < total) std::fill(out + n_copy, out + total, t_sample(0));
    return w + 5;
}

void receiveDsp(Receiver* x, t_signal** sp) {
    x->in_dsp = true;
    x->dsp_length = sp[0]->s_length;
    int out_chans = 1;
    if (x->explicit_chans > 0) {
        out_chans = x->explicit_chans;
    } else if (x->bus) {
        out_chans = x->bus->nchans;
    }
    if (out_chans < 1) out_chans = 1;
    x->dsp_chans = out_chans;
    clock_delay(getHub()->length_check_clock, 0);
    signal_setmultiout(&sp[0], out_chans);
    dsp_add(receivePerform, 4, x, sp[0]->s_vec,
            static_cast<t_int>(out_chans), static_cast<t_int>(sp[0]->s_length));
}

void receiveSet(Receiver* x, t_symbol* s) {
    attachReceiver(x, s);
}

void receiveChannels(Receiver* x, t_floatarg f) {
    int c = static_cast<int>(f);
    x->explicit_chans = c > 0 ? c : 0;
    if (x->bus) syncBusDimensions(x->bus);
    if (x->in_dsp && pd_getdspstate()) scheduleDspUpdate();
}

void* receiveNew(t_symbol* /*s*/, int argc, t_atom* argv) {
    auto* x = reinterpret_cast<Receiver*>(pd_new(receive_class));
    x->sym = &s_;
    x->bus = nullptr;
    x->explicit_chans = 0;
    x->dsp_chans = 1;
    x->dsp_length = sys_getblksize();
    x->in_dsp = false;
    outlet_new(&x->obj, &s_signal);

    t_symbol* name = &s_;
    if (argc >= 1 && argv[0].a_type == A_SYMBOL) name = atom_getsymbol(&argv[0]);
    if (argc >= 2 && argv[1].a_type == A_FLOAT) {
        int c = static_cast<int>(atom_getfloat(&argv[1]));
        x->explicit_chans = c > 0 ? c : 0;
    }
    attachReceiver(x, name);
    return x;
}

void receiveFree(Receiver* x) {
    detachReceiver(x);
}

// ---------------------------------------------------------------- registration
t_newmethod constructor(void* (*f)(t_symbol*, int, t_atom*)) {
    return reinterpret_cast<t_newmethod>(reinterpret_cast<void*>(f));
}

void registerClasses() {
    static bool done = false;
    if (done) return;
    done = true;

    send_class = class_new(gensym("gr.send~"), constructor(sendNew),
                           reinterpret_cast<t_method>(sendFree), sizeof(Sender),
                           CLASS_MULTICHANNEL, A_GIMME, 0);
    class_addcreator(constructor(sendNew), gensym("gr.s~"), A_GIMME, 0);
    CLASS_MAINSIGNALIN(send_class, Sender, f);
    class_addmethod(send_class, reinterpret_cast<t_method>(sendDsp), gensym("dsp"), A_CANT, 0);
    class_addmethod(send_class, reinterpret_cast<t_method>(sendSet), gensym("set"), A_DEFSYMBOL, 0);
    class_addmethod(send_class, reinterpret_cast<t_method>(sendChannels), gensym("channels"), A_FLOAT, 0);
    class_sethelpsymbol(send_class, gensym("gr.send~"));

    receive_class = class_new(gensym("gr.receive~"), constructor(receiveNew),
                              reinterpret_cast<t_method>(receiveFree), sizeof(Receiver),
                              CLASS_MULTICHANNEL, A_GIMME, 0);
    class_addcreator(constructor(receiveNew), gensym("gr.r~"), A_GIMME, 0);
    class_addmethod(receive_class, reinterpret_cast<t_method>(receiveDsp), gensym("dsp"), A_CANT, 0);
    class_addmethod(receive_class, reinterpret_cast<t_method>(receiveSet), gensym("set"), A_DEFSYMBOL, 0);
    class_addmethod(receive_class, reinterpret_cast<t_method>(receiveChannels), gensym("channels"), A_FLOAT, 0);
    class_sethelpsymbol(receive_class, gensym("gr.send~"));
}

}  // namespace

extern "C" void setup_gr0x2esend_tilde(void) { registerClasses(); }
extern "C" void setup_gr0x2es_tilde(void) { registerClasses(); }
extern "C" void setup_gr0x2ereceive_tilde(void) { registerClasses(); }
extern "C" void setup_gr0x2er_tilde(void) { registerClasses(); }
