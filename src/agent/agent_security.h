// What happens when a patch made by the AI has boxes that can run programs, use the network, change
// files or talk to Pd. The user chooses; the choice is kept in security.json, in the settings folder.
// gr_agent_host.py has the same logic.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "agent_patch.h"

namespace gragent {

// the kinds of risky boxes, from the least to the most dangerous
inline const std::vector<std::string>& riskKinds() {
    static const std::vector<std::string> kinds{"read", "write", "network", "pd", "programs"};
    return kinds;
}

struct RiskRules {
    std::map<std::string, std::string> kinds;   // class name -> kind
    std::set<std::string> fileReading;          // the forms of [file] that only look

    void load(const json& rules) {
        const auto it = rules.find("risky");
        if (it != rules.end() && it->is_object())
            for (const auto& kind : riskKinds()) {
                const auto list = it->find(kind);
                if (list == it->end()) continue;
                for (const auto& name : *list)
                    if (name.is_string()) kinds[name.get<std::string>()] = kind;
            }
        const auto reading = rules.find("file_reading");
        if (reading != rules.end())
            for (const auto& w : *reading)
                if (w.is_string()) fileReading.insert(w.get<std::string>());
    }

    // every class that is risky in some form
    std::set<std::string> classes() const {
        std::set<std::string> out{"file"};
        for (const auto& k : kinds) out.insert(k.first);
        return out;
    }

    // the kind of risk of an object or message box, "" if there is none
    std::string kindOf(const std::string& type, const std::string& text) const {
        if (type == "obj") {
            const auto words = splitWords(text);
            if (words.empty()) return "";
            const size_t slash = words[0].find_last_of('/');
            const std::string base = slash == std::string::npos ? words[0] : words[0].substr(slash + 1);
            if (base == "file") return words.size() > 1 && fileReading.count(words[1]) ? "read" : "write";
            if ((base == "s" || base == "send") && words.size() > 1 && reachesPd(words[1])) return "pd";
            auto it = kinds.find(words[0]);
            if (it == kinds.end()) it = kinds.find(base);
            return it == kinds.end() ? "" : it->second;
        }
        if (type == "msg") {   // "; pd quit" and friends talk to Pd itself; only the DSP switch is harmless
            std::string part;
            std::vector<std::string> parts;
            for (char c : text) {
                if (c == ';') { parts.push_back(part); part.clear(); }
                else if (c != '\\') part += c;
            }
            parts.push_back(part);
            for (size_t i = 1; i < parts.size(); ++i) {
                const auto w = splitWords(parts[i]);
                if (!w.empty() && reachesPd(w[0]) && !(w[0] == "pd" && w.size() > 1 && w[1] == "dsp")) return "pd";
            }
        }
        return "";
    }
};

struct SecurityPrefs {
    std::string mode = "ask";   // ask | disarm | allow
    std::set<std::string> permitted{"read"};
    bool chosen = false;        // the user picked the mode, in the window

    static bool isMode(const std::string& m) { return m == "ask" || m == "disarm" || m == "allow"; }
    static bool isKind(const std::string& k) {
        for (const auto& known : riskKinds())
            if (known == k) return true;
        return false;
    }

    // whether a box of this kind needs the user's permission
    bool held(const std::string& kind) const { return !kind.empty() && mode != "allow" && !permitted.count(kind); }

    void read(const json& j) {
        if (!j.is_object()) return;
        const std::string m = str(j, "mode", mode);
        mode = isMode(m) ? m : "ask";
        const auto allow = j.find("allow");
        if (allow != j.end() && allow->is_object())
            for (const auto& kind : riskKinds()) {
                const auto v = allow->find(kind);
                if (v == allow->end() || !v->is_boolean()) continue;
                if (v->get<bool>()) permitted.insert(kind);
                else permitted.erase(kind);
            }
        const auto c = j.find("chosen");
        chosen = c != j.end() && c->is_boolean() && c->get<bool>();
    }

    json toJson() const {
        json allow = json::object();
        for (const auto& kind : riskKinds()) allow[kind] = permitted.count(kind) > 0;
        return {{"mode", mode}, {"allow", allow}, {"chosen", chosen}};
    }

    // the file, with what each choice means
    std::string file() const {
        json j = toJson();
        j["_help"] = {"gr.agent security preferences. Change them in the window of gr.agent (the gear) or here.",
                      "mode: what happens when a patch has risky boxes.",
                      "  ask     nothing is created until you click \"Create anyway\"",
                      "  disarm  it is created at once with those boxes blocked, until you click \"Activate\"",
                      "  allow   everything is created without asking (not recommended)",
                      "allow: kinds that never need permission.",
                      "  read: list folders and look at files.  write: change or record files.",
                      "  network: send or receive over the network.  pd: messages that control Pure Data.",
                      "  programs: run other programs or scripts."};
        return j.dump(2) + "\n";
    }
};

struct RiskItem {
    std::string kind, box;
};

// the boxes of a patch that need permission
inline void riskyItems(const json& patch, const RiskRules& rules, const SecurityPrefs& prefs, std::vector<RiskItem>& found) {
    for (const auto& box : patch["objects"]) {
        const std::string type = box["type"], text = box["text"];
        if (type == "subpatch") { riskyItems(box["patch"], rules, prefs, found); continue; }
        const std::string kind = rules.kindOf(type, text);
        if (prefs.held(kind)) found.push_back({kind, type == "msg" ? "message: " + text : "[" + text + "]"});
    }
}

// The patch with those boxes turned into comments and without their cables
inline json disarm(const json& patch, const RiskRules& rules, const SecurityPrefs& prefs, const std::string& blocked) {
    json out = patch;
    std::set<std::string> gone;
    for (auto& box : out["objects"]) {
        const std::string type = box["type"], text = box["text"];
        if (type == "subpatch") { box["patch"] = disarm(box["patch"], rules, prefs, blocked); continue; }
        const std::string kind = rules.kindOf(type, text);
        if (!prefs.held(kind)) continue;
        std::string shown = text;
        std::replace(shown.begin(), shown.end(), ';', ' ');
        box["type"] = "text";
        box["text"] = blocked + " (" + kind + "): " + shown;
        gone.insert(box["id"].get<std::string>());
    }
    json wires = json::array();
    for (const auto& w : out["connections"])
        if (!gone.count(w[0].get<std::string>()) && !gone.count(w[2].get<std::string>())) wires.push_back(w);
    out["connections"] = wires;
    return out;
}

} // namespace gragent
