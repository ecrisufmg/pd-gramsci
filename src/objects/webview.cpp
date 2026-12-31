/**
 * @file webview.cpp
 * @brief [gr.webview] - Interactive WebView (WKWebView, WebView2 or WebKitGTK) inside Pure Data patches
 *
 * Features:
 *  - Renders full WebKit HTML5 / CSS3 / Canvas2D / WebGL / p5.js pages directly
 *    inside the Pure Data patch canvas.
 *  - Drag the right edge, the bottom edge or the bottom-right corner to resize.
 *  - Runs WebKit in a dedicated helper process (webview_host) so heavy web pages
 *    and JavaScript animations NEVER block the Pure Data audio thread.
 *  - Creation: [gr.webview <file or URL>] and the attributes @file/@readfile, @url,
 *    @width/@w, @height/@h, @guifps/@fps, @pic (PlugData).
 *  - Messages:
 *      * url <address or file>, readfile <file> (searched in the patch folder, the folders of
 *        the parent patches, Pd's search path and the folder of the external)
 *      * html <inline_html_string>, js <javascript_code> (also evaljs, eval)
 *      * back, forward, reload
 *      * size <w> <h>, width <w>, height <h>, guifps <fps>, pic <name>, properties
 *      * bang, float, symbol, list and any other message are dispatched to JavaScript:
 *        window.pd.onMessage((sel, ...args) => ...)
 *  - Outlet:
 *      * url <current_url>, title <page_title>
 *      * size <width> <height> (when resized)
 *      * any message sent from JavaScript with window.pd.send(...) or window.max.outlet(...)
 *  - @in N and @out N (creation only; macOS and Windows): N signal channels on the left inlet go to the page, and the
 *    audio of the page (WebAudio and the media it may read) comes out of a multichannel signal outlet on the
 *    left instead of the speakers. The page uses pd.audio.input(context) for the incoming signal.
 */

#include "gramsci.hpp"
#include "../webview/webview_shm.h"
#include <cmath>
#include <fstream>

#if __has_include("plugdata_gpu.hpp")
#include "plugdata_gpu.hpp"
#else
namespace gramsci {
inline bool plugdataUploadBGRA(void*, const uint8_t*, int, int) { return false; }
inline bool plugdataTextureSize(void*, int*, int*) { return false; }
inline bool plugdataGpuEnabled() { return false; }
inline void plugdataRelease(void*) {}
}
#endif

#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#ifdef __linux__
#include <sched.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#endif
#else
#include <sys/stat.h>
#include <io.h>
#endif

class PxWebView : public gramsci::Object<PxWebView> {
public:
    struct QueuedOutletMsg {
        std::string selector;
        std::vector<gramsci::AtomValue> args;
    };

#ifndef _WIN32
    pid_t child_pid = -1;
    int to_child_fd = -1;
    int from_child_fd = -1;
#else
    HANDLE child_proc_ = nullptr;      // webview_host.exe
    HANDLE job_ = nullptr;             // the helper dies with Pd (kill-on-close job)
    HANDLE to_child_h_ = nullptr;      // its stdin
    HANDLE from_child_h_ = nullptr;    // its stdout
    HANDLE shm_map_ = nullptr;         // named file mapping shared with the helper
#endif
    std::thread stdout_reader_thread;
    // shared with the reader thread so it never touches a destroyed object if it has to be detached
    std::shared_ptr<std::atomic<bool>> reader_run_ = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> reader_done_ = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> host_running{false};
    // set by the reader thread when the helper closes its end of the pipe on its own
    std::shared_ptr<std::atomic<bool>> host_exited_ = std::make_shared<std::atomic<bool>>(false);
    bool exitReported_ = false;

    std::mutex outlet_queue_mutex;
    std::vector<QueuedOutletMsg> outlet_queue;
    t_clock* outlet_clock = nullptr;

    int audioIn_ = 0, audioOut_ = 0;   // @in, @out: signal channels to and from the page
    t_sample* inVec_ = nullptr;
    int inChans_ = 1;
    int msgOut_ = 0;                   // index of the message outlet
    t_sample* outVec_ = nullptr;
    double sr_ = 48000.0, readPos_ = 0.0;
    bool synced_ = false, playing_ = false;

    std::string pic_name_;            // PlugData: name of a [pic -receive <name>] that displays the frames
    std::atomic<bool> has_live_frame{false};

    // Shared memory with webview_host
    WebViewShmHeader* shm_ = nullptr;
    std::string shmPath_;
    uint32_t lastSeenSeq_ = 0;
    int outW_ = 0, outH_ = 0;
    bool guiPending_ = false;          // Vanilla: a PPM flush is queued and not yet processed
    int ppmSlot_ = 0;                  // alternates between the two PPM files
    std::string picFile_[2];
    int picSlot_ = 0;

    std::string page_;                 // file or URL last requested (shown in the properties panel)
    std::string pic_attr_;             // value of @pic, kept even when not running in PlugData
    bool show_popout_btn_ = true;
    bool sync_popout_ = false;
    int resend_ = 0;                   // polls in which the current frame must be shown again

    static constexpr float kDefaultFps = 24.0f;
    static constexpr int kMinW = 220, kMinH = 140;

    ~PxWebView() {
        gramsci::plugdataRelease(&hdr.pd.te_g);
        stopHostProcess();
        if (outlet_clock) clock_free(outlet_clock);
        for (int i = 0; i < 2; ++i) {
            if (!picFile_[i].empty()) std::remove(picFile_[i].c_str());
        }
    }

    void setup(const gramsci::ArgParser& parser) {
        float w = parser.getFloat("width w", 480.0f);
        float h = parser.getFloat("height h", 300.0f);
        setResizable(true, kMinW, kMinH);
        setSize(std::min(w, static_cast<float>(GRAMSCI_WEBVIEW_MAX_W)),
                std::min(h, static_cast<float>(GRAMSCI_WEBVIEW_MAX_H)));
        setGuiFps(std::clamp(parser.getFloat("guifps fps", kDefaultFps), 2.0f, 120.0f));
        show_popout_btn_ = parser.getFloat("popout_btn extbutton", 1.0f) >= 0.5f;
        sync_popout_ = parser.getFloat("sync_popout", 0.0f) >= 0.5f;
        pic_attr_ = parser.getText("pic", "");
        pic_name_ = gramsci::isRunningInPlugData() ? pic_attr_ : "";
        // Stop the default software raster worker since webview_host renders the frames
        stopRenderWorker();

        outlet_clock = clock_new(this, reinterpret_cast<t_method>(&PxWebView::onOutletFlushTick));
        createInlets(1);
        const int maxCh = static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS);
        audioIn_ = std::clamp(static_cast<int>(parser.getFloat("in", 0.0f)), 0, maxCh);
        audioOut_ = std::clamp(static_cast<int>(parser.getFloat("out", 0.0f)), 0, maxCh);
        if (audioIn_ || audioOut_) createDspOutlets(audioOut_ ? 1 : 0, 1);
        else createOutlets(1);
        msgOut_ = audioOut_ ? 1 : 0;

        startHostProcess();
        if (sync_popout_) sendHostCommand("SYNC_POPOUT 1");

