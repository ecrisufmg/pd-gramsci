// Turns the structured patch description returned by a model into Pure Data files.
//
// The model never writes .pd syntax or object indices: it names objects with ids and connects
// those ids. Escaping, indices and layout are done here. gr_agent_host.py has the same logic.
// The idea of a structured graph with a single builder of the file format comes from
// pd-mcp-server (see NOTICE.md).
#pragma once

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "../third_party/nlohmann/json.hpp"

namespace gragent {

using json = nlohmann::json;

constexpr double kCharWidth = 7.3;
constexpr int kCommentColumns = 72;

struct SpecError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline std::vector<std::string> splitWords(const std::string& text) {
    std::istringstream in(text);
    std::vector<std::string> words;
    std::string w;
    while (in >> w) words.push_back(w);
    return words;
}

inline std::string firstWord(const std::string& text) {
    const auto w = splitWords(text);
    return w.empty() ? "" : w[0];
}

// a string member, also accepting numbers (models sometimes write them)
inline std::string str(const json& j, const char* key, const std::string& fallback = "") {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number() || it->is_boolean()) return it->dump();
    return fallback;
}

// ---------------------------------------------------------------- reply of the model

// strings with raw newlines or tabs are common in model replies and not valid JSON
inline std::string escapeControls(const std::string& s) {
    std::string out;
    bool inString = false, escaped = false;
    for (char c : s) {
        if (inString) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') inString = false;
            else if (c == '\n') { out += "\\n"; continue; }
            else if (c == '\t') { out += "\\t"; continue; }
            else if (c == '\r') continue;
        } else if (c == '"') {
            inString = true;
        }
        out += c;
    }
    return out;
}

// position after the brace that closes the one at `start`, or npos
inline size_t closingBrace(const std::string& s, size_t start) {
    int depth = 0;
    bool inString = false, escaped = false;
    for (size_t i = start; i < s.size(); ++i) {
        const char c = s[i];
        if (inString) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') inString = false;
        } else if (c == '"') inString = true;
        else if (c == '{') ++depth;
        else if (c == '}' && --depth == 0) return i + 1;
    }
    return std::string::npos;
}

// The JSON object of a reply: the first one with "action" or "patch", else the first that parses.
// Returns null if there is none.
inline json extractJson(const std::string& text) {
    json other;
    size_t pos = text.find('{');
    int tries = 0;
    while (pos != std::string::npos && tries++ < 200) {
        const size_t end = closingBrace(text, pos);
        if (end == std::string::npos) { pos = text.find('{', pos + 1); continue; }
        json v = json::parse(escapeControls(text.substr(pos, end - pos)), nullptr, false);
        if (v.is_discarded() || !v.is_object()) { pos = text.find('{', pos + 1); continue; }
        if (v.contains("action") || v.contains("patch")) return v;
        if (other.is_null()) other = std::move(v);
        pos = text.find('{', end);
    }
    return other;
}

// What can be shown of a reply while it is being written: the text of its "reply" member, or the
// reply itself when it is not JSON; `boxes` counts the boxes of the patch written so far
inline std::string replyPreview(const std::string& reply, int& boxes) {
    boxes = 0;
    for (size_t at = reply.find("\"id\""); at != std::string::npos; at = reply.find("\"id\"", at + 4)) ++boxes;
    const size_t key = reply.find("\"reply\"");
    if (key == std::string::npos) {
        const size_t start = reply.find_first_not_of(" \t\r\n");
        if (start == std::string::npos || reply[start] == '{' || reply.compare(start, 3, "```") == 0) return "";
        return reply.substr(start);
    }
    size_t at = reply.find_first_not_of(" \t\r\n:", key + 7);
    if (at == std::string::npos || reply[at] != '"') return "";
    std::string raw;
    bool escaped = false;
    for (++at; at < reply.size(); ++at) {
        const char c = reply[at];
        if (!escaped && c == '"') break;
        escaped = !escaped && c == '\\';
        raw += c;
    }
    // drop what is still incomplete at the end: half an escape, half a character
    const size_t slash = raw.find_last_of('\\');
    if (slash != std::string::npos && raw.size() - slash < (slash + 1 < raw.size() && raw[slash + 1] == 'u' ? 6u : 2u))
        raw.erase(slash);
    const json text = json::parse(escapeControls("\"" + raw + "\""), nullptr, false);
    return text.is_string() ? text.get<std::string>() : "";
}

