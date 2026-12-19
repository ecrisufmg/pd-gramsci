/**
 * @file gr_wind_box.h
 * @brief Shared object code of gr.phys.reed~, gr.phys.flute~ and gr.phys.freereed~.
 *
 * Each object describes itself with a traits struct:
 *   Voice, Params, Preset         the model (gr_wind.h)
 *   name()                        class name
 *   presets()                     the instrument table
 *   fields()                      the numeric parameters (message name, panel label, range)
 *   freqForLength(preset, m)      frequency of a pipe of that length, 0 if length has no meaning
 *
 * Inlet 0: signal added to the breath pressure, and messages:
 *          instrument <name>, freq <Hz>, note <midi>, play <midi> [pressure], length <m>,
 *          pressure <0..1.5>, <the other fields>, gain <v>, stop, clear
 * Inlet 1: float frequency in Hz
 * Outlet 0: audio
 */

#pragma once

#include "gr_phys_box.h"
#include "gr_wind.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace gramsci::phys::wind {

template <class P>
struct Field {
    const char* key;
    const char* label;
    double P::*member;
    double lo, hi;
};

template <class T>
class WindObject : public gramsci::phys::Box<WindObject<T>> {
public:
    using Base = gramsci::phys::Box<WindObject<T>>;
    using PropertyBuilder = typename Base::PropertyBuilder;
    static constexpr const char* kName = T::kName;
    static constexpr const char* kSummarySample = "  accordion_bassoon  0000.0 Hz";

    typename T::Voice voice;
    typename T::Params prm;
    int instrument = 0;
    double gain = 1.0;
    double sr = 44100.0;
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? sys_getsr() : 44100.0;
        prm = typename T::Params{};
        prm.pressure = 0.0;      // silent until the player blows
        bool haveFreq = false;
        double wanted = 0.0;
        this->parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type == A_SYMBOL) {
                    selectByName(a.a_w.w_symbol->s_name);
                } else if (k == 0) {
                    wanted = atom_getfloat(const_cast<t_atom*>(&a));
                    haveFreq = wanted > 10.0;
                }
            },
            [&](const std::string&, int, t_atom*) {});
        prm.freq = T::presets()[instrument].freq;
        voice.init(sr);
        apply();
        // the attributes come after the instrument is known
        this->parseCreation([](int, const t_atom&) {},
                            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        if (haveFreq) prm.freq = wanted;
        apply();
        this->boxSetup(p);
        this->portsInit(1);
        this->addMessageInlet();
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(this->stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            voice.init(sr);
            apply();
        }
        block = sp[0]->s_n;
        in_vec = sp[0]->s_vec;
        out_vec = sp[1]->s_vec;
        dsp_add(&WindObject::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<WindObject*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const double g = gain;
        bool bad = false;
        for (int i = 0; i < block; ++i) {
            const double mod = static_cast<double>(in_vec[i]);
            double y = T::process(voice, mod);
            if (!std::isfinite(y)) {
                bad = true;
                y = 0.0;
            }
            out_vec[i] = static_cast<t_sample>(gramsci::phys::softLimit(static_cast<float>(y * g), 0.92f));
        }
        if (bad) voice.reset();
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("freq", argc, argv);
    }

    bool selectByName(const char* name) {
        if (name && name[0] == '@') ++name;
        const auto& list = T::presets();
        for (size_t i = 0; i < list.size(); ++i) {
            if (std::strcmp(list[i].name, name) == 0) {
                instrument = static_cast<int>(i);
                return true;
            }
        }
        pd_error(&this->hdr.pd, "%s: unknown instrument '%s'", kName, name);
        return false;
    }

    void apply() {
        voice.setPreset(T::presets()[instrument]);
        voice.setParams(prm);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const double v = num ? static_cast<double>(atom_getfloat(argv)) : 0.0;
        const double before = prm.pressure;
        if (key == "instrument") {
            if (argc < 1) return true;
            if (num) {        // the panel sends the index
                instrument = std::clamp(static_cast<int>(v), 0, static_cast<int>(T::presets().size()) - 1);
            } else if (!selectByName(atom_getsymbol(argv)->s_name)) {
                return true;
            }
            const auto& pr = T::presets()[instrument];
            // keep the note when the new instrument can play it
            if (!this->restoringState() && (prm.freq < pr.lo || prm.freq > pr.hi)) prm.freq = pr.freq;
        } else if (key == "freq" && num) {
            prm.freq = gramsci::phys::clampd(v, 15.0, 5000.0);
        } else if (key == "note" && num) {
            prm.freq = gramsci::phys::clampd(440.0 * std::pow(2.0, (v - 69.0) / 12.0), 15.0, 5000.0);
        } else if (key == "play" && num) {
            prm.freq = gramsci::phys::clampd(440.0 * std::pow(2.0, (v - 69.0) / 12.0), 15.0, 5000.0);
            prm.pressure = argc >= 2 ? gramsci::phys::clampd(atom_getfloat(argv + 1), 0.0, 1.5) : 0.5;
        } else if (key == "length" && num) {
            const double f = T::freqForLength(T::presets()[instrument], v);
            if (f <= 0.0) {
                pd_error(&this->hdr.pd, "%s: 'length' needs a pipe length in metres", kName);
                return true;
            }
            prm.freq = gramsci::phys::clampd(f, 15.0, 5000.0);
        } else if (key == "stop") {
            prm.pressure = 0.0;
        } else if (key == "clear" || key == "panic") {
            prm.pressure = 0.0;
            voice.reset();
        } else if ((key == "gain" || key == "amp") && num) {
            gain = std::max(0.0, v);
        } else {
            bool found = false;
            for (const auto& f : T::fields()) {
                if (key == f.key) {
                    if (num) prm.*(f.member) = gramsci::phys::clampd(v, f.lo, f.hi);
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        apply();
        if (before <= 0.0 && prm.pressure > 0.0) T::start(voice);
        this->repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        std::vector<const char*> names;
        for (const auto& pr : T::presets()) names.push_back(pr.name);
        b.section("Instrument");
        b.addCombo("Instrument", "instrument", instrument, names);
        b.addFloat("Frequency (Hz)", "freq", static_cast<float>(prm.freq), 15.0f, 5000.0f);
        const auto& pr = T::presets()[instrument];
        char text[96];
        std::snprintf(text, sizeof text, "%.0f to %.0f Hz", pr.lo, pr.hi);
        b.addInfo("Usual range", text);
        if (T::freqForLength(pr, 1.0) > 0.0) {
            std::snprintf(text, sizeof text, "%.3f m", T::freqForLength(pr, 1.0) / std::max(1.0, prm.freq));
            b.addInfo("Ideal pipe length (message: length <m>)", text);
        }
        b.section("Playing");
        for (const auto& f : T::fields())
            b.addFloat(f.label, f.key, static_cast<float>(prm.*(f.member)), static_cast<float>(f.lo),
                       static_cast<float>(f.hi));
        b.section("Output");
        b.addFloat("Gain", "gain", static_cast<float>(gain), 0.0f, 8.0f);
        b.section("Appearance");
        this->themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %s  %.1f Hz", T::presets()[instrument].name, prm.freq);
    }
};

}  // namespace gramsci::phys::wind