        const std::string url = parser.getText("url", "");
        std::string file = parser.getText("file readfile", "");
        // positional words are the page (a number, e.g. an unset $1 in an abstraction, is ignored)
        if (url.empty() && file.empty() && parser.positionalCount() > 0 && parser.positional()[0].is_symbol) {
            std::vector<std::string> words;
            for (const auto& v : parser.positional()) words.push_back(v.raw);
            const std::string joined = gramsci::joinWords(words);
            // [gr.webview page.html anything] keeps working: fall back to the first word
            loadPage(hasScheme(joined) || !resolveFile(joined).empty() ? joined : words[0]);
        } else if (!file.empty()) {
            loadLocalFile(file);
        } else if (!url.empty()) {
            loadPage(url);
        } else {
            loadLocalFile("webview_demos.html");
        }

        // Start main-thread poll clock for live frames & outlet messages
        clock_delay(outlet_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    void dspSetup(t_signal** sp) {
        if (!audioIn_ && !audioOut_) return;
        inVec_ = sp[0]->s_vec;
        inChans_ = std::max(1, static_cast<int>(sp[0]->s_nchans));
        if (audioOut_) {
            signal_setmultiout(&sp[1], audioOut_);
            outVec_ = sp[1]->s_vec;
        }
        sr_ = sys_getsr() > 0.0f ? sys_getsr() : 48000.0;
        synced_ = false;
        dsp_add(&PxWebView::audioPerform, 2, this, static_cast<t_int>(sp[0]->s_n));
    }

    static t_int* audioPerform(t_int* w) {
        PxWebView* self = reinterpret_cast<PxWebView*>(w[1]);
        const int n = static_cast<int>(w[2]);
        if (self->audioIn_) self->writeAudio(n);   // first: Pd may reuse the input vector for the output
        if (self->audioOut_) self->readAudio(n);
        return w + 3;
    }

    void writeAudio(int n) {
        if (!shm_) return;
        WebViewAudioRing* ring = webviewShmAudio(shm_, 1);
        const uint64_t w = ring->written.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i) {
            const size_t at = ((w + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * audioIn_;
            for (int c = 0; c < audioIn_; ++c)
                ring->data[at + c] = c < inChans_ ? static_cast<float>(inVec_[c * n + i]) : 0.0f;
        }
        ring->channels.store(static_cast<uint32_t>(audioIn_), std::memory_order_relaxed);
        ring->rate.store(static_cast<uint32_t>(sr_), std::memory_order_relaxed);
        ring->written.store(w + n, std::memory_order_release);
    }

    // Reads the ring at the page's rate, a little faster or slower to stay at the target fill (the page and
    // the sound card have different clocks). Blocks arrive every 2048 frames, so the target is three blocks.
    void readAudio(int n) {
        std::fill(outVec_, outVec_ + audioOut_ * n, 0.0f);
        if (!shm_) return;
        WebViewAudioRing* ring = webviewShmAudio(shm_, 0);
        const uint64_t written = ring->written.load(std::memory_order_acquire);
        const uint32_t rate = ring->rate.load(std::memory_order_relaxed);
        if (!rate || ring->channels.load(std::memory_order_relaxed) != static_cast<uint32_t>(audioOut_)) return;
        constexpr double kTarget = 3 * 2048;
        double fill = static_cast<double>(written) - readPos_;
        if (!synced_ || fill < 0.0 || fill > GRAMSCI_WEBVIEW_AUDIO_FRAMES / 2) {
            readPos_ = static_cast<double>(written);   // start over from what is being written now
            synced_ = true;
            playing_ = false;
            return;
        }
        if (!playing_) {
            if (fill < kTarget) return;
            playing_ = true;
        }
        const double drift = std::clamp((fill - kTarget) / kTarget, -1.0, 1.0) * 0.004;
        const double step = static_cast<double>(rate) / sr_ * (1.0 + drift);
        for (int i = 0; i < n; ++i) {
            const uint64_t at = static_cast<uint64_t>(readPos_);
            if (at + 1 >= written) { playing_ = false; return; }   // ran out: buffer again
            const float frac = static_cast<float>(readPos_ - static_cast<double>(at));
            const size_t a = (at & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * audioOut_;
            const size_t b = ((at + 1) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * audioOut_;
            for (int c = 0; c < audioOut_; ++c)
                outVec_[c * n + i] = ring->data[a + c] + frac * (ring->data[b + c] - ring->data[a + c]);
            readPos_ += step;
        }
    }

    void drawBackground(gramsci::Graphics& g) {
        // The core is repainting the object (patch window opened again, zoom changed...): the picture
        // is about to be covered, and a static page publishes no new frame, so show the last one again.
        // A flush queued before the window was closed was dropped, so it is no longer pending.
        guiPending_ = false;
        resend_ = gramsci::isRunningInPlugData() ? static_cast<int>(guiFps()) : 1;
        if (!pic_name_.empty()) return;  // the [pic] underneath shows the page
        if (!has_live_frame.load(std::memory_order_acquire)) {
            g.setColor(13, 16, 23);
            g.fillRect(0, 0, static_cast<float>(width()), static_cast<float>(height()));
        }
    }

    void draw(gramsci::Graphics& g) {
        if (!pic_name_.empty()) return;
        if (gramsci::isPlugDataLuaHost() && !gramsci::plugdataGpuEnabled()) {   // details: /tmp/gramsci_image.log
            g.setColor(130, 170, 245);
            g.drawText("webview: no direct image here, use @pic <name> with a [pic]", 8.0f,
                       static_cast<float>(height()) * 0.5f - 4.0f, static_cast<float>(width()) - 12.0f, 8.0f);
            return;
        }
        if (!has_live_frame.load(std::memory_order_acquire)) {
            g.setColor(130, 170, 245);
            g.drawText(host_running.load() ? "webview starting WebKit..." : "webview_host is not running",
                       14.0f, static_cast<float>(height()) * 0.5f - 4.0f,
                       static_cast<float>(width()) - 20.0f, 8.0f);
        }
        if (show_popout_btn_) {
            const float bw = popoutBtnSizePts();
            const float bx = 6.0f;
            const float by = static_cast<float>(height()) - 6.0f - bw;
            const float lw = std::max(1.8f, bw * 0.11f);
            const float x0 = bx + bw * 0.20f, x1 = bx + bw * 0.70f;
            const float y0 = by + bw * 0.30f, y1 = by + bw * 0.80f;
            const float xm = bx + bw * 0.44f, ym = by + bw * 0.56f;
            const float ax1 = bx + bw * 0.80f, ay0 = by + bw * 0.20f;
            const float ahl = bw * 0.24f;
            auto drawIcon = [&](float ox, float oy, float w) {
                g.drawLine(x0 + ox, y0 + oy, x0 + ox, y1 + oy, w);
                g.drawLine(x0 + ox, y1 + oy, x1 + ox, y1 + oy, w);
                g.drawLine(x0 + ox, y0 + oy, xm + ox, y0 + oy, w);
                g.drawLine(x1 + ox, ym + oy, x1 + ox, y1 + oy, w);
                g.drawLine(xm + ox, ym + oy, ax1 + ox, ay0 + oy, w);
                g.drawLine(ax1 - ahl + ox, ay0 + oy, ax1 + ox, ay0 + oy, w);
                g.drawLine(ax1 + ox, ay0 + oy, ax1 + ox, ay0 + ahl + oy, w);
            };
            g.setColor(255, 255, 255, 180);
            drawIcon(-0.8f, -0.8f, lw * 0.9f);
            g.setColor(0, 0, 0, 180);
            drawIcon(0.8f, 0.8f, lw * 0.9f);
            g.setColor(0, 0, 0, 115);
            drawIcon(0.0f, 0.0f, lw * 0.85f);
        }
    }

    // Called from gramsci::Object after the Tk image has been updated
    void onGuiFlushed() { guiPending_ = false; }

    // Called by gramsci::Object when user drags the right border, bottom border, or corner handle!
    void onResized(int newW, int newH) {
        outW_ = outH_ = 0;   // SIZE resets the output size of the helper: send it again
        char cmd[64];
        std::snprintf(cmd, sizeof(cmd), "SIZE %d %d", newW, newH);
        sendHostCommand(cmd);

        t_atom args[2];
        SETFLOAT(&args[0], static_cast<t_float>(newW));
        SETFLOAT(&args[1], static_cast<t_float>(newH));
        outletAnything(msgOut_, gensym("size"), 2, args);
    }

    float popoutBtnSizePts() const {
        return std::clamp(std::min(static_cast<float>(width()), static_cast<float>(height())) * 0.11f, 20.0f, 30.0f);
    }

    bool hitPopoutBtn(float x, float y) const {
        if (!show_popout_btn_) return false;
        const float s = popoutBtnSizePts();
        const float m = 6.0f;
        const float h = static_cast<float>(height());
        return x >= m - 2.0f && x <= m + s + 2.0f && y >= h - m - s - 2.0f && y <= h - m + 2.0f;
    }

    // Forward Mouse Events from Pd Patch Canvas into the WebView DOM!
    void mousePressed(float x, float y, int, int mods) {
        if (hitPopoutBtn(x, y)) {
            sendHostCommand("POPOUT 1");
            return;
        }
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd), "MOUSE mousedown %.1f %.1f 1 %d", x, y, mods);
        sendHostCommand(cmd);
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd), "MOUSE mousemove %.1f %.1f 1 %d", x, y, mods);
        sendHostCommand(cmd);
    }

