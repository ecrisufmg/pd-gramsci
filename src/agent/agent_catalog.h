// What the AI is told about objects, and the check of the names it uses. The system prompt carries a
// short index of the active libraries; the documentation of single objects ("cards") is sent only for
// the objects that are asked for, mentioned or present. The data are the files of catalog/.
// gr_agent_host.py has the same logic.
#pragma once

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "agent_patch.h"

namespace gragent {

constexpr size_t kCardBudget = 20000;   // characters of documentation in one request
constexpr size_t kMaxCards = 12;        // cards sent when the AI asks for them

class Catalog {
public:
    // the libraries gr.agent knows, in the order they are listed
    static const std::vector<std::string>& known() {
        static const std::vector<std::string> names{"gramsci", "else"};
        return names;
    }

    void load(const std::string& library, const std::string& text) {
        const json data = json::parse(text, nullptr, false);
        if (!data.is_object() || !data.contains("objects")) return;
        if (library == "vanilla") {
            for (const auto& n : data["objects"])
                if (n.is_string()) vanilla_.insert(n.get<std::string>());
        } else {
            libraries_[library] = data;
        }
    }

    // ------------------------------------------------------------ the setting

    // the libraries of a setting: "default", "vanilla" or names joined with "+"
    static std::vector<std::string> parse(const std::string& setting) {
        if (setting == "default" || setting.empty()) return known();
        std::vector<std::string> out;
        std::string word;
        for (const char c : setting + "+") {
            if (c != '+') { word += c; continue; }
            if (std::find(known().begin(), known().end(), word) != known().end()) out.push_back(word);
            word.clear();
        }
        return out;
    }

    static std::string setting(const std::set<std::string>& wanted) {
        std::string out;
        size_t n = 0;
        for (const auto& name : known())
            if (wanted.count(name)) { out += (out.empty() ? "" : "+") + name; ++n; }
        if (n == known().size()) return "default";
        return out.empty() ? "vanilla" : out;
    }

    // Applies the arguments of /libs ("vanilla", "else", "+else -gramsci"...) to a setting.
    // False: `error` says what is wrong.
    static bool change(const std::string& current, const std::string& arguments, std::string& result, std::string& error) {
        const auto words = splitWords(arguments);
        std::set<std::string> wanted;
        const bool relative = !words.empty() && (words[0][0] == '+' || words[0][0] == '-');
        if (relative)
            for (const auto& n : parse(current)) wanted.insert(n);
        for (std::string w : words) {
            std::string joined = w;
            std::replace(joined.begin(), joined.end(), ',', '+');
            std::string part;
            for (const char c : joined + "+") {
                if (c != '+') { part += c; continue; }
                if (part.empty()) continue;
                const bool remove = part[0] == '-';
                if (remove) part.erase(0, 1);
                if (part == "default") {
                    for (const auto& n : known()) wanted.insert(n);
                } else if (part == "vanilla") {
                    wanted.clear();
                } else if (std::find(known().begin(), known().end(), part) != known().end()) {
                    if (remove) wanted.erase(part);
                    else wanted.insert(part);
                } else {
                    error = "Unknown library: " + part + ". Known: default, vanilla";
                    for (const auto& n : known()) error += ", " + n;
                    error += ". Other installed libraries are not supported yet.";
                    return false;
                }
                part.clear();
            }
        }
        result = setting(wanted);
        return true;
    }

    // ------------------------------------------------------------ names

    bool has(const std::string& library, const std::string& name) const {
        const auto it = libraries_.find(library);
        if (it == libraries_.end()) return false;
        return it->second["objects"].contains(canonical(library, name));
    }

    // the library that documents a name: among `libs`, in order; "" if none
    std::string libraryOf(const std::string& name, const std::vector<std::string>& libs) const {
        std::string prefix, base;
        split(name, prefix, base);
        for (const auto& l : libs)
            if ((prefix.empty() || prefix == l) && has(l, base)) return l;
        return "";
    }

    bool isVanilla(const std::string& name) const { return vanilla_.count(name) > 0; }

    // The names of the object boxes of a patch (and of its subpatches)
    static void classes(const json& patch, std::vector<std::string>& out) {
        for (const auto& box : patch["objects"]) {
            if (box["type"] == "obj") {
                const std::string name = firstWord(box["text"].get<std::string>());
                if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
            } else if (box["type"] == "subpatch") {
                classes(box["patch"], out);
            }
        }
    }

    // The names in a patch description of the external (see describe in agent.cpp)
    static std::vector<std::string> describedClasses(const std::string& description) {
        std::vector<std::string> out;
        std::istringstream lines(description);
        std::string line;
        while (std::getline(lines, line)) {
            const size_t at = line.find(" obj \"");
            if (at == std::string::npos) continue;
            std::string rest = line.substr(at + 6);
            rest = rest.substr(0, rest.find('"'));
            const std::string name = firstWord(rest);
            if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
        }
        return out;
    }

