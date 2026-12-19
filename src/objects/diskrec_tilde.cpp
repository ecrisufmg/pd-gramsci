/**
 * @file diskrec_tilde.cpp
 * @brief gr.diskrec~ - records many channels straight to a sound file: its own signal inlets and, if
 *        wanted, the inputs of the sound card and everything the open patches send to its outputs.
 *
 * [gr.diskrec~ 2]               two signal inlets (each may carry a multichannel signal)
 * [gr.diskrec~ @mc 16 @adc 1 2]   one inlet that takes a 16-channel signal (a snake), plus card inputs
 * [gr.diskrec~ 0 @dac all]      no inlet channels, only what goes out to the sound card
 * [gr.diskrec~ @adc 1 2 @dac 1 2]
 *
 * The channels of the file are, in this order: the inlets from left to right, the card inputs, the card
 * outputs. With @split 1 each of the three goes to its own file (-in, -adc, -dac). Card channels count
 * from 1, as in adc~ and dac~.
 *
 * Audio goes to disk while it is recorded, through a memory buffer (gr_wavwrite.h, DiskStream): the
 * length of a take is limited by the disk only. If the disk cannot keep up, the lost part is written as
 * silence and reported.
 *
 * The card outputs are only complete after every dac~ has run, and Pd gives an object no say in that
 * order. So, once the DSP graph is built, a routine is appended at the very end of the chain.
 *
 * Messages: record [0|1], stop, bang (record), float (0 = stop), adc <all|none|channels...>,
 *   dac <all|none|channels...>, split 0|1, folder <dir>, file <name> (none = YYYYMMDD_hhmmss_patchname),
 *   bits 16|24|32f, overwrite 0|1, buffer <seconds>, info, theme <name>, properties.
 * Outlet: recording 0|1 | file <path> <channels> | done <path> <channels> <frames> <ms> |
 *   dropped <at ms> <total ms lost> | writeerror <path> | info <channels> <in> <adc> <dac>.
 */

#include "gramsci.hpp"
#include "gr_audio_hw.h"
#include "gr_transport.h"
#include "gr_wavwrite.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr int kMaxInlets = 32;
constexpr int kMaxTotal = 256;
constexpr float kHeaderH = 17.0f;
constexpr const char* kObj = "gr.diskrec~";
enum Source { SrcIn, SrcAdc, SrcDac, kSources };
const char* const kSuffix[kSources] = {"-in", "-adc", "-dac"};
const char* const kLabel[kSources] = {"in", "adc", "dac"};

// the card channels asked for: none, all, or a list (from 1)
struct Channels {
    bool all = false;
    std::vector<int> list;

    bool wanted() const { return all || !list.empty(); }

    void parse(const std::string& text) {
        all = false;
        list.clear();
        std::istringstream in(text);
        std::string word;
        while (in >> word) {
            if (word == "all") {
                all = true;
            } else {
                const int c = std::atoi(word.c_str());      // "none", "-" and 0 add nothing
                if (c >= 1 && c <= 1024 && static_cast<int>(list.size()) < kMaxTotal) list.push_back(c);
            }
        }
    }

    std::string text() const {
        if (all) return "all";
        if (list.empty()) return "none";
        std::string s;
        for (int c : list) s += (s.empty() ? "" : " ") + std::to_string(c);
        return s;
    }

    std::vector<int> resolve(int available) const {
        if (!all) return list;
        std::vector<int> v;
        for (int c = 1; c <= available; ++c) v.push_back(c);
        return v;
    }
};

}  // namespace

class GrDiskRec : public gramsci::Object<GrDiskRec> {
public:
    // configuration
    int inlets_ = 1;                       // signal inlets that are recorded (0 = none)
    int mc_ = 0;                           // @mc: one inlet with this many channels, whatever arrives (0 = off)
    enum class Mode { Stream, Buffer };
    Mode mode_ = Mode::Stream;
    double ram_s_ = 30.0;                  // pre-allocated buffer length in seconds (buffer mode)
    std::string array_name_;               // optional auxiliary Pd array/table name

    Channels adc_, dac_;
    bool split_ = false, overwrite_ = false;
    std::string folder_, filename_;        // empty name: date, time and patch name
    gramsci::wavwrite::Format fmt_ = gramsci::wavwrite::Format::Float32;
    double buffer_s_ = 4.0;

    // pre-allocated internal RAM buffer (used in Mode::Buffer)
    std::vector<std::vector<float>> ram_buf_[kSources];
    std::string planned_paths_[kSources];
    int planned_chans_[kSources] = {0, 0, 0};
    size_t ram_cap_ = 0;
    size_t ram_written_ = 0;
    bool take_buffer_mode_ = false;

