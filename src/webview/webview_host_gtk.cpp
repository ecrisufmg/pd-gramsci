/**
 * @file webview_host_gtk.cpp
 * @brief Helper process of [gr.webview] on Linux: WebKitGTK (webkit2gtk-4.1, GTK3) with frame capture
 *
 * Same protocol as webview_host.mm (macOS): commands as lines on stdin (URL, FILE, HTML, JS, BACK, FORWARD,
 * RELOAD, SIZE, FPS, OUT, MOUSE, POPOUT, SYNC_POPOUT, FULLSCREEN, QUIT), replies on stdout (URL, TITLE, OUTLET, ERR), BGRA frames and the audio
 * rings of @in/@out in shared memory (webview_shm.h; the page side is gr_audio_tap.h). The page lives in a GtkOffscreenWindow (nothing shows on screen) and the frames come
 * from webkit_web_view_get_snapshot (premultiplied cairo ARGB32, that is, BGRA in little-endian). POPOUT moves
 * that same view into a real window (so the page keeps its state) and back when the window closes.
 *
 * Usage: webview_host <width> <height> <shm_path> <fps> [<audio in> <audio out>]
 * Needs a graphical session (Wayland or X11). Uses X11 (XWayland included) when there is one: on Wayland, the
 * offscreen window of GTK3 has no OpenGL context and the WebKit DMA-BUF renderer aborts the process.
 */
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gr_audio_tap.h"
#include "gr_params.h"
#include "webview_shm.h"

namespace {

WebViewShmHeader* gShm = nullptr;
uint64_t gLastHash = 0;
uint32_t gLastW = 0, gLastH = 0;
int gOutW = 0, gOutH = 0;                  // output size of the pixels (0 = same as the page)
bool gHaveFrame = false;
std::chrono::steady_clock::time_point gLastPublish;

GtkWidget* gWindow = nullptr;
WebKitWebView* gWeb = nullptr;
int gViewW = 320, gViewH = 180;
bool gSnapshotInFlight = false;
guint gTimer = 0;
FILE* gOut = nullptr;                      // the protocol stdout (fd 1 becomes stderr)
std::string gInput;                        // bytes of stdin without a line ending yet
pid_t gParent = 0;

int gAudioIn = 0, gAudioOut = 0;                   // @in, @out
WebViewAudioRing* gRingOut = nullptr;              // page to Pure Data
WebViewAudioRing* gRingIn = nullptr;               // Pure Data to page
bool gPageReady = false;                           // a document is loaded (window.__grAudioIn may exist)

GtkWidget* gExtWindow = nullptr;                   // the external window (POPOUT), created on first use
bool gPopoutActive = false;                        // the view lives in gExtWindow
bool gSyncPopout = false;                          // while popped out, keep publishing frames to the patch
bool gExtFullscreen = false;

int clampDim(int v, int hi) { return std::min(std::max(32, v), hi); }

void writeOut(const std::string& line) {
    if (!gOut) return;
    std::fwrite(line.data(), 1, line.size(), gOut);
    std::fputc('\n', gOut);
    std::fflush(gOut);
}

std::string oneLine(std::string s) {
    for (char& c : s) if (c == '\n' || c == '\r') c = ' ';
    return s;
}

// window.pd / window.max bridge (same API as the macOS host); the message to Pd is already formatted ("OUTLET F:1 S:x")
const char* const kBridgeJS = R"JS(
window.pd = {
  _handlers: [],
  _post: function(args) {
    var t = [];
    for (var i = 0; i < args.length; i++) {
      var a = args[i];
      if (typeof a === 'number' || typeof a === 'boolean') { var n = Number(a); if (isFinite(n)) t.push('F:' + n); }
      else if (typeof a === 'string') t.push('S:' + a.replace(/[\r\n]/g, ' ').replace(/ /g, '_'));
    }
    if (t.length) window.webkit.messageHandlers.pd.postMessage('OUTLET ' + t.join(' '));
  },
  send: function() { this._post(Array.prototype.slice.call(arguments)); },
  outlet: function() { this._post(Array.prototype.slice.call(arguments)); },
  onMessage: function(fn) { this._handlers.push(fn); },
  _dispatch: function(sel, args) {
    for (var i = 0; i < this._handlers.length; i++) {
      try { this._handlers[i].apply(null, [sel].concat(args)); } catch(e) {}
    }
    if (window.max && window.max._inlets && window.max._inlets[sel]) {
      try { window.max._inlets[sel].apply(null, args); } catch(e) {}
    }
  },
  _synthMouse: function(type, x, y, buttons) {
    var el = document.elementFromPoint(x, y) || document.body || document.documentElement;
    if (!el) return;
    var opts = {bubbles: true, cancelable: true, clientX: x, clientY: y, screenX: x, screenY: y, button: 0, buttons: buttons};
    try { el.dispatchEvent(new PointerEvent(type.replace('mouse', 'pointer'), opts)); } catch(e) {}
    try { el.dispatchEvent(new MouseEvent(type, opts)); } catch(e) {}
    if (type === 'mousedown') {
      if (el.focus) el.focus();
    } else if (type === 'mouseup') {
      try { el.dispatchEvent(new MouseEvent('click', opts)); } catch(e) {}
    }
  }
};
window.max = {
  _inlets: {},
  outlet: function() { window.pd._post(Array.prototype.slice.call(arguments)); },
  bindInlet: function(name, fn) { this._inlets[name] = fn; }
};
)JS";