    // Objects named in a request. Names that are also ordinary words ("pan", "mix") count only
    // between brackets.
    std::vector<std::string> mentioned(const std::string& text, const std::vector<std::string>& libs) const {
        std::vector<std::string> out;
        std::string word;
        bool bracket = false;
        auto flush = [&] {
            while (!word.empty() && (word.back() == '.' || word.back() == '-')) word.pop_back();
            const bool distinct = word.find_first_of("._~/") != std::string::npos;
            if (!word.empty() && (distinct || bracket) && !libraryOf(word, libs).empty() &&
                std::find(out.begin(), out.end(), word) == out.end())
                out.push_back(word);
            word.clear();
            bracket = false;
        };
        for (const char c : text + " ") {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 128 && (isalnum(u) || c == '.' || c == '_' || c == '~' || c == '/' || c == '-')) { word += c; continue; }
            flush();
            bracket = c == '[';
        }
        return out;
    }

    // ------------------------------------------------------------ texts for the AI

    // The documentation of the objects of `names` found in the libraries, skipping those already in
    // `sent` and adding the new ones to it
    std::string cards(const std::vector<std::string>& names, const std::vector<std::string>& libs,
                      std::set<std::string>& sent) const {
        std::string out;
        for (const auto& name : names) {
            const std::string library = libraryOf(name, libs);
            if (library.empty()) continue;
            std::string prefix, base;
            split(name, prefix, base);
            const std::string key = canonical(library, base);
            if (sent.count(library + "/" + key)) continue;
            const json& o = libraries_.at(library)["objects"][key];
            std::string card = "[" + base + "] (" + library + "): " + str(o, "desc") + "\n" + str(o, "doc") + "\n\n";
            if (out.size() + card.size() > kCardBudget) break;
            sent.insert(library + "/" + key);
            out += card;
        }
        return out;
    }

    // The "Libraries" part of the system prompt
    std::string section(const std::vector<std::string>& libs) const {
        std::string out = "\nLibraries\n";
        if (libs.empty())
            return out + "- Use only Pure Data Vanilla objects: no externals, no gr.* objects, nothing from ELSE or other libraries.\n"
                         "- GUI objects: just bng, tgl, nbx, hsl, vsl, hradio, vradio, vu with no arguments.\n";
        std::string names;
        for (const auto& l : libs) names += (names.empty() ? "" : ", ") + l;
        out += "- Besides Pure Data Vanilla you may use the objects of these libraries, all installed: " + names +
               ". Prefer them when they do the job better than a vanilla construction; use no other library.\n"
               "- Write library names without a prefix (\"plate.rev~\", not \"else/plate.rev~\"). Do not add [declare]:\n"
               "  gr.agent does it.\n"
               "- The index below gives names only. Before using a library object whose arguments, inlets or messages you\n"
               "  do not have in <object_docs>, answer only {\"action\": \"need\", \"objects\": [\"name\", ...]} (at most " +
               std::to_string(kMaxCards) + " names,\n"
               "  all at once). The documentation comes back and you then build the patch.\n"
               "- Vanilla GUI objects: just bng, tgl, nbx, hsl, vsl, hradio, vradio, vu with no arguments.\n";
        for (const auto& l : libs) {
            const auto it = libraries_.find(l);
            if (it == libraries_.end()) continue;
            const json& objects = it->second["objects"];
            out += "\nIndex of " + l;
            if (l == "gramsci") {
                out += " (names start with \"gr.\"; graphical objects take @attribute value arguments)\n";
                for (auto o = objects.begin(); o != objects.end(); ++o) out += o.key() + ": " + str(o.value(), "desc") + "\n";
            } else {   // by category
                std::map<std::string, std::string> categories;
                for (auto o = objects.begin(); o != objects.end(); ++o) categories[str(o.value(), "category", "Other")] += " " + o.key();
                out += "\n";
                for (const auto& c : categories) out += c.first + ":" + c.second + "\n";
            }
        }
        return out;
    }

private:
    static void split(const std::string& name, std::string& prefix, std::string& base) {
        const size_t slash = name.find('/');
        const std::string first = slash == std::string::npos ? "" : name.substr(0, slash);
        const bool library = std::find(known().begin(), known().end(), first) != known().end();
        prefix = library ? first : "";
        base = library ? name.substr(slash + 1) : name;
    }

    std::string canonical(const std::string& library, const std::string& name) const {
        const auto it = libraries_.find(library);
        if (it == libraries_.end()) return name;
        const auto aliases = it->second.find("aliases");
        return aliases != it->second.end() ? str(*aliases, name.c_str(), name) : name;
    }

    std::map<std::string, json> libraries_;
    std::set<std::string> vanilla_;
};

} // namespace gragent