// ---------------------------------------------------------------- names and escaping

// A short, lower case ASCII name usable as a file and object name
inline std::string sanitizeName(const std::string& raw, const std::string& fallback = "patch") {
    static const std::pair<const char*, char> folds[] = {
        {"àáâãäåÀÁÂÃÄÅ", 'a'}, {"èéêëÈÉÊË", 'e'}, {"ìíîïÌÍÎÏ", 'i'}, {"òóôõöøÒÓÔÕÖØ", 'o'},
        {"ùúûüÙÚÛÜ", 'u'}, {"çÇ", 'c'}, {"ñÑ", 'n'}, {"ýÿÝ", 'y'}};
    std::string s = raw;
    while (!s.empty() && isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    const bool signal = !s.empty() && s.back() == '~';
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char mapped = 0;
        size_t len = 1;
        if (c >= 0x80) {
            len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
            const std::string ch = s.substr(i, len);
            for (const auto& f : folds)
                if (std::string(f.first).find(ch) != std::string::npos) { mapped = f.second; break; }
        } else if (isalnum(c)) {
            mapped = static_cast<char>(tolower(c));
        } else if (c == '_') {
            mapped = '_';
        } else {
            mapped = '-';
        }
        if (mapped && !(mapped == '-' && (out.empty() || out.back() == '-'))) out += mapped;
        i += len;
    }
    auto trim = [](std::string& t) {
        while (!t.empty() && (t.back() == '-' || t.back() == '_')) t.pop_back();
        while (!t.empty() && (t.front() == '-' || t.front() == '_')) t.erase(t.begin());
    };
    trim(out);
    if (out.size() > 24) out.resize(24);
    trim(out);
    if (out.empty() || isdigit(static_cast<unsigned char>(out[0]))) out = fallback;
    if (signal) out += '~';
    return out;
}

// name -> name-2, keeping a trailing ~ at the end
inline std::string numberedName(const std::string& name, int n) {
    if (!name.empty() && name.back() == '~') return name.substr(0, name.size() - 1) + "-" + std::to_string(n) + "~";
    return name + "-" + std::to_string(n);
}

// Escapes the characters that have a meaning in a .pd file. Commas and semicolons are separate
// atoms ("1 \, 0"): attached to a word they would be read as part of it. In `text` a backslash means what it
// means in Pd: "\ " is a space inside a word, "\\" a backslash; before anything else it says nothing.
inline std::string escapePd(const std::string& text) {
    std::string out, word;
    auto endWord = [&] {
        if (!word.empty()) out += (out.empty() ? "" : " ") + word;
        word.clear();
    };
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\\') {
            if (i + 1 < text.size() && (text[i + 1] == ' ' || text[i + 1] == '\\')) {
                word += c;
                word += text[++i];
            }
            continue;
        }
        if (isspace(static_cast<unsigned char>(c))) endWord();
        else if (c == ',' || c == ';') {
            endWord();
            word = std::string("\\") + c;
            endWord();
        }
        else if (c == '$') word += "\\$";
        else word += c;
    }
    endWord();
    return out;
}

// ---------------------------------------------------------------- validation

struct Wire {
    std::string from;
    int outlet;
    std::string to;
    int inlet;
    bool operator==(const Wire& o) const { return from == o.from && outlet == o.outlet && to == o.to && inlet == o.inlet; }
};

inline std::vector<Wire> wiresOf(const json& patch) {
    std::vector<Wire> wires;
    const auto it = patch.find("connections");
    if (it == patch.end() || !it->is_array()) return wires;
    for (const auto& w : *it) wires.push_back({w[0].get<std::string>(), w[1].get<int>(), w[2].get<std::string>(), w[3].get<int>()});
    return wires;
}