    void mouseReleased(float x, float y, int mods) {
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd), "MOUSE mouseup %.1f %.1f 0 %d", x, y, mods);
        sendHostCommand(cmd);
    }

    void mouseMoved(float x, float y, int mods) {
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd), "MOUSE mousemove %.1f %.1f 0 %d", x, y, mods);
        sendHostCommand(cmd);
    }

    // Pd Messages
    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;
        if (setParam(sel, argc, argv)) return;
        if (sel == "html") {
            if (argc >= 1) sendHostCommand("HTML " + rawText(argc, argv));
        } else if (sel == "back") {
            sendHostCommand("BACK");
        } else if (sel == "forward") {
            sendHostCommand("FORWARD");
        } else if (sel == "reload") {
            sendHostCommand("RELOAD");
        } else if (sel == "js" || sel == "evaljs" || sel == "eval") {
            if (argc >= 1) sendHostCommand("JS " + rawText(argc, argv));
        } else {
            dispatchToPage(sel, argc, argv);
        }
    }

    void onBang(int) { dispatchToPage("bang", 0, nullptr); }

    void onFloat(int, float f) {
        t_atom a;
        SETFLOAT(&a, f);
        dispatchToPage("float", 1, &a);
    }

    void onSymbol(int, t_symbol* sym) {
        t_atom a;
        SETSYMBOL(&a, sym);
        dispatchToPage("symbol", 1, &a);
    }

    void onList(int, int argc, t_atom* argv) {
        dispatchToPage("list", argc, argv);
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "url") {
            if (argc >= 1) loadPage(gramsci::atomsToText(argc, argv));
        } else if (sel == "readfile" || sel == "file") {
            if (argc >= 1) loadLocalFile(gramsci::atomsToText(argc, argv));
        } else if (sel == "size") {
            if (argc >= 2) applySize(atom_getfloat(&argv[0]), atom_getfloat(&argv[1]));
        } else if (sel == "width") {
            if (argc >= 1) applySize(atom_getfloat(&argv[0]), static_cast<float>(height()));
        } else if (sel == "height") {
            if (argc >= 1) applySize(static_cast<float>(width()), atom_getfloat(&argv[0]));
        } else if (sel == "guifps") {
            if (argc >= 1) {
                setGuiFps(std::clamp(atom_getfloat(&argv[0]), 2.0f, 120.0f));
                sendHostCommand("FPS " + std::to_string(static_cast<int>(guiFps())));
            }
        } else if (sel == "popout") {
            const int open = (argc >= 1) ? (atom_getfloat(&argv[0]) >= 0.5f ? 1 : 0) : 1;
            sendHostCommand(open ? "POPOUT 1" : "POPOUT 0");
        } else if (sel == "fullscreen") {
            const int fs = (argc >= 1) ? (atom_getfloat(&argv[0]) >= 0.5f ? 1 : 0) : 1;
            sendHostCommand(fs ? "FULLSCREEN 1" : "FULLSCREEN 0");
        } else if (sel == "popout_btn") {
            if (argc >= 1) {
                show_popout_btn_ = atom_getfloat(&argv[0]) >= 0.5f;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel == "sync_popout") {
            if (argc >= 1) {
                sync_popout_ = atom_getfloat(&argv[0]) >= 0.5f;
                sendHostCommand(sync_popout_ ? "SYNC_POPOUT 1" : "SYNC_POPOUT 0");
            }
        } else if (sel == "pic") {
            pic_attr_ = gramsci::atomsToText(argc, argv);
            pic_name_ = gramsci::isRunningInPlugData() ? pic_attr_ : "";
            resend_ = 1;
        } else {
            return false;
        }
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Page");
        b.addText("File or URL", "url", page_.c_str());

        b.section("Size");
        b.addInt("Width", "width", width(), kMinW, static_cast<int>(GRAMSCI_WEBVIEW_MAX_W));
        b.addInt("Height", "height", height(), kMinH, static_cast<int>(GRAMSCI_WEBVIEW_MAX_H));
        b.addInt("Frames per second", "guifps", static_cast<int>(guiFps()), 2, 120);

        b.section("plugdata");
        b.addText("pic receive name", "pic", pic_attr_.c_str());
        b.addBool("External window button", "popout_btn", show_popout_btn_);
        b.addBool("Sync patch & external window", "sync_popout", sync_popout_);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        // The dialog sends text fields again when they lose focus: an unchanged page is not reloaded.
        // (The dialog shows some characters, such as ~ and commas, as spaces.)
        if (m == "url" && words(gramsci::atomsToText(argc, argv)) == words(PropertyBuilder::tclq(page_))) return;
        if (m == "pic" && words(gramsci::atomsToText(argc, argv)) == words(PropertyBuilder::tclq(pic_attr_))) return;
        if (m == "width" && argc >= 1 && static_cast<int>(atom_getfloat(&argv[0])) == width()) return;
        if (m == "height" && argc >= 1 && static_cast<int>(atom_getfloat(&argv[0])) == height()) return;
        if (setParam(m, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

private:
#if defined(__linux__) && defined(__x86_64__)
    static constexpr const char* kHostName = "webview_host.l_amd64";
#elif defined(__linux__) && defined(__aarch64__)
    static constexpr const char* kHostName = "webview_host.l_arm64";
#else
    static constexpr const char* kHostName = "webview_host";
#endif

    // Folder of this external (where webview_host sits)
    static std::string moduleDir() {
#ifdef _WIN32
        HMODULE self = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&PxWebView::onOutletFlushTick), &self)) {
            wchar_t w[MAX_PATH];
            const DWORD n = GetModuleFileNameW(self, w, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                char u[MAX_PATH * 3];
                const int k = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), u, sizeof u, nullptr, nullptr);
                std::string path(u, static_cast<size_t>(std::max(k, 0)));
                for (char& c : path) if (c == '\\') c = '/';
                const size_t slash = path.find_last_of('/');
                if (slash != std::string::npos) return path.substr(0, slash);
            }
        }