    // signal
    double sr_ = 48000.0;
    int block_ = 64;
    std::vector<const t_sample*> in_vec_;
    std::vector<int> in_nch_;              // channels each inlet takes in the file
    std::vector<int> in_act_;              // channels that actually arrive in each inlet
    int in_channels_ = 0;                  // all the inlets together, as of the last DSP graph
    gramsci::HardwareAudio hw_;
    bool hw_ok_ = false;
    std::vector<float> staged_;            // the inlets of this cycle, kept until the end of the chain

    // the take being recorded (layout fixed when it starts)
    gramsci::wavwrite::DiskStream stream_[kSources];
    bool used_[kSources] = {false, false, false};
    int take_in_ = 0;
    std::vector<int> take_adc_, take_dac_;
    bool recording_ = false, open_ = false, take_split_ = false;
    uint64_t taken_ = 0;                   // frames sent to the files
    uint64_t reported_drop_ = 0;
    double take_sr_ = 48000.0;
    std::string last_path_;
    bool problem_ = false;

    // display
    std::array<float, kMaxTotal> peak_{};
    std::array<float, kMaxTotal> shown_{};
    double free_gb_ = -1.0;
    int free_wait_ = 0;

    std::optional<gramsci::theme::Theme> themed_;
    t_clock* clock_ = nullptr;
    t_clock* tail_clock_ = nullptr;

    ~GrDiskRec() {
        if (tail_clock_) clock_free(tail_clock_);
        if (clock_) clock_free(clock_);
        for (auto& s : stream_) s.finish();      // deleting the object closes the files
    }

    void setup(const gramsci::ArgParser& p) {
        inlets_ = std::clamp(static_cast<int>(p.getPositionalFloat(0, 1.0f)), 0, kMaxInlets);
        if (p.has("mc")) {
            mc_ = std::clamp(static_cast<int>(p.getFloat("mc", 1.0f)), 1, kMaxTotal);
            inlets_ = 1;
        }
        auto joined = [&](const char* names) {
            std::string s;
            for (const auto& v : p.getValues(names)) s += (s.empty() ? "" : " ") + v.raw;
            return s;
        };
        adc_.parse(joined("adc"));
        dac_.parse(joined("dac"));
        if (p.has("adc") && joined("adc").empty()) adc_.all = true;      // a bare @adc
        if (p.has("dac") && joined("dac").empty()) dac_.all = true;
        split_ = p.getBool("split", false);
        overwrite_ = p.getBool("overwrite", false);
        folder_ = p.getString("folder", "");
        filename_ = p.getString("file filename", "");
        if (filename_ == "none") filename_.clear();
        const std::string bits = joined("bits");
        if (!bits.empty()) fmt_ = gramsci::wavwrite::parseFormat(bits, fmt_);
        const std::string mstr = p.getString("mode", "stream");
        if (mstr == "buffer" || mstr == "ram" || mstr == "memory") mode_ = Mode::Buffer;
        ram_s_ = std::clamp(static_cast<double>(p.getFloat("maxsec ramsec", 30.0f)), 0.5, 600.0);
        array_name_ = p.getString("array buf", "");
        if (array_name_ == "none" || array_name_ == "-") array_name_.clear();
        buffer_s_ = std::clamp(static_cast<double>(p.getFloat("buffer", 4.0f)), 0.1, 60.0);
        setGuiFps(std::clamp(p.getFloat("fps guifps", 20.0f), 1.0f, 60.0f));
        useTheme(p);

        createOutlets(1);
        createSignalInlets(std::max(1, inlets_));
        in_vec_.assign(static_cast<size_t>(std::max(1, inlets_)), nullptr);
        in_nch_.assign(static_cast<size_t>(std::max(1, inlets_)), 1);
        in_act_.assign(static_cast<size_t>(std::max(1, inlets_)), 1);
        if (this->hasGui()) {
            setResizable(true, 180, 78, false);
            setSize(p.getFloat("width w", 250.0f), p.getFloat("height h", 78.0f));
        }
        clock_ = clock_new(this, reinterpret_cast<t_method>(&GrDiskRec::onTick));
        tail_clock_ = clock_new(this, reinterpret_cast<t_method>(&GrDiskRec::appendTail));
        clock_delay(clock_, 100.0);
    }

