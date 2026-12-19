/**
 * @file webview_host_gtk.cpp
 * @brief Helper process of [gr.webview] on Linux: WebKitGTK (webkit2gtk-4.1, GTK3) with frame capture
 *
 * Same protocol as webview_host.mm (macOS): commands as lines on stdin (URL, FILE, HTML, JS, BACK, FORWARD,
 * RELOAD, SIZE, FPS, OUT, MOUSE, QUIT), replies on stdout (URL, TITLE, OUTLET, ERR) and BGRA frames in shared
 * memory (webview_shm.h). The page lives in a GtkOffscreenWindow (nothing shows on screen) and the frames come
 * from webkit_web_view_get_snapshot (premultiplied cairo ARGB32, that is, BGRA in little-endian).
 *
 * Usage: webview_host <width> <height> <shm_path> <fps>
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

// ----------------------------------------------------------------------------- comandos
void runJS(const char* js) {
    webkit_web_view_evaluate_javascript(gWeb, js, -1, nullptr, nullptr, nullptr, nullptr, nullptr);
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
            gtk_widget_set_size_request(GTK_WIDGET(gWeb), gViewW, gViewH);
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
    if (!value || !jsc_value_is_string(value)) return;
    gchar* s = jsc_value_to_string(value);
    const std::string line = oneLine(s ? s : "");
    g_free(s);
    if (line.rfind("OUTLET ", 0) == 0) writeOut(line);
}

void onLoadChanged(WebKitWebView* web, WebKitLoadEvent event, gpointer) {
    if (event != WEBKIT_LOAD_FINISHED) return;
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
    const std::string js = std::string(kBridgeJS) + GR_PARAMS_JS;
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

    const int fd = open(argv[3], O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) { std::perror("open shm"); return 1; }
    if (ftruncate(fd, static_cast<off_t>(GRAMSCI_WEBVIEW_SHM_BYTES)) != 0) { std::perror("ftruncate"); return 1; }
    void* base = mmap(nullptr, GRAMSCI_WEBVIEW_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (base == MAP_FAILED) { std::perror("mmap"); return 1; }
    gShm = static_cast<WebViewShmHeader*>(base);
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

    gtk_main();

    // a page stuck in a loop must not outlive the host
    webkit_web_view_terminate_web_process(gWeb);
    return 0;
}