// Checks and normalizes a patch in place
inline void checkPatch(json& patch, int depth = 0) {
    if (!patch.is_object() || !patch.contains("objects") || !patch["objects"].is_array())
        throw SpecError("'patch' must be an object with an 'objects' list");
    if (depth > 6) throw SpecError("subpatches are nested too deeply");
    if (patch["objects"].size() > 600) throw SpecError("too many objects (limit: 600)");
    std::map<std::string, std::string> types;
    int i = 0;
    for (auto& box : patch["objects"]) {
        if (!box.is_object()) throw SpecError("object " + std::to_string(i) + " is not a JSON object");
        const std::string type = str(box, "type", "obj");
        if (type != "obj" && type != "msg" && type != "floatatom" && type != "symbolatom" && type != "text" && type != "subpatch")
            throw SpecError("unknown object type '" + type + "'");
        const std::string id = str(box, "id", "_" + std::to_string(i));
        if (types.count(id)) throw SpecError("duplicate object id '" + id + "'");
        types[id] = type;
        box["type"] = type;
        box["id"] = id;
        box["text"] = str(box, "text");
        if (type == "obj" && firstWord(box["text"].get<std::string>()).empty()) throw SpecError("object '" + id + "' has no text");
        if (type == "subpatch") {
            box["name"] = sanitizeName(str(box, "name", firstWord(box["text"].get<std::string>())), "sub");
            if (!box.contains("patch")) throw SpecError("subpatch '" + id + "' has no patch");
            checkPatch(box["patch"], depth + 1);
        }
        ++i;
    }
    std::vector<Wire> wires;
    if (patch.contains("connections") && patch["connections"].is_array()) {
        for (const auto& w : patch["connections"]) {
            auto id = [](const json& v) { return v.is_string() ? v.get<std::string>() : v.dump(); };
            if (!w.is_array() || w.size() != 4 || !w[1].is_number() || !w[3].is_number())
                throw SpecError("a connection must be [from_id, outlet, to_id, inlet]: " + w.dump());
            const Wire wire{id(w[0]), w[1].get<int>(), id(w[2]), w[3].get<int>()};
            if (!types.count(wire.from) || !types.count(wire.to))
                throw SpecError("connection " + w.dump() + " uses an id that does not exist");
            if (wire.outlet < 0 || wire.inlet < 0) throw SpecError("connection " + w.dump() + " has a negative outlet or inlet");
            if (types[wire.from] == "text" || types[wire.to] == "text") throw SpecError("connection " + w.dump() + " involves a comment");
            if (std::find(wires.begin(), wires.end(), wire) == wires.end()) wires.push_back(wire);
        }
    }
    json list = json::array();
    for (const auto& w : wires) list.push_back({w.from, w.outlet, w.to, w.inlet});
    patch["connections"] = list;
}

// "pd" is Pd itself and "pd-name" a window: a message to either can quit Pd or erase a patch
inline bool reachesPd(const std::string& receiver) { return receiver == "pd" || receiver.rfind("pd-", 0) == 0; }

// Descriptions of the boxes that need confirmation before the patch is created
inline void unsafeItems(const json& patch, const std::set<std::string>& unsafeClasses, std::vector<std::string>& found) {
    for (const auto& box : patch["objects"]) {
        const std::string type = box["type"], text = box["text"];
        if (type == "obj") {
            // as Pd will read it: a backslash must not hide a name ("sh\ell")
            std::string plain = text;
            plain.erase(std::remove(plain.begin(), plain.end(), '\\'), plain.end());
            const auto words = splitWords(plain);
            const std::string name = words.empty() ? "" : words[0];
            const size_t slash = name.find_last_of('/');
            const std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
            if (unsafeClasses.count(name) || unsafeClasses.count(base) ||
                ((name == "s" || name == "send") && words.size() > 1 && reachesPd(words[1])))
                found.push_back("[" + text + "]");
        } else if (type == "msg") {
            // "; pd quit" and friends talk to Pd itself; only the DSP switch is harmless
            std::string part;
            std::vector<std::string> parts;
            for (char c : text) {
                if (c == ';') { parts.push_back(part); part.clear(); }
                else if (c != '\\') part += c;
            }
            parts.push_back(part);
            for (size_t i = 1; i < parts.size(); ++i) {
                const auto w = splitWords(parts[i]);
                if (!w.empty() && reachesPd(w[0]) && !(w[0] == "pd" && w.size() > 1 && w[1] == "dsp"))
                    found.push_back("message to Pure Data: '" + parts[i] + "'");
            }
        } else if (type == "subpatch") {
            unsafeItems(box["patch"], unsafeClasses, found);
        }
    }
}