// ----------------------------------------------------------------------------- capture
// Draws the capture straight into the free slot of shared memory, at the output size
void publishFrame(cairo_surface_t* shot) {
    const int snapW = gOutW > 0 ? gOutW : gViewW;
    const int snapH = gOutH > 0 ? gOutH : gViewH;
    const int sw = cairo_image_surface_get_width(shot);
    const int sh = cairo_image_surface_get_height(shot);
    if (sw <= 0 || sh <= 0) return;

    const uint32_t slot = 1 - (gShm->active_slot & 1);
    uint8_t* px = webviewShmPixels(gShm, slot);
    cairo_surface_t* dst = cairo_image_surface_create_for_data(px, CAIRO_FORMAT_ARGB32, snapW, snapH, snapW * 4);
    cairo_t* cr = cairo_create(dst);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_surface_set_device_scale(shot, 1.0, 1.0);
    if (sw != snapW || sh != snapH) cairo_scale(cr, static_cast<double>(snapW) / sw, static_cast<double>(snapH) / sh);
    cairo_set_source_surface(cr, shot, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    const bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_flush(dst);
    cairo_surface_destroy(dst);
    if (!ok) return;

    const uint64_t h64 = webviewHashPixels(px, static_cast<size_t>(snapW) * snapH * 4);
    if (gHaveFrame && h64 == gLastHash && static_cast<uint32_t>(snapW) == gLastW && static_cast<uint32_t>(snapH) == gLastH)
        return;                                 // identical frame: nothing to publish
    gHaveFrame = true;
    gLastHash = h64;
    gLastW = static_cast<uint32_t>(snapW);
    gLastH = static_cast<uint32_t>(snapH);
    gShm->width = gLastW;
    gShm->height = gLastH;
    gShm->stride = gLastW * 4;
    gShm->active_slot = slot;
    gShm->frame_hash = h64;
    gLastPublish = std::chrono::steady_clock::now();
    gShm->seq.store(gShm->seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void onSnapshot(GObject* source, GAsyncResult* result, gpointer) {
    GError* error = nullptr;
    cairo_surface_t* shot = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), result, &error);
    gSnapshotInFlight = false;
    if (shot) {
        publishFrame(shot);
        cairo_surface_destroy(shot);
    }
    if (error) g_error_free(error);             // e.g. a capture requested while the page was changing
}

gboolean captureFrame(gpointer) {
    if (gSnapshotInFlight || !gWeb || !gShm) return G_SOURCE_CONTINUE;
    if (gPopoutActive && !gSyncPopout) return G_SOURCE_CONTINUE;   // the patch keeps the last frame
    const uint32_t curSeq = gShm->seq.load(std::memory_order_relaxed);
    const uint32_t ackSeq = gShm->ack_seq.load(std::memory_order_acquire);
    if (curSeq != ackSeq) {                     // the external has not consumed the last frame yet
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - gLastPublish).count();
        if (ms < 250) return G_SOURCE_CONTINUE;
    }
    gSnapshotInFlight = true;
    webkit_web_view_get_snapshot(gWeb, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE, nullptr,
                                 onSnapshot, nullptr);
    return G_SOURCE_CONTINUE;
}