#endif
        return "";
    }

    std::string findHostBinaryPath() const {
#ifdef _WIN32
        const std::string dir = moduleDir();
        if (!dir.empty() && readableFile(dir + "/webview_host.exe")) return dir + "/webview_host.exe";
        if (canvas()) {
            const std::string candidate = std::string(canvas_getdir(canvas())->s_name) + "/webview_host.exe";
            if (readableFile(candidate)) return candidate;
        }
        return "";
#endif
#ifndef _WIN32
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(&PxWebView::onOutletFlushTick), &info) && info.dli_fname) {
            std::string soPath = info.dli_fname;
            size_t slash = soPath.find_last_of('/');
            if (slash != std::string::npos) {
                std::string candidate = soPath.substr(0, slash + 1) + kHostName;
                if (access(candidate.c_str(), X_OK) == 0) return candidate;
            }
        }
#endif
        if (canvas()) {
            std::string cdir = canvas_getdir(canvas())->s_name;
            std::string candidate = cdir + "/" + kHostName;
            if (access(candidate.c_str(), X_OK) == 0) return candidate;
        }
        return "";
    }

    static std::string words(const std::string& in) {
        std::istringstream iss(in);
        std::string w, out;
        while (iss >> w) out += w + ' ';
        return out;
    }

    // Exact text of the atoms joined by spaces (no escaping, quotes kept): for HTML and JavaScript
    static std::string rawText(int argc, const t_atom* argv) {
        std::string out;
        for (int i = 0; i < argc; ++i) {
            if (i) out += ' ';
            out += gramsci::AtomValue::fromAtom(argv[i]).raw;
        }
        return out;
    }

    static std::string jsString(const std::string& in) {
        std::string o = "'";
        for (char c : in) {
            if (c == '\\' || c == '\'') { o += '\\'; o += c; }
            else if (c == '\n' || c == '\r') o += ' ';
            else o += c;
        }
        return o + "'";
    }

    static std::string jsNumber(float f) {
        if (std::isnan(f)) return "NaN";
        if (std::isinf(f)) return f > 0 ? "Infinity" : "-Infinity";
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(f));
        return buf;
    }

    // window.pd._dispatch(sel, [args...])
    void dispatchToPage(const std::string& sel, int argc, const t_atom* argv) {
        std::string js = "if(window.pd && window.pd._dispatch) window.pd._dispatch(" + jsString(sel) + ", [";
        for (int i = 0; i < argc; ++i) {
            if (i > 0) js += ",";
            if (argv[i].a_type == A_FLOAT) js += jsNumber(atom_getfloat(const_cast<t_atom*>(&argv[i])));
            else js += jsString(gramsci::AtomValue::fromAtom(argv[i]).raw);
        }
        js += "]);";
        sendHostCommand("JS " + js);
    }

    void applySize(float w, float h) {
        setSize(std::min(w, static_cast<float>(GRAMSCI_WEBVIEW_MAX_W)),
                std::min(h, static_cast<float>(GRAMSCI_WEBVIEW_MAX_H)));
        onResized(width(), height());
    }

    static bool hasScheme(const std::string& s) {
        for (const char* p : {"http://", "https://", "file://", "about:", "data:"})
            if (s.rfind(p, 0) == 0) return true;
        return false;
    }

    static bool isAbsolute(const std::string& f) {
        if (f.empty()) return false;
        if (f[0] == '/') return true;
#ifdef _WIN32
        if (f[0] == '\\') return true;
        if (f.size() > 2 && std::isalpha(static_cast<unsigned char>(f[0])) && f[1] == ':' && (f[2] == '/' || f[2] == '\\')) return true;
#endif
        return false;
    }

    static bool readableFile(const std::string& path) {
        struct stat st{};
        return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(path.c_str(), R_OK) == 0;
    }

    std::string externalDir() const {
#ifdef _WIN32
        return moduleDir();
#endif
#ifndef _WIN32
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(&PxWebView::onOutletFlushTick), &info) && info.dli_fname) {
            std::string soPath = info.dli_fname;
            size_t slash = soPath.find_last_of('/');
            if (slash != std::string::npos) return soPath.substr(0, slash);
        }
