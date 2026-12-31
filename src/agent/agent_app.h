// The application behind [gr.agent]: conversations, slash commands, requests to the AI and the
// creation of the patch. Independent of the window; gr_agent_host.py has the same behavior.
//
// Messages to the Pd object (see agent_protocol.h):
//   settings BACKEND MODEL TARGET LANG CHANGED     effective settings; CHANGED=1: chosen by the user
//   backends B1 B2 ...                             known AI backends (including config.json servers)
//   models BACKEND OK [M1 M2 ...]                  model list for BACKEND (OK is 1 or 0)
//   status idle|busy|ready|error TEXT
//   log ROLE TEXT | log clear                      append to or clear the object's compact log
//   apply REQ KIND NAME FILE OLDKIND OLDNAME CONNECTIONS ABSDIR LIBRARIES   create (or replace) a box
//   query REQ KIND NAME        remove REQ KIND NAME
//   describe REQ SCOPE NAME    annotate REQ SCOPE NAME FILE    unannotate REQ
//   fix REQ SCOPE NAME FILE    mark REQ TOKEN 0|1    (operations of FILE: agent_fix.h)
//   offer KIND NAME            open KIND NAME           reply TEXT
// Images pasted or dropped in the window travel between the page and this application only:
//   page: attach (id, data, thumb), detach (id); input and explain list the ids shown ("images")
//   app: attachments (list, blocked, rejected); draft (a request that was not sent, back to the prompt)
// They wait in private files of the settings folder and go with the next request to the AI.
// Messages from the Pd object:
//   (settings also carries WHERE: local, network, cloud or unknown; LIBS, the libraries setting; and
//   WORKBENCH, 1 or 0)
//   hello DIR FILE [HOST [INSTALLED]]   set KEY VALUE   models   input TEXT   show   stop   opened NAME   quit
//   applied REQ OK NAME ERRORS       state REQ FOUND CONTENT
//   description REQ OK TEXT ERROR    annotated REQ OK COUNT ERROR
//   fixed REQ OK ERROR ADDED         marked REQ OK
#pragma once

#include <condition_variable>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

#include <algorithm>

#include "agent_backends.h"
#include "agent_bench.h"
#include "agent_catalog.h"
#include "agent_security.h"
#include "agent_fix.h"
#include "agent_protocol.h"

namespace gragent {

inline bool readFile(const std::string& path, std::string& out) {
    std::ifstream f(os::path(path), std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

inline bool writeFile(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(os::path(tmp), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << text;
        if (!f.good()) return false;
    }
    return os::replaceFile(tmp, path);
}

inline void makeDirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i)
        if (i == path.size() || path[i] == '/') os::makeDir(path.substr(0, i));
}

inline bool fileExists(const std::string& path) { return os::fileExists(path); }

// the folder of config.json, the conversations and the working files
inline std::string appHome() {
    std::string h = os::getEnv("GR_AGENT_HOME");
#ifdef _WIN32
    h = win::forwardSlashes(h);
#endif
    return h.empty() ? os::homeDir() + "/.config/gr.agent" : h;
}

class App {
public:
    struct Hooks {
        std::function<void(const std::vector<std::string>&)> toPd;
        std::function<void(const json&)> toUi;
        std::function<void()> showWindow;
        std::function<void(const std::string&)> openUrl;   // a link of the safety notice
    };

    App(std::string resourceDir, Hooks hooks) : res_(std::move(resourceDir)), hooks_(std::move(hooks)) {
        home_ = appHome();
        for (const char* d : {"/work", "/sessions", "/backups"}) makeDirs(home_ + d);
        os::makePrivateDir(home_ + "/images");
        // images left behind by a helper that did not end properly
        sweep(home_ + "/images", "img-");
        sweep(home_ + "/work", "gragent-image-");
        std::string text;
        if (readFile(res_ + "/rules.json", text)) rules_ = json::parse(text, nullptr, false);
        if (!rules_.is_object()) rules_ = json::object();
        readFile(res_ + "/system_prompt.txt", system_);
        readFile(res_ + "/explain_prompt.txt", explainSystem_);
        risk_.load(rules_);
        unsafe_ = risk_.classes();
        for (const auto& w : splitWords(str(rules_, "reserved_names"))) reserved_.insert(w);
        for (std::string library : {"vanilla", "gramsci", "else"})
            if (readFile(res_ + "/catalog/" + library + ".json", text)) catalog_.load(library, text);
        loadConfig();
        loadTrust();
        loadSecurity();
        newConversationLocked();
    }

    ~App() { shutdown(); }

    void shutdown() {
        {
            // under the mutex askPd() waits with: otherwise the notification can be lost, and it waits 20 s
            std::lock_guard<std::mutex> lk(replyMutex_);
            quitting_ = true;
        }
        cancel_ = true;
        modelsCancel_ = true;
        replyCv_.notify_all();
        std::unique_ptr<std::thread> worker;
        {
            std::lock_guard<std::mutex> lk(workerMutex_);
            worker = std::move(worker_);
        }
        if (worker && worker->joinable()) worker->join();
        std::unique_ptr<std::thread> modelsWorker;
        {
            std::lock_guard<std::mutex> lk(modelsMutex_);
            modelsWorker = std::move(modelsWorker_);
        }
        if (modelsWorker && modelsWorker->joinable()) modelsWorker->join();
        std::lock_guard<std::recursive_mutex> lk(m_);
        for (const auto& a : attached_) os::removeFile(a.file);
        attached_.clear();
    }