// ---------------------------------------------------------------- layout

struct Layout {
    std::map<std::string, std::pair<int, int>> pos;
    int width = 420, height = 260;
};

inline std::pair<int, int> boxSize(const json& box) {
    const std::string type = box["type"], text = box["text"];
    if (type == "floatatom" || type == "symbolatom") return {60, 20};
    if (type == "subpatch") return {static_cast<int>((box["name"].get<std::string>().size() + 3) * kCharWidth + 12), 22};
    if (type == "obj") {
        static const std::map<std::string, std::pair<int, int>> gui = {
            {"bng", {25, 25}}, {"tgl", {25, 25}}, {"hsl", {140, 20}}, {"vsl", {22, 136}},
            {"hradio", {130, 20}}, {"vradio", {20, 130}}, {"nbx", {80, 20}}, {"vu", {50, 150}}, {"cnv", {110, 70}}};
        const auto words = splitWords(text);
        const auto it = gui.find(words[0]);
        if (it != gui.end() && words.size() == 1) return it->second;
        if (words[0].rfind("gr.", 0) == 0) return {240, 110};
    }
    const int lines = std::max(1, static_cast<int>((text.size() + 59) / 60));
    return {static_cast<int>(std::min<size_t>(text.size(), 60) * kCharWidth + 18), 22 * lines};
}

inline int commentLines(const std::string& text) {
    int lines = 0, row = 0;
    for (const auto& w : splitWords(text)) {
        const int n = static_cast<int>(w.size());
        if (row && row + 1 + n > kCommentColumns) { ++lines; row = n; }
        else row += n + (row ? 1 : 0);
    }
    return lines + (row ? 1 : 0);
}

