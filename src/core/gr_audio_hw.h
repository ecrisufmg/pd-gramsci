/**
 * @file gr_audio_hw.h
 * @brief Input and output buffers of the sound card, the same ones adc~ and dac~ use
 *
 * Pd has no public function for this: the pointers are in struct _instancestuff (s_stuff.h), reached
 * from the current instance. The position of the fields differs between Pd and PlugData, so it is found
 * at run time: the sample rate and the channel counts, in sequence, equal to those of sys_getsr(),
 * sys_get_inchannels() and sys_get_outchannels(); the output and input pointers come right after. If the
 * sequence is not found, hardwareAudio() returns false.
 */
#ifndef GR_AUDIO_HW_H
#define GR_AUDIO_HW_H

#include "m_pd.h"

#include <cstddef>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace gramsci {

constexpr int kHardwareBlock = 64;      // DEFDACBLKSIZE: samples per channel in each cycle

struct HardwareAudio {
    t_sample* in = nullptr;             // channel c starts at in + c * kHardwareBlock
    t_sample* out = nullptr;            // same; writers add to it
    int inChannels = 0, outChannels = 0;
};

namespace detail {

// Finds the fields in struct _instancestuff:
//   ... t_float st_dacsr; int st_inchannels; int st_outchannels; t_sample *st_soundout, *st_soundin; ...
// Before them there are five pointers and a few integers (two in Pd, three in PlugData 0.9.4).
inline bool locateAudio(const void* stuff, t_float sr, int in, int out, HardwareAudio& hw) {
    const auto* base = static_cast<const char*>(stuff);
    const size_t first = 5 * sizeof(void*);
    for (size_t at = first; at <= first + 6 * sizeof(int); at += sizeof(int)) {
        t_float foundSr;
        int foundIn, foundOut;
        std::memcpy(&foundSr, base + at, sizeof foundSr);
        std::memcpy(&foundIn, base + at + sizeof(t_float), sizeof foundIn);
        std::memcpy(&foundOut, base + at + sizeof(t_float) + sizeof(int), sizeof foundOut);
        if (foundSr != sr || foundIn != in || foundOut != out) continue;
        const size_t end = at + sizeof(t_float) + 2 * sizeof(int);
        const size_t pointers = (end + sizeof(void*) - 1) / sizeof(void*) * sizeof(void*);
        t_sample* soundout;
        t_sample* soundin;
        std::memcpy(&soundout, base + pointers, sizeof soundout);
        std::memcpy(&soundin, base + pointers + sizeof(void*), sizeof soundin);
        if ((in > 0 && !soundin) || (out > 0 && !soundout)) return false;
        hw.in = soundin;
        hw.out = soundout;
        hw.inChannels = in;
        hw.outChannels = out;
        return true;
    }
    return false;
}

inline void* pdSymbol(const char* name) {
#ifdef _WIN32
    HMODULE pd = GetModuleHandleA("pd.dll");
    return pd ? reinterpret_cast<void*>(GetProcAddress(pd, name)) : nullptr;
#else
    return dlsym(RTLD_DEFAULT, name);
#endif
}

// the instance in use. libpd_this_instance() (PlugData) and pd_getinstance() (multi-instance
// builds) apply to the calling thread; in plain Pd it is pd_maininstance
inline const ::_pdinstance* currentInstance() {
    using GetInstance = ::_pdinstance* (*)();
    static const auto get = [] {
        void* f = pdSymbol("libpd_this_instance");
        if (!f) f = pdSymbol("pd_getinstance");
        return reinterpret_cast<GetInstance>(f);
    }();
    if (get) return get();
    static const auto* main = reinterpret_cast<const ::_pdinstance*>(pdSymbol("pd_maininstance"));
    return main;
}

}  // namespace detail

// Call on the Pd thread (for instance in the dsp method). The pointers stay valid until the DSP graph
// is rebuilt, which Pd does when the audio settings change.
inline bool hardwareAudio(HardwareAudio& hw) {
    const ::_pdinstance* instance = detail::currentInstance();
    if (!instance || !instance->pd_stuff) return false;
    return detail::locateAudio(instance->pd_stuff, sys_getsr(), sys_get_inchannels(), sys_get_outchannels(), hw);
}

}  // namespace gramsci

#endif