void startTimer(double fps) {
    if (gTimer) g_source_remove(gTimer);
    gTimer = g_timeout_add(static_cast<guint>(std::max(1.0, 1000.0 / std::max(2.0, fps))), captureFrame, nullptr);
}

// ----------------------------------------------------------------------------- external window (POPOUT)
// Moves the one live view between the offscreen window and gExtWindow (a widget keeps its page when reparented)
void moveView(GtkWidget* to) {
    GtkWidget* web = GTK_WIDGET(gWeb);
    GtkWidget* from = gtk_widget_get_parent(web);
    if (from == to) return;
    g_object_ref(web);
    if (from) gtk_container_remove(GTK_CONTAINER(from), web);
    gtk_container_add(GTK_CONTAINER(to), web);
    g_object_unref(web);
}

void restoreViewToPatch() {
    gPopoutActive = false;
    gExtFullscreen = false;
    moveView(gWindow);
    gtk_widget_set_size_request(GTK_WIDGET(gWeb), gViewW, gViewH);
    gtk_widget_show(GTK_WIDGET(gWeb));
}

void closePopout() {
    if (gExtWindow) gtk_widget_hide(gExtWindow);
    if (gPopoutActive) restoreViewToPatch();
}

void setExtFullscreen(bool on) {
    if (!gExtWindow) return;
    if (on) gtk_window_fullscreen(GTK_WINDOW(gExtWindow));
    else gtk_window_unfullscreen(GTK_WINDOW(gExtWindow));
}

void ensureExtWindow() {
    if (gExtWindow) return;
    gExtWindow = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(gExtWindow), 960, 640);
    gtk_window_set_position(GTK_WINDOW(gExtWindow), GTK_WIN_POS_CENTER);

    GtkWidget* bar = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(bar), "gr.webview");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(bar), TRUE);
    GtkWidget* fs = gtk_button_new_from_icon_name("view-fullscreen-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(fs, "Fullscreen (F11)");
    g_signal_connect(fs, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) { setExtFullscreen(!gExtFullscreen); }), nullptr);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), fs);
    gtk_window_set_titlebar(GTK_WINDOW(gExtWindow), bar);
    gtk_widget_show_all(bar);

    // closing only hides it: the view goes back to the patch
    g_signal_connect(gExtWindow, "delete-event", G_CALLBACK(+[](GtkWidget*, GdkEvent*, gpointer) -> gboolean {
        closePopout();
        return TRUE;
    }), nullptr);
    g_signal_connect(gExtWindow, "window-state-event",
                     G_CALLBACK(+[](GtkWidget*, GdkEventWindowState* ev, gpointer) -> gboolean {
                         gExtFullscreen = (ev->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
                         return FALSE;
                     }), nullptr);
    // Ctrl+W closes, F11 and Esc (out of fullscreen) as in browsers; anything else goes to the page
    g_signal_connect(gExtWindow, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* ev, gpointer) -> gboolean {
        const bool ctrl = (ev->state & GDK_CONTROL_MASK) != 0;
        if (ctrl && (ev->keyval == GDK_KEY_w || ev->keyval == GDK_KEY_W)) {
            closePopout();
            return TRUE;
        }
        if (ev->keyval == GDK_KEY_F11) {
            setExtFullscreen(!gExtFullscreen);
            return TRUE;
        }
        if (ev->keyval == GDK_KEY_Escape && gExtFullscreen) {
            setExtFullscreen(false);
            return TRUE;
        }
        return FALSE;
    }), nullptr);
}

void openPopout() {
    ensureExtWindow();
    gPopoutActive = true;
    gtk_widget_set_size_request(GTK_WIDGET(gWeb), -1, -1);   // follows the window
    moveView(gExtWindow);
    gtk_widget_show_all(gExtWindow);
    gtk_window_present(GTK_WINDOW(gExtWindow));
    gtk_widget_grab_focus(GTK_WIDGET(gWeb));
}

// ----------------------------------------------------------------------------- comandos
void runJS(const char* js) {
    webkit_web_view_evaluate_javascript(gWeb, js, -1, nullptr, nullptr, nullptr, nullptr, nullptr);
}