// Comments go on top, then the boxes in rows that follow the signal flow. Inlets share the first
// row and outlets the last one, in the order they are declared (Pd numbers them by x position).
inline Layout layoutPatch(const json& patch) {
    Layout out;
    int y = 15, right = 420;
    std::vector<std::string> order;
    std::map<std::string, const json*> byId;
    for (const auto& box : patch["objects"]) {
        const std::string id = box["id"];
        if (box["type"] == "text") {
            const std::string text = box["text"];
            out.pos[id] = {20, y};
            y += commentLines(text) * 16 + 10;
            right = std::max(right, 20 + static_cast<int>(std::min<size_t>(text.size(), kCommentColumns)) * 7 + 20);
        } else {
            order.push_back(id);
            byId[id] = &box;
        }
    }
    std::map<std::string, std::vector<std::string>> parents, children;
    std::map<std::string, std::vector<std::pair<std::string, int>>> inputs;
    for (const auto& w : wiresOf(patch)) {
        children[w.from].push_back(w.to);
        parents[w.to].push_back(w.from);
        inputs[w.to].push_back({w.from, w.inlet});
    }

    // drop the edges that close a cycle, then rank by the longest path from a source
    std::map<std::string, int> state;
    std::set<std::pair<std::string, std::string>> back;
    for (const auto& start : order) {
        if (state.count(start)) continue;
        std::vector<std::pair<std::string, size_t>> stack{{start, 0}};
        state[start] = 1;
        while (!stack.empty()) {
            const std::string node = stack.back().first;
            const size_t k = stack.back().second;
            if (k >= children[node].size()) { state[node] = 2; stack.pop_back(); continue; }
            ++stack.back().second;
            const std::string next = children[node][k];
            if (!state.count(next)) { state[next] = 1; stack.push_back({next, 0}); }
            else if (state[next] == 1) back.insert({node, next});
        }
    }
    std::map<std::string, int> rank;
    std::vector<std::string> pending = order;
    while (!pending.empty()) {
        std::vector<std::string> rest;
        for (const auto& node : pending) {
            bool ready = true;
            int level = 0;
            for (const auto& p : parents[node]) {
                if (p == node || back.count({p, node})) continue;
                if (!rank.count(p)) { ready = false; break; }
                level = std::max(level, rank[p] + 1);
            }
            if (ready) rank[node] = level;
            else rest.push_back(node);
        }
        if (rest.size() == pending.size()) {
            for (const auto& node : rest) rank[node] = 0;
            break;
        }
        pending = rest;
    }

    std::set<std::string> isIn, isOut;
    for (const auto& id : order) {
        const std::string w = firstWord((*byId[id])["text"]);
        if (w == "inlet" || w == "inlet~") isIn.insert(id);
        if (w == "outlet" || w == "outlet~") isOut.insert(id);
    }
    for (const auto& id : isIn) rank[id] = 0;
    if (!isIn.empty())
        for (const auto& id : order)
            if (!isIn.count(id) && parents[id].empty() && children[id].empty()) rank[id] = std::max(rank[id], 1);
    if (!isOut.empty()) {
        int last = 0;
        for (const auto& id : order)
            if (!isOut.count(id)) last = std::max(last, rank[id]);
        for (const auto& id : isOut) rank[id] = last + 1;
    }

    y += 10;
    std::set<int> levels;
    for (const auto& id : order) levels.insert(rank[id]);
    for (int level : levels) {
        std::vector<std::string> row;
        for (const auto& id : order)
            if (rank[id] == level) row.push_back(id);
        auto wanted = [&](const std::string& id, double& x) {
            double sum = 0;
            int n = 0;
            for (const auto& in : inputs[id]) {
                const auto it = out.pos.find(in.first);
                if (it != out.pos.end()) { sum += it->second.first; ++n; }
            }
            if (n) x = sum / n;
            return n > 0;
        };
        const bool fixed = std::all_of(row.begin(), row.end(), [&](const std::string& id) { return isIn.count(id) || isOut.count(id); });
        if (!fixed) {
            std::stable_sort(row.begin(), row.end(), [&](const std::string& a, const std::string& b) {
                double xa = 0, xb = 0;
                const bool ha = wanted(a, xa), hb = wanted(b, xb);
                if (ha != hb) return ha;
                return ha && xa < xb;
            });
        }
        int x = 30, height = 22;
        for (const auto& id : row) {
            const auto size = boxSize(*byId[id]);
            double want = 0;
            if (wanted(id, want)) x = std::max(x, static_cast<int>(want));
            out.pos[id] = {x, y};
            x += size.first + 25;
            height = std::max(height, size.second);
        }
        right = std::max(right, x + 20);
        y += height + 28;
    }
    out.width = std::min(right, 1400);
    out.height = std::min(std::max(y + 30, 260), 900);
    return out;
}

// ---------------------------------------------------------------- .pd text

// Appends the boxes and connections of a patch; returns the number of connections
inline int emitPatch(const json& patch, std::string& out) {
    const Layout lay = layoutPatch(patch);
    std::map<std::string, int> index;
    int total = static_cast<int>(patch["connections"].size());
    int i = 0;
    for (const auto& box : patch["objects"]) {
        const std::string id = box["id"], type = box["type"], text = box["text"];
        index[id] = i++;
        const std::string at = std::to_string(lay.pos.at(id).first) + " " + std::to_string(lay.pos.at(id).second);
        if (type == "obj") out += "#X obj " + at + " " + escapePd(text) + ";\n";
        else if (type == "msg") out += "#X msg " + at + " " + escapePd(text) + ";\n";
        else if (type == "floatatom") out += "#X floatatom " + at + " 6 0 0 0 - - - 0;\n";
        else if (type == "symbolatom") out += "#X symbolatom " + at + " 12 0 0 0 - - - 0;\n";
        else if (type == "text") out += "#X text " + at + " " + escapePd(text) + ", f " + std::to_string(kCommentColumns) + ";\n";
        else {
            const Layout sub = layoutPatch(box["patch"]);
            const std::string name = box["name"];
            out += "#N canvas 120 120 " + std::to_string(sub.width) + " " + std::to_string(sub.height) + " " + name + " 0;\n";
            total += emitPatch(box["patch"], out);
            out += "#X restore " + at + " pd " + name + ";\n";
        }
    }
    for (const auto& w : wiresOf(patch))
        out += "#X connect " + std::to_string(index[w.from]) + " " + std::to_string(w.outlet) + " " +
               std::to_string(index[w.to]) + " " + std::to_string(w.inlet) + ";\n";
    return total;
}