    bool usesCard() const { return adc_.wanted() || dac_.wanted(); }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        block_ = sp[0]->s_n;
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 48000.0;
        if (recording_ && rate != take_sr_) {
            pd_error(&hdr.pd, "%s: the sample rate changed, recording stopped", kObj);
            record(false);
        }
        sr_ = rate;
        in_channels_ = 0;
        for (int i = 0; i < inlets_; ++i) {
            in_vec_[static_cast<size_t>(i)] = sp[i]->s_vec;
            in_act_[static_cast<size_t>(i)] = std::max(1, static_cast<int>(sp[i]->s_nchans));
            in_nch_[static_cast<size_t>(i)] = mc_ > 0 ? mc_ : in_act_[static_cast<size_t>(i)];
            in_channels_ += in_nch_[static_cast<size_t>(i)];
        }
        in_channels_ = std::min(in_channels_, kMaxTotal);
        staged_.assign(static_cast<size_t>(in_channels_) * static_cast<size_t>(block_), 0.0f);
        hw_ok_ = gramsci::hardwareAudio(hw_);
        if (usesCard()) {
            if (!hw_ok_) pd_error(&hdr.pd, "%s: cannot reach the audio buffers of this version of Pure Data", kObj);
            else if (block_ != gramsci::kHardwareBlock)
                pd_error(&hdr.pd, "%s: to record the sound card the block size must be %d", kObj,
                         gramsci::kHardwareBlock);
        }
        dsp_add(&GrDiskRec::performCallback, 1, this);
        clock_delay(tail_clock_, 0);      // runs when the whole graph has been built
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrDiskRec*>(w[1])->stage();
        return w + 2;
    }

    static void appendTail(GrDiskRec* self) {
        if (pd_getdspstate() && self->usesCard()) dsp_add(&GrDiskRec::tailCallback, 1, self);
    }

    static t_int* tailCallback(t_int* w) {
        reinterpret_cast<GrDiskRec*>(w[1])->capture();
        return w + 2;
    }

    // at the object's place in the chain: keep the inlets (Pd reuses their buffers afterwards)
    void stage() {
        const int n = block_;
        int c = 0;
        for (int i = 0; i < inlets_ && c < in_channels_; ++i) {
            for (int k = 0; k < in_nch_[static_cast<size_t>(i)] && c < in_channels_; ++k, ++c) {
                if (k >= in_act_[static_cast<size_t>(i)]) continue;      // fewer channels than @mc: the rest stays silent
                const t_sample* src = in_vec_[static_cast<size_t>(i)] + static_cast<size_t>(k) * static_cast<size_t>(n);
                float* dst = staged_.data() + static_cast<size_t>(c) * static_cast<size_t>(n);
                for (int s = 0; s < n; ++s) dst[s] = static_cast<float>(src[s]);
            }
        }
        if (!usesCard()) capture();
    }

    // gathers the channels of this cycle, measures them and sends them to disk
    void capture() {
        const int n = block_;
        const bool card = hw_ok_ && n == gramsci::kHardwareBlock;
        const float* chans[kMaxTotal];
        int count = 0;
        const int nin = recording_ ? take_in_ : in_channels_;
        for (int c = 0; c < nin && count < kMaxTotal; ++c)
            chans[count++] = c < in_channels_ ? staged_.data() + static_cast<size_t>(c) * static_cast<size_t>(n) : nullptr;
        const int firstAdc = count;
        auto addCard = [&](const Channels& want, const std::vector<int>& take, const t_sample* base, int available) {
            const int total = recording_ ? static_cast<int>(take.size())
                                         : want.all ? available : static_cast<int>(want.list.size());
            for (int i = 0; i < total && count < kMaxTotal; ++i) {
                const int h = recording_ ? take[static_cast<size_t>(i)]
                                         : want.all ? i + 1 : want.list[static_cast<size_t>(i)];
                chans[count++] = card && h <= available
                                     ? reinterpret_cast<const float*>(base + static_cast<size_t>(h - 1) * gramsci::kHardwareBlock)
                                     : nullptr;
            }
        };
        addCard(adc_, take_adc_, hw_.in, hw_.inChannels);
        const int firstDac = count;
        addCard(dac_, take_dac_, hw_.out, hw_.outChannels);

        for (int c = 0; c < count; ++c) {
            float pk = peak_[static_cast<size_t>(c)];
            if (chans[c])
                for (int s = 0; s < n; ++s) pk = std::max(pk, std::fabs(chans[c][s]));
            peak_[static_cast<size_t>(c)] = pk;
        }

        if (recording_) {
            if (take_buffer_mode_) {
                const size_t avail = ram_written_ < ram_cap_ ? (ram_cap_ - ram_written_) : 0;
                const size_t take_n = std::min(avail, static_cast<size_t>(n));
                if (take_n > 0) {
                    if (take_split_) {
                        auto copySrc = [&](int src, const float* const* src_chans, int ch_count) {
                            if (!used_[src]) return;
                            for (int c = 0; c < ch_count; ++c) {
                                float* dst = ram_buf_[src][static_cast<size_t>(c)].data() + ram_written_;
                                if (src_chans[c]) std::memcpy(dst, src_chans[c], take_n * sizeof(float));
                                else std::memset(dst, 0, take_n * sizeof(float));
                            }
                        };
                        copySrc(SrcIn, chans, firstAdc);
                        copySrc(SrcAdc, chans + firstAdc, firstDac - firstAdc);
                        copySrc(SrcDac, chans + firstDac, count - firstDac);
                    } else {
                        for (int c = 0; c < count; ++c) {
                            float* dst = ram_buf_[0][static_cast<size_t>(c)].data() + ram_written_;
                            if (chans[c]) std::memcpy(dst, chans[c], take_n * sizeof(float));
                            else std::memset(dst, 0, take_n * sizeof(float));
                        }
                    }
                    ram_written_ += take_n;
                    taken_ += static_cast<uint64_t>(take_n);
                }
            } else {
                if (take_split_) {
                    if (used_[SrcIn]) stream_[SrcIn].push(chans, firstAdc, n);
                    if (used_[SrcAdc]) stream_[SrcAdc].push(chans + firstAdc, firstDac - firstAdc, n);
                    if (used_[SrcDac]) stream_[SrcDac].push(chans + firstDac, count - firstDac, n);
                } else {
                    stream_[0].push(chans, count, n);
                }
                taken_ += static_cast<uint64_t>(n);
            }
        }
        std::fill(staged_.begin(), staged_.end(), 0.0f);
    }

    // ------------------------------------------------------------------ transport
    std::string baseDir() {
        t_glist* cnv = canvas();
        if (!cnv) cnv = canvas_getcurrent();
        return cnv ? canvas_getdir(cnv)->s_name : ".";
    }

    // YYYYMMDD_hhmmss_<patch name>
    std::string stampName() {
        const std::time_t now = std::time(nullptr);
        char text[32];
        std::strftime(text, sizeof text, "%Y%m%d_%H%M%S", std::localtime(&now));
        std::string patch = "patch";
        if (t_glist* cnv = canvas()) {
            if (t_glist* root = canvas_getrootfor(cnv))
                if (root->gl_name && root->gl_name->s_name[0]) patch = root->gl_name->s_name;
        }
        const auto dot = patch.rfind(".pd");
        if (dot != std::string::npos && dot + 3 == patch.size()) patch.erase(dot);
        for (char& c : patch)
            if (c == '/' || c == '\\' || c == ':' || c == ' ') c = '_';
        return std::string(text) + "_" + patch;
    }

    bool start() {
        if (!pd_getdspstate() || (inlets_ > 0 && in_channels_ == 0)) {
            pd_error(&hdr.pd, "%s: turn DSP on before recording", kObj);
            return false;
        }
        hw_ok_ = gramsci::hardwareAudio(hw_);
        if (usesCard() && (!hw_ok_ || block_ != gramsci::kHardwareBlock)) {
            pd_error(&hdr.pd, "%s: cannot record the sound card from here", kObj);
            return false;
        }
        take_in_ = inlets_ > 0 ? in_channels_ : 0;
        take_adc_ = adc_.resolve(hw_.inChannels);
        take_dac_ = dac_.resolve(hw_.outChannels);
        const int counts[kSources] = {take_in_, static_cast<int>(take_adc_.size()), static_cast<int>(take_dac_.size())};
        const int total = counts[0] + counts[1] + counts[2];
        if (total < 1 || total > kMaxTotal) {
            pd_error(&hdr.pd, total < 1 ? "%s: nothing to record" : "%s: too many channels", kObj);
            return false;
        }
        namespace ww = gramsci::wavwrite;
        const std::string path = ww::joinPath(baseDir(), folder_, filename_.empty() ? stampName() : filename_);
        take_split_ = split_;
        take_buffer_mode_ = (mode_ == Mode::Buffer);
        taken_ = 0;
        reported_drop_ = 0;
        problem_ = false;
        ram_written_ = 0;
        ram_cap_ = take_buffer_mode_ ? static_cast<size_t>(std::max(1.0, std::round(ram_s_ * sr_))) : 0;
        for (int i = 0; i < kSources; ++i) used_[i] = false;
        for (int i = 0; i < (take_split_ ? kSources : 1); ++i) {
            const int channels = take_split_ ? counts[i] : total;
            if (channels < 1) continue;
            std::filesystem::path p(path);
            if (take_split_) p = p.parent_path() / (p.stem().string() + kSuffix[i] + p.extension().string());
            const std::string file = ww::uniquePath(p.string(), overwrite_);
            if (take_buffer_mode_) {
                ram_buf_[i].assign(static_cast<size_t>(channels), std::vector<float>(ram_cap_, 0.0f));
                // In buffer mode we defer file opening until stop(), but remember target path via stream_[i]
                stream_[i].finish();
                used_[i] = true;
                last_path_ = file;
                // Store planned file path in a lightweight way by starting only at stop(),
                // or keep planned paths in planned_paths_[i]:
                planned_paths_[i] = file;
                planned_chans_[i] = channels;
            } else {
                if (!stream_[i].start(file, channels, sr_, fmt_, buffer_s_)) {
                    pd_error(&hdr.pd, "%s: cannot write '%s' (%d channels)", kObj, file.c_str(), channels);
                    for (auto& s : stream_) s.finish();
                    t_atom a;
                    SETSYMBOL(&a, gensym(file.c_str()));
                    outletAnything(0, gensym("writeerror"), 1, &a);
                    return false;
                }
                used_[i] = true;
                last_path_ = file;
                planned_paths_[i] = stream_[i].path();
                planned_chans_[i] = stream_[i].channels();
            }
        }
        take_sr_ = sr_;
        open_ = true;
        recording_ = true;
        free_wait_ = 0;
        for (int i = 0; i < kSources; ++i) {
            if (!used_[i]) continue;
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(planned_paths_[i].c_str()));
            SETFLOAT(&a[1], static_cast<t_float>(planned_chans_[i]));
            outletAnything(0, gensym("file"), 2, a);
        }
        return true;
    }

    void copyToAuxArray(int src, size_t frames) {
        if (array_name_.empty() || frames == 0 || ram_buf_[src].empty()) return;
        const int ch_count = static_cast<int>(ram_buf_[src].size());
        for (int c = 0; c < ch_count; ++c) {
            const std::string name = (ch_count == 1 && src == 0) ? array_name_
                                                                 : (array_name_ + "-" + std::to_string(c));
            t_garray* arr = reinterpret_cast<t_garray*>(pd_findbyclass(gensym(name.c_str()), garray_class));
            if (!arr && c == 0) arr = reinterpret_cast<t_garray*>(pd_findbyclass(gensym(array_name_.c_str()), garray_class));
            if (!arr) continue;
            int npts = 0;
            t_word* vec = nullptr;
            if (!garray_getfloatwords(arr, &npts, &vec) || !vec || npts <= 0) continue;
            const size_t copy_n = std::min(frames, static_cast<size_t>(npts));
            const float* src_ptr = ram_buf_[src][static_cast<size_t>(c)].data();
            for (size_t i = 0; i < copy_n; ++i) vec[i].w_float = src_ptr[i];
            garray_redraw(arr);
        }
    }

    void flushRamBuffersToDisk() {
        const size_t frames = ram_written_;
        const double sec = std::max(0.5, static_cast<double>(frames) / std::max(1.0, take_sr_) + 0.5);
        for (int i = 0; i < kSources; ++i) {
            if (!used_[i]) continue;
            copyToAuxArray(i, frames);
            const int channels = planned_chans_[i];
            if (frames == 0 || !stream_[i].start(planned_paths_[i], channels, take_sr_, fmt_, sec)) {
                if (frames > 0) {
                    pd_error(&hdr.pd, "%s: cannot write '%s' (%d channels)", kObj, planned_paths_[i].c_str(), channels);
                }
                t_atom a;
                SETSYMBOL(&a, gensym(planned_paths_[i].c_str()));
                outletAnything(0, gensym("writeerror"), 1, &a);
                used_[i] = false;
                continue;
            }
            std::vector<const float*> ptrs(static_cast<size_t>(channels));
            for (int c = 0; c < channels; ++c) ptrs[static_cast<size_t>(c)] = ram_buf_[i][static_cast<size_t>(c)].data();
            constexpr size_t kChunk = 4096;
            for (size_t off = 0; off < frames; off += kChunk) {
                const size_t n = std::min(kChunk, frames - off);
                std::vector<const float*> c_ptrs(static_cast<size_t>(channels));
                for (int c = 0; c < channels; ++c) c_ptrs[static_cast<size_t>(c)] = ptrs[static_cast<size_t>(c)] + off;
                stream_[i].push(c_ptrs.data(), channels, static_cast<int>(n));
            }
            stream_[i].requestStop();
        }
    }

    void emitRecording(bool on) {
        t_atom a;
        SETFLOAT(&a, on ? 1.0f : 0.0f);
        outletAnything(0, gensym("recording"), 1, &a);
    }

    void record(bool on) {
        if (on) {
            if (recording_ || open_) return;      // the previous files are still being closed
            if (!start()) return;
            emitRecording(true);
            clock_delay(clock_, 50.0);
        } else {
            if (!recording_) return;
            recording_ = false;
            if (take_buffer_mode_) {
                flushRamBuffersToDisk();
            } else {
                for (int i = 0; i < kSources; ++i)
                    if (used_[i]) stream_[i].requestStop();
            }
            emitRecording(false);
            clock_delay(clock_, 20.0);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ polling (Pd thread)
    static void onTick(GrDiskRec* self) {
        {
            gramsci::StateLock lk(self->stateMutex());
            self->tick();
        }
        clock_delay(self->clock_, 1000.0 / static_cast<double>(self->guiFps()));
    }

    void tick() {
        if (recording_ && take_buffer_mode_ && ram_written_ >= ram_cap_) {
            record(false);
        }
        if (open_) {
            uint64_t dropped = 0, at = 0;
            bool failed = false, finished = true;
            for (int i = 0; i < kSources; ++i) {
                if (!used_[i]) continue;
                if (recording_ && take_buffer_mode_) {
                    finished = false;
                    continue;
                }
                dropped = std::max(dropped, stream_[i].droppedFrames());
                at = std::max(at, stream_[i].lastGapFrame());
                failed |= stream_[i].failed();
                finished &= stream_[i].finished();
            }
            if (dropped > reported_drop_) {
                reported_drop_ = dropped;
                problem_ = true;
                t_atom a[2];
                SETFLOAT(&a[0], static_cast<t_float>(1000.0 * static_cast<double>(at) / take_sr_));
                SETFLOAT(&a[1], static_cast<t_float>(1000.0 * static_cast<double>(dropped) / take_sr_));
                outletAnything(0, gensym("dropped"), 2, a);
                pd_error(&hdr.pd, "%s: the disk cannot keep up, %.0f ms replaced by silence", kObj,
                         1000.0 * static_cast<double>(dropped) / take_sr_);
            }
            if (failed && recording_) {
                problem_ = true;
                pd_error(&hdr.pd, "%s: error while writing (is the disk full?), recording stopped", kObj);
                record(false);
            }
            if (!recording_ && finished) {
                open_ = false;
                for (int i = 0; i < kSources; ++i) {
                    if (!used_[i]) continue;
                    auto& s = stream_[i];
                    const std::string path = s.path();
                    const int channels = s.channels();
                    const uint64_t frames = s.frames();
                    const double ms = s.ms();
                    const bool ok = !s.failed();
                    s.finish();
                    t_atom a[4];
                    SETSYMBOL(&a[0], gensym(path.c_str()));
                    if (ok) {
                        SETFLOAT(&a[1], static_cast<t_float>(channels));
                        SETFLOAT(&a[2], static_cast<t_float>(frames));
                        SETFLOAT(&a[3], static_cast<t_float>(ms));
                        outletAnything(0, gensym("done"), 4, a);
                    } else {
                        outletAnything(0, gensym("writeerror"), 1, a);
                    }
                }
            }
        }
        if (--free_wait_ <= 0) {
            free_wait_ = static_cast<int>(guiFps()) * 2;
            std::error_code ec;
            std::filesystem::path dir = folder_.empty() ? std::filesystem::path(baseDir()) : std::filesystem::path(folder_);
            if (dir.is_relative()) dir = std::filesystem::path(baseDir()) / dir;
            while (!dir.empty() && !std::filesystem::exists(dir, ec) && dir != dir.parent_path()) dir = dir.parent_path();
            const auto space = std::filesystem::space(dir, ec);
            free_gb_ = ec ? -1.0 : static_cast<double>(space.available) / 1e9;
        }
        bool changed = recording_ || open_;
        for (size_t i = 0; i < peak_.size(); ++i) {
            const float v = std::max(peak_[i], shown_[i] * 0.75f);
            if (std::fabs(v - shown_[i]) > 0.002f) changed = true;
            shown_[i] = v < 0.0005f ? 0.0f : v;
            peak_[i] = 0.0f;
        }
        if (changed) repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ drawing
    gramsci::transport::Look look() const {
        return themed_ ? gramsci::transport::lookFrom(*themed_) : gramsci::transport::Look();
    }
    void onTheme(const gramsci::theme::Theme& t) { themed_ = t; }

    void sourceCounts(int (&n)[kSources]) const {
        if (recording_) {
            n[0] = take_in_;
            n[1] = static_cast<int>(take_adc_.size());
            n[2] = static_cast<int>(take_dac_.size());
        } else {
            n[0] = inlets_ > 0 ? std::max(in_channels_, inlets_) : 0;
            n[1] = static_cast<int>(adc_.resolve(hw_.inChannels).size());
            n[2] = static_cast<int>(dac_.resolve(hw_.outChannels).size());
        }
    }

    static std::string clockText(double seconds) {
        const int s = static_cast<int>(seconds);
        char t[32];
        std::snprintf(t, sizeof t, "%d:%02d:%02d.%d", s / 3600, (s / 60) % 60, s % 60,
                      static_cast<int>(seconds * 10.0) % 10);
        return t;
    }

    void draw(gramsci::Graphics& g) {
        const gramsci::transport::Look k = look();
        const gramsci::Color well = themed_ ? themed_->well : gramsci::Color(20, 23, 30, 255);
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        gramsci::transport::drawBar(g, 0, 0, W, H, k);
        const float nameW = drawObjectName(g, kObj, 6.0f, kHeaderH * 0.5f + 1.0f, 8.5f, k.icon, k.bar);

        int n[kSources];
        sourceCounts(n);
        int total = n[0] + n[1] + n[2];
        char info[96];
        std::snprintf(info, sizeof info, "%d ch%s", total, split_ ? "  split" : "");
        g.setColor(k.icon.withAlpha(0.6f));
        drawTextCY(g, info, 6.0f + nameW + 8.0f, kHeaderH * 0.5f + 1.0f, std::max(0.0f, W - nameW - 20.0f), 8.0f);

        const gramsci::transport::State st{recording_, false, false, false};
        gramsci::transport::drawButton(g, {gramsci::transport::Button::Record, 8.0f, 22.0f, 16.0f, true}, st, k);
        gramsci::transport::drawButton(g, {gramsci::transport::Button::Stop, 32.0f, 22.0f, 16.0f, true}, st, k);
        g.setColor(recording_ ? k.rec : k.icon.withAlpha(0.85f));
        drawTextCY(g, clockText(static_cast<double>(taken_) / take_sr_), 58.0f, 30.0f, 80.0f, 11.0f);

        const double bytes = static_cast<double>(taken_) * total * gramsci::wavwrite::formatBytes(fmt_);
        char size[96];
        if (open_ || taken_)
            std::snprintf(size, sizeof size, "%.1f MB   free %.0f GB", bytes / 1e6, std::max(0.0, free_gb_));
        else
            std::snprintf(size, sizeof size, "free %.0f GB", std::max(0.0, free_gb_));
        const float sw = std::min(textWidth(size, 8.0f) + 2.0f, std::max(0.0f, W - 146.0f));
        g.setColor(k.icon.withAlpha(0.6f));
        if (free_gb_ >= 0.0 && sw > 20.0f) drawTextCY(g, size, W - sw - 6.0f, 30.0f, sw, 8.0f);

        // one bar per channel, grouped by source
        const float top = 42.0f, bottom = H - 18.0f, h = std::max(4.0f, bottom - top);
        g.setColor(well);
        g.fillRoundedRect(6.0f, top - 2.0f, W - 12.0f, h + 4.0f, 2.0f);
        int groups = 0;
        for (int s = 0; s < kSources; ++s) groups += n[s] > 0;
        if (total > 0) {
            const float labelW = 22.0f;
            const float room = W - 18.0f - groups * labelW;
            const float step = std::clamp(room / total, 1.0f, 9.0f);
            float x = 9.0f;
            int c = 0;
            for (int s = 0; s < kSources; ++s) {
                if (!n[s]) continue;
                g.setColor(k.icon.withAlpha(0.5f));
                drawTextCY(g, kLabel[s], x, top + h * 0.5f, labelW, 8.0f);
                x += labelW;
                for (int i = 0; i < n[s] && c < kMaxTotal; ++i, ++c) {
                    const float v = shown_[static_cast<size_t>(c)];
                    const float db = v > 0.001f ? 20.0f * std::log10(v) : -60.0f;
                    const float level = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
                    g.setColor(v >= 1.0f ? k.rec : v > 0.5f ? gramsci::Color(225, 180, 60) : gramsci::Color(95, 190, 110));
                    if (level > 0.0f && x < W - 8.0f)
                        g.fillRect(x, top + h * (1.0f - level), std::max(1.0f, step - 1.0f), h * level);
                    x += step;
                }
            }
        }

        std::string file;
        if (problem_) file = "disk problem: see the Pure Data window";
        else if (!last_path_.empty()) file = std::filesystem::path(last_path_).filename().string();
        else file = filename_.empty() ? "file: date_time_patch" : "file: " + filename_;
        g.setColor(problem_ ? k.rec : k.icon.withAlpha(0.7f));
        drawTextCY(g, file, 8.0f, H - 8.0f, W - 16.0f, 8.0f);
    }

    void mousePressed(float x, float y, int, int) {
        if (y < 18.0f || y > 42.0f) return;
        if (x >= 4.0f && x < 28.0f) record(!recording_);
        else if (x >= 28.0f && x < 54.0f) record(false);
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { record(true); }
    void onFloat(int, float f) { record(f != 0.0f); }

    // returns false for an unknown selector
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        const float v = argc >= 1 && argv[0].a_type == A_FLOAT ? atom_getfloat(argv) : 0.0f;
        const std::string text = gramsci::atomsToText(argc, argv);
        const bool layout = sel == "adc" || sel == "dac" || sel == "split";
        if (layout && recording_) {
            pd_error(&hdr.pd, "%s: stop recording before changing '%s'", kObj, sel.c_str());
            return true;
        }
        if (sel == "adc" || sel == "dac") {
            Channels& c = sel == "adc" ? adc_ : dac_;
            const bool before = usesCard();
            c.parse(argc == 0 ? std::string("all") : text);
            shown_.fill(0.0f);
            if (before != usesCard()) canvas_update_dsp();      // the end-of-chain routine comes or goes
        }
        else if (sel == "split") split_ = argc == 0 || v != 0.0f;
        else if (sel == "overwrite") overwrite_ = argc == 0 || v != 0.0f;
        else if (sel == "folder") folder_ = text == "-" ? "" : text;
        else if (sel == "file" || sel == "filename") filename_ = (text == "-" || text == "none") ? "" : text;
        else if (sel == "bits") {
            fmt_ = gramsci::wavwrite::parseFormat(argc >= 1 && argv[0].a_type == A_FLOAT
                                                      ? std::to_string(static_cast<int>(v)) : text, fmt_);
        }
        else if (sel == "buffer") buffer_s_ = std::clamp(static_cast<double>(v), 0.1, 60.0);
        else if (sel == "mode") {
            if (recording_) {
                pd_error(&hdr.pd, "%s: stop recording before changing mode", kObj);
                return true;
            }
            mode_ = (text == "buffer" || text == "ram" || text == "memory" || v != 0.0f) ? Mode::Buffer : Mode::Stream;
        } else if (sel == "maxsec" || sel == "ramsec") {
            ram_s_ = std::clamp(static_cast<double>(v), 0.5, 600.0);
        } else if (sel == "array" || sel == "buf") {
            array_name_ = (text == "-" || text == "none") ? "" : text;
        }
        else if (sel == "fps" || sel == "guifps") setGuiFps(std::clamp(v, 1.0f, 60.0f));
        else return false;
        free_wait_ = 0;
        return true;
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "record" || sel == "rec") {
            record(argc == 0 || atom_getfloat(argv) != 0.0f);
        } else if (sel == "stop") {
            record(false);
        } else if (sel == "info") {
            int n[kSources];
            sourceCounts(n);
            t_atom a[4];
            SETFLOAT(&a[0], static_cast<t_float>(n[0] + n[1] + n[2]));
            for (int i = 0; i < kSources; ++i) SETFLOAT(&a[i + 1], static_cast<t_float>(n[i]));
            outletAnything(0, gensym("info"), 4, a);
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Recording Mode");
        b.addCombo("Mode", "mode", mode_ == Mode::Buffer ? 1 : 0, {"stream", "buffer"});
        b.addFloat("Pre-allocated buffer (s)", "maxsec", static_cast<float>(ram_s_), 0.5f, 600.0f);
        b.addText("Auxiliary Pure Data array (optional)", "array", array_name_.c_str());
        b.section("Sources");
        b.addText("Card inputs (all, none or numbers from 1)", "adc", adc_.text().c_str());
        b.addText("Card outputs (all, none or numbers from 1)", "dac", dac_.text().c_str());
        b.addBool("One file for each source (-in, -adc, -dac)", "split", split_);
        b.section("File");
        b.addText("Folder (empty = patch folder)", "folder", folder_.c_str());
        b.addText("File name (empty = YYYYMMDD_hhmmss_patchname)", "filename", filename_.c_str());
        b.addCombo("Bits", "bits", fmt_ == gramsci::wavwrite::Format::Pcm16 ? 0 : fmt_ == gramsci::wavwrite::Format::Pcm24 ? 1 : 2,
                   {"16", "24", "32f"});
        b.addBool("Overwrite (otherwise -1, -2...)", "overwrite", overwrite_);
        b.addFloat("Memory buffer (s)", "buffer", static_cast<float>(buffer_s_), 0.1f, 60.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        if (m == "bits") {                       // combo index
            const int i = argc >= 1 ? static_cast<int>(atom_getfloat(&argv[0])) : 2;
            fmt_ = i <= 0 ? gramsci::wavwrite::Format::Pcm16 : i == 1 ? gramsci::wavwrite::Format::Pcm24
                                                                      : gramsci::wavwrite::Format::Float32;
        } else if (!setParam(m, argc, argv)) {
            return;
        }
        repaint(gramsci::LAYER_ALL);
    }

    bool savesProperty(const std::string&) const { return true; }
};

extern "C" void setup_gr0x2ediskrec_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrDiskRec::registerClass("gr.diskrec~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ediskrec0x7e(void) { setup_gr0x2ediskrec_tilde(); }