// ----------------------------------------------------------------------------- page audio (@out N, @in N)
// {type: 'audio', id, rate, data}: one block of interleaved floats (base64) from a page. Only one source at a
// time is written: the first to play, until it has been quiet for half a second.
void writeAudio(JSCValue* msg) {
    static std::string source;
    static std::chrono::steady_clock::time_point last;
    if (!gRingOut || gAudioOut <= 0) return;
    JSCValue* idV = jsc_value_object_get_property(msg, "id");
    JSCValue* rateV = jsc_value_object_get_property(msg, "rate");
    JSCValue* dataV = jsc_value_object_get_property(msg, "data");
    if (idV && rateV && dataV && jsc_value_is_string(idV) && jsc_value_is_number(rateV) && jsc_value_is_string(dataV)) {
        gchar* idS = jsc_value_to_string(idV);
        const std::string id = idS ? idS : "";
        g_free(idS);
        const double rate = jsc_value_to_double(rateV);
        const auto now = std::chrono::steady_clock::now();
        if ((source.empty() || source == id || now - last >= std::chrono::milliseconds(500)) && rate >= 1000.0) {
            source = id;
            last = now;
            gchar* b64 = jsc_value_to_string(dataV);
            gsize bytes = 0;
            guchar* data = b64 ? g_base64_decode(b64, &bytes) : nullptr;
            g_free(b64);
            const size_t ch = static_cast<size_t>(gAudioOut);
            const size_t frames = data ? bytes / (ch * sizeof(float)) : 0;
            if (frames > 0 && frames <= GRAMSCI_WEBVIEW_AUDIO_FRAMES) {
                const uint64_t w = gRingOut->written.load(std::memory_order_relaxed);
                for (size_t i = 0; i < frames; ++i) {
                    const size_t at = ((w + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * ch;
                    std::memcpy(&gRingOut->data[at], data + i * ch * sizeof(float), ch * sizeof(float));
                }
                gRingOut->channels.store(static_cast<uint32_t>(ch), std::memory_order_relaxed);
                gRingOut->rate.store(static_cast<uint32_t>(rate), std::memory_order_relaxed);
                gRingOut->written.store(w + frames, std::memory_order_release);
            }
            g_free(data);
        }
    }
    for (JSCValue* v : {idV, rateV, dataV})
        if (v) g_object_unref(v);
}

// Hands the frames Pure Data wrote since the last call to the page.
gboolean pumpAudioIn(gpointer) {
    static uint64_t readPos = 0;
    if (!gRingIn || gAudioIn <= 0 || !gWeb || !gPageReady) return G_SOURCE_CONTINUE;
    const size_t ch = static_cast<size_t>(gAudioIn);
    const uint64_t written = gRingIn->written.load(std::memory_order_acquire);
    const uint32_t rate = gRingIn->rate.load(std::memory_order_relaxed);
    if (!rate || gRingIn->channels.load(std::memory_order_relaxed) != ch) return G_SOURCE_CONTINUE;
    if (written < readPos || written - readPos > GRAMSCI_WEBVIEW_AUDIO_FRAMES / 2) readPos = written;
    const size_t frames = static_cast<size_t>(written - readPos);
    if (!frames) return G_SOURCE_CONTINUE;
    std::vector<float> block(frames * ch);
    for (size_t i = 0; i < frames; ++i) {
        const size_t at = ((readPos + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * ch;
        std::memcpy(&block[i * ch], &gRingIn->data[at], ch * sizeof(float));
    }
    readPos = written;
    gchar* b64 = g_base64_encode(reinterpret_cast<const guchar*>(block.data()), block.size() * sizeof(float));
    const std::string js = std::string("window.__grAudioIn && window.__grAudioIn('") + b64 + "', " +
                           std::to_string(rate) + ")";
    g_free(b64);
    runJS(js.c_str());
    return G_SOURCE_CONTINUE;
}

void handleCommand(const std::string& line) {
    auto starts = [&](const char* p) { return line.rfind(p, 0) == 0; };
    // the protocol is free text: WebKit requires valid UTF-8
    gchar* valid = g_utf8_make_valid(line.c_str(), -1);
    const std::string text = valid;
    g_free(valid);

    if (starts("URL ")) {
        webkit_web_view_load_uri(gWeb, text.c_str() + 4);
    } else if (starts("FILE ")) {
        // the path goes with the original bytes (file names need not be UTF-8)
        GError* error = nullptr;
        gchar* uri = g_filename_to_uri(line.c_str() + 5, nullptr, &error);
        if (uri) {
            webkit_web_view_load_uri(gWeb, uri);
            g_free(uri);
        } else {
            writeOut("ERR " + oneLine(error ? error->message : "invalid file name"));
        }
        if (error) g_error_free(error);
    } else if (starts("HTML ")) {
        webkit_web_view_load_html(gWeb, text.c_str() + 5, nullptr);
    } else if (line == "BACK") {
        if (webkit_web_view_can_go_back(gWeb)) webkit_web_view_go_back(gWeb);
    } else if (line == "FORWARD") {
        if (webkit_web_view_can_go_forward(gWeb)) webkit_web_view_go_forward(gWeb);
    } else if (line == "RELOAD") {
        webkit_web_view_reload(gWeb);
    } else if (starts("JS ")) {
        runJS(text.c_str() + 3);
    } else if (starts("SIZE ")) {
        int w = 0, h = 0;
        if (std::sscanf(line.c_str() + 5, "%d %d", &w, &h) == 2) {
            gViewW = clampDim(w, static_cast<int>(GRAMSCI_WEBVIEW_MAX_W));
            gViewH = clampDim(h, static_cast<int>(GRAMSCI_WEBVIEW_MAX_H));
            if (!gPopoutActive) gtk_widget_set_size_request(GTK_WIDGET(gWeb), gViewW, gViewH);
            gtk_window_resize(GTK_WINDOW(gWindow), gViewW, gViewH);
        }
    } else if (starts("FPS ")) {
        startTimer(std::atof(line.c_str() + 4));
    } else if (starts("OUT ")) {
        int w = 0, h = 0;
        if (std::sscanf(line.c_str() + 4, "%d %d", &w, &h) == 2) {
            gOutW = w > 0 ? clampDim(w, static_cast<int>(GRAMSCI_WEBVIEW_MAX_W)) : 0;
            gOutH = h > 0 ? clampDim(h, static_cast<int>(GRAMSCI_WEBVIEW_MAX_H)) : 0;
        }
    } else if (starts("MOUSE ")) {
        char type[32]{};
        float x = 0.0f, y = 0.0f;
        int buttons = 0;
        if (std::sscanf(line.c_str() + 6, "%31s %f %f %d", type, &x, &y, &buttons) == 4 &&
            std::strspn(type, "abcdefghijklmnopqrstuvwxyz") == std::strlen(type)) {
            char js[256];
            // numbers regardless of the locale (GTK uses the system one, with a decimal comma in pt_BR)
            std::snprintf(js, sizeof js, "if(window.pd && window.pd._synthMouse) window.pd._synthMouse('%s', %d, %d, %d);",
                          type, static_cast<int>(x), static_cast<int>(y), buttons);
            runJS(js);
        }
    } else if (starts("POPOUT ")) {
        if (std::atoi(line.c_str() + 7)) openPopout();
        else closePopout();
    } else if (starts("SYNC_POPOUT ")) {
        gSyncPopout = std::atoi(line.c_str() + 12) != 0;
    } else if (starts("FULLSCREEN ")) {
        const bool want = std::atoi(line.c_str() + 11) != 0;
        if (want && !gPopoutActive) openPopout();
        setExtFullscreen(want);
    } else if (line == "QUIT") {
        gtk_main_quit();
    }
}

gboolean onStdin(gint fd, GIOCondition, gpointer) {
    char tmp[65536];
    const ssize_t n = read(fd, tmp, sizeof tmp);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return G_SOURCE_CONTINUE;
    if (n <= 0) {                               // the external closed the channel (or Pd ended)
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }
    gInput.append(tmp, static_cast<size_t>(n));
    size_t start = 0, nl;
    while ((nl = gInput.find('\n', start)) != std::string::npos) {
        std::string line = gInput.substr(start, nl - start);
        start = nl + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        handleCommand(line);
        if (line == "QUIT") return G_SOURCE_REMOVE;
    }
    gInput.erase(0, start);
    return G_SOURCE_CONTINUE;
}

// ----------------------------------------------------------------------------- WebKit signals
void onScriptMessage(WebKitUserContentManager*, WebKitJavascriptResult* result, gpointer) {
    JSCValue* value = webkit_javascript_result_get_js_value(result);
    if (value && jsc_value_is_object(value) && !jsc_value_is_string(value)) {   // {type: 'audio', ...} (gr_audio_tap.h)
        JSCValue* type = jsc_value_object_get_property(value, "type");
        gchar* t = type && jsc_value_is_string(type) ? jsc_value_to_string(type) : nullptr;
        if (t && std::strcmp(t, "audio") == 0) writeAudio(value);
        g_free(t);
        if (type) g_object_unref(type);
        return;
    }
    if (!value || !jsc_value_is_string(value)) return;
    gchar* s = jsc_value_to_string(value);
    const std::string line = oneLine(s ? s : "");
    g_free(s);
    if (line.rfind("OUTLET ", 0) == 0) writeOut(line);
}

void onLoadChanged(WebKitWebView* web, WebKitLoadEvent event, gpointer) {
    if (event == WEBKIT_LOAD_STARTED) gPageReady = false;
    if (event != WEBKIT_LOAD_FINISHED) return;
    gPageReady = true;
    const gchar* uri = webkit_web_view_get_uri(web);
    writeOut("URL " + oneLine(uri ? uri : ""));
    // webkit_web_view_get_title may still be empty here: asks the document
    webkit_web_view_evaluate_javascript(web, "String(document.title)", -1, nullptr, nullptr, nullptr,
        [](GObject* source, GAsyncResult* res, gpointer) {
            GError* error = nullptr;
            JSCValue* value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), res, &error);
            if (value) {
                gchar* s = jsc_value_to_string(value);
                writeOut("TITLE " + oneLine(s ? s : ""));
                g_free(s);
                g_object_unref(value);
            }
            if (error) g_error_free(error);
        }, nullptr);
}

void onWebProcessTerminated(WebKitWebView*, WebKitWebProcessTerminationReason reason, gpointer) {
    if (reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API) return;
    gSnapshotInFlight = false;
    writeOut(reason == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT
                 ? "ERR the page exceeded the memory limit (send reload)"
                 : "ERR the WebKit web process crashed (send reload)");
}

// alert(), confirm() and prompt() would hang the page: there is no window to answer in
gboolean onScriptDialog(WebKitWebView*, WebKitScriptDialog*, gpointer) { return TRUE; }

void createView() {
    WebKitUserContentManager* ucm = webkit_user_content_manager_new();
    std::string js = std::string(kBridgeJS) + GR_PARAMS_JS;
    if (gAudioIn > 0 || gAudioOut > 0)   // before the page's own scripts, so that it hooks AudioNode.connect first
        js += "window.__grAudio = {in: " + std::to_string(gAudioIn) + ", out: " + std::to_string(gAudioOut) + "};\n" +
              GR_AUDIO_TAP_JS;
    WebKitUserScript* script = webkit_user_script_new(js.c_str(), WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(ucm, script);
    webkit_user_script_unref(script);
    g_signal_connect(ucm, "script-message-received::pd", G_CALLBACK(onScriptMessage), nullptr);
    webkit_user_content_manager_register_script_message_handler(ucm, "pd");

    WebKitSettings* settings = webkit_settings_new();
    webkit_settings_set_enable_webgl(settings, TRUE);
    webkit_settings_set_media_playback_requires_user_gesture(settings, FALSE);
    webkit_settings_set_allow_file_access_from_file_urls(settings, TRUE);   // fetch/XHR of local files

    WebKitWebsitePolicies* policies =
        webkit_website_policies_new_with_policies("autoplay", WEBKIT_AUTOPLAY_ALLOW, nullptr);

    gWeb = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "user-content-manager", ucm, "settings", settings,
                                        "website-policies", policies, nullptr));
    g_object_unref(ucm);
    g_object_unref(settings);
    g_object_unref(policies);
    g_signal_connect(gWeb, "load-changed", G_CALLBACK(onLoadChanged), nullptr);
    g_signal_connect(gWeb, "web-process-terminated", G_CALLBACK(onWebProcessTerminated), nullptr);
    g_signal_connect(gWeb, "script-dialog", G_CALLBACK(onScriptDialog), nullptr);

    gWindow = gtk_offscreen_window_new();
    gtk_widget_set_size_request(GTK_WIDGET(gWeb), gViewW, gViewH);
    gtk_container_add(GTK_CONTAINER(gWindow), GTK_WIDGET(gWeb));
    gtk_widget_show_all(gWindow);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: webview_host <width> <height> <shm_path> <fps>\n");
        return 1;
    }
    gParent = getppid();
    signal(SIGPIPE, SIG_IGN);
    // stdout belongs to the protocol: what libraries print on fd 1 goes to stderr
    const int proto = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (proto < 0 || !(gOut = fdopen(proto, "w"))) { std::perror("stdout"); return 1; }
    dup2(STDERR_FILENO, STDOUT_FILENO);

    gViewW = clampDim(std::atoi(argv[1]), static_cast<int>(GRAMSCI_WEBVIEW_MAX_W));
    gViewH = clampDim(std::atoi(argv[2]), static_cast<int>(GRAMSCI_WEBVIEW_MAX_H));
    const double fps = std::max(2.0, std::atof(argv[4]));
    if (argc > 6) {
        gAudioIn = std::clamp(std::atoi(argv[5]), 0, static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS));
        gAudioOut = std::clamp(std::atoi(argv[6]), 0, static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS));
    }

    const int fd = open(argv[3], O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) { std::perror("open shm"); return 1; }
    if (ftruncate(fd, static_cast<off_t>(GRAMSCI_WEBVIEW_SHM_BYTES)) != 0) { std::perror("ftruncate"); return 1; }
    void* base = mmap(nullptr, GRAMSCI_WEBVIEW_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (base == MAP_FAILED) { std::perror("mmap"); return 1; }
    // Mapped on both sides: the name is no longer needed. Removed here because Pd may quit before the first
    // picture arrives. Only the names gr.webview makes: a tool that runs the helper alone may still open its file.
    if (std::strstr(argv[3], "/gramsci_wv_")) unlink(argv[3]);
    gShm = static_cast<WebViewShmHeader*>(base);
    gRingOut = webviewShmAudio(base, 0);
    gRingIn = webviewShmAudio(base, 1);
    if (gShm->magic != GRAMSCI_WEBVIEW_SHM_MAGIC) {
        gShm->width = gShm->height = gShm->stride = gShm->active_slot = 0;
        gShm->frame_hash = 0;
        gShm->seq.store(0, std::memory_order_relaxed);
        gShm->ack_seq.store(0, std::memory_order_relaxed);
        gShm->magic = GRAMSCI_WEBVIEW_SHM_MAGIC;
    }
    gLastPublish = std::chrono::steady_clock::now();

    // one page pixel per frame pixel (the enlargement asked by OUT is done in the copy)
    g_setenv("GDK_SCALE", "1", TRUE);
    g_setenv("GDK_DPI_SCALE", "1", TRUE);
    g_set_prgname("gramsci-webview");
    gdk_set_allowed_backends("x11,*");          // X11 first (see the top of the file)
    if (!gtk_init_check(&argc, &argv)) {
        writeOut("ERR no graphical session (DISPLAY or WAYLAND_DISPLAY): the page cannot be rendered");
        return 2;
    }
    // Wayland only (no XWayland, or GDK_BACKEND=wayland): turns off the DMA-BUF renderer before creating the page
    if (std::strcmp(G_OBJECT_TYPE_NAME(gdk_display_get_default()), "GdkWaylandDisplay") == 0)
        g_setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", TRUE);
    createView();

    g_unix_fd_add(STDIN_FILENO, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), onStdin, nullptr);
    g_unix_signal_add(SIGTERM, [](gpointer) -> gboolean { gtk_main_quit(); return G_SOURCE_CONTINUE; }, nullptr);
    // besides the end of stdin: exits if the process that created it no longer exists
    g_timeout_add_seconds(1, [](gpointer) -> gboolean {
        if (getppid() != gParent) gtk_main_quit();
        return G_SOURCE_CONTINUE;
    }, nullptr);
    startTimer(fps);
    if (gAudioIn > 0) g_timeout_add(20, pumpAudioIn, nullptr);

    gtk_main();

    // a page stuck in a loop must not outlive the host
    webkit_web_view_terminate_web_process(gWeb);
    return 0;
}