// One [pd name] box; the Pd object rewrites the position in "restore"
inline std::string subpatchText(const json& patch, const std::string& name, int& connections) {
    const Layout lay = layoutPatch(patch);
    std::string out = "#N canvas 120 120 " + std::to_string(lay.width) + " " + std::to_string(lay.height) + " " + name + " 0;\n";
    connections = emitPatch(patch, out);
    out += "#X restore 0 0 pd " + name + ";\n";
    return out;
}

inline std::string fileText(const json& patch, int& connections) {
    const Layout lay = layoutPatch(patch);
    std::string out = "#N canvas 100 100 " + std::to_string(lay.width) + " " + std::to_string(lay.height) + " 12;\n";
    connections = emitPatch(patch, out);
    return out;
}

// The declarations of the libraries a file uses: the record Pd obeys on loading, and a [declare] box,
// without which the record would be lost when the file is saved again
inline std::string withDeclare(const std::string& file, const std::vector<std::string>& flags) {
    if (flags.empty()) return file;
    std::string words;
    for (const auto& f : flags) words += " " + f;
    const size_t first = file.find('\n') + 1;
    return file.substr(0, first) + "#X declare" + words + ";\n" + file.substr(first) + "#X obj 450 15 declare" + words + ";\n";
}

// Comment boxes made of the help the model wrote
inline json helpComments(const json& help) {
    json boxes = json::array();
    int n = 0;
    auto add = [&](const std::string& text) {
        if (!text.empty()) boxes.push_back({{"id", "_help" + std::to_string(n++)}, {"type", "text"}, {"text", text}});
    };
    add(str(help, "title"));
    add(str(help, "summary"));
    if (help.is_object() && help.contains("usage")) {
        const json& usage = help["usage"];
        if (usage.is_string()) add("- " + usage.get<std::string>());
        else if (usage.is_array())
            for (const auto& line : usage)
                if (line.is_string()) add("- " + line.get<std::string>());
    }
    return boxes;
}

// The patch of a subpatch, with the help on top when the model did not comment it
inline json withHelp(const json& patch, const json& help) {
    for (const auto& box : patch["objects"])
        if (box["type"] == "text") return patch;
    json boxes = helpComments(help);
    for (const auto& box : patch["objects"]) boxes.push_back(box);
    return {{"objects", boxes}, {"connections", patch["connections"]}};
}

// The text of name-help.pd: explanation plus a working example (or one bare instance)
inline std::string helpText(const std::string& name, const json& help, const std::set<std::string>& unsafeClasses) {
    json demo;
    if (help.is_object() && help.contains("demo")) {
        demo = help["demo"];
        try {
            checkPatch(demo);
            std::vector<std::string> bad;
            unsafeItems(demo, unsafeClasses, bad);
            bool uses = false;
            for (const auto& box : demo["objects"])
                if (firstWord(box["text"]) == name) uses = true;
            if (!bad.empty() || !uses) demo = nullptr;
        } catch (const std::exception&) {
            demo = nullptr;
        }
    }
    if (demo.is_null())
        demo = {{"objects", {{{"id", "instance"}, {"type", "obj"}, {"text", name}}}}, {"connections", json::array()}};
    json boxes = helpComments(help);
    if (boxes.empty()) boxes.push_back({{"id", "_help0"}, {"type", "text"}, {"text", name}});
    for (const auto& box : demo["objects"]) boxes.push_back(box);
    int unused = 0;
    return fileText({{"objects", boxes}, {"connections", demo["connections"]}}, unused);
}

} // namespace gragent
