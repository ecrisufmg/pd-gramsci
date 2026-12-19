// Adapters for the AI backends. Command line tools run in non-interactive mode, in an empty
// working folder and without write permissions; HTTP services are reached with the system's curl.
// Every request is stateless: the conversation is kept by the application, so the backend can be
// changed at any time. gr_agent_host.py has the same adapters.
#pragma once

#include <cstdlib>
#include <map>

#include "agent_image.h"
#include "agent_patch.h"
#include "agent_run.h"

namespace gragent {

// ---------------------------------------------------------------- backends

struct BackendCall {
    std::string backend, model, system, prompt, workDir;
    json config;
    int timeout = 600;
    std::vector<Image> images;   // attached to the request
};

inline std::string tail(const std::string& s, size_t n = 600) {
    std::string t = s.size() > n ? s.substr(s.size() - n) : s;
    while (!t.empty() && isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
    return t;
}

inline std::string programFor(const json& config, const std::string& name) {
    if (config.contains("programs") && config["programs"].is_object()) return str(config["programs"], name.c_str(), name);
    return name;
}

// object member or empty object, never throws
inline const json& member(const json& j, const char* key) {
    static const json empty = json::object();
    if (j.is_object()) {
        const auto it = j.find(key);
        if (it != j.end()) return *it;
    }
    return empty;
}

inline std::string ollamaUrl(const json& config) { return str(config, "ollama_url", "http://127.0.0.1:11434"); }

// ---------------------------------------------------------------- addresses and keys

struct Url {
    std::string scheme, host;
};

inline Url parseUrl(const std::string& url) {
    Url u;
    const size_t sep = url.find("://");
    if (sep == std::string::npos) return u;
    for (size_t i = 0; i < sep; ++i) u.scheme += static_cast<char>(tolower(static_cast<unsigned char>(url[i])));
    std::string authority = url.substr(sep + 3);
    authority = authority.substr(0, authority.find_first_of("/?#\\"));
    const size_t at = authority.find_last_of('@');   // "user@host": the host is what follows
    if (at != std::string::npos) authority.erase(0, at + 1);
    if (!authority.empty() && authority[0] == '[') authority = authority.substr(1, authority.find(']') - 1);
    else authority = authority.substr(0, authority.find(':'));
    for (char c : authority) u.host += static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return u;
}

// this computer, the local network, or somewhere else
inline std::string placeOf(const std::string& url) {
    const std::string h = parseUrl(url).host;
    auto starts = [&](const char* p) { return h.rfind(p, 0) == 0; };
    auto numeric = [&] { return !h.empty() && h.find_first_not_of("0123456789.") == std::string::npos; };
    if (h == "localhost" || h == "::1" || h == "0.0.0.0" || (starts("127.") && numeric())) return "local";
    bool lan = h.size() > 6 && h.compare(h.size() - 6, 6, ".local") == 0;
    if (numeric()) {
        if (starts("10.") || starts("192.168.")) lan = true;
        if (starts("172.")) {
            const int second = std::atoi(h.c_str() + 4);
            if (second >= 16 && second <= 31) lan = true;
        }
    }
    return lan ? "network" : "cloud";
}

// An OpenAI-compatible server: "openai" and the entries of "servers" (presets in rules.json, merged
// with those of config.json)
struct Server {
    std::string url, keyEnv, model;
    int timeout = 0;
};

// "api" is the generic OpenAI-compatible service; "openai" (and the "openai" entry of config.json) is the
// old name, still accepted
inline std::string canonicalBackend(const std::string& name) { return name == "openai" ? "api" : name; }
inline const json& apiEntry(const json& config) {
    return config.contains("api") ? member(config, "api") : member(config, "openai");
}

inline bool serverFor(const json& config, const std::string& requested, Server& s) {
    const std::string name = canonicalBackend(requested);
    const json* entry = nullptr;
    if (name == "api") entry = &apiEntry(config);
    else if (member(config, "servers").contains(name)) entry = &member(member(config, "servers"), name.c_str());
    if (!entry) return false;
    s.url = str(*entry, "base_url", name == "api" ? "https://api.openai.com/v1" : "");
    while (!s.url.empty() && s.url.back() == '/') s.url.pop_back();
    s.keyEnv = str(*entry, "api_key_env");
    s.model = str(*entry, "model");
    if (entry->contains("timeout") && (*entry)["timeout"].is_number()) s.timeout = (*entry)["timeout"].get<int>();
    return true;
}

// A key goes only where it was meant to: OPENAI_API_KEY to api.openai.com, and any other server gets
// a key only when its "api_key_env" names one
inline std::string apiKey(const Server& s) {
    const Url u = parseUrl(s.url);
    std::string variable = s.keyEnv;
    if (variable.empty() && u.scheme == "https" && u.host == "api.openai.com") variable = "OPENAI_API_KEY";
    if (variable.empty()) return "";
    const std::string key = os::getEnv(variable.c_str());
    if (!key.empty() && u.scheme != "https" && placeOf(s.url) == "cloud")
        throw BackendError("the API key is not sent without https: " + s.url);
    return key;
}

// where the request goes: "local", "network", "cloud" or "unknown"
inline std::string placeFor(const json& config, const std::string& backend, const std::string& model) {
    Server s;
    if (serverFor(config, backend, s)) return placeOf(s.url);
    if (backend == "ollama")   // Ollama also offers models that run on its servers
        return model.find("cloud") != std::string::npos ? "cloud" : placeOf(ollamaUrl(config));
    if (backend == "command") return "unknown";
    return "cloud";
}

inline void writePrivate(const std::string& path, const std::string& text) {
    if (!os::writePrivate(path, text)) throw BackendError("cannot write " + path);
}

// curl with a JSON body; the API key goes in a private header file, never on the command line
inline ProcessResult curl(const BackendCall& c, const std::string& url, const std::string& body, const std::atomic<bool>& cancel,
                          const std::string& key, const std::function<void(const std::string&)>& onLine = {}) {
    std::vector<std::string> argv{programFor(c.config, "curl"), "-sS", "-N", "--max-time", std::to_string(c.timeout)};
    std::string headerFile;
    if (!key.empty()) {
        headerFile = c.workDir + "/header-" + std::to_string(os::processId());
        writePrivate(headerFile, "Authorization: Bearer " + key + "\n");
        argv.insert(argv.end(), {"-H", "@" + headerFile});
    }
    if (!body.empty()) argv.insert(argv.end(), {"-H", "Content-Type: application/json", "--data-binary", "@-"});
    argv.push_back(url);
    struct Remove {
        const std::string& f;
        ~Remove() { if (!f.empty()) os::removeFile(f); }
    } remove{headerFile};
    ProcessResult r = runProcess(argv, body, c.workDir, cancel, c.timeout + 5, onLine);
    if (r.status != 0) throw BackendError("cannot reach " + url + ": " + tail(r.err));
    return r;
}

inline std::vector<std::string> serverModels(const BackendCall& c, const Server& s, const std::atomic<bool>& cancel) {
    std::vector<std::string> models;
    const auto r = curl(c, s.url + "/models", "", cancel, apiKey(s));
    const json answer = json::parse(r.out, nullptr, false);
    const json& list = member(answer, "data");
    if (list.is_array())
        for (const auto& m : list) models.push_back(str(m, "id"));
    return models;
}

// removes the reasoning some local models write before their answer
inline std::string stripThinking(std::string text) {
    for (size_t a; (a = text.find("<think>")) != std::string::npos;) {
        const size_t b = text.find("</think>", a);
        if (b == std::string::npos) break;
        text.erase(a, b + 8 - a);
    }
    const size_t close = text.find("</think>");   // some templates open the block themselves
    if (close != std::string::npos) text.erase(0, close + 8);
    return text;
}

// ---------------------------------------------------------------- no tools for the AI
//
// gr.agent only needs text back. Every backend is told to offer no tools, and a request is stopped if
// one is executed anyway.

[[noreturn]] inline void forbiddenTool(const std::string& tool) {
    throw BackendError("the AI used a tool (" + (tool.empty() ? std::string("unnamed") : tool) +
                       "): the request was stopped and its answer discarded");
}

// Writes an opencode agent without permissions and checks that opencode reads it that way; an
// unknown agent would silently become the default one, which may do anything
inline void restrictOpencode(const BackendCall& c, const std::atomic<bool>& cancel) {
    writePrivate(c.workDir + "/opencode.json",
                 json({{"$schema", "https://opencode.ai/config.json"},
                       {"agents", {{"gragent", {{"mode", "primary"},
                                             {"description", "Answers with text only"},
                                             {"permissions", {{{"action", "*"}, {"resource", "*"}, {"effect", "deny"}},
                                                              {{"action", "skill"}, {"resource", "*"}, {"effect", "deny"}}}}}}}}})
                     .dump(1));
    const auto r = runProcess({programFor(c.config, "opencode"), "debug", "agents"}, "", c.workDir, cancel, 60);
    const json agents = json::parse(r.out, nullptr, false);
    bool denied = false;
    if (agents.is_array())
        for (const auto& a : agents) {
            if (str(a, "id") != "gragent") continue;
            const json& rules = member(a, "permissions");
            if (!rules.is_array()) continue;
            for (const auto& rule : rules) {   // the last matching rule wins: nothing may be allowed after "deny all"
                const std::string effect = str(rule, "effect");
                if (effect == "deny" && str(rule, "action") == "*" && str(rule, "resource") == "*") denied = true;
                else if (effect != "deny") denied = false;
            }
        }
    if (!denied)
        throw BackendError("opencode could not be restricted (this version does not accept the agent without "
                           "permissions): nothing was sent");
}

// ---------------------------------------------------------------- attached images
//
// They reach the AI inside the request itself, put there by gr.agent or by the command line tool: no
// backend is given a tool or a permission to read files. Where that is not possible, or the model is
// known not to see images, nothing is sent.

// why this backend cannot receive images ("" if it can)
inline std::string imagesBlocked(const json& config, const std::string& backend) {
    if (backend == "agy")
        return "agy cannot receive images from gr.agent (only by reading files, which it is not allowed to do)";
    if (backend == "command" && !(config.contains("command_images") && config["command_images"] == true))
        return "the program of \"command\" receives text only (set \"command_images\": true in config.json if it "
               "accepts --image <file>)";
    const json* entry = nullptr;
    if (canonicalBackend(backend) == "api") entry = &apiEntry(config);
    else if (member(config, "servers").contains(backend)) entry = &member(member(config, "servers"), backend.c_str());
    if (entry && entry->contains("images") && (*entry)["images"] == false)
        return "the server " + backend + " is set not to receive images (\"images\": false in config.json)";
    return "";
}

// private copies in the working folder, for the tools that take files; removed after the request
struct Staged {
    std::vector<std::string> names, paths;
    explicit Staged(const BackendCall& c) {
        for (size_t i = 0; i < c.images.size(); ++i) {
            names.push_back("gragent-image-" + std::to_string(os::processId()) + "-" + std::to_string(i) + "." + c.images[i].ext);
            paths.push_back(c.workDir + "/" + names.back());
            os::removeFile(paths.back());
            if (!os::writePrivate(paths.back(), c.images[i].data)) {
                remove();
                throw BackendError("cannot write " + c.workDir + "/" + names.back());
            }
        }
    }
    ~Staged() { remove(); }
    void remove() {
        for (const auto& p : paths) os::removeFile(p);
    }
};

// opencode replaces an image its model cannot see with a note in the text: the model is checked
// first. Returns the model to use.
inline std::string opencodeImageModel(const BackendCall& c, const std::atomic<bool>& cancel) {
    const std::string path = c.model.empty() ? "/api/model/default" : "/api/model";
    const auto r = runProcess({programFor(c.config, "opencode"), "api", "get", path}, "", c.workDir, cancel, 60);
    const json answer = json::parse(r.out, nullptr, false);
    const json& data = member(answer, "data");
    const std::string wanted = c.model.substr(0, c.model.find('#'));
    const json* found = nullptr;
    if (c.model.empty()) {
        if (data.is_object()) found = &data;
    } else if (data.is_array()) {
        for (const auto& m : data)
            if (str(m, "providerID") + "/" + str(m, "id") == wanted) found = &m;
    }
    const std::string name = found ? str(*found, "providerID") + "/" + str(*found, "id") : wanted;
    json input;
    if (found) input = member(member(*found, "capabilities"), "input");
    if (!input.is_array())
        throw BackendError("cannot check whether the opencode model " + (name.empty() ? std::string("(default)") : name) +
                           " accepts images: nothing was sent. Choose a model (/models) or remove the image.");
    for (const auto& kind : input)
        if (kind == "image") return c.model.empty() ? name : c.model;
    throw BackendError("the opencode model " + name + " does not accept images: nothing was sent. Choose another model "
                       "(/models) or remove the image.");
}

// Ollama says what each model can do
inline void requireOllamaVision(const BackendCall& c, const std::string& model, const std::atomic<bool>& cancel) {
    const auto r = curl(c, ollamaUrl(c.config) + "/api/show", json({{"model", model}}).dump(), cancel, "");
    const json answer = json::parse(r.out, nullptr, false);
    const json& capabilities = member(answer, "capabilities");
    if (!capabilities.is_array())
        throw BackendError("cannot check whether the Ollama model " + model + " accepts images (" +
                           str(answer, "error", "it reports no capabilities; update Ollama") + "): nothing was sent");
    for (const auto& kind : capabilities)
        if (kind == "vision") return;
    throw BackendError("the Ollama model " + model + " does not accept images: nothing was sent. Choose a model with "
                       "vision (/models) or remove the image.");
}

// Sends one request and returns the text of the reply. `progress` receives characters and tokens so far.
struct Progress {
    size_t chars = 0;
    size_t tokens = 0;
    bool exact = false;
    const std::string* text = nullptr;       // the reply so far, while the call lasts
    const std::string* thinking = nullptr;   // what the model says it is thinking, where it says
};

inline std::string askBackend(const BackendCall& c, const std::atomic<bool>& cancel,
                              const std::function<void(const Progress&)>& progress) {
    const std::string full = c.system + "\n\n" + c.prompt;
    if (!c.images.empty()) {
        const std::string why = imagesBlocked(c.config, c.backend);
        if (!why.empty()) throw BackendError(why + ": nothing was sent");
    }
    std::string reply, error, thinking;
    size_t exactTokens = 0, chunkTokens = 0;
    auto readTok = [&](const json& obj, const char* key) {
        if (obj.is_object() && obj.contains(key) && obj[key].is_number()) {
            const long long v = obj[key].get<long long>();
            if (v > 0) exactTokens = static_cast<size_t>(v);
        }
    };
    auto emitProgress = [&] {
        const size_t tok = exactTokens ? exactTokens
                         : chunkTokens ? chunkTokens
                         : (reply.empty() ? 0 : std::max<size_t>(1, (reply.size() + 3) / 4));
        progress({reply.size(), tok, exactTokens > 0, &reply, &thinking});
    };
    auto addModel = [&](std::vector<std::string>& argv, const char* flag) {
        if (!c.model.empty()) argv.insert(argv.end(), {flag, c.model});
    };
    auto events = [&](const std::function<void(const json&)>& handle) {
        return [&, handle](const std::string& line) {
            const json e = json::parse(line, nullptr, false);
            if (e.is_object()) {
                handle(e);
                emitProgress();
            }
        };
    };
    auto finish = [&](const ProcessResult& r) {
        if (!error.empty()) throw BackendError(error);
        reply = stripThinking(reply);
        if (reply.empty()) {
            std::string why = tail(r.err);
            if (why.empty()) why = tail(r.out);
            throw BackendError(c.backend + " gave no reply (exit " + std::to_string(r.status) + "): " + why);
        }
        return reply;
    };

    if (c.backend == "claude") {
        // in a file: with the index of the libraries it does not fit a Windows command line comfortably
        const std::string systemFile = c.workDir + "/system-" + std::to_string(os::processId()) + ".txt";
        writePrivate(systemFile, c.system);
        std::vector<std::string> argv{programFor(c.config, "claude"), "-p", "--output-format", "stream-json", "--verbose",
                                      "--include-partial-messages", "--no-session-persistence", "--tools", "",
                                      "--strict-mcp-config", "--setting-sources", "", "--system-prompt-file", systemFile};
        addModel(argv, "--model");
        std::string input = c.prompt;
        if (!c.images.empty()) {   // one message with the images and the text
            json content = json::array();
            for (const auto& i : c.images)
                content.push_back({{"type", "image"},
                                   {"source", {{"type", "base64"}, {"media_type", i.mime}, {"data", base64Encode(i.data)}}}});
            content.push_back({{"type", "text"}, {"text", c.prompt}});
            input = json({{"type", "user"}, {"message", {{"role", "user"}, {"content", content}}}})
                        .dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
            argv.insert(argv.end(), {"--input-format", "stream-json"});
        }
        // without them claude reads any file the text names with "@path", even with no tools, and the
        // text includes the user's patches
        const std::vector<std::string> noFiles{"CLAUDE_CODE_DISABLE_ATTACHMENTS=1", "CLAUDE_CODE_DISABLE_FILE_MENTIONS=1"};
        bool done = false;
        const auto r = runProcess(argv, input, c.workDir, cancel, c.timeout, events([&](const json& e) {
            const std::string type = str(e, "type");
            if (type == "stream_event") {
                const json& ev = member(e, "event");
                const json& block = member(ev, "content_block");
                if (str(block, "type") == "tool_use") forbiddenTool(str(block, "name"));
                const json& delta = member(ev, "delta");
                if (!done && str(delta, "type") == "text_delta") reply += str(delta, "text");
                if (str(delta, "type") == "thinking_delta") thinking += str(delta, "thinking");
                readTok(member(ev, "usage"), "output_tokens");
            } else if (type == "result") {
                done = true;
                readTok(member(e, "usage"), "output_tokens");
                if (e.value("is_error", false)) error = str(e, "result", str(e, "subtype", "error"));
                else if (!str(e, "result").empty()) reply = str(e, "result");
            }
        }), noFiles);
        return finish(r);
    }
    if (c.backend == "opencode") {
        restrictOpencode(c, cancel);
        const std::string model = c.images.empty() ? c.model : opencodeImageModel(c, cancel);
        const Staged staged(c);
        std::vector<std::string> argv{programFor(c.config, "opencode"), "run", "--format", "json", "--agent", "gragent"};
        if (!model.empty()) argv.insert(argv.end(), {"-m", model});
        for (const auto& name : staged.names) argv.insert(argv.end(), {"-f", name});
        argv.push_back(full);
        const auto r = runProcess(argv, "", c.workDir, cancel, c.timeout, events([&](const json& e) {
            const std::string type = str(e, "type");
            if (type == "tool_use") {   // a refused call is reported with another status
                const json& part = member(e, "part");
                if (str(member(part, "state"), "status") == "completed") forbiddenTool(str(part, "tool"));
            } else if (type == "text") reply += str(member(e, "part"), "text");
            else if (type == "step_finish") readTok(member(member(e, "part"), "tokens"), "output");
            else if (type == "error") error = member(e, "error").dump();
        }));
        return finish(r);
    }
    if (c.backend == "agy") {
        const json deny = {{"permissions", {{"deny", {"command(*)", "read_file(*)", "write_file(*)", "mcp(*)"}}}}};
        std::vector<std::string> argv{programFor(c.config, "agy"), "-p", full, "--output-format", "stream-json",
                                      "--sandbox", "--disable-slash-commands", "--settings", deny.dump()};
        addModel(argv, "--model");
        const auto r = runProcess(argv, "", c.workDir, cancel, c.timeout, events([&](const json& e) {
            if (str(e, "event") == "step_update") {
                const json& step = member(e, "step_update");
                if (str(step, "step_type") == "tool") forbiddenTool(str(step, "tool_name"));
                reply += str(step, "text_delta");
            }
            else if (str(e, "event") == "result") {
                const json& res = member(e, "result");
                readTok(member(res, "usage"), "output_tokens");
                if (str(res, "status") != "SUCCESS") error = str(res, "error", str(res, "status", "error"));
                else if (!str(res, "response").empty()) reply = str(res, "response");
            }
        }));
        return finish(r);
    }
    if (c.backend == "codex") {
        // shell and web search are turned off and the sandbox is read-only; any other tool use still stops the request
        std::vector<std::string> argv{programFor(c.config, "codex"), "exec", "--json", "--skip-git-repo-check",
                                      "--ephemeral", "--ignore-user-config", "--ignore-rules", "-s", "read-only",
                                      "--disable", "shell_tool", "--disable", "unified_exec", "--disable", "view_image",
                                      "-c", "web_search=\"disabled\"", "-c", "approval_policy=\"never\""};
        addModel(argv, "-m");
        const Staged staged(c);
        for (const auto& name : staged.names) argv.insert(argv.end(), {"-i", name});
        argv.push_back("-");
        std::string finalText, spoken;
        const auto r = runProcess(argv, full, c.workDir, cancel, c.timeout, events([&](const json& e) {
            const std::string type = str(e, "type");
            if (type == "item.completed") {
                const json& item = member(e, "item");
                const std::string kind = str(item, "type");
                if (kind == "agent_message") {
                    (str(item, "phase") == "final_answer" ? finalText : spoken) += str(item, "text");
                    reply = finalText.empty() ? spoken : finalText;
                }
                else if (!kind.empty() && kind != "reasoning") forbiddenTool(str(item, "tool", kind));
            }
            else if (type == "turn.completed") readTok(member(e, "usage"), "output_tokens");
            else if (type == "error" || type == "turn.failed") error = str(e, "message", member(e, "error").dump());
        }));
        return finish(r);
    }
    if (c.backend == "gemini") {
        const std::string policy = c.workDir + "/gemini-deny.toml";
        writePrivate(policy, "[[rule]]\ntoolName = \"*\"\ndecision = \"deny\"\npriority = 999\n");
        std::vector<std::string> argv{programFor(c.config, "gemini"), "-o", "stream-json", "--approval-mode", "default",
                                      "--skip-trust", "-e", "none", "--admin-policy", policy};
        std::map<std::string, std::string> tools;   // call id -> name
        addModel(argv, "-m");
        argv.insert(argv.end(), {"-p", ""});
        // gemini itself puts a file of the working folder named with "@" inside the request
        const Staged staged(c);
        std::string input = full;
        for (const auto& name : staged.names) input += "\n\n@" + name;
        if (!staged.names.empty()) input += "\n";
        const auto r = runProcess(argv, input, c.workDir, cancel, c.timeout, events([&, tools](const json& e) mutable {
            const std::string type = str(e, "type");
            if (type == "tool_use") tools[str(e, "tool_id")] = str(e, "tool_name");
            if (type == "tool_result" && str(e, "status") == "success") {
                const std::string name = tools[str(e, "tool_id")];
                if (name != "update_topic") forbiddenTool(name);   // that one only labels the session
            }
            if (type == "message" && str(e, "role") == "assistant") reply += str(e, "content");
            else if (type == "result") {
                readTok(member(e, "stats"), "output_tokens");
                if (str(e, "status") == "error") error = member(e, "error").dump();
            }
        }));
        return finish(r);
    }
    if (c.backend == "ollama") {
        std::string model = c.model;
        if (model.empty()) {
            const auto r = curl(c, ollamaUrl(c.config) + "/api/tags", "", cancel, "");
            const json tags = json::parse(r.out, nullptr, false);
            const json& list = member(tags, "models");
            if (!list.is_array() || list.empty()) throw BackendError("Ollama has no model installed (ollama pull <model>)");
            model = str(list[0], "name");
        }
        json body = {{"model", model}, {"stream", true},
                     {"messages", {{{"role", "system"}, {"content", c.system}}, {{"role", "user"}, {"content", c.prompt}}}}};
        if (!c.images.empty()) {
            requireOllamaVision(c, model, cancel);
            json images = json::array();
            for (const auto& i : c.images) images.push_back(base64Encode(i.data));
            body["messages"][1]["images"] = images;
        }
        // the default context may be too small for the request, and the excess is silently dropped
        int context = 16384;
        if (c.config.contains("ollama_num_ctx") && c.config["ollama_num_ctx"].is_number())
            context = c.config["ollama_num_ctx"].get<int>();
        if (context > 0) body["options"] = {{"num_ctx", context}};
        const auto r = curl(c, ollamaUrl(c.config) + "/api/chat", body.dump(), cancel, "", events([&](const json& e) {
            const std::string piece = str(member(e, "message"), "content");
            if (!piece.empty()) { reply += piece; ++chunkTokens; }
            readTok(e, "eval_count");
            if (e.contains("error")) error = str(e, "error", "error");
        }));
        return finish(r);
    }
    Server server;
    if (serverFor(c.config, c.backend, server)) {
        if (server.url.empty()) throw BackendError("set \"base_url\" of the server " + c.backend + " in config.json");
        BackendCall call = c;
        if (server.timeout > 0) call.timeout = server.timeout;
        std::string model = c.model.empty() ? server.model : c.model;
        if (model.empty()) {
            const auto models = serverModels(call, server, cancel);
            if (models.empty()) throw BackendError("choose a model first (/model <name>): " + server.url + " lists none");
            if (placeOf(server.url) == "cloud") throw BackendError("choose a model first (/models, then /model <name>)");
            model = models[0];
        }
        json content = c.prompt;
        if (!c.images.empty()) {
            content = json::array({{{"type", "text"}, {"text", c.prompt}}});
            for (const auto& i : c.images)
                content.push_back({{"type", "image_url"},
                                   {"image_url", {{"url", "data:" + i.mime + ";base64," + base64Encode(i.data)}}}});
        }
        const json body = {{"model", model}, {"stream", true},
                           {"messages", {{{"role", "system"}, {"content", c.system}}, {{"role", "user"}, {"content", content}}}}};
        auto read = [&](const json& answer, const char* where) {
            readTok(member(answer, "usage"), "completion_tokens");
            const json& choices = member(answer, "choices");
            if (choices.is_array() && !choices.empty()) reply += str(member(choices[0], where), "content");
            else if (answer.is_object() && answer.contains("error")) error = answer["error"].dump();
        };
        const auto r = curl(call, server.url + "/chat/completions", body.dump(), cancel, apiKey(server),
                            [&](const std::string& line) {
                                if (line.rfind("data:", 0) != 0) return;
                                const json e = json::parse(line.substr(5), nullptr, false);
                                if (!e.is_object()) return;
                                read(e, "delta");
                                emitProgress();
                            });
        if (reply.empty() && error.empty()) {   // a server that does not stream
            const json answer = json::parse(r.out, nullptr, false);
            if (answer.is_object()) read(answer, "message");
        }
        if (!c.images.empty() && (reply.empty() || !error.empty())) {
            if (error.empty()) error = c.backend + " gave no reply: " + tail(r.out.empty() ? r.err : r.out);
            error += " (the request had an image: this model or server may not accept images)";
        }
        return finish(r);
    }
    if (c.backend == "command") {
        const json& cmd = member(c.config, "command");
        std::vector<std::string> argv;
        if (cmd.is_array())
            for (const auto& a : cmd)
                if (a.is_string()) argv.push_back(a.get<std::string>());
        if (argv.empty()) throw BackendError("set \"command\" (a list: program and arguments) in config.json");
        if (!c.model.empty()) argv.push_back(c.model);
        const Staged staged(c);
        for (const auto& path : staged.paths) argv.insert(argv.end(), {"--image", path});
        const auto r = runProcess(argv, full, c.workDir, cancel, c.timeout);
        if (r.status != 0) throw BackendError("command failed (exit " + std::to_string(r.status) + "): " + tail(r.err));
        reply = r.out;
        return finish(r);
    }
    throw BackendError("unknown backend: " + c.backend);
}

inline std::vector<std::string> listModels(const BackendCall& c, const std::atomic<bool>& cancel) {
    std::vector<std::string> models;
    if (c.backend == "claude") return {"fable", "opus", "sonnet", "haiku"};
    if (c.backend == "gemini") return {"auto", "pro", "flash"};
    if (c.backend == "codex") return {};   // the models offered depend on the account
    if (c.backend == "opencode" || c.backend == "agy") {
        const auto r = runProcess({programFor(c.config, c.backend), "models"}, "", c.workDir, cancel, 60);
        std::istringstream lines(r.out);
        std::string line;
        while (std::getline(lines, line)) {
            const std::string w = firstWord(line);
            // skip headings such as "Fetching available models..."
            if (!w.empty() && (w.find('/') != std::string::npos || w.find('-') != std::string::npos)) models.push_back(w);
        }
    } else if (c.backend == "ollama") {
        const auto r = curl(c, ollamaUrl(c.config) + "/api/tags", "", cancel, "");
        const json tags = json::parse(r.out, nullptr, false);
        const json& list = member(tags, "models");
        if (list.is_array())
            for (const auto& m : list) models.push_back(str(m, "name"));
    } else {
        Server server;
        if (serverFor(c.config, c.backend, server)) models = serverModels(c, server, cancel);
    }
    return models;
}

} // namespace gragent