#endif
        return "";
    }

    // Absolute path of a local page, or "" if there is no such file
    std::string resolveFile(const std::string& name) {
        if (name.empty()) return "";
        std::string f = name;
        if (f.rfind("~/", 0) == 0) {
#ifdef _WIN32
            if (const char* home = std::getenv("USERPROFILE")) f = std::string(home) + f.substr(1);
#else
            if (const char* home = std::getenv("HOME")) f = std::string(home) + f.substr(1);
#endif
        }
        if (isAbsolute(f)) return readableFile(f) ? f : "";
        // the patch folder, then the folders of the parent patches (for abstractions)
        for (t_canvas* c = canvas(); c; c = c->gl_owner) {
            const std::string candidate = std::string(canvas_getdir(c)->s_name) + "/" + f;
            if (readableFile(candidate)) return candidate;
        }
        // [declare] and Pd's search path
        if (canvas()) {
            char dir[MAXPDSTRING];
            char* base = nullptr;
            const int fd = canvas_open(canvas(), f.c_str(), "", dir, &base, MAXPDSTRING, 1);
            if (fd >= 0) {
                sys_close(fd);
                const std::string candidate = std::string(dir) + "/" + base;
                if (readableFile(candidate)) return candidate;
            }
        }
        // pages shipped next to the external (webview_demos.html, examples/...)
        const std::string candidate = externalDir() + "/" + f;
        return readableFile(candidate) ? candidate : "";
    }

    // A URL, a local file or a web address without "https://"
    void loadPage(const std::string& page) {
        if (page.empty()) return;
        std::string target = page;
        if (target.rfind("file://", 0) == 0) {
            std::string path = target.substr(7);
            std::string decoded;
            decoded.reserve(path.size());
            for (size_t i = 0; i < path.size(); ++i) {
                if (path[i] == '%' && i + 2 < path.size() &&
                    std::isxdigit(static_cast<unsigned char>(path[i + 1])) &&
                    std::isxdigit(static_cast<unsigned char>(path[i + 2]))) {
                    char h[3] = {path[i + 1], path[i + 2], '\0'};
                    decoded += static_cast<char>(std::strtol(h, nullptr, 16));
                    i += 2;
                } else {
                    decoded += path[i];
                }
            }
#ifdef _WIN32
            if (decoded.size() > 2 && decoded[0] == '/' && std::isalpha(static_cast<unsigned char>(decoded[1])) && decoded[2] == ':')
                decoded.erase(0, 1);
#endif
            loadLocalFile(decoded);
            return;
        }
        if (!hasScheme(target)) {
            if (!resolveFile(target).empty()) { loadLocalFile(target); return; }
            std::string lower = target;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto ends = [&lower](const std::string& e) {
                return lower.size() >= e.size() && lower.compare(lower.size() - e.size(), e.size(), e) == 0;
            };
            if (isAbsolute(target) || target[0] == '.' || target[0] == '~' || ends(".html") || ends(".htm") || ends(".svg")) {
                pd_error(&hdr.pd, "[gr.webview] file not found: %s", page.c_str());
                return;
            }
            target = "https://" + target;
        }
        page_ = page;
        std::string encoded;
        for (char c : target) {
            if (c == ' ') encoded += "%20";
            else encoded += c;
        }
        sendHostCommand("URL " + encoded);
    }

    void loadLocalFile(const std::string& filename) {
        const std::string resolved = resolveFile(filename);
        if (resolved.empty()) {
            pd_error(&hdr.pd, "[gr.webview] file not found: %s", filename.c_str());
            return;
        }
        page_ = filename;
        sendHostCommand("FILE " + resolved);
    }

    void startHostProcess() {
#ifndef _WIN32
        std::string hostBin = findHostBinaryPath();
        if (access(hostBin.c_str(), X_OK) != 0) {
            pd_error(&hdr.pd, "[gr.webview] helper binary not found at %s", hostBin.c_str());
            return;
        }

        static std::atomic<int> idCounter{0};
        std::string shmDir = "/tmp";
#ifdef __linux__
        if (access("/dev/shm", W_OK) == 0) shmDir = "/dev/shm";   // in memory: frames never reach a disk
#endif
        shmPath_ = shmDir + "/gramsci_wv_" + std::to_string(getpid()) + "_" + std::to_string(idCounter++) + ".shm";
        int sfd = open(shmPath_.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (sfd < 0 || ftruncate(sfd, static_cast<off_t>(GRAMSCI_WEBVIEW_SHM_BYTES)) != 0) {
            pd_error(&hdr.pd, "[gr.webview] cannot create shared memory %s", shmPath_.c_str());
            if (sfd >= 0) close(sfd);
            return;
        }
        void* mem = mmap(nullptr, GRAMSCI_WEBVIEW_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
        close(sfd);
        if (mem == MAP_FAILED) {
            pd_error(&hdr.pd, "[gr.webview] mmap failed");
            unlink(shmPath_.c_str());
            return;
        }
        std::memset(mem, 0, sizeof(WebViewShmHeader));
        shm_ = static_cast<WebViewShmHeader*>(mem);
        shm_->magic = GRAMSCI_WEBVIEW_SHM_MAGIC;
        lastSeenSeq_ = 0;

        int pipeIn[2];
        int pipeOut[2];
#ifdef __linux__
        // a socket instead of a pipe: send() with MSG_NOSIGNAL never signals Pd if the helper is gone
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pipeIn) != 0) { stopHostProcess(); return; }
#else
        if (pipe(pipeIn) != 0) { stopHostProcess(); return; }
#endif
        if (pipe(pipeOut) != 0) { close(pipeIn[0]); close(pipeIn[1]); stopHostProcess(); return; }
        // Other webview hosts forked later must not inherit these ends (they would keep the pipes open)
        for (int fd : {pipeIn[0], pipeIn[1], pipeOut[0], pipeOut[1]}) fcntl(fd, F_SETFD, FD_CLOEXEC);

        // Everything the child needs is prepared BEFORE fork(): allocating between fork and exec
        // in a multithreaded process can deadlock on the malloc lock.
        const std::string wStr = std::to_string(width());
        const std::string hStr = std::to_string(height());
        const std::string fpsStr = std::to_string(static_cast<int>(guiFps()));

        const std::string inStr = std::to_string(audioIn_), outStr = std::to_string(audioOut_);
        pid_t pid = fork();
        if (pid == 0) {
            dup2(pipeIn[0], STDIN_FILENO);
            dup2(pipeOut[1], STDOUT_FILENO);
#ifdef __linux__
            cleanHostChild();
#endif
            execl(hostBin.c_str(), "webview_host",
                  wStr.c_str(), hStr.c_str(), shmPath_.c_str(), fpsStr.c_str(), inStr.c_str(), outStr.c_str(), nullptr);
            _exit(1);
        } else if (pid < 0) {
            pd_error(&hdr.pd, "[gr.webview] cannot start webview_host");
            for (int fd : {pipeIn[0], pipeIn[1], pipeOut[0], pipeOut[1]}) close(fd);
            stopHostProcess();
        } else {
            child_pid = pid;
            close(pipeIn[0]);
            close(pipeOut[1]);
            to_child_fd = pipeIn[1];
            from_child_fd = pipeOut[0];
#ifdef F_SETNOSIGPIPE
            fcntl(to_child_fd, F_SETNOSIGPIPE, 1);   // a dead helper must not signal Pd
#endif
            host_running.store(true, std::memory_order_release);

            auto run = reader_run_;
            auto done = reader_done_;
            auto exited = host_exited_;
            const int rfd = from_child_fd;
            stdout_reader_thread = std::thread([this, run, done, exited, rfd]() {
                // read(), not stdio: a thread blocked inside getline() holds the FILE lock, and exit()
                // (quitting Pd with the object open) waits for the locks of all streams
                std::string buf;                    // grows with the line (long lists, data URLs)
                char tmp[4096];
                while (run->load(std::memory_order_acquire)) {
                    const ssize_t got = read(rfd, tmp, sizeof tmp);
                    if (got < 0 && errno == EINTR) continue;
                    if (got <= 0) break;
                    readHostBytes(buf, tmp, static_cast<size_t>(got), *run);
                }
                close(rfd);
                if (run->load(std::memory_order_acquire)) exited->store(true, std::memory_order_release);
                done->store(true, std::memory_order_release);
            });
        }
#else
        const std::string hostBin = findHostBinaryPath();
        if (hostBin.empty()) {
            pd_error(&hdr.pd, "[gr.webview] webview_host.exe not found next to the external");
            return;
        }
        static std::atomic<int> idCounter{0};
        const std::string mapName = "Local\\gramsci_wv_" + std::to_string(_getpid()) + "_" + std::to_string(idCounter++);
        shm_map_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                      static_cast<DWORD>(static_cast<uint64_t>(GRAMSCI_WEBVIEW_SHM_BYTES) >> 32),
                                      static_cast<DWORD>(static_cast<uint64_t>(GRAMSCI_WEBVIEW_SHM_BYTES) & 0xFFFFFFFFu), mapName.c_str());
        void* mem = shm_map_ ? MapViewOfFile(shm_map_, FILE_MAP_ALL_ACCESS, 0, 0, GRAMSCI_WEBVIEW_SHM_BYTES) : nullptr;
        if (!mem) {
            pd_error(&hdr.pd, "[gr.webview] cannot create shared memory (error %lu)", GetLastError());
            if (shm_map_) { CloseHandle(shm_map_); shm_map_ = nullptr; }
            return;
        }
        std::memset(mem, 0, sizeof(WebViewShmHeader));
        shm_ = static_cast<WebViewShmHeader*>(mem);
        shm_->magic = GRAMSCI_WEBVIEW_SHM_MAGIC;
        lastSeenSeq_ = 0;

        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
        if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0)) {
            pd_error(&hdr.pd, "[gr.webview] cannot create pipes");
            for (HANDLE h : {inR, inW, outR, outW}) if (h) CloseHandle(h);
            stopHostProcess();
            return;
        }
        SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);       // only the helper's ends are inherited
        SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);

        auto wide = [](const std::string& u) {
            std::wstring w(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, nullptr, 0)), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, &w[0], static_cast<int>(w.size()));
            if (!w.empty()) w.pop_back();
            return w;
        };
        std::wstring host = wide(hostBin);
        for (wchar_t& c : host) if (c == L'/') c = L'\\';
        std::wstring cmd = L"\"" + host + L"\" " + std::to_wstring(width()) + L" " + std::to_wstring(height()) + L" \"" +
                           wide(mapName) + L"\" " + std::to_wstring(static_cast<int>(guiFps())) + L" " +
                           std::to_wstring(audioIn_) + L" " + std::to_wstring(audioOut_);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = inR;
        si.hStdOutput = outW;
        si.hStdError = outW;
        PROCESS_INFORMATION pi{};
        const BOOL created = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(inR);
        CloseHandle(outW);
        if (!created) {
            pd_error(&hdr.pd, "[gr.webview] cannot start webview_host.exe (error %lu)", GetLastError());
            CloseHandle(inW);
            CloseHandle(outR);
            stopHostProcess();
            return;
        }
        CloseHandle(pi.hThread);
        child_proc_ = pi.hProcess;
        to_child_h_ = inW;
        from_child_h_ = outR;
        job_ = CreateJobObjectW(nullptr, nullptr);              // the helper must not outlive Pd
        if (job_) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
            jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &jl, sizeof jl);
            AssignProcessToJobObject(job_, child_proc_);
        }
        host_running.store(true, std::memory_order_release);

        auto run = reader_run_;
        auto done = reader_done_;
        auto exited = host_exited_;
        const HANDLE rh = from_child_h_;
        stdout_reader_thread = std::thread([this, run, done, exited, rh]() {
            std::string buf;
            char tmp[4096];
            DWORD got = 0;
            while (run->load(std::memory_order_acquire) && ReadFile(rh, tmp, sizeof tmp, &got, nullptr) && got > 0) {
                readHostBytes(buf, tmp, got, *run);
            }
            if (run->load(std::memory_order_acquire)) exited->store(true, std::memory_order_release);
            done->store(true, std::memory_order_release);
        });
