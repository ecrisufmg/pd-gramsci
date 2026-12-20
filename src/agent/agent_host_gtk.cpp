// gr_agent_host (Linux): helper process of [gr.agent]. Reads the object's messages on stdin, writes its own on
// stdout and shows the conversation in a native window (WebKitGTK, ui.html). Same behavior as the macOS and
// Windows hosts: closing the window only hides it, the window remembers its size and whether it stays above the
// others (window.json in the agent's folder), and the page never leaves ui.html.
//
//   gr_agent_host --dir <folder with ui.html, rules.json and system_prompt.txt>
//
// GR_AGENT_NO_WINDOW=1 never opens the window (used by the tests).

#include <glib-unix.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <signal.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <thread>

#include "agent_app.h"

namespace {

using gragent::json;

gragent::App* gApp = nullptr;
std::string gResources;
GtkWidget* gWindow = nullptr;
WebKitWebView* gWeb = nullptr;
bool gReady = false;     // the page has said "ready"
bool gNoWindow = false;

// what the window remembers between runs: its size and whether it stays above the others
struct Placement {
    int w = 560, h = 680;
    bool pinned = true;
} gPlace;

std::string placementFile() { return gragent::appHome() + "/window.json"; }

void loadPlacement() {
    std::string text;
    if (!gragent::readFile(placementFile(), text)) return;
    const json j = json::parse(text, nullptr, false);
    if (!j.is_object()) return;
    if (j.contains("width") && j["width"].is_number()) gPlace.w = std::max(360, j["width"].get<int>());
    if (j.contains("height") && j["height"].is_number()) gPlace.h = std::max(360, j["height"].get<int>());
    if (j.contains("pinned") && j["pinned"].is_boolean()) gPlace.pinned = j["pinned"].get<bool>();
}

void savePlacement() {
    if (gWindow && gtk_widget_get_visible(gWindow)) gtk_window_get_size(GTK_WINDOW(gWindow), &gPlace.w, &gPlace.h);
    const json j = {{"pinned", gPlace.pinned}, {"width", gPlace.w}, {"height", gPlace.h}};
    gragent::writeFile(placementFile(), j.dump(1));
}

void runJS(const std::string& js) {
    if (gWeb) webkit_web_view_evaluate_javascript(gWeb, js.c_str(), -1, nullptr, nullptr, nullptr, nullptr, nullptr);
}

void applyPin() {
    if (gWindow) gtk_window_set_keep_above(GTK_WINDOW(gWindow), gPlace.pinned);
    if (gReady)
        runJS(std::string("window.gragent && window.gragent.receive({type:'pin',pinned:") +
              (gPlace.pinned ? "true" : "false") + "})");
}

// ----------------------------------------------------------------------------- page
void onScriptMessage(WebKitUserContentManager*, WebKitJavascriptResult* result, gpointer) {
    JSCValue* value = webkit_javascript_result_get_js_value(result);
    if (!value || !jsc_value_is_string(value) || !gApp) return;
    gchar* s = jsc_value_to_string(value);
    const json m = json::parse(s ? s : "", nullptr, false);
    g_free(s);
    if (!m.is_object()) return;
    const std::string op = gragent::str(m, "op");
    if (op == "pin") {
        gPlace.pinned = !m.contains("value") || !m["value"].is_boolean() || m["value"].get<bool>();
        savePlacement();
        applyPin();
        return;
    }
    if (op == "ready") gReady = true;
    gApp->fromUi(m);
    if (op == "ready") applyPin();
}

// the page never leaves ui.html (links go through hooks.openUrl)
gboolean onDecidePolicy(WebKitWebView*, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type, gpointer) {
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
    WebKitNavigationAction* action =
        webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    const gchar* uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
    if (uri && g_str_has_prefix(uri, "about:")) webkit_policy_decision_use(decision);
    else webkit_policy_decision_ignore(decision);
    return TRUE;
}

// alert(), confirm() and prompt() would hang the page
gboolean onScriptDialog(WebKitWebView*, WebKitScriptDialog*, gpointer) { return TRUE; }

void build() {
    loadPlacement();
    gWindow = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(gWindow), "gr.agent");
    gtk_window_set_default_size(GTK_WINDOW(gWindow), gPlace.w, gPlace.h);
    gtk_window_set_position(GTK_WINDOW(gWindow), GTK_WIN_POS_CENTER);
    GdkGeometry min{};
    min.min_width = 360;
    min.min_height = 360;
    gtk_window_set_geometry_hints(GTK_WINDOW(gWindow), nullptr, &min, GDK_HINT_MIN_SIZE);

    WebKitUserContentManager* ucm = webkit_user_content_manager_new();
    g_signal_connect(ucm, "script-message-received::gragent", G_CALLBACK(onScriptMessage), nullptr);
    webkit_user_content_manager_register_script_message_handler(ucm, "gragent");
    gWeb = WEBKIT_WEB_VIEW(webkit_web_view_new_with_user_content_manager(ucm));
    g_object_unref(ucm);
    g_signal_connect(gWeb, "decide-policy", G_CALLBACK(onDecidePolicy), nullptr);
    g_signal_connect(gWeb, "script-dialog", G_CALLBACK(onScriptDialog), nullptr);
    gtk_container_add(GTK_CONTAINER(gWindow), GTK_WIDGET(gWeb));