    // ------------------------------------------------------------ from the Pd object
    void fromPd(const std::vector<std::string>& f) {
        const std::string& what = f[0];
        auto arg = [&](size_t i) { return i < f.size() ? f[i] : std::string(); };
        if (what == "applied" || what == "state" || what == "description" || what == "annotated" || what == "fixed" ||
            what == "marked") {
            std::lock_guard<std::mutex> lk(replyMutex_);
            replies_[std::atoi(arg(1).c_str())] = f;
            replyCv_.notify_all();
        } else if (what == "hello") {
            std::string b;
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                patchDir_ = arg(1);
                patchFile_ = arg(2);
                if (!arg(3).empty()) hostApp_ = arg(3);
                if (f.size() > 4) installed_ = splitWords(arg(4));
                loadSessions();
                sendSettings(false);
                sendBackends();
                replayLogLocked();
                b = settings_["backend"];
            }
            if (b == "claude" || b == "gemini") fetchModels();
        } else if (what == "set") {
            bool doFetch = false;
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                if (applySetting(arg(1), arg(2))) {
                    sendSettings(false);
                    snapshot();
                    doFetch = (arg(1) == "backend" && isInstantModelsBackend(settings_["backend"]));
                }
            }
            if (doFetch) fetchModels();
        } else if (what == "models") {
            fetchModels();
        } else if (what == "input") {
            input(arg(1));
        } else if (what == "show") {
            if (hooks_.showWindow) hooks_.showWindow();
        } else if (what == "stop") {
            input("/stop");
        } else if (what == "preferences") {
            openPreferences();
        } else if (what == "theme") {   // theme SURFACE WELL RAISED BORDER TEXT TEXTDIM ACCENT ONACCENT
            static const char* roles[] = {"surface", "well", "raised", "border", "text", "textDim", "accent", "onAccent"};
            std::lock_guard<std::recursive_mutex> lk(m_);
            theme_ = nullptr;
            if (f.size() >= 9) {
                theme_ = json::object();
                for (int i = 0; i < 8; ++i) theme_[roles[i]] = f[static_cast<size_t>(i) + 1];
            }
            ui({{"type", "theme"}, {"theme", theme_}});
        } else if (what == "opened") {
            ui({{"type", "offer"}, {"name", ""}});
        }
    }

    // ------------------------------------------------------------ from the window
    void fromUi(const json& m) {
        const std::string op = str(m, "op");
        if (op == "ready") {
            std::lock_guard<std::recursive_mutex> lk(m_);
            pageLanguages_.clear();
            const json& languages = member(m, "languages");
            if (languages.is_array())
                for (const auto& l : languages)
                    if (l.is_string()) pageLanguages_.push_back(l.get<std::string>());
            snapshot();
        } else if (op == "accept") {   // "send": also send the request that was waiting
            std::lock_guard<std::recursive_mutex> lk(m_);
            const std::string mode = str(m, "mode");
            if (SecurityPrefs::isMode(mode)) {
                loadSecurity();
                security_.mode = mode;
                security_.chosen = true;
                saveSecurity();
            }
            accept();
            const json& send = member(m, "send");
            release(send.is_boolean() && send.get<bool>());
        } else if (op == "link") {
            std::lock_guard<std::recursive_mutex> lk(m_);
            const std::string url = str(m, "url");
            const json links = member(member(locale(), "safety"), "more");   // only the notice's own links
            if (links.is_array())
                for (const auto& l : links)
                    if (l.is_array() && l.size() == 2 && l[1] == url && url.rfind("https://", 0) == 0 && hooks_.openUrl)
                        hooks_.openUrl(url);
        } else if (op == "attach") {
            std::lock_guard<std::recursive_mutex> lk(m_);
            attach(m);
        } else if (op == "detach") {
            std::lock_guard<std::recursive_mutex> lk(m_);
            detach(str(m, "id"));
        } else if (op == "input") {
            const std::string text = str(m, "text");
            std::lock_guard<std::recursive_mutex> lk(m_);
            const std::string word = text.substr(0, text.find(' '));
            if ((word.rfind("/", 0) != 0 || word == "/explain" || word == "/teachme") && !holdsAll(m, text)) return;
            fromWindow_ = true;
            input(text);
            fromWindow_ = false;
        } else if (op == "apply" || op == "discard") {
            command("/" + op, false);
        } else if (op == "preferences") {
            std::lock_guard<std::recursive_mutex> lk(m_);
            savePreferences(m);
        } else if (op == "explain") {
            std::lock_guard<std::recursive_mutex> lk(m_);
            if (holdsAll(m, "")) command("/explain");
        } else if (op == "new" || op == "open" || op == "stop") {   // buttons: not written in the conversation
            command("/" + op, false);
        } else if (op == "set") {
            bool doFetch = false;
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                if (applySetting(str(m, "key"), str(m, "value"))) {
                    sendSettings(true);
                    snapshot();
                    doFetch = (str(m, "key") == "backend" && isInstantModelsBackend(settings_["backend"]));
                }
            }
            if (doFetch) fetchModels();
        }
    }

    void input(std::string text) {
        while (!text.empty() && isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
        while (!text.empty() && isspace(static_cast<unsigned char>(text.front()))) text.erase(text.begin());
        if (text.empty()) return;
        if (text[0] == '/') {
            command(text);
            return;
        }
        std::lock_guard<std::recursive_mutex> lk(m_);
        if (busy_) {
            say("error", "A request is already running (/stop cancels it).");
            return;
        }
        if (!accepted()) {   // nothing is sent before the safety notice is accepted
            hold(text);
            return;
        }
        std::vector<Image> images;
        if (!takeImages(images, text)) return;
        add("user", images.empty() ? text : text + "\n" + imagesNote(images));
        if (str(conv(), "title").empty()) conv()["title"] = text.substr(0, utf8Cut(text, 48));
        save();
        start([this, text, images] { withImages(images, text, [&] { request(text, images); }); });
    }

private:
    // ------------------------------------------------------------ attached images
    struct Attachment {
        Image image;   // without the data, which is in the file
        std::string file, thumb;
    };

    // removes files named PREFIX<process>-... whose helper is gone, or too old
    static void sweep(const std::string& folder, const std::string& prefix) {
        for (const auto& name : os::listDir(folder)) {
            if (name.rfind(prefix, 0) != 0) continue;
            const unsigned pid = static_cast<unsigned>(std::strtoul(name.c_str() + prefix.size(), nullptr, 10));
            const std::string path = folder + "/" + name;
            if (pid == os::processId() || !os::processAlive(pid) || os::fileAge(path) > 86400) os::removeFile(path);
        }
    }

    void sendAttachments(const std::string& rejected = "") {
        json m = {{"type", "attachments"}, {"list", attachmentList()},
                  {"blocked", !imagesBlocked(config_, settings_["backend"]).empty()}};
        if (!rejected.empty()) m["rejected"] = rejected;
        ui(m);
    }

    json attachmentList() const {
        json list = json::array();
        for (const auto& a : attached_)
            list.push_back({{"id", a.image.id}, {"thumb", a.thumb}, {"label", describeImage(a.image)}});
        return list;
    }

    // an image pasted or dropped in the window: checked and kept in a private file until it is used
    void attach(const json& m) {
        Attachment a;
        a.image.id = str(m, "id");
        std::string problem;
        std::string data;
        const std::string encoded = str(m, "data");
        auto plain = [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '-'; };
        if (a.image.id.empty() || a.image.id.size() > 40 || !std::all_of(a.image.id.begin(), a.image.id.end(), plain)) return;
        for (const auto& other : attached_)
            if (other.image.id == a.image.id) return;
        if (attached_.size() >= kMaxImages)
            problem = "At most " + std::to_string(kMaxImages) + " images go with a request.";
        else if (encoded.size() > (kMaxImageBytes + 2) / 3 * 4)
            problem = "The image is too large.";
        else if (!base64Decode(encoded, data) || data.size() > kMaxImageBytes || !recognizeImage(data, a.image))
            problem = "Only PNG, JPEG, GIF and WebP images of up to " + std::to_string(kMaxImageSide) +
                      " pixels per side can be attached.";
        if (problem.empty()) {
            a.file = home_ + "/images/img-" + std::to_string(os::processId()) + "-" + std::to_string(nextImage_++) + "." +
                     a.image.ext;
            os::removeFile(a.file);
            if (!os::writePrivate(a.file, data)) problem = "Cannot write " + a.file;
        }
        if (!problem.empty()) {
            say("error", problem);
            sendAttachments(a.image.id);
            return;
        }
        // the miniature is only shown back by the page
        const std::string thumb = str(m, "thumb");
        for (const char* head : {"data:image/png;base64,", "data:image/jpeg;base64,"})
            if (thumb.size() <= kMaxThumbChars && thumb.rfind(head, 0) == 0 &&
                std::all_of(thumb.begin() + static_cast<long>(std::strlen(head)), thumb.end(),
                            [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '/' || c == '='; }))
                a.thumb = thumb;
        attached_.push_back(std::move(a));
        sendAttachments();
    }

    void detach(const std::string& id) {
        for (size_t i = 0; i < attached_.size(); ++i)
            if (attached_[i].image.id == id) {
                os::removeFile(attached_[i].file);
                attached_.erase(attached_.begin() + static_cast<long>(i));
                break;
            }
        sendAttachments();
    }

    void clearImages() {
        for (const auto& a : attached_) os::removeFile(a.file);
        attached_.clear();
        sendAttachments();
    }

    // nothing is sent: the request goes back to the prompt of the window
    void giveBack(const std::string& text) {
        if (!text.empty()) ui({{"type", "draft"}, {"text", text}});
        sendAttachments();
    }

    // every image the page shows with the request is here
    bool holdsAll(const json& m, const std::string& text) {
        const json& list = member(m, "images");
        if (!list.is_array()) return true;
        for (const auto& id : list) {
            bool found = false;
            for (const auto& a : attached_) found = found || (id.is_string() && id.get<std::string>() == a.image.id);
            if (!found) {
                say("error", "An image of this request is not attached any more: nothing was sent.");
                giveBack(text);
                return false;
            }
        }
        return true;
    }

    // the images that go with a request about to start; false if it must not be sent
    bool takeImages(std::vector<Image>& images, const std::string& text) {
        if (attached_.empty()) return true;
        const std::string why = imagesBlocked(config_, settings_["backend"]);
        if (!why.empty()) {
            say("error", "Nothing was sent: " + why + ". Choose another AI or remove the image.");
            giveBack(text);
            return false;
        }
        for (const auto& a : attached_) {
            Image image = a.image;
            Image check;
            if (!readFile(a.file, image.data) || image.data.size() > kMaxImageBytes || !recognizeImage(image.data, check)) {
                say("error", "An attached image can no longer be read and was removed: nothing was sent.");
                detach(image.id);
                giveBack(text);
                return false;
            }
            images.push_back(std::move(image));
        }
        return true;
    }

    // runs a request: its images are dropped once it succeeds, and stay if it fails
    void withImages(const std::vector<Image>& images, const std::string& text, const std::function<void()>& job) {
        try {
            job();
        } catch (...) {
            if (!images.empty()) {
                std::lock_guard<std::recursive_mutex> lk(m_);
                say("system", "The image is still attached.");
                giveBack(text);
            }
            throw;
        }
        if (images.empty()) return;
        std::lock_guard<std::recursive_mutex> lk(m_);
        for (const auto& image : images) detach(image.id);
    }
    static size_t utf8Cut(const std::string& s, size_t n) {
        if (s.size() <= n) return s.size();
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
        return n;
    }

    // ------------------------------------------------------------ settings and sessions
    void loadConfig() {
        std::string text;
        config_ = json::object();
        if (readFile(home_ + "/config.json", text)) {
            json c = json::parse(text, nullptr, false, true);
            if (c.is_object()) config_ = c;
            else configError_ = "config.json is not valid JSON and was ignored";
        }
        // the preset servers, replaced or completed by those of config.json
        json servers = member(rules_, "servers");
        const json& own = member(config_, "servers");
        if (own.is_object())
            for (auto it = own.begin(); it != own.end(); ++it) servers[it.key()] = it.value();
        config_["servers"] = servers.is_object() ? servers : json::object();
        for (const char* k : {"backend", "model", "target", "lang"}) settings_[k] = str(config_, k);
        settings_["backend"] = canonicalBackend(settings_["backend"]);
        std::string libs, ignored;
        if (!Catalog::change("default", str(config_, "libs", "default"), libs, ignored)) libs = "default";
        settings_["libs"] = libs;
        settings_["workbench"] = onOff(str(config_, "workbench", "on")) == "off" ? "off" : "on";
        if (settings_["backend"].empty()) settings_["backend"] = "claude";
        if (settings_["target"].empty()) settings_["target"] = "auto";
        if (settings_["lang"].empty()) settings_["lang"] = "auto";
    }

    std::vector<std::string> backends() const {
        std::vector<std::string> list;
        for (const auto& b : member(rules_, "backends"))
            if (b.is_string()) list.push_back(b.get<std::string>());
        const json& servers = member(config_, "servers");
        if (servers.is_object())
            for (auto it = servers.begin(); it != servers.end(); ++it)
                if (std::find(list.begin(), list.end(), it.key()) == list.end()) list.push_back(it.key());
        return list;
    }

    // ------------------------------------------------------------ security
    // read again before each request: the user may edit the file
    void loadSecurity() {
        std::lock_guard<std::recursive_mutex> lk(m_);
        std::string text;
        security_ = SecurityPrefs();
        if (!readFile(home_ + "/security.json", text)) {
            saveSecurity();
            return;
        }
        const json j = json::parse(text, nullptr, false, true);
        if (j.is_object()) security_.read(j);
        else configError_ = "security.json is not valid JSON: gr.agent asks before creating risky patches";
    }
    void saveSecurity() { writeFile(home_ + "/security.json", security_.file()); }

    json pendingInfo() {
        if (!pending_.is_object() || pending_.value("conversation", -1) != current_) return nullptr;
        return {{"mode", pending_["mode"]}, {"items", pending_["items"]}};
    }
    // tells the window and the object whether a patch waits for permission
    void sendPending() {
        const json info = pendingInfo();
        const json items = info.is_object() ? info["items"] : json::array();
        const std::string mode = info.is_object() ? str(info, "mode") : "";
        ui({{"type", "held"}, {"mode", mode}, {"items", items}});
        pd({"held", mode, std::to_string(items.size())});
    }
    void clearPending() {
        if (!pending_.is_object()) return;
        pending_ = nullptr;
        sendPending();
    }
    static json itemList(const std::vector<RiskItem>& items) {
        json out = json::array();
        for (const auto& i : items) out.push_back({{"kind", i.kind}, {"box", i.box}});
        return out;
    }
    std::string heldText(const std::vector<RiskItem>& items, const std::string& mode) {
        const json texts = member(locale(), "ui");
        std::string out = mode == "disarm"
                              ? str(texts, "heldDisarmed", "Created with these boxes blocked. It may work only in part until you activate them.")
                              : str(texts, "heldAsk", "Not created yet: this patch needs your permission.");
        for (const auto& i : items) out += "\n  " + i.box + "   (" + i.kind + ")";
        return out;
    }

    // ------------------------------------------------------------ preferences (the gear)
    void openPreferences() {
        std::lock_guard<std::recursive_mutex> lk(m_);
        wantPreferences_ = true;
        if (hooks_.showWindow) hooks_.showWindow();
        ui({{"type", "preferences"}});
    }

    // the defaults of every patch, as kept in config.json and security.json
    json preferences() {
        auto get = [&](const char* key, const char* fallback) {
            const std::string v = str(config_, key);
            return v.empty() ? std::string(fallback) : v;
        };
        return {{"backend", get("backend", "claude")}, {"model", get("model", "")}, {"target", get("target", "auto")},
                {"libs", get("libs", "default")}, {"workbench", get("workbench", "on")}, {"bench_source", get("bench_source", "auto")},
                {"bench_guide", get("bench_guide", "on")}, {"lang", get("lang", "auto")}, {"ui_lang", get("ui_lang", "")},
                {"security", security_.toJson()}, {"folder", home_}};
    }

    void savePreferences(const json& m) {
        const json& values = member(m, "values");
        json file = json::object();
        std::string text;
        if (readFile(home_ + "/config.json", text)) {
            file = json::parse(text, nullptr, false, true);
            if (!file.is_object()) {
                say("error", "config.json is not valid JSON: correct or remove it before saving preferences.");
                return;
            }
            backup(home_ + "/config.json");   // comments are not kept in the new file
        }
        bool changed = false;
        for (const char* key : {"backend", "model", "target", "libs", "workbench", "bench_source", "bench_guide", "lang", "ui_lang"}) {
            const auto v = values.find(key);
            if (v == values.end() || !v->is_string()) continue;
            const std::string value = v->get<std::string>(), before = str(preferences(), key);
            if (value == before) continue;
            const std::string k = key;
            if (k == "bench_source" && value != "auto" && value != "pulse" && value != "noise" && value != "tone" &&
                value != "mic" && value != "none") continue;
            if (k == "bench_guide" && onOff(value).empty()) continue;
            if ((k == "backend" || k == "target" || k == "libs" || k == "workbench" || k == "lang" || k == "model") &&
                !applySetting(k, value)) continue;
            if (value.empty()) {
                file.erase(k);
                config_.erase(k);
            } else {
                file[k] = value;
                config_[k] = value;
            }
            changed = true;
        }
        if (changed && !writeFile(home_ + "/config.json", file.dump(2) + "\n")) say("error", "cannot write " + home_ + "/config.json");
        const json& security = member(m, "security");
        if (security.is_object()) {
            loadSecurity();
            security_.read(security);
            security_.chosen = true;
            saveSecurity();
        }
        sendSettings(false);
        snapshot();
        say("system", "Preferences saved in " + home_ + " (config.json and security.json). An object with its own "
                      "@ settings keeps them.");
    }

    // ------------------------------------------------------------ the reply while it is written
    void progress(const std::string& verb, int secs, const Progress& p, const BackendCall& c) {
        pd({"status", "busy", formatProgress(verb, secs, p)});
        int boxes = 0;
        const std::string preview = p.text ? replyPreview(*p.text, boxes) : "";
        std::string thinking = p.thinking ? *p.thinking : "";
        if (thinking.size() > 400) {
            size_t from = thinking.size() - 400;
            while (from < thinking.size() && (static_cast<unsigned char>(thinking[from]) & 0xC0) == 0x80) ++from;
            thinking = thinking.substr(from);
        }
        ui({{"type", "live"}, {"backend", c.backend}, {"model", c.model}, {"seconds", secs}, {"tokens", p.tokens},
            {"exact", p.exact}, {"text", preview}, {"thinking", thinking}, {"boxes", boxes}});
    }

    // what the user has accepted, kept in the settings folder
    void loadTrust() {
        std::string text;
        trust_ = json::object();
        if (readFile(home_ + "/trust.json", text)) {
            json t = json::parse(text, nullptr, false);
            if (t.is_object()) trust_ = t;
        }
    }
    void saveTrust() { writeFile(home_ + "/trust.json", trust_.dump(1)); }

    int noticeVersion() {
        const json texts = locale();
        const json& safety = member(texts, "safety");
        return safety.contains("version") && safety["version"].is_number() ? safety["version"].get<int>() : 1;
    }
    bool accepted() {
        if (config_.contains("safety_accepted") && config_["safety_accepted"] == true) return true;
        return trust_.contains("safety") && trust_["safety"].is_number() && trust_["safety"].get<int>() >= noticeVersion();
    }
    void accept() {
        trust_["safety"] = noticeVersion();
        saveTrust();
        snapshot();
        pd({"status", "idle", "safety notice accepted"});
    }
    // A request made before the safety notice was accepted waits for the user's decision: the notice
    // shows it and offers to send it
    void hold(const std::string& line) {
        held_ = line;
        say("system", "Your request is waiting. Accept the safety notice in the window to send it "
                      "(or type /safety accept, then /send).");
        pd({"status", "idle", "waiting: accept the safety notice"});
        ui({{"type", "safety"}, {"held", held_}});
        if (hooks_.showWindow) hooks_.showWindow();
    }
    void release(bool send) {
        const std::string line = held_;
        held_.clear();
        if (send && !line.empty() && accepted()) input(line);
    }
    bool trusted(const std::string& backend) const {
        if (!member(rules_, "confirm_backends").contains(backend)) return true;
        for (const char* list : {"backends"})
            if (member(trust_, list).is_array())
                for (const auto& b : member(trust_, list))
                    if (b == backend) return true;
        return false;
    }

    // the texts of the window and of the safety notice, in the user's language if available
    json locale() {
        std::vector<std::string> available;
        for (const std::string& n : os::listDir(res_ + "/locales"))
            if (n.size() > 5 && n.compare(n.size() - 5, 5, ".json") == 0) available.push_back(n.substr(0, n.size() - 5));
        std::sort(available.begin(), available.end());
        auto lower = [](std::string s) {
            for (char& c : s) c = c == '_' ? '-' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
            return s;
        };
        std::vector<std::string> wanted{chosenLanguage_, str(config_, "ui_lang")};
        wanted.insert(wanted.end(), pageLanguages_.begin(), pageLanguages_.end());
        std::string found = "en";
        for (const auto& w : wanted) {
            if (w.empty()) continue;
            const std::string full = lower(w), base = full.substr(0, full.find('-'));
            std::string match;
            for (const auto& a : available) {
                if (lower(a) == full) { match = a; break; }
                if (match.empty() && lower(a).substr(0, lower(a).find('-')) == base) match = a;
            }
            if (!match.empty()) { found = match; break; }
        }
        std::string text;
        json result = json::object();
        if (readFile(res_ + "/locales/" + found + ".json", text)) result = json::parse(text, nullptr, false);
        return result.is_object() ? result : json::object();
    }

    // the texts in the language the AI says it wrote in, if available; else those of the user
    json localeFor(const std::string& code) {
        const std::string saved = chosenLanguage_;
        if (!code.empty() && code.size() < 12) chosenLanguage_ = code;
        const json result = locale();
        chosenLanguage_ = saved;
        return result;
    }

    std::string noticeText() {
        const json l = locale();
        const json& safety = member(l, "safety");
        std::string out = str(safety, "title") + "\n\n" + str(safety, "intro") + "\n";
        const json& points = member(safety, "points");
        if (points.is_array())
            for (const auto& p : points)
                if (p.is_array() && p.size() == 2) out += "\n- " + p[0].get<std::string>() + ": " + p[1].get<std::string>();
        out += "\n";
        const json& more = member(safety, "more");
        if (more.is_array())
            for (const auto& m : more)
                if (m.is_array() && m.size() == 2) out += "\n" + m[0].get<std::string>() + ": " + m[1].get<std::string>();
        return out;
    }

    bool listed(const char* key, const std::string& v) const {
        for (const auto& item : member(rules_, key))
            if (item.is_string() && item.get<std::string>() == v) return true;
        return false;
    }

    bool applySetting(const std::string& key, std::string value) {
        if (key == "backend") {
            value = canonicalBackend(value);
            const auto known = backends();
            if (std::find(known.begin(), known.end(), value) == known.end()) { say("error", "Unknown backend: " + value); return false; }
            if (value != settings_["backend"]) {
                settings_["model"] = value == str(config_, "backend") ? str(config_, "model") : "";
                models_.clear();
            }
        } else if (key == "target") {
            if (!listed("targets", value)) { say("error", "Target must be auto, subpatch or abstraction."); return false; }
        } else if (key == "model") {
            if (value == "default") value.clear();
        } else if (key == "lang") {
            if (value.empty()) value = "auto";
        } else if (key == "workbench") {
            value = onOff(value);
            if (value.empty()) { say("error", "Use /workbench on or off."); return false; }
        } else if (key == "libs") {
            std::string result, error;
            if (!Catalog::change(settings_["libs"], value.empty() ? "default" : value, result, error)) { say("error", error); return false; }
            value = result;
        } else {
            return false;
        }
        settings_[key] = value;
        return true;
    }

    std::string place() { return placeFor(config_, settings_["backend"], settings_["model"]); }

    void sendSettings(bool changed) {
        pd({"settings", settings_["backend"], settings_["model"], settings_["target"], settings_["lang"], changed ? "1" : "0",
            place(), settings_["libs"], settings_["workbench"] == "on" ? "1" : "0"});
    }

    // "on", "off" or "" for something else
    static std::string onOff(const std::string& v) {
        if (v == "on" || v == "1" || v == "true") return "on";
        if (v == "off" || v == "0" || v == "false") return "off";
        return "";
    }

    // the box of the patch that stands for an object of a conversation: its workbench, if it has one
    static std::string boxKind(const json& o) { return str(o, "bench").empty() ? str(o, "kind") : std::string("subpatch"); }
    static std::string boxName(const json& o) { return str(o, str(o, "bench").empty() ? "name" : "bench"); }

    // ------------------------------------------------------------ libraries
    bool installed(const std::string& library) const {
        return std::find(installed_.begin(), installed_.end(), library) != installed_.end();
    }

    // those of the setting that are installed; with `every`, all the installed ones
    std::vector<std::string> activeLibs(bool every = false) const {
        std::vector<std::string> out;
        const auto it = settings_.find("libs");
        for (const auto& l : Catalog::parse(every || it == settings_.end() ? "default" : it->second))
            if (installed(l)) out.push_back(l);
        return out;
    }

    static std::string joined(const std::vector<std::string>& list, const char* separator = ", ") {
        std::string out;
        for (const auto& v : list) out += (out.empty() ? "" : separator) + v;
        return out;
    }

    std::string librariesText() {
        const auto active = activeLibs();
        std::string out = "Libraries: " + settings_["libs"] + " (" + (active.empty() ? std::string("Pure Data Vanilla only") : "vanilla, " + joined(active)) + ")";
        for (const auto& l : Catalog::parse(settings_["libs"]))
            if (!installed(l)) out += "\n" + l + " is not installed (Help > Find externals > " + l + ").";
        return out;
    }

    // the names of the object boxes of a .pd text
    static std::vector<std::string> fileClasses(const std::string& content) {
        std::vector<std::string> out;
        std::istringstream lines(content);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.rfind("#X obj ", 0) != 0) continue;
            auto w = splitWords(line);
            if (w.size() < 5) continue;
            std::string name = w[4];
            while (!name.empty() && (name.back() == ';' || name.back() == ',')) name.pop_back();
            out.push_back(name);
        }
        return out;
    }

    // a name no active library, vanilla or file beside the patch accounts for
    bool unknownObject(const std::string& name, const std::vector<std::string>& libs, const std::string& context) {
        if (catalog_.isVanilla(name) || !catalog_.libraryOf(name, libs).empty()) return false;
        if (name.find('$') != std::string::npos || isdigit(static_cast<unsigned char>(name[0])) || name[0] == '-') return false;
        if (context.find(name) != std::string::npos) return false;   // the user's own, or already in the object
        std::lock_guard<std::recursive_mutex> lk(m_);
        return !fileExists(patchDir_ + "/" + name + ".pd") && !fileExists(abstractionDir() + "/" + name + ".pd");
    }

    // the libraries the boxes of a reply come from
    std::vector<std::string> librariesUsed(const std::vector<std::string>& names) const {
        std::set<std::string> found;
        for (const auto& n : names) {
            if (catalog_.isVanilla(n)) continue;
            const std::string l = catalog_.libraryOf(n, activeLibs(true));
            if (!l.empty()) found.insert(l);
        }
        return {found.begin(), found.end()};
    }

    static std::vector<std::string> declareFlags(const std::vector<std::string>& libs) {
        std::vector<std::string> flags;
        for (const auto& l : libs) {
            flags.insert(flags.end(), {"-path", l});
            if (l == "else") flags.insert(flags.end(), {"-lib", l});
        }
        return flags;
    }

    void sendBackends() {
        std::vector<std::string> msg{"backends"};
        for (const auto& b : backends()) msg.push_back(b);
        pd(msg);
    }

    void sendModels(const std::string& backend, bool ok, const std::vector<std::string>& list) {
        std::vector<std::string> msg{"models", backend, ok ? "1" : "0"};
        msg.insert(msg.end(), list.begin(), list.end());
        pd(msg);
    }

    static bool isInstantModelsBackend(const std::string& b) {
        return b == "claude" || b == "gemini" || b == "command";
    }

    void fetchModels() {
        BackendCall c = call();
        c.timeout = 10;
        if (isInstantModelsBackend(c.backend)) {
            const auto all = listModels(c, modelsCancel_);
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                if (settings_["backend"] == c.backend) models_ = all;
            }
            ui({{"type", "models"}, {"models", all}});
            sendModels(c.backend, true, all);
            return;
        }
        std::lock_guard<std::mutex> lk(modelsMutex_);
        modelsCancel_ = true;
        if (modelsWorker_ && modelsWorker_->joinable()) modelsWorker_->join();
        if (quitting_) return;
        modelsCancel_ = false;
        modelsWorker_ = std::make_unique<std::thread>([this, c] {
            std::vector<std::string> all;
            bool ok = true;
            try {
                all = listModels(c, modelsCancel_);
            } catch (const Cancelled&) {
                return;
            } catch (const std::exception&) {
                ok = false;
            }
            if (modelsCancel_ || quitting_) return;
            bool current = false;
            {
                std::lock_guard<std::recursive_mutex> l(m_);
                current = (settings_["backend"] == c.backend);
                if (current && ok) models_ = all;
            }
            if (!current) return;
            if (ok) ui({{"type", "models"}, {"models", all}});
            sendModels(c.backend, ok, all);
        });
    }

    // no folder of its own: unsaved patches, and help patches (they sit in the externals folder)
    bool untitled() const {
        const bool help = patchFile_.size() > 8 && patchFile_.compare(patchFile_.size() - 8, 8, "-help.pd") == 0;
        return patchDir_.empty() || help || patchFile_.rfind("Untitled", 0) == 0;
    }

    std::string sessionPath() const {
        uint64_t h = 1469598103934665603ull;
        for (unsigned char c : patchDir_ + "/" + patchFile_) h = (h ^ c) * 1099511628211ull;
        char name[32];
        std::snprintf(name, sizeof name, "%016llx.json", static_cast<unsigned long long>(h));
        return home_ + "/sessions/" + name;
    }

    void loadSessions() {
        if (untitled()) return;
        std::string text;
        if (!readFile(sessionPath(), text)) return;
        const json s = json::parse(text, nullptr, false);
        if (!s.is_object() || !s.contains("conversations") || !s["conversations"].is_array() || s["conversations"].empty()) return;
        conversations_ = s["conversations"];
        const int n = static_cast<int>(conversations_.size());
        current_ = std::clamp(s.value("current", n - 1), 0, n - 1);
    }

    void save() {
        if (untitled()) return;
        const json s = {{"patch", patchDir_ + "/" + patchFile_}, {"current", current_}, {"conversations", conversations_}};
        writeFile(sessionPath(), s.dump(1, ' ', false, json::error_handler_t::replace));
    }

    json& conv() { return conversations_[static_cast<size_t>(current_)]; }

    void newConversationLocked() {
        if (!conversations_.empty() && conversations_.back()["messages"].empty()) {
            current_ = static_cast<int>(conversations_.size()) - 1;
            return;
        }
        conversations_.push_back({{"title", ""}, {"messages", json::array()}, {"object", nullptr}, {"undo", json::array()}});
        current_ = static_cast<int>(conversations_.size()) - 1;
    }

    // ------------------------------------------------------------ output
    void pd(const std::vector<std::string>& fields) {
        if (hooks_.toPd) hooks_.toPd(fields);
    }

    void ui(const json& m) {
        if (hooks_.toUi) hooks_.toUi(m);
    }

    void sendLog(const std::string& role, const std::string& text) {
        pd({"log", role, clip(text, 4000)});
    }

    void replayLogLocked() {
        pd({"log", "clear"});
        const json& msgs = conv()["messages"];
        const size_t n = msgs.size();
        const size_t from = n > 12 ? n - 12 : 0;
        for (size_t i = from; i < n; ++i)
            sendLog(str(msgs[i], "role"), str(msgs[i], "text"));
    }

    // a message of the conversation, kept and shown
    void add(const std::string& role, const std::string& text) {
        std::lock_guard<std::recursive_mutex> lk(m_);
        conv()["messages"].push_back({{"role", role}, {"text", text}});
        ui({{"type", "msg"}, {"role", role}, {"text", text}});
        sendLog(role, text);
    }

    // a notice of the application: shown, not kept
    void say(const std::string& role, const std::string& text) {
        ui({{"type", "msg"}, {"role", role}, {"text", text}});
        sendLog(role, text);
        if (role == "error") pd({"status", "error", text});
    }

    void snapshot() {
        std::lock_guard<std::recursive_mutex> lk(m_);
        json offer = nullptr;
        if (conv()["object"].is_object())
            offer = {{"kind", boxKind(conv()["object"])}, {"name", boxName(conv()["object"])}};
        json commands = member(rules_, "commands");
        std::vector<std::string> modelsList = models_;
        if (modelsList.empty() && (settings_["backend"] == "claude" || settings_["backend"] == "gemini")) {
            modelsList = listModels(call(), modelsCancel_);
        }
        ui({{"type", "snapshot"}, {"installed", installed_}, {"settings", settings_}, {"messages", conv()["messages"]}, {"busy", busy_.load()},
            {"object", offer}, {"backends", backends()}, {"models", modelsList}, {"targets", member(rules_, "targets")},
            {"commands", commands}, {"patch", patchFile_}, {"conversation", current_}, {"theme", theme_},
            {"where", place()}, {"locale", locale()}, {"accepted", accepted()}, {"held", held_},
            {"attachments", attachmentList()}, {"preferences", preferences()}, {"openPreferences", wantPreferences_},
            {"pending", pendingInfo()}, {"blocked", !imagesBlocked(config_, settings_["backend"]).empty()}});
        wantPreferences_ = false;
        if (!configError_.empty()) say("error", configError_);
    }

    void status(const std::string& state, const std::string& text) {
        pd({"status", state, text});
        ui({{"type", "busy"}, {"busy", state == "busy"}, {"text", text}});
        // the window shows the steps of the answer under the request
        if (state != "busy") ui({{"type", "live"}, {"end", true}});
        else {
            std::lock_guard<std::recursive_mutex> lk(m_);
            ui({{"type", "live"}, {"step", text}, {"backend", settings_["backend"]}, {"model", settings_["model"]}});
        }
    }

    // ------------------------------------------------------------ worker
    void start(std::function<void()> job) {
        std::lock_guard<std::mutex> lk(workerMutex_);
        if (worker_ && worker_->joinable()) worker_->join();
        busy_ = true;
        cancel_ = false;
        worker_ = std::make_unique<std::thread>([this, job] {
            final_ = {"idle", ""};
            try {
                job();
            } catch (const Cancelled&) {
                done("idle", "cancelled");
                say("system", "Cancelled.");
            } catch (const std::exception& e) {
                done("error", e.what());
                add("error", e.what());
            }
            const auto last = final_;
            {
                // last use of m_: whoever sees busy_ false under m_ may join this thread
                std::lock_guard<std::recursive_mutex> l(m_);
                save();
                busy_ = false;
            }
            // announced only now, so that the next request is accepted
            status(last.first, last.second);
        });
    }

    // the status shown when the running job is over
    void done(const std::string& state, const std::string& text) { final_ = {state, text}; }

    // sends a request to the Pd object and waits for its answer
    std::vector<std::string> askPd(std::vector<std::string> fields) {
        const int req = nextRequest_++;
        fields.insert(fields.begin() + 1, std::to_string(req));
        pd(fields);
        std::unique_lock<std::mutex> lk(replyMutex_);
        if (!replyCv_.wait_for(lk, std::chrono::seconds(20), [&] { return replies_.count(req) || quitting_.load(); }) || quitting_)
            throw BackendError("Pure Data did not answer");
        auto r = replies_[req];
        replies_.erase(req);
        return r;
    }

    std::string defaultAbsDir() const {
        std::string d = os::getEnv("GR_AGENT_ABS_DIR");
        if (d.empty()) d = str(config_, "abstractions_dir");
#ifdef _WIN32
        d = win::forwardSlashes(d);
#endif
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        if (!d.empty()) return d;
        return os::homeDir() + "/Documents/" + (hostApp_ == "plugdata" ? "plugdata" : "Pd") + "/gr_agent";
    }

    std::string abstractionDir() const { return untitled() ? defaultAbsDir() : patchDir_; }

    static std::string formatProgress(const std::string& verb, int secs, const Progress& p) {
        if (p.tokens > 0) return verb + " " + (p.exact ? "" : "~") + std::to_string(p.tokens) + " tok";
        if (secs >= 1) return verb + " " + std::to_string(secs) + " s";
        return verb;
    }

    // the box made by this conversation, if it is still in the patch
    json currentObject(std::string& content, std::string& helpContent) {
        json object;
        std::string absDir;
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            object = conv()["object"];
            absDir = str(object, "dir", abstractionDir());
        }
        if (!object.is_object()) return nullptr;
        const std::string kind = str(object, "kind"), name = str(object, "name");
        const auto r = askPd({"query", boxKind(object), boxName(object)});
        if (r.size() < 3 || r[2] != "1") return nullptr;
        if (kind == "abstraction") {
            if (!readFile(absDir + "/" + name + ".pd", content)) return nullptr;
            readFile(absDir + "/" + name + "-help.pd", helpContent);
            if (!str(object, "bench").empty() && r.size() > 3) object["bench_content"] = r[3];
        } else if (r.size() > 3) {
            content = r[3];
        }
        return object;
    }

    std::string buildPrompt(const std::string& text, const json& object, const std::string& content,
                            const std::vector<Image>& images) {
        std::lock_guard<std::recursive_mutex> lk(m_);
        std::string p = "<session>\n";
        if (!untitled()) {
            p += "patch saved to disk: yes\nabstractions folder: next to the patch\n";
        } else {
            p += "patch saved to disk: no\nabstractions folder: " + abstractionDir() +
                 " (automatic: abstractions are available even before saving the patch)\n";
        }
        p += "requested target: " + settings_["target"] + "\n";
        p += "workbench: " + settings_["workbench"] + "\n";
        p += "libraries: " + (activeLibs().empty() ? std::string("Pure Data Vanilla only") : "vanilla, " + joined(activeLibs())) + "\n";
        p += "language: " + (settings_["lang"] == "auto" ? std::string("the one the user writes in, unless the request asks for another")
                                                          : settings_["lang"]) + "\n";
        if (object.is_object())
            p += "object of this conversation: " + str(object, "kind") + " '" + str(object, "name") + "' (current content below)\n";
        else
            p += "object of this conversation: none yet\n";
        p += "</session>\n";
        if (object.is_object()) {
            p += "<current_content>\n" + content.substr(0, utf8Cut(content, 60000)) + "</current_content>\n";
            const json& bench = member(conv(), "bench");
            if (settings_["workbench"] == "on" && bench.is_object() && !bench.empty())
                p += "<current_workbench>\n" + bench.dump() + "\n</current_workbench>\n";
        }
        const json& messages = conv()["messages"];
        const size_t n = messages.size();
        if (n > 1) {
            p += "<conversation>\n";
            // the last message is the request itself
            for (size_t i = n > 13 ? n - 13 : 0; i + 1 < n; ++i) {
                const std::string t = str(messages[i], "text");
                p += str(messages[i], "role") + ": " + t.substr(0, utf8Cut(t, 2000)) + "\n";
            }
            p += "</conversation>\n";
        }
        p += imagesPrompt(images) + "<request>\n" + text + "\n</request>\n";
        return p;
    }

    BackendCall call() {
        std::lock_guard<std::recursive_mutex> lk(m_);
        BackendCall c;
        c.backend = settings_["backend"];
        c.model = settings_["model"];
        c.system = system_ + catalog_.section(activeLibs());
        c.workDir = home_ + "/work";
        c.config = config_;
        c.timeout = config_.contains("timeout") && config_["timeout"].is_number() ? config_["timeout"].get<int>() : 600;
        return c;
    }

    void request(const std::string& text, const std::vector<Image>& images) {
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            checkTrusted();
        }
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            clearPending();
        }
        loadSecurity();
        status("busy", "reading the patch");
        std::string content, helpContent;
        const json object = currentObject(content, helpContent);
        BackendCall c = call();
        c.images = images;
        std::string base = buildPrompt(text, object, content, images);
        {
            json explained;
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                explained = member(conv(), "explained");
            }
            if (!object.is_object() && explained.is_object() && explained.contains("scope")) {
                const auto r = askPd({"describe", str(explained, "scope"), str(explained, "name")});
                if (r.size() > 3 && r[2] == "1") base = "<patch>\n" + r[3].substr(0, utf8Cut(r[3], 60000)) + "</patch>\n" + base;
            }
        }
        std::vector<std::string> libs;
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            libs = activeLibs();
            for (const auto& l : Catalog::parse(settings_["libs"]))
                if (!installed(l) && warned_.insert(l).second)
                    say("system", l + " is not installed: it is left out (Help > Find externals > " + l + ").");
        }
        // documentation of what is named in the request or already in the object or patch
        std::vector<std::string> wanted = catalog_.mentioned(text, libs);
        for (const auto& n : fileClasses(content)) wanted.push_back(n);
        if (base.rfind("<patch>", 0) == 0)
            for (const auto& n : Catalog::describedClasses(base)) wanted.push_back(n);
        std::set<std::string> sent;
        std::string docs = catalog_.cards(wanted, libs, sent);
        auto prompt = [&](const std::string& after) {
            return (docs.empty() ? "" : "<object_docs>\n" + docs + "</object_docs>\n") + base + after;
        };
        c.prompt = prompt("");
        json target = object;
        int asked = 0;
        bool checked = false;
        for (int attempt = 0;;) {
            const std::string verb = attempt ? "patching (fix)..." : "patching...";
            status("busy", verb);
            const auto begin = std::chrono::steady_clock::now();
            auto last = begin;
            const std::string reply = askBackend(c, cancel_, [&](const Progress& p) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::milliseconds(250)) return;
                last = now;
                const int secs = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - begin).count());
                progress(verb, secs, p, c);
            });
            json spec = extractJson(reply);
            if (spec.is_null()) {   // plain text: show it
                add("assistant", reply);
                done("idle", "answered");
                pd({"reply", reply});
                return;
            }
            const std::string message = str(spec, "reply");
            if (str(spec, "action") == "need") {   // documentation of some objects, then the patch
                if (++asked > 2) throw BackendError("the AI keeps asking for documentation and sends no patch");
                std::vector<std::string> names, missing;
                const json& list = member(spec, "objects");
                if (list.is_array() && asked == 1)
                    for (const auto& n : list)
                        if (n.is_string() && names.size() < kMaxCards) names.push_back(n.get<std::string>());
                for (const auto& n : names)
                    if (catalog_.libraryOf(n, libs).empty() && !catalog_.isVanilla(n)) missing.push_back(n);
                if (!names.empty()) status("busy", "reading the docs: " + joined(names));
                docs += catalog_.cards(names, libs, sent);
                std::string note;
                if (asked > 1) note = "No more documentation can be sent: send the complete patch now.\n";
                else if (!missing.empty()) note = "Not available in the active libraries: " + joined(missing) + "\n";
                c.prompt = prompt(note.empty() ? "" : "<check>\n" + note + "</check>\n");
                continue;
            }
            if (str(spec, "action", spec.contains("patch") ? "create" : "none") != "create") {
                add("assistant", message.empty() ? reply : message);
                done("idle", "answered");
                pd({"reply", message});
                return;
            }
            std::string problem;
            try {
                if (!spec.contains("patch")) throw SpecError("no 'patch' in the reply");
                checkPatch(spec["patch"]);
                std::lock_guard<std::recursive_mutex> lk(m_);
                if (settings_["workbench"] == "on") {
                    // what a modification leaves out stays as it was
                    const json& before = member(conv(), "bench");
                    const bool replaces = !(spec.contains("new_object") && spec["new_object"] == true) && target.is_object();
                    if (replaces && before.is_object())
                        for (const char* k : {"controls", "test_source", "guide"})
                            if (!spec.contains(k) && before.contains(k)) spec[k] = before[k];
                    spec["bench"] = checkBench(spec, spec["patch"]);
                    const std::string source = str(config_, "bench_source", "auto");
                    if (source != "auto") spec["bench"]["test_source"] = source;
                    if (str(config_, "bench_guide") == "off") spec["bench"]["guide"] = json::array();
                }
            } catch (const std::exception& e) {
                problem = e.what();
            }
            if (!problem.empty()) {
                if (attempt >= 2) throw BackendError("invalid patch description: " + problem);
                c.prompt = prompt("<previous_reply>\n" + spec.dump() + "\n</previous_reply>\n<errors>\n" + problem + "\n</errors>\n");
                ++attempt;
                continue;
            }
            if (!checked) {   // before anything is created: names that do not exist, objects used blind
                std::vector<std::string> names, unknown, blind;
                Catalog::classes(spec["patch"], names);
                const auto before = fileClasses(content);
                for (const auto& n : names) {
                    if (unknownObject(n, libs, text + "\n" + content + "\n" + base)) unknown.push_back(n);
                    const std::string l = catalog_.isVanilla(n) ? "" : catalog_.libraryOf(n, libs);
                    if (!l.empty() && std::find(before.begin(), before.end(), n) == before.end()) {
                        const std::string more = catalog_.cards({n}, libs, sent);
                        if (!more.empty()) { blind.push_back(n); docs += more; }
                    }
                }
                if (!unknown.empty() || !blind.empty()) {
                    checked = true;
                    std::string note;
                    if (!unknown.empty())
                        note += "Not found in vanilla, in the active libraries or beside the patch: " + joined(unknown) +
                                ". Replace them.\n";
                    if (!blind.empty())
                        note += "You used these objects without their documentation: " + joined(blind) +
                                ". Check them against <object_docs>.\n";
                    status("busy", "checking " + joined(unknown.empty() ? blind : unknown));
                    c.prompt = prompt("<previous_reply>\n" + spec.dump() + "\n</previous_reply>\n<check>\n" + note +
                                      "Send the complete patch again.\n</check>\n");
                    continue;
                }
            }
            std::vector<RiskItem> risky;
            SecurityPrefs prefs;
            std::string blockedWord;
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                prefs = security_;
                blockedWord = str(member(locale(), "bench"), "blocked", "BLOCKED");
            }
            riskyItems(spec["patch"], risk_, prefs, risky);
            if (!risky.empty()) {
                const std::string mode = prefs.mode == "disarm" ? "disarm" : "ask";
                json waiting = {{"spec", spec}, {"target", target}, {"content", content}, {"help", helpContent},
                                {"mode", mode}, {"items", itemList(risky)}};
                const std::string notice = heldText(risky, mode);
                if (mode == "disarm") {   // created now, without what needs permission
                    json safe = spec;
                    safe["patch"] = disarm(spec["patch"], risk_, prefs, blockedWord);
                    const Result r = materialize(safe, target, content, helpContent, attempt == 0);
                    say("warning", notice);
                    report(message, r);
                } else {
                    say("warning", notice);
                    add("assistant", message);
                    done("ready", "waiting for your permission");
                    pd({"reply", notice});
                }
                {
                    std::lock_guard<std::recursive_mutex> lk(m_);
                    waiting["conversation"] = current_;
                    pending_ = std::move(waiting);
                    sendPending();
                }
                return;
            }
            const Result r = materialize(spec, target, content, helpContent, attempt == 0);
            if (!r.errors.empty() && attempt < 2) {
                target = {{"kind", r.kind}, {"name", r.name}};
                if (!r.bench.empty()) target["bench"] = r.bench;
                if (!r.dir.empty()) target["dir"] = r.dir;
                content = r.content;
                c.prompt = prompt("<previous_reply>\n" + spec.dump() + "\n</previous_reply>\n<errors>\nThe object '" + r.name +
                                  "' was created, but Pure Data reported:\n" + r.errors + "\n</errors>\n");
                ++attempt;
                continue;
            }
            report(message, r);
            return;
        }
    }

    struct Result {
        std::string kind, name, dir, errors, content, note, bench;
    };

    void report(const std::string& message, const Result& r) {
        if (!message.empty()) add("assistant", message);
        std::string note = r.note.empty() ? "" : r.note + "\n";
        if (r.bench.empty())
            note += std::string(r.kind == "abstraction" ? "Abstraction" : "Subpatch") + " [" +
                    (r.kind == "abstraction" ? "" : "pd ") + r.name + "] is in the patch.";
        else
            note += "Workbench [pd " + r.bench + "] is in the patch, with " +
                    (r.kind == "abstraction" ? "the abstraction [" + r.name + "]" : std::string("[pd core]")) +
                    " inside. Its sound starts muted.";
        if (r.kind == "abstraction") {
            const std::string where = (!r.dir.empty() && r.dir != patchDir_) ? r.dir + "/" : "";
            note += " Files: " + where + r.name + ".pd and " + r.name + "-help.pd.";
        }
        say("system", note);
        if (!r.errors.empty()) add("error", "It still has problems:\n" + r.errors);
        done(r.errors.empty() ? "ready" : "error", r.errors.empty() ? r.name + " is ready" : r.name + " has errors");
        const std::string offerKind = r.bench.empty() ? r.kind : "subpatch", offerName = r.bench.empty() ? r.name : r.bench;
        ui({{"type", "offer"}, {"name", offerName}, {"kind", offerKind}});
        pd({"offer", offerKind, offerName});
        pd({"reply", message.empty() ? note : message});
    }

    // copies a file that is about to be overwritten to the backup folder
    void backup(const std::string& path) {
        std::string text;
        if (!readFile(path, text)) return;
        const size_t slash = path.find_last_of('/');
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&now));
        writeFile(home_ + "/backups/" + stamp + "-" + std::to_string(nextRequest_++) + "-" + path.substr(slash + 1), text);
    }

    bool nameTaken(const std::string& name, const std::string& dir) const {
        return reserved_.count(name) || !catalog_.libraryOf(name, activeLibs(true)).empty() || fileExists(dir + "/" + name + ".pd") ||
               fileExists(dir + "/" + name + "-help.pd") || fileExists(dir + "/" + name + ".pd_lua");
    }

    // writes the files and asks the object to create the box
    Result materialize(const json& spec, const json& old, const std::string& oldContent, const std::string& oldHelp,
                       bool recordUndo) {
        Result r;
        const json help = spec.contains("help") ? spec["help"] : json::object();
        std::string target, baseDir;
        bool workbench, vanilla;
        BenchTexts texts;
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            target = settings_["target"];
            baseDir = abstractionDir();
            workbench = spec.contains("bench");
            const auto libs = activeLibs();
            vanilla = std::find(libs.begin(), libs.end(), "gramsci") == libs.end();
            if (workbench) texts = BenchTexts::of(localeFor(str(spec, "language")));
        }
        r.kind = target != "auto" ? target : str(spec, "kind", "subpatch");
        if (r.kind != "abstraction") r.kind = "subpatch";
        const bool separate = spec.contains("new_object") && spec["new_object"].is_boolean() && spec["new_object"].get<bool>();
        const bool replace = old.is_object() && !(separate && recordUndo);
        const bool sameFile = replace && str(old, "kind") == r.kind;
        r.name = sameFile ? str(old, "name") : sanitizeName(str(spec, "name"));
        if (r.kind == "abstraction") {
            r.dir = sameFile ? str(old, "dir", baseDir) : baseDir;
            if (!sameFile) {
                const std::string wanted = r.name;
                for (int n = 2; nameTaken(r.name, r.dir); ++n) r.name = numberedName(wanted, n);
            }
        }

        std::vector<std::string> names;
        Catalog::classes(spec["patch"], names);
        const auto used = librariesUsed(names);
        std::vector<std::string> inBench = names;
        if (workbench && !vanilla) inBench.push_back("gr.text");
        const auto benchUsed = librariesUsed(inBench);
        const std::string title = str(help, "title", str(spec, "title", r.name));
        std::string boxKindNew = r.kind, boxNameNew = r.name, benchText;
        if (workbench && replace && !str(old, "bench").empty()) boxNameNew = str(old, "bench");

        int connections = 0;
        std::string file, absDir;
        json created = json::array();
        if (r.kind == "abstraction") {
            makeDirs(r.dir);
            r.content = withDeclare(fileText(spec["patch"], connections), declareFlags(used));
            file = r.dir + "/" + r.name + ".pd";
            const std::string helpFile = r.dir + "/" + r.name + "-help.pd";
            for (const auto& f : {file, helpFile})
                if (!fileExists(f)) created.push_back(f);
            backup(file);
            backup(helpFile);
            std::vector<std::string> inHelp = names;
            if (help.is_object() && help.contains("demo") && help["demo"].is_object() && help["demo"].contains("objects"))
                for (const auto& box : help["demo"]["objects"])
                    if (box.is_object()) inHelp.push_back(firstWord(str(box, "text")));
            std::string helpText_;
            if (workbench) {   // the help is the workbench itself
                const Bench b = buildBench(spec["patch"], r.name, title, spec["bench"], vanilla, texts);
                boxKindNew = "subpatch";
                benchText = benchSubpatch(b, boxNameNew);
                helpText_ = withDeclare(benchFile(b), declareFlags(benchUsed));
            } else {
                helpText_ = withDeclare(helpText(r.name, help, unsafe_), declareFlags(librariesUsed(inHelp)));
            }
            if (!writeFile(file, r.content) || !writeFile(helpFile, helpText_))
                throw BackendError("cannot write " + file);
            if (r.dir != patchDir_) absDir = r.dir;
        } else if (workbench) {
            const Bench b = buildBench(spec["patch"], "", title, spec["bench"], vanilla, texts);
            r.content = benchText = benchSubpatch(b, boxNameNew);
        } else {
            r.content = subpatchText(withHelp(spec["patch"], help), r.name, connections);
        }
        if (boxKindNew == "subpatch") {   // the text Pd evaluates to make the box
            file = home_ + "/work/apply-" + std::to_string(os::processId()) + ".pd";
            if (!writeFile(file, benchText.empty() ? r.content : benchText)) throw BackendError("cannot write " + file);
        }
        status("busy", "creating " + r.name);
        const auto answer = askPd({"apply", boxKindNew, boxNameNew, file, replace ? boxKind(old) : "", replace ? boxName(old) : "",
                                   std::to_string(connections), absDir, joined(workbench ? benchUsed : used, " ")});
        if (boxKindNew == "subpatch") os::removeFile(file);
        if (answer.size() < 3 || answer[2] != "1") {
            throw BackendError("Pure Data could not create the object" + (answer.size() > 4 ? ": " + answer[4] : std::string()));
        }
        if (answer.size() > 3 && !answer[3].empty()) boxNameNew = answer[3];
        if (!workbench || r.kind == "subpatch") r.name = boxNameNew;
        if (workbench) r.bench = boxNameNew;
        if (answer.size() > 4) r.errors = answer[4];

        std::lock_guard<std::recursive_mutex> lk(m_);
        if (recordUndo) {
            json previous = nullptr;
            if (replace) {
                previous = {{"kind", str(old, "kind")}, {"name", str(old, "name")}, {"content", oldContent}, {"help", oldHelp}};
                for (const char* k : {"dir", "bench", "bench_content"})
                    if (old.contains(k)) previous[k] = old[k];
                if (conv().contains("bench")) previous["description"] = conv()["bench"];
            }
            json& undo = conv()["undo"];
            undo.push_back({{"previous", previous}, {"kind", r.kind}, {"name", r.name}, {"dir", r.dir}, {"created", created},
                            {"bench", r.bench}});
            if (undo.size() > 20) undo.erase(undo.begin());
        } else if (!conv()["undo"].empty()) {   // a correction of the same change
            json& last = conv()["undo"].back();
            last["kind"] = r.kind;
            last["name"] = r.name;
            last["dir"] = r.dir;
            last["bench"] = r.bench;
        }
        json obj = {{"kind", r.kind}, {"name", r.name}};
        if (!r.dir.empty()) obj["dir"] = r.dir;
        if (!r.bench.empty()) obj["bench"] = r.bench;
        conv()["object"] = obj;
        if (workbench) conv()["bench"] = spec["bench"];
        else conv().erase("bench");
        save();
        return r;
    }

    void undo() {
        json entry;
        std::string baseDir;
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            if (conv()["undo"].empty()) {
                say("system", "Nothing to undo.");
                done("idle", "nothing to undo");
                return;
            }
            entry = conv()["undo"].back();
            baseDir = abstractionDir();
        }
        if (entry.contains("explain")) {
            unexplain();
            return;
        }
        if (entry.contains("fix")) {
            revertFix(str(entry, "fix"));
            return;
        }
        const std::string kind = str(entry, "kind"), name = str(entry, "name");
        const json previous = member(entry, "previous");
        if (previous.is_object() && previous.contains("kind")) {
            const std::string pk = str(previous, "kind"), pn = str(previous, "name"), content = str(previous, "content");
            if (content.empty()) throw BackendError("the previous version was not kept");
            std::string file, absDir, dir;
            if (pk == "abstraction") {
                dir = str(previous, "dir", baseDir);
                makeDirs(dir);
                file = dir + "/" + pn + ".pd";
                backup(file);
                writeFile(file, content);
                const std::string help = str(previous, "help");
                if (!help.empty()) {
                    backup(dir + "/" + pn + "-help.pd");
                    writeFile(dir + "/" + pn + "-help.pd", help);
                }
                if (dir != patchDir_) absDir = dir;
            } else {
                file = home_ + "/work/apply-" + std::to_string(os::processId()) + ".pd";
                writeFile(file, content);
            }
            std::string bk = pk, bn = pn;
            if (!str(previous, "bench").empty()) {   // the box is the workbench
                bk = "subpatch";
                bn = str(previous, "bench");
                if (pk == "abstraction") {
                    file = home_ + "/work/apply-" + std::to_string(os::processId()) + ".pd";
                    writeFile(file, str(previous, "bench_content"));
                }
            }
            const auto a = askPd({"apply", bk, bn, file, boxKind(entry), boxName(entry), "-1", absDir, ""});
            if (bk == "subpatch") os::removeFile(file);
            if (a.size() < 3 || a[2] != "1") throw BackendError("Pure Data could not restore the object");
            std::lock_guard<std::recursive_mutex> lk(m_);
            const std::string made = a.size() > 3 && !a[3].empty() ? a[3] : bn;
            json obj = {{"kind", pk}, {"name", pk == "subpatch" ? made : pn}};
            if (!dir.empty()) obj["dir"] = dir;
            if (!str(previous, "bench").empty()) obj["bench"] = made;
            if (previous.contains("description")) conv()["bench"] = previous["description"];
            else conv().erase("bench");
            conv()["object"] = obj;
            add("system", "Undone: " + pn + " is back to the previous version.");
        } else {
            askPd({"remove", boxKind(entry), boxName(entry)});
            std::string files;
            for (const auto& f : member(entry, "created")) {
                if (!f.is_string()) continue;
                backup(f.get<std::string>());
                os::removeFile(f.get<std::string>());
                files += " " + f.get<std::string>();
            }
            std::lock_guard<std::recursive_mutex> lk(m_);
            conv()["object"] = nullptr;
            add("system", "Undone: " + name + " was removed" + (files.empty() ? "." : " (copies of its files are in " +
                                                                                           home_ + "/backups)."));
        }
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            if (!conv()["undo"].empty()) conv()["undo"].erase(conv()["undo"].end() - 1);
        }
        done("idle", "undone");
    }

    // ------------------------------------------------------------ explaining the patch
    static std::string clip(const std::string& s, size_t n) { return s.substr(0, utf8Cut(s, n)); }

    void explain(const std::string& scope, const std::string& name, const std::string& level, const std::string& question,
                 const std::vector<Image>& images) {
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            checkTrusted();
        }
        status("busy", "reading the patch");
        const auto d = askPd({"describe", scope, name});
        if (d.size() < 3 || d[2] != "1") throw BackendError("Nothing to explain" + (d.size() > 4 ? ": " + d[4] : std::string()));
        const std::string patch = d[3];
        BackendCall c = call();
        c.images = images;
        std::set<std::string> sent;
        const std::string docs = catalog_.cards(Catalog::describedClasses(patch), activeLibs(true), sent);
        json texts;
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            const json l = locale();
            texts = member(l, "explain");
            const std::string system = str(l, "name", "English");
            std::string language = settings_["lang"];
            if (language == "auto")
                language = question.empty() ? system : "the one of the request (the system is set to " + system + ")";
            c.system = explainSystem_;
            c.prompt = (docs.empty() ? "" : "<object_docs>\n" + docs + "</object_docs>\n") + "<session>\nlevel: " +
                       (level.empty() ? std::string("beginner") : level) + "\nlanguage: " + language + "\n</session>\n<patch>\n" + clip(patch, 60000) + "</patch>\n" +
                       imagesPrompt(images) + "<request>\n" +
                       (question.empty() ? str(texts, "request", "Explain this patch and point out its errors.") : question) +
                       "\n</request>\n";
        }
        status("busy", "explaining...");
        const auto begin = std::chrono::steady_clock::now();
        auto last = begin;
        const std::string reply = askBackend(c, cancel_, [&](const Progress& p) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(250)) return;
            last = now;
            const int secs = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - begin).count());
            progress("explaining...", secs, p, c);
        });
        const json spec = extractJson(reply);
        if (spec.is_null() || !spec.contains("balloons")) {
            const std::string message = spec.is_null() ? reply : str(spec, "reply", reply);
            add("assistant", message);
            done("error", "the AI sent no balloons");
            pd({"reply", message});
            return;
        }

        // the boxes of the description, to check the targets and the proposed corrections
        const Described described = readDescription(patch);
        std::string file;
        int count = 0, errors = 0, warnings = 0, number = 0;
        json fixes = json::array();
        char stamp[32];
        std::snprintf(stamp, sizeof stamp, "x%llx%x",
                      static_cast<unsigned long long>(std::chrono::system_clock::now().time_since_epoch().count() & 0xffffffffffull),
                      os::processId());
        auto addBalloon = [&](int canvas, int object, const std::string& kind, const std::string& title, std::string text,
                              const json* fix, int label) {
            const auto box = described.boxes.find({canvas, object});
            if (box == described.boxes.end()) object = -1;
            std::string token;
            Correction c;
            if (fix && (kind == "error" || kind == "warning") && readCorrection(*fix, canvas, described, texts, unsafe_, c)) {
                token = std::string(stamp) + "-" + std::to_string(label);
                text += "\n" + str(texts, "fix", "Fix:") + c.summary;
                fixes.push_back({{"token", token}, {"number", label}, {"title", title}, {"summary", c.summary}, {"ops", c.ops},
                                 {"scope", scope}, {"name", name}, {"applied", false}});
            }
            const bool known = box != described.boxes.end();
            file += encodeLine({std::to_string(canvas), std::to_string(object), known ? clip(box->second.text, 60) : "",
                                kind, title, text, known ? std::to_string(box->second.x) : "",
                                known ? std::to_string(box->second.y) : "", token, token.empty() ? "" : str(texts, "button", "Apply fix")});
            ++count;
            errors += kind == "error";
            warnings += kind == "warning";
        };
        const json& overview = member(spec, "overview");
        if (!str(overview, "text").empty()) {
            addBalloon(0, -1, "note", clip(str(overview, "title"), 60), clip(str(overview, "text"), 600), nullptr, -1);
            --count;
        }
        std::set<std::pair<int, int>> reported;
        const json& list = member(spec, "balloons");
        if (list.is_array())
            for (const auto& b : list) {
                if (!b.is_object() || str(b, "text").empty() || count >= 40) continue;
                std::string kind = str(b, "kind", "note");
                if (kind != "tip" && kind != "warning" && kind != "error") kind = "note";
                const std::string id = str(b, "canvas", "c0");
                const int canvas = std::atoi(id.c_str() + (id.empty() || id[0] != 'c' ? 0 : 1));
                const json& o = member(b, "object");
                const int object = o.is_number() ? o.get<int>() : -1;
                if (kind == "error") reported.insert({canvas, object});
                const int label = number++;
                addBalloon(canvas, object, kind, std::to_string(label) + " " + clip(str(b, "title"), 60),
                           clip(str(b, "text"), 600), b.contains("fix") ? &b["fix"] : nullptr, label);
            }
        // what Pd could not create is a fact, whether or not the AI noticed it
        for (const auto& target : described.broken) {
            if (reported.count(target)) continue;
            std::string text = str(texts, "broken", "Pure Data could not create [{box}].");
            text = fill(text, {{"{box}", described.boxes.at(target).text}});
            const int label = number++;
            addBalloon(target.first, target.second, "error", std::to_string(label) + " " + str(texts, "brokenTitle", "Not created"),
                       text, nullptr, label);
        }
        const std::string path = home_ + "/work/balloons-" + std::to_string(os::processId()) + ".txt";
        if (!writeFile(path, file)) throw BackendError("cannot write " + path);
        status("busy", "placing the balloons");
        const auto a = askPd({"annotate", scope, name, path});
        os::removeFile(path);
        if (a.size() < 4 || a[2] != "1") throw BackendError("Pure Data could not place the balloons" + (a.size() > 4 ? ": " + a[4] : std::string()));

        const std::string message = str(spec, "reply");
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            conv()["explained"] = {{"scope", scope}, {"name", name}};
            conv()["undo"].push_back({{"explain", true}});
            conv()["fixes"] = fixes;
            if (str(conv(), "title").empty()) conv()["title"] = "/explain " + name;
        }
        if (!message.empty()) add("assistant", message);
        std::string note = a[3] + " balloons placed (" + std::to_string(errors) + " errors, " + std::to_string(warnings) +
                           " warnings). Click a title to fold one. /explain off removes them.";
        if (!fixes.empty())
            note += " " + std::to_string(fixes.size()) + " corrections proposed: use the button of a balloon, /fix N or /fix all.";
        say("system", note);
        done("ready", std::to_string(errors) + " errors, " + std::to_string(warnings) + " warnings explained");
        if (scope == "pd") {
            ui({{"type", "offer"}, {"name", name}, {"kind", "subpatch"}});
            pd({"offer", "subpatch", name});
        }
        pd({"reply", message.empty() ? note : message});
    }

    // ------------------------------------------------------------ corrections
    // a correction of the current conversation by number, or of any conversation by its token
    json* findFix(const std::string& which) {
        const bool token = !which.empty() && which[0] == 'x';
        for (size_t i = 0; i < conversations_.size(); ++i) {
            const size_t c = token ? i : static_cast<size_t>(current_);
            json& list = conversations_[c]["fixes"];
            if (list.is_array())
                for (auto& f : list)
                    if (token ? str(f, "token") == which : std::to_string(f.value("number", -1)) == which) return &f;
            if (!token) break;
        }
        return nullptr;
    }

    // sends operations to the object; returns its answer: fixed REQ OK ERROR ADDED
    std::vector<std::string> sendOps(const json& fix, const json& ops) {
        std::string text;
        for (const auto& op : ops) {
            std::vector<std::string> fields;
            for (const auto& v : op) fields.push_back(v.get<std::string>());
            text += encodeLine(fields);
        }
        const std::string path = home_ + "/work/fix-" + std::to_string(os::processId()) + ".txt";
        if (!writeFile(path, text)) throw BackendError("cannot write " + path);
        auto a = askPd({"fix", str(fix, "scope"), str(fix, "name"), path});
        os::removeFile(path);
        a.resize(std::max<size_t>(a.size(), 5));
        return a;
    }

    void applyFixes(const std::vector<std::string>& tokens) {
        int done_ = 0, failed = 0;
        for (const auto& token : tokens) {
            json fix;
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                const json* found = findFix(token);
                if (found) fix = *found;
            }
            if (!fix.is_object() || fix.value("applied", false)) continue;
            status("busy", "fixing " + str(fix, "title"));
            const auto a = sendOps(fix, fix["ops"]);
            const json inverse = invertCorrection(fix["ops"], a[4]);
            if (a[2] != "1" || !a[3].empty()) {
                if (a[2] == "1") sendOps(fix, inverse);   // put back what did change
                add("error", "The correction of \"" + str(fix, "title") + "\" could not be applied: " + a[3]);
                ++failed;
                continue;
            }
            askPd({"mark", token, "1"});
            {
                std::lock_guard<std::recursive_mutex> lk(m_);
                if (json* found = findFix(token)) {
                    (*found)["applied"] = true;
                    (*found)["inverse"] = inverse;
                }
                conv()["undo"].push_back({{"fix", token}});
            }
            add("system", "Fixed " + str(fix, "title") + ":" + str(fix, "summary") + "\n/undo reverts it.");
            ++done_;
        }
        const std::string result = std::to_string(done_) + " corrections applied" +
                                   (failed ? ", " + std::to_string(failed) + " failed" : std::string());
        done(failed ? "error" : "ready", result);
        pd({"reply", result});
    }

    void revertFix(const std::string& token) {
        json fix;
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            const json* found = findFix(token);
            if (found) fix = *found;
        }
        if (fix.is_object() && fix.value("applied", false)) {
            const auto a = sendOps(fix, member(fix, "inverse"));
            if (a[2] != "1" || !a[3].empty()) throw BackendError("The correction could not be reverted: " + a[3]);
            askPd({"mark", token, "0"});
            std::lock_guard<std::recursive_mutex> lk(m_);
            if (json* found = findFix(token)) (*found)["applied"] = false;
            add("system", "Undone: the correction of " + str(fix, "title") + ".");
        }
        std::lock_guard<std::recursive_mutex> lk(m_);
        json& undo = conv()["undo"];
        for (size_t i = undo.size(); i-- > 0;)
            if (undo[i].value("fix", std::string()) == token) { undo.erase(undo.begin() + static_cast<long>(i)); break; }
        done("idle", "undone");
    }

    // /fix [number|all|token]
    void fixCommand(const std::string& arg) {
        std::vector<std::string> tokens;
        const json& list = member(conv(), "fixes");
        if (arg.empty()) {
            std::string out;
            if (list.is_array())
                for (const auto& f : list)
                    out += str(f, "title") + (f.value("applied", false) ? "  (applied)" : "") + str(f, "summary") + "\n";
            say("system", out.empty() ? "No corrections proposed. /explain looks for errors."
                                      : out + "/fix N applies one (the number of its title), /fix all applies all.");
            pd({"reply", out.empty() ? "no corrections" : out});
            return;
        }
        if (arg == "all") {
            if (list.is_array())
                for (const auto& f : list)
                    if (!f.value("applied", false)) tokens.push_back(str(f, "token"));
        } else if (const json* f = findFix(arg)) {
            if (f->value("applied", false)) { say("system", "Already applied (/undo reverts the last change)."); return; }
            tokens.push_back(str(*f, "token"));
        }
        if (tokens.empty()) {
            say("error", arg == "all" ? "Nothing to correct." : "This correction is not available: /explain again.");
            return;
        }
        start([this, tokens] { applyFixes(tokens); });
    }

    void unexplain() {
        const auto a = askPd({"unannotate"});
        const std::string n = a.size() > 3 ? a[3] : "0";
        {
            std::lock_guard<std::recursive_mutex> lk(m_);
            conv().erase("explained");
            json& undo = conv()["undo"];
            for (size_t i = undo.size(); i-- > 0;)
                if (undo[i].contains("explain")) undo.erase(undo.begin() + static_cast<long>(i));
        }
        add("system", n + " balloons removed.");
        done("idle", n + " balloons removed");
    }

    // /explain [off | selection | pd <name>] [beginner|intermediate|advanced] [question]
    void explainCommand(const std::string& arg) {
        std::istringstream in(arg);
        std::string word, scope = "patch", name, level, question;
        bool off = false;
        while (in >> word) {
            if (question.empty() && word == "off") off = true;
            else if (question.empty() && word == "selection") scope = "selection";
            else if (question.empty() && word == "pd" && scope == "patch" && (in >> name)) scope = "pd";
            else if (question.empty() && (word == "beginner" || word == "intermediate" || word == "advanced")) level = word;
            else question += (question.empty() ? "" : " ") + word;
        }
        if (off) {
            start([this] { unexplain(); });
            return;
        }
        if (!accepted()) {
            hold("/explain " + arg);
            return;
        }
        const std::string line = arg.empty() ? "/explain" : "/explain " + arg;
        std::vector<Image> images;
        if (!takeImages(images, line)) return;
        if (!images.empty()) add("system", "Sent with " + line + " " + imagesNote(images));
        start([this, scope, name, level, question, line, images] {
            withImages(images, line, [&] { explain(scope, name, level, question, images); });
        });
    }

    void checkTrusted() {
        const std::string backend = settings_["backend"];
        if (!trusted(backend))
            throw BackendError(str(member(rules_, "confirm_backends"), backend.c_str()) + " Nothing was sent. Type /trust " +
                               backend + " to use it anyway.");
    }

    // from the patch the settings can only be made stricter: otherwise a patch could remove the protection
    void securityCommand(const std::string& arg) {
        loadSecurity();
        const auto words = splitWords(arg);
        auto rank = [](const std::string& m) { return m == "allow" ? 2 : m == "disarm" ? 1 : 0; };
        if (!words.empty()) {
            bool looser = false;
            SecurityPrefs next = security_;
            if (words.size() == 1 && SecurityPrefs::isMode(words[0])) {
                looser = rank(words[0]) > rank(security_.mode);
                next.mode = words[0];
            } else if (words.size() == 2 && (words[0] == "permit" || words[0] == "forbid") && SecurityPrefs::isKind(words[1])) {
                looser = words[0] == "permit" && !security_.permitted.count(words[1]);
                if (words[0] == "permit") next.permitted.insert(words[1]);
                else next.permitted.erase(words[1]);
            } else {
                say("error", "Use /security ask|disarm|allow, or /security permit|forbid read|write|network|pd|programs.");
                return;
            }
            if (looser && !fromWindow_) {
                say("error", "The settings can only be loosened in the window of gr.agent (the gear).");
                return;
            }
            next.chosen = true;
            security_ = next;
            saveSecurity();
            snapshot();
        }
        std::string permitted;
        for (const auto& k : security_.permitted) permitted += " " + k;
        say("system", "Security: " + security_.mode +
                          (security_.mode == "ask" ? " (asks before creating risky patches)"
                           : security_.mode == "disarm" ? " (creates them with the risky boxes blocked)"
                                                        : " (creates everything without asking)") +
                          "\nNo permission needed for:" + (permitted.empty() ? " nothing" : permitted) +
                          "\nFile: " + home_ + "/security.json");
    }

    // ------------------------------------------------------------ slash commands
    void command(const std::string& line, bool echo = true) {
        std::lock_guard<std::recursive_mutex> lk(m_);
        const size_t space = line.find(' ');
        const std::string cmd = line.substr(0, space);
        std::string arg = space == std::string::npos ? "" : line.substr(space + 1);
        while (!arg.empty() && arg.front() == ' ') arg.erase(arg.begin());
        if (echo) ui({{"type", "msg"}, {"role", "command"}, {"text", line}});

        if (cmd == "/stop") {
            if (busy_) cancel_ = true;
            else say("system", "No request is running.");
            return;
        }
        if (cmd == "/safety") {
            if (arg == "accept") {
                accept();
                say("system", "Safety notice accepted.");
                if (!held_.empty()) say("system", "Waiting request: " + held_ + "\n/send sends it.");
                return;
            }
            if (!arg.empty()) chosenLanguage_ = arg;
            snapshot();
            ui({{"type", "safety"}});
            say("system", noticeText());
            if (!accepted()) say("system", "/safety accept confirms that you read it.");
            pd({"reply", noticeText()});
            return;
        }
        if (cmd == "/send") {
            if (!accepted()) say("system", "Accept the safety notice first (/safety accept).");
            else if (held_.empty()) say("system", "No request is waiting.");
            else release(true);
            return;
        }
        if (cmd == "/help") {
            std::string out;
            for (const auto& c : member(rules_, "commands"))
                if (c.is_array() && c.size() == 2) out += c[0].get<std::string>() + "  -  " + c[1].get<std::string>() + "\n";
            say("system", out);
            return;
        }
        if (cmd == "/preferences" || cmd == "/settings") {
            openPreferences();
            return;
        }
        if (cmd == "/security") {
            securityCommand(arg);
            return;
        }
        if (cmd == "/status") {
            say("system", "backend: " + settings_["backend"] + "\nmodel: " + (settings_["model"].empty() ? "default" : settings_["model"]) +
                              "\ntarget: " + settings_["target"] + "\n" + librariesText() + "\nlanguage: " + settings_["lang"] + "\npatch: " + patchFile_ +
                              "\nconversation: " + std::to_string(current_) + "\nsettings folder: " + home_);
            return;
        }
        // everything below changes the conversation or the patch
        if (busy_) {
            say("error", "A request is running (/stop cancels it).");
            return;
        }
        if (cmd == "/trust") {
            const json& reasons = member(rules_, "confirm_backends");
            if (arg.empty() || !reasons.contains(arg)) {
                say("system", "/trust <ai> allows an AI that cannot be fully restricted: " +
                                  std::string(reasons.is_object() && !reasons.empty() ? reasons.begin().key() : "none"));
                return;
            }
            if (!trusted(arg)) trust_["backends"].push_back(arg);
            saveTrust();
            say("system", arg + " is now allowed. " + str(reasons, arg.c_str()));
        } else if (cmd == "/fix") {
            fixCommand(arg);
        } else if (cmd == "/explain" || cmd == "/teachme") {
            explainCommand(arg);
        } else if (cmd == "/new" || cmd == "/clear") {
            newConversationLocked();
            clearPending();
            held_.clear();
            clearImages();
            save();
            snapshot();
            replayLogLocked();
            pd({"status", "idle", "new conversation"});
        } else if (cmd == "/sessions") {
            std::string out;
            for (size_t i = 0; i < conversations_.size(); ++i) {
                const std::string title = str(conversations_[i], "title", "(empty)");
                const json& o = member(conversations_[i], "object");
                out += (static_cast<int>(i) == current_ ? "* " : "  ") + std::to_string(i) + "  " +
                       (title.empty() ? "(empty)" : title) + (o.contains("name") ? "  [" + str(o, "name") + "]" : "") + "\n";
            }
            say("system", out + "/resume N goes back to one of them.");
        } else if (cmd == "/resume") {
            const int n = arg.empty() || !isdigit(static_cast<unsigned char>(arg[0])) ? -1 : std::atoi(arg.c_str());
            if (n < 0 || n >= static_cast<int>(conversations_.size())) {
                say("error", "Use /resume N with a number listed by /sessions.");
                return;
            }
            current_ = n;
            clearPending();
            held_.clear();
            clearImages();
            save();
            snapshot();
            replayLogLocked();
        } else if (cmd == "/backend" || cmd == "/agent") {
            if (arg.empty()) {
                std::string out = "Current: " + settings_["backend"] + " (" + place() + ")\nAvailable:";
                for (const auto& b : backends()) out += " " + b;
                say("system", out);
            } else if (applySetting("backend", arg)) {
                sendSettings(true);
                snapshot();
                say("system", "Backend: " + settings_["backend"]);
            }
        } else if (cmd == "/model") {
            if (arg.empty()) {
                say("system", "Model: " + (settings_["model"].empty() ? "default" : settings_["model"]) + "  (/models lists them)");
                return;
            }
            if (arg.find_first_not_of("0123456789") == std::string::npos) {
                const size_t n = static_cast<size_t>(std::atoi(arg.c_str()));
                if (n >= models_.size()) { say("error", "Run /models first and use one of its numbers."); return; }
                arg = models_[n];
            }
            applySetting("model", arg);
            sendSettings(true);
            snapshot();
            say("system", "Model: " + (settings_["model"].empty() ? "default" : settings_["model"]));
        } else if (cmd == "/models") {
            start([this, arg] {
                status("busy", "listing models");
                const BackendCall c = call();
                const auto all = listModels(c, cancel_);
                std::string out;
                {
                    std::lock_guard<std::recursive_mutex> l(m_);
                    models_.clear();
                    for (const auto& m : all)
                        if (arg.empty() || m.find(arg) != std::string::npos) {
                            out += std::to_string(models_.size()) + "  " + m + "\n";
                            models_.push_back(m);
                        }
                }
                ui({{"type", "models"}, {"models", all}});
                sendModels(c.backend, true, all);
                say("system", out.empty() ? "No models found." : out + "/model N or /model name chooses one.");
                done("idle", "models listed");
            });
        } else if (cmd == "/workbench") {
            if (!arg.empty() && !applySetting("workbench", arg)) return;
            if (!arg.empty()) {
                sendSettings(true);
                snapshot();
            }
            say("system", "Workbench: " + settings_["workbench"] +
                              (settings_["workbench"] == "on" ? " (controls, muted output and guide around what is made)"
                                                               : " (only the object is made)"));
        } else if (cmd == "/libs") {
            if (arg.empty()) say("system", librariesText() + "\n/libs vanilla | default | gramsci | else | +else | -else");
            else if (applySetting("libs", arg)) {
                warned_.clear();
                sendSettings(true);
                snapshot();
                say("system", librariesText());
            }
        } else if (cmd == "/target" || cmd == "/lang") {
            const std::string key = cmd.substr(1);
            if (arg.empty()) say("system", key + ": " + settings_[key]);
            else if (applySetting(key, arg)) {
                sendSettings(true);
                snapshot();
                say("system", key + ": " + settings_[key]);
            }
        } else if (cmd == "/open") {
            const json& o = conv()["object"];
            if (!o.is_object()) say("system", "This conversation has no object yet.");
            else pd({"open", boxKind(o), boxName(o)});
        } else if (cmd == "/undo") {
            start([this] { undo(); });
        } else if (cmd == "/apply") {
            if (!pending_.is_object() || pending_.value("conversation", -1) != current_) {
                say("system", "Nothing is waiting for confirmation.");
                return;
            }
            const json p = pending_;
            clearPending();
            start([this, p] {
                json old = member(p, "target").contains("name") ? p["target"] : json(nullptr);
                std::string content = str(p, "content"), help = str(p, "help");
                if (str(p, "mode") == "disarm") old = currentObject(content, help);   // the one already made
                const Result r = materialize(p["spec"], old, content, help, true);
                report(str(p["spec"], "reply"), r);
            });
        } else if (cmd == "/discard") {
            if (!pendingInfo().is_object()) {
                say("system", "Nothing is waiting for confirmation.");
                return;
            }
            const bool made = str(pending_, "mode") == "disarm";
            clearPending();
            say("system", made ? "The blocked boxes stay blocked." : "Discarded: nothing was changed.");
        } else {
            say("error", "Unknown command: " + cmd + "  (/help lists them)");
        }
    }

    std::string res_, home_, system_, explainSystem_, patchDir_, patchFile_, configError_;
    std::string hostApp_ = "pd";
    Hooks hooks_;
    json rules_, config_, pending_, theme_, trust_;
    std::string chosenLanguage_;
    std::string held_;   // the request waiting for the safety notice
    std::vector<Attachment> attached_;   // the images waiting for the next request
    int nextImage_ = 0;
    std::vector<std::string> pageLanguages_;
    json conversations_ = json::array();
    int current_ = 0;
    std::map<std::string, std::string> settings_;
    std::set<std::string> unsafe_, reserved_;
    RiskRules risk_;
    SecurityPrefs security_;
    bool fromWindow_ = false, wantPreferences_ = false;
    Catalog catalog_;
    std::vector<std::string> installed_ = Catalog::known();   // until the object says otherwise
    std::set<std::string> warned_;
    std::vector<std::string> models_;

    std::recursive_mutex m_;
    std::mutex workerMutex_, modelsMutex_, replyMutex_;
    std::condition_variable replyCv_;
    std::map<int, std::vector<std::string>> replies_;
    std::unique_ptr<std::thread> worker_, modelsWorker_;
    std::pair<std::string, std::string> final_;   // used by the worker thread only
    std::atomic<bool> busy_{false}, cancel_{false}, modelsCancel_{false}, quitting_{false};
    std::atomic<int> nextRequest_{0};
};

} // namespace gragent
