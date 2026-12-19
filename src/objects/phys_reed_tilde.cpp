/**
 * @file phys_reed_tilde.cpp
 * @brief gr.phys.reed~ - single and double reed instruments
 *
 * Clarinets, oboes, bassoons and saxophones: a reed with its own resonance driving a
 * cylindrical or conical bore (model in gr_wind.h). The oscillation is self-sustained: it
 * starts when the pressure is high enough, as on the instrument.
 *
 * Inlet 0: signal added to the breath pressure, and messages:
 *          instrument <name>, freq <Hz>, note <midi>, play <midi> [pressure], length <m>,
 *          pressure <0..1.5>, emb <0.4..2.5>, stiff <0..1>, bright <0..1>, noise <0..3>,
 *          vib_rate <Hz>, vib_depth <0..1>, gain <v>, stop, clear
 * Inlet 1: float frequency in Hz
 * Outlet 0: audio
 *
 * Instruments: clarinet clarinet_a clarinet_eb alto_clarinet basset_horn bass_clarinet
 *              contra_clarinet oboe oboe_damore english_horn bassoon contrabassoon soprano_sax
 *              alto_sax tenor_sax baritone_sax chalumeau duduk
 */

#include "gr_wind_box.h"

#include <array>

namespace {

namespace wind = gramsci::phys::wind;

struct ReedTraits {
    using Voice = wind::ReedVoice;
    using Params = wind::ReedParams;
    using Preset = wind::ReedPreset;
    static constexpr const char* kName = "gr.phys.reed~";
    static const auto& presets() { return wind::reedPresets(); }
    static const auto& fields() {
        static const std::array<wind::Field<Params>, 7> f = {{
            {"pressure", "Breath pressure (0 silent, 0.5 normal)", &Params::pressure, 0.0, 1.5},
            {"emb", "Lip position (reed resonance)", &Params::emb, 0.4, 2.5},
            {"stiff", "Reed strength", &Params::stiff, 0.0, 1.0},
            {"bright", "Brightness", &Params::bright, 0.0, 1.0},
            {"noise", "Noise", &Params::noise, 0.0, 3.0},
            {"vib_rate", "Vibrato rate (Hz)", &Params::vibRate, 0.0, 12.0},
            {"vib_depth", "Vibrato depth", &Params::vibDepth, 0.0, 1.0},
        }};
        return f;
    }
    static double freqForLength(const Preset& p, double metres) {
        // a cylinder closed at the reed is a quarter wave, a cone a half wave
        return metres > 0.0 ? wind::kSoundSpeed / ((p.apex > 0.0 ? 2.0 : 4.0) * metres) : 0.0;
    }
    static void start(Voice& v) { (void)v; }
    static double process(Voice& v, double breath) { return v.process(breath, 0.0); }
};

}  // namespace

using GrPhysReed = wind::WindObject<ReedTraits>;

extern "C" void setup_gr0x2ephys0x2ereed_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysReed::registerClass("gr.phys.reed~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2ereed0x7e(void) { setup_gr0x2ephys0x2ereed_tilde(); }