    // closing only hides the window: the conversation goes on in the helper
    g_signal_connect(gWindow, "delete-event", G_CALLBACK(+[](GtkWidget* w, GdkEvent*, gpointer) -> gboolean {
        savePlacement();
        gtk_widget_hide(w);
        return TRUE;
    }), nullptr);
    // Ctrl+W closes, as in the other hosts
    g_signal_connect(gWindow, "key-press-event", G_CALLBACK(+[](GtkWidget* w, GdkEventKey* ev, gpointer) -> gboolean {
        if ((ev->state & GDK_CONTROL_MASK) && (ev->keyval == GDK_KEY_w || ev->keyval == GDK_KEY_W)) {
            savePlacement();
            gtk_widget_hide(w);
            return TRUE;
        }
        return FALSE;
    }), nullptr);

    std::string html;
    if (!gragent::readFile(gResources + "/ui.html", html)) html = "<p>ui.html not found</p>";
    webkit_web_view_load_html(gWeb, html.c_str(), "about:blank");
    applyPin();
}

void show() {
    if (gNoWindow) return;
    if (!gWindow) build();
    gtk_widget_show_all(gWindow);
    gtk_window_present(GTK_WINDOW(gWindow));
    gtk_widget_grab_focus(GTK_WIDGET(gWeb));
    if (gReady) runJS("window.gragent && window.gragent.focus()");
}

// runs fn on GTK's thread
template <class F>
void onMain(F fn) {
    auto* heap = new std::function<void()>(std::move(fn));
    g_idle_add(+[](gpointer p) -> gboolean {
        auto* f = static_cast<std::function<void()>*>(p);
        (*f)();
        delete f;
        return G_SOURCE_REMOVE;
    }, heap);
}

}  // namespace

int main(int argc, char** argv) {
    std::string dir;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--dir") dir = argv[i + 1];
    if (dir.empty()) {
        std::fprintf(stderr, "usage: gr_agent_host --dir <resources>\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    const char* quiet = std::getenv("GR_AGENT_NO_WINDOW");
    gNoWindow = quiet && *quiet && std::string(quiet) != "0";
    gResources = dir;

    g_set_prgname("gr.agent");
    gdk_set_allowed_backends("x11,*");   // X11 first (XWayland included): Wayland ignores "keep above" (the pin)
    if (!gNoWindow && !gtk_init_check(&argc, &argv)) {
        std::fprintf(stderr, "gr_agent_host: no graphical session (DISPLAY or WAYLAND_DISPLAY)\n");
        gNoWindow = true;
    }
    GMainLoop* loop = gNoWindow ? g_main_loop_new(nullptr, FALSE) : nullptr;

    static std::mutex outMutex;
    gragent::App::Hooks hooks;
    hooks.toPd = [](const std::vector<std::string>& fields) {
        const std::string line = gragent::encodeLine(fields);
        std::lock_guard<std::mutex> lk(outMutex);
        size_t done = 0;
        while (done < line.size()) {
            const ssize_t n = write(1, line.data() + done, line.size() - done);
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
    };
    hooks.toUi = [](const json& m) {
        std::string text = m.dump(-1, ' ', false, json::error_handler_t::replace);
        std::string patch = gragent::str(m, "type") == "snapshot" ? gragent::str(m, "patch") : std::string();
        onMain([text = std::move(text), patch = std::move(patch)] {
            if (!gReady) return;   // a snapshot is sent when the page is ready
            if (!patch.empty() && gWindow) gtk_window_set_title(GTK_WINDOW(gWindow), ("gr.agent - " + patch).c_str());
            runJS("window.gragent.receive(" + text + ")");
        });
    };
    hooks.openUrl = [](const std::string& url) {
        onMain([url] {
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return;
            GError* error = nullptr;
            if (!g_app_info_launch_default_for_uri(url.c_str(), nullptr, &error) && error) {
                std::fprintf(stderr, "gr_agent_host: %s\n", error->message);
            }
            if (error) g_error_free(error);
        });
    };
    hooks.showWindow = [] { onMain([] { show(); }); };
    gApp = new gragent::App(dir, hooks);

    // the object's messages; the helper ends with its standard input (Pd closed or crashed)
    std::thread([] {
        std::string pending;
        char buf[4096];
        for (;;) {
            const ssize_t n = read(0, buf, sizeof buf);
            if (n <= 0) break;
            pending.append(buf, static_cast<size_t>(n));
            size_t nl;
            bool quit = false;
            while (!quit && (nl = pending.find('\n')) != std::string::npos) {
                const auto fields = gragent::decodeLine(pending.substr(0, nl));
                pending.erase(0, nl + 1);
                if (!fields.empty() && fields[0] == "quit") quit = true;
                else gApp->fromPd(fields);
            }
            if (quit) break;
        }
        gApp->shutdown();   // also stops a running AI process
        _exit(0);
    }).detach();

    g_unix_signal_add(SIGTERM, +[](gpointer) -> gboolean {
        gApp->shutdown();
        _exit(0);
        return G_SOURCE_REMOVE;
    }, nullptr);

    if (loop) g_main_loop_run(loop);
    else gtk_main();
    return 0;
}