#endif
    }

#ifndef _WIN32
    void writeToHost(const char* data, size_t size) {
        while (size > 0) {
#ifdef __linux__
            const ssize_t n = send(to_child_fd, data, size, MSG_NOSIGNAL);
#else
            const ssize_t n = write(to_child_fd, data, size);
#endif
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;                 // the helper is gone (reported by the clock)
            data += n;
            size -= static_cast<size_t>(n);
        }
    }
#endif

#ifdef __linux__
    // Runs in the child between fork() and exec: only async-signal-safe calls. Pd may run with real-time
    // priority and keeps descriptors open (audio devices, sockets): the helper must inherit none of it.
    static void cleanHostChild() {
        struct sched_param sp{};
        sched_setscheduler(0, SCHED_OTHER, &sp);
        for (int sig : {SIGPIPE, SIGINT, SIGTERM, SIGCHLD}) signal(sig, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
#ifdef SYS_close_range
        if (syscall(SYS_close_range, 3u, ~0u, 0u) == 0) return;
#endif
        for (int fd = 3; fd < 4096; ++fd) close(fd);
    }
#endif

    void stopHostProcess() {
#ifndef _WIN32
        if (host_running.exchange(false, std::memory_order_acq_rel)) {
            reader_run_->store(false, std::memory_order_release);
            if (to_child_fd >= 0) {
                writeToHost("QUIT\n", 5);
                close(to_child_fd);
                to_child_fd = -1;
            }
            if (child_pid > 0) {
                // Never block Pd's main thread on the helper: SIGTERM, short wait, then SIGKILL.
                int status = 0;
                kill(child_pid, SIGTERM);
                bool gone = false;
                for (int i = 0; i < 40 && !gone; ++i) {           // up to ~200 ms
                    gone = waitpid(child_pid, &status, WNOHANG) != 0;
                    if (!gone) usleep(5000);
                }
                if (!gone) {
                    kill(child_pid, SIGKILL);
                    for (int i = 0; i < 100 && !gone; ++i) {      // up to ~500 ms
                        gone = waitpid(child_pid, &status, WNOHANG) != 0;
                        if (!gone) usleep(5000);
                    }
                }
                child_pid = -1;
            }
            // The reader ends when the pipe closes (the helper is gone). If something still keeps
            // it open, do not hang Pd: detach the thread instead of joining.
            for (int i = 0; i < 100 && !reader_done_->load(std::memory_order_acquire); ++i) usleep(5000);
            if (stdout_reader_thread.joinable()) {
                if (reader_done_->load(std::memory_order_acquire)) stdout_reader_thread.join();
                else stdout_reader_thread.detach();
            }
        }
        if (shm_) {
            munmap(shm_, GRAMSCI_WEBVIEW_SHM_BYTES);
            shm_ = nullptr;
        }
        if (!shmPath_.empty()) { unlink(shmPath_.c_str()); shmPath_.clear(); }
#else
        if (host_running.exchange(false, std::memory_order_acq_rel)) {
            reader_run_->store(false, std::memory_order_release);
            if (to_child_h_) {
                const char* q = "QUIT\n";
                DWORD w = 0;
                WriteFile(to_child_h_, q, static_cast<DWORD>(std::strlen(q)), &w, nullptr);
                CloseHandle(to_child_h_);
                to_child_h_ = nullptr;
            }
            if (child_proc_) {
                // Never block Pd on the helper: it gets a moment to quit, then it is terminated.
                if (WaitForSingleObject(child_proc_, 300) != WAIT_OBJECT_0) {
                    TerminateProcess(child_proc_, 1);
                    WaitForSingleObject(child_proc_, 500);
                }
                CloseHandle(child_proc_);
                child_proc_ = nullptr;
            }
            if (job_) { CloseHandle(job_); job_ = nullptr; }
            for (int i = 0; i < 100 && !reader_done_->load(std::memory_order_acquire); ++i) Sleep(5);
            if (stdout_reader_thread.joinable()) {
                if (reader_done_->load(std::memory_order_acquire)) stdout_reader_thread.join();
                else stdout_reader_thread.detach();
            }
            if (from_child_h_) { CloseHandle(from_child_h_); from_child_h_ = nullptr; }
        }
        if (shm_) { UnmapViewOfFile(shm_); shm_ = nullptr; }
        if (shm_map_) { CloseHandle(shm_map_); shm_map_ = nullptr; }
#endif
    }

    void sendHostCommand(const std::string& cmd) {
#ifndef _WIN32
        if (to_child_fd >= 0 && host_running.load(std::memory_order_acquire)) {
            std::string line = cmd;
            for (char& c : line)                     // the protocol is one command per line
                if (c == '\n' || c == '\r') c = ' ';
            line += '\n';
            writeToHost(line.data(), line.size());
        }
#else
        if (to_child_h_ && host_running.load(std::memory_order_acquire)) {
            std::string line = cmd;
            for (char& c : line)                     // the protocol is one command per line
                if (c == '\n' || c == '\r') c = ' ';
            line += '\n';
            DWORD w = 0;
            WriteFile(to_child_h_, line.data(), static_cast<DWORD>(line.size()), &w, nullptr);
        }
#endif
    }

    // Bytes from the helper's stdout (reader thread): handles each complete line
    void readHostBytes(std::string& buf, const char* data, size_t size, const std::atomic<bool>& run) {
        buf.append(data, size);
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            while (!line.empty() && line.back() == '\r') line.pop_back();
            if (!run.load(std::memory_order_acquire)) break;
            handleHostLine(line);
        }
    }

    // One line from the helper's stdout: URL, TITLE or an OUTLET/MSG list from JavaScript
    void handleHostLine(const std::string& line) {
                    if (line.rfind("ERR ", 0) == 0) {
                        QueuedOutletMsg m;
                        m.selector = "\x01host_error";
                        gramsci::AtomValue v; v.is_symbol = true; v.s = line.substr(4);
                        m.args.push_back(v);
                        enqueueOutletMsg(std::move(m));
                    } else if (line.rfind("URL ", 0) == 0) {
                        QueuedOutletMsg m;
                        m.selector = "url";
                        gramsci::AtomValue v; v.is_symbol = true; v.s = line.substr(4);
                        m.args.push_back(v);
                        enqueueOutletMsg(std::move(m));
                    } else if (line.rfind("TITLE ", 0) == 0) {
                        QueuedOutletMsg m;
                        m.selector = "title";
                        gramsci::AtomValue v; v.is_symbol = true; v.s = line.substr(6);
                        m.args.push_back(v);
                        enqueueOutletMsg(std::move(m));
                    } else if (line.rfind("OUTLET ", 0) == 0 || line.rfind("MSG ", 0) == 0) {
                        std::istringstream iss(line.substr(line[0] == 'O' ? 7 : 4));
                        std::string tok;
                        std::vector<gramsci::AtomValue> parsed;
                        while (iss >> tok) {
                            if (tok.rfind("F:", 0) == 0) {
                                gramsci::AtomValue v; v.is_symbol = false;
                                v.f = static_cast<float>(std::atof(tok.c_str() + 2));
                                parsed.push_back(v);
                            } else if (tok.rfind("S:", 0) == 0) {
                                gramsci::AtomValue v; v.is_symbol = true;
                                v.s = tok.substr(2);
                                parsed.push_back(v);
                            }
                        }
                        if (!parsed.empty()) {
                            QueuedOutletMsg m;
                            if (parsed[0].is_symbol) {
                                m.selector = parsed[0].s;
                                m.args.assign(parsed.begin() + 1, parsed.end());
                            } else {
                                m.selector = "list";
                                m.args = std::move(parsed);
                            }
                            enqueueOutletMsg(std::move(m));
                        }
                    }
    }

    void enqueueOutletMsg(QueuedOutletMsg&& msg) {
        std::lock_guard<std::mutex> lk(outlet_queue_mutex);
        outlet_queue.push_back(std::move(msg));
    }

    static void blendPixelBGRA(uint8_t* p, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        const int inv = 255 - a;
        p[0] = static_cast<uint8_t>((b * a + p[0] * inv) / 255);
        p[1] = static_cast<uint8_t>((g * a + p[1] * inv) / 255);
        p[2] = static_cast<uint8_t>((r * a + p[2] * inv) / 255);
        p[3] = 255;
    }

    static float distPointToSegment(float px, float py, float x1, float y1, float x2, float y2) {
        const float vx = x2 - x1, vy = y2 - y1;
        const float wx = px - x1, wy = py - y1;
        const float len2 = vx * vx + vy * vy;
        const float t = (len2 > 1e-8f) ? std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
        const float dx = px - (x1 + t * vx), dy = py - (y1 + t * vy);
        return std::sqrt(dx * dx + dy * dy);
    }

    static float distPopoutIcon(float u, float v) {
        float d = 1e9f;
        d = std::min(d, distPointToSegment(u, v, 0.20f, 0.30f, 0.20f, 0.80f));
        d = std::min(d, distPointToSegment(u, v, 0.20f, 0.80f, 0.70f, 0.80f));
        d = std::min(d, distPointToSegment(u, v, 0.20f, 0.30f, 0.44f, 0.30f));
        d = std::min(d, distPointToSegment(u, v, 0.70f, 0.56f, 0.70f, 0.80f));
        d = std::min(d, distPointToSegment(u, v, 0.44f, 0.56f, 0.80f, 0.20f));
        d = std::min(d, distPointToSegment(u, v, 0.56f, 0.20f, 0.80f, 0.20f));
        d = std::min(d, distPointToSegment(u, v, 0.80f, 0.20f, 0.80f, 0.44f));
        return d;
    }

    static void overlayPopoutIcon(uint8_t* bgra, int fw, int fh, int boxW, int boxH, float btnPts) {
        if (!bgra || fw < 32 || fh < 32 || boxW <= 0 || boxH <= 0) return;
        const float sx = static_cast<float>(fw) / static_cast<float>(boxW);
        const float sy = static_cast<float>(fh) / static_cast<float>(boxH);
        const int bw = std::max(14, static_cast<int>(std::round(btnPts * sx)));
        const int bh = std::max(14, static_cast<int>(std::round(btnPts * sy)));
        const int mx = std::max(2, static_cast<int>(std::round(6.0f * sx)));
        const int my = std::max(2, static_cast<int>(std::round(6.0f * sy)));
        const int bx = mx, by = fh - my - bh;
        for (int dy = 0; dy < bh; ++dy) {
            const int y = by + dy;
            if (y < 0 || y >= fh) continue;
            const float ny = (static_cast<float>(dy) + 0.5f) / static_cast<float>(bh);
            for (int dx = 0; dx < bw; ++dx) {
                const int x = bx + dx;
                if (x < 0 || x >= fw) continue;
                const float nx = (static_cast<float>(dx) + 0.5f) / static_cast<float>(bw);
                uint8_t* px = bgra + (static_cast<size_t>(y) * fw + x) * 4;
                const float dCore = distPopoutIcon(nx, ny);
                if (dCore <= 0.048f) {
                    blendPixelBGRA(px, 0, 0, 0, 115); // preenchimento vítreo semitransparente
                    continue;
                }
                const float dDark = distPopoutIcon(nx - 0.028f, ny - 0.028f);
                const float dLight = distPopoutIcon(nx + 0.028f, ny + 0.028f);
                if (dDark <= 0.052f && (dLight > 0.052f || dDark <= dLight)) {
                    blendPixelBGRA(px, 0, 0, 0, 180);
                } else if (dLight <= 0.052f) {
                    blendPixelBGRA(px, 255, 255, 255, 180);
                }
            }
        }
    }

    // Checks the shared memory for a new frame published by webview_host (main thread).
    void pollShm() {
        if (!shm_ || shm_->magic != GRAMSCI_WEBVIEW_SHM_MAGIC) return;
        uint32_t seq = shm_->seq.load(std::memory_order_acquire);
        if (seq == 0) return;                      // nothing published yet
#ifndef _WIN32
        if (!shmPath_.empty()) {                   // the helper has mapped the file: no leftover in /tmp
            unlink(shmPath_.c_str());
            shmPath_.clear();
        }
#endif
        // PlugData: the host produces pixels at the exact texture size (followed on every cycle, with or without
        // a new frame)
        if (gramsci::isRunningInPlugData() && pic_name_.empty() && gramsci::plugdataGpuEnabled()) {
            int tw = 0, th = 0;
            if (gramsci::plugdataTextureSize(&hdr.pd.te_g, &tw, &th) && (tw != outW_ || th != outH_)) {
                outW_ = tw; outH_ = th;
                char cmd[64];
                std::snprintf(cmd, sizeof(cmd), "OUT %d %d", tw, th);
                sendHostCommand(cmd);
            }
        }
        // Pd Vanilla: the page follows the zoom of the patch window (SIZE alone gives one pixel per unit)
        if (!gramsci::isRunningInPlugData()) {
            const int tw = std::min(pictureWidth(), static_cast<int>(GRAMSCI_WEBVIEW_MAX_W));
            const int th = std::min(pictureHeight(), static_cast<int>(GRAMSCI_WEBVIEW_MAX_H));
            if (tw != (outW_ ? outW_ : width()) || th != (outH_ ? outH_ : height())) {
                outW_ = tw; outH_ = th;
                char cmd[64];
                std::snprintf(cmd, sizeof(cmd), "OUT %d %d", tw, th);
                sendHostCommand(cmd);
            }
        }
        if (seq == lastSeenSeq_ && resend_ <= 0) return;
        const int fw = static_cast<int>(shm_->width);
        const int fh = static_cast<int>(shm_->height);
        uint8_t* bgra = const_cast<uint8_t*>(webviewShmPixels(shm_, shm_->active_slot));
        if (fw <= 0 || fh <= 0 || fw > static_cast<int>(GRAMSCI_WEBVIEW_MAX_W) ||
            fh > static_cast<int>(GRAMSCI_WEBVIEW_MAX_H)) {
            lastSeenSeq_ = seq;
            shm_->ack_seq.store(seq, std::memory_order_release);
            return;
        }
        if (show_popout_btn_) overlayPopoutIcon(bgra, fw, fh, width(), height(), popoutBtnSizePts());

        if (gramsci::isRunningInPlugData()) {
            bool shown = false;
            if (pic_name_.empty()) {
                if (gramsci::plugdataGpuEnabled())
                    shown = gramsci::plugdataUploadBGRA(&hdr.pd.te_g, bgra, fw, fh);
            } else {
                shown = sendToPic(bgra, fw, fh);
            }
            // If the upload failed (e.g. the texture of the object does not exist yet) the frame is not counted as
            // consumed: tries again on the next cycle. Static pages publish no other frame.
            if (shown || !pic_name_.empty()) lastSeenSeq_ = seq;
            if (shown) {
                // 0.9.4+: repaint once to drop the "starting" text (up to 0.9.3 the texture covers it)
                if (!has_live_frame.exchange(true, std::memory_order_acq_rel) && gramsci::isPlugDataLuaHost())
                    repaint(gramsci::LAYER_ALL);
                if (resend_ > 0) --resend_;
            }
            shm_->ack_seq.store(seq, std::memory_order_release);
            return;
        }

        // Vanilla: BGRA -> PPM P6 -> Tk photo (one flush in flight at a time)
        if (guiPending_) return;
        lastSeenSeq_ = seq;
        if (!hdr.canvas || !glist_isvisible(hdr.canvas) || !gobj_shouldvis(&hdr.pd.te_g, hdr.canvas)) {
            shm_->ack_seq.store(seq, std::memory_order_release);
            return;
        }
        int slot = ppmSlot_;
        ppmSlot_ ^= 1;
        std::vector<uint8_t> ppm;
        const size_t npx = static_cast<size_t>(fw) * fh;
        std::string head = "P6\n" + std::to_string(fw) + " " + std::to_string(fh) + "\n255\n";
        ppm.resize(head.size() + npx * 3);
        std::memcpy(ppm.data(), head.data(), head.size());
        uint8_t* d = ppm.data() + head.size();
        for (size_t i = 0; i < npx; ++i) {
            d[0] = bgra[2]; d[1] = bgra[1]; d[2] = bgra[0];
            d += 3; bgra += 4;
        }
        const std::string& tmp = tmpPath(slot);
        const std::string& fin = pngPath(slot);   // Tk detects the format by content
        FILE* fp = std::fopen(tmp.c_str(), "wb");
        bool ok = fp && std::fwrite(ppm.data(), 1, ppm.size(), fp) == ppm.size();
        if (fp) std::fclose(fp);
        if (ok) gramsci::replaceFile(tmp.c_str(), fin.c_str());
        shm_->ack_seq.store(seq, std::memory_order_release);
        if (!ok) return;
        has_live_frame.store(true, std::memory_order_release);
        resend_ = 0;
        guiPending_ = true;
        notifyExternalFrameReady(slot);
        pollExternalFrameOnMainThread();  // sys_queuegui (+ ping throttle) for the Tk flush
    }

    // PlugData fallback: write a PNG for [pic -receive <name>] and tell it to reload.
    bool sendToPic(const uint8_t* bgra, int fw, int fh) {
        if (pic_name_.empty()) return false;
        gramsci::RasterSurface surf(fw, fh);
        uint8_t* d = surf.pixels().data();
        const size_t npx = static_cast<size_t>(fw) * fh;
        for (size_t i = 0; i < npx; ++i) {
            d[0] = bgra[2]; d[1] = bgra[1]; d[2] = bgra[0]; d[3] = 255;
            d += 4; bgra += 4;
        }
        int slot = picSlot_;
        picSlot_ ^= 1;
        picFile_[slot] = pngPath(slot);
        if (!surf.writePNGFile(tmpPath(slot), picFile_[slot])) return false;
        t_symbol* target = gensym(pic_name_.c_str());
        if (target->s_thing) {
            t_atom a;
            SETSYMBOL(&a, gensym(picFile_[slot].c_str()));
            pd_typedmess(target->s_thing, gensym("open"), 1, &a);
        }
        return true;
    }

    static void onOutletFlushTick(PxWebView* self) {
        self->pollShm();
        if (!self->exitReported_ && self->host_exited_->load(std::memory_order_acquire)) {
            self->exitReported_ = true;
            pd_error(&self->hdr.pd, "[gr.webview] webview_host quit unexpectedly");
        }

        std::vector<QueuedOutletMsg> batch;
        {
            std::lock_guard<std::mutex> lk(self->outlet_queue_mutex);
            batch.swap(self->outlet_queue);
        }
        for (const auto& m : batch) {
            if (m.selector == "\x01host_error") {
                pd_error(&self->hdr.pd, "[gr.webview] %s", m.args.empty() ? "helper error" : m.args[0].s.c_str());
            } else if (m.selector == "bang" && m.args.empty()) {
                self->outletBang(self->msgOut_);
            } else if (m.selector == "list" && m.args.size() == 1 && !m.args[0].is_symbol) {
                self->outletFloat(self->msgOut_, m.args[0].f);
            } else {
                std::vector<t_atom> atoms(m.args.size());
                for (size_t i = 0; i < m.args.size(); ++i) {
                    if (m.args[i].is_symbol) SETSYMBOL(&atoms[i], gensym(m.args[i].s.c_str()));
                    else SETFLOAT(&atoms[i], m.args[i].f);
                }
                self->outletAnything(self->msgOut_, gensym(m.selector.c_str()), static_cast<int>(atoms.size()), atoms.data());
            }
        }

        if (self->host_running.load(std::memory_order_relaxed)) {
            clock_delay(self->outlet_clock, 1000.0 / static_cast<double>(self->guiFps()));
        }
    }
};

extern "C" void setup_gr0x2ewebview(void) {
    PxWebView::registerClass("gr.webview", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
