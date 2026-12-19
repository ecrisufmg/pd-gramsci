// Corrections proposed by an explanation: checking them against the description of the patch,
// writing the operations for the object, describing them to the user and reverting them.
// gr_agent_host.py has the same logic.
//
// A box is named by four fields: number, x, y, text. Number -1: a box added by the same correction
// (the text is its id); -2: find it by its position only. Operations, fields after the name:
//   retype|restore CANVAS box NEWTEXT TYPE        connect|disconnect CANVAS box OUTLET box INLET
//   add CANVAS ID TYPE TEXT nearbox       delete CANVAS X Y TEXT
#pragma once

#include <array>
#include <regex>

#include "agent_patch.h"

namespace gragent {

struct Described {
    struct Box {
        std::string type, text;
        int x = 0, y = 0;
        bool canvas = false;
    };
    std::map<std::pair<int, int>, Box> boxes;                  // (canvas, number)
    std::set<std::array<int, 5>> wires;                        // canvas, from, outlet, to, inlet
    std::vector<std::pair<int, int>> broken;
};

inline Described readDescription(const std::string& patch) {
    static const std::regex boxLine(R"re(^  (\d+) (\S+) "(.*)" at (-?\d+) (-?\d+)(.*)$)re");
    static const std::regex wire(R"re( (\d+):(\d+)~?-?>(\d+):(\d+);)re");
    Described d;
    std::istringstream lines(patch);
    std::string line;
    int canvas = -1;
    while (std::getline(lines, line)) {
        if (line.rfind("canvas c", 0) == 0) { canvas = std::atoi(line.c_str() + 8); continue; }
        if (line.rfind("  connections", 0) == 0) {
            for (std::sregex_iterator it(line.begin(), line.end(), wire), end; it != end; ++it)
                d.wires.insert({canvas, std::stoi((*it)[1]), std::stoi((*it)[2]), std::stoi((*it)[3]), std::stoi((*it)[4])});
            continue;
        }
        std::smatch m;
        if (!std::regex_match(line, m, boxLine)) continue;
        const std::string rest = m[6];
        const std::pair<int, int> key{canvas, std::stoi(m[1])};
        d.boxes[key] = {m[2], m[3], std::stoi(m[4]), std::stoi(m[5]),
                        rest.find("(subpatch:") != std::string::npos || rest.find("(abstraction:") != std::string::npos};
        if (rest.find("[Pd COULD NOT CREATE THIS OBJECT]") != std::string::npos) d.broken.push_back(key);
    }
    return d;
}

struct Correction {
    json ops = json::array();       // each one a list of fields, the canvas included
    std::string summary;            // one line per operation, in the user's language
};

inline std::string fill(std::string text, const std::vector<std::pair<std::string, std::string>>& values) {
    for (const auto& v : values) {
        const size_t at = text.find(v.first);
        if (at != std::string::npos) text.replace(at, v.first.size(), v.second);
    }
    return text;
}

// Turns the "fix" of a balloon into operations; false if any part of it cannot be trusted
inline bool readCorrection(const json& fix, int canvas, const Described& d, const json& words,
                           const std::set<std::string>& unsafeClasses, Correction& out) {
    if (!fix.is_array() || fix.empty() || fix.size() > 8) return false;
    std::map<std::string, std::string> added;                      // id -> text
    auto word = [&](const char* key, const char* fallback) {
        const auto it = words.find(key);
        return it != words.end() && it->is_string() ? it->get<std::string>() : std::string(fallback);
    };
    auto number = [](const json& op, const char* key) {
        const auto it = op.find(key);
        return it != op.end() && it->is_number_integer() ? it->get<int>() : -1;
    };
    // the four fields of a box, its text for the summary and its number (-1: added)
    auto box = [&](const json& value, std::vector<std::string>& fields, std::string& text, int& index) {
        if (value.is_number_integer()) {
            const auto it = d.boxes.find({canvas, value.get<int>()});
            if (it == d.boxes.end()) return false;
            index = value.get<int>();
            fields.insert(fields.end(), {std::to_string(index), std::to_string(it->second.x), std::to_string(it->second.y), it->second.text});
            text = it->second.text;
            return true;
        }
        if (!value.is_string() || !added.count(value.get<std::string>())) return false;
        index = -1;
        fields.insert(fields.end(), {"-1", "", "", value.get<std::string>()});
        text = added[value.get<std::string>()];
        return true;
    };
    auto safe = [&](const std::string& type, const std::string& text) {
        if (splitWords(text).empty() || text.size() > 400 || firstWord(text) == "gr.agent") return false;
        const json patch = {{"objects", {{{"id", "a"}, {"type", type}, {"text", text}}}}};
        std::vector<std::string> bad;
        unsafeItems(patch, unsafeClasses, bad);
        return bad.empty();
    };
    for (const auto& op : fix) {
        if (!op.is_object()) return false;
        const std::string kind = str(op, "op");
        std::vector<std::string> line{kind, std::to_string(canvas)};
        std::string a, b, summary;
        int ia = -1, ib = -1;
        if (kind == "retype") {
            if (!op.contains("object") || !op["object"].is_number_integer() || !box(op["object"], line, a, ia)) return false;
            const auto& target = d.boxes.at({canvas, ia});
            const std::string text = str(op, "text");
            if ((target.type != "obj" && target.type != "msg") || target.canvas || target.text.rfind("gr.", 0) == 0 ||
                !safe(target.type, text))
                return false;
            line.push_back(escapePd(text));
            line.push_back(target.type);
            summary = fill(word("retype", "change [{a}] to [{b}]"), {{"{a}", a}, {"{b}", text}});
        } else if (kind == "add") {
            const std::string id = str(op, "id"), type = str(op, "type", "obj"), text = str(op, "text");
            if (id.empty() || added.count(id) || (type != "obj" && type != "msg") || !safe(type, text)) return false;
            line.insert(line.end(), {id, type, escapePd(text)});
            if (!op.contains("near") || !box(op["near"], line, a, ia)) return false;
            added[id] = text;
            summary = fill(word("add", "add [{b}]"), {{"{b}", text}});
        } else if (kind == "connect" || kind == "disconnect") {
            const int outlet = number(op, "outlet"), inlet = number(op, "inlet");
            if (outlet < 0 || inlet < 0 || !op.contains("from") || !op.contains("to") || !box(op["from"], line, a, ia)) return false;
            line.push_back(std::to_string(outlet));
            if (!box(op["to"], line, b, ib)) return false;
            line.push_back(std::to_string(inlet));
            // only an existing connection can be removed: reverting would otherwise create one
            if (kind == "disconnect" && !d.wires.count({canvas, ia, outlet, ib, inlet})) return false;
            if (kind == "connect" && d.wires.count({canvas, ia, outlet, ib, inlet})) continue;
            summary = fill(word(kind.c_str(), kind == "connect" ? "connect [{a}] outlet {o} to [{b}] inlet {i}"
                                                                : "disconnect [{a}] outlet {o} from [{b}] inlet {i}"),
                           {{"{a}", a}, {"{b}", b}, {"{o}", std::to_string(outlet)}, {"{i}", std::to_string(inlet)}});
        } else {
            return false;
        }
        out.ops.push_back(line);
        out.summary += "\n- " + summary;
    }
    return !out.ops.empty();
}

// The operations that undo `ops`; `added` holds "id x y;" for the boxes the object created
inline json invertCorrection(const json& ops, const std::string& added) {
    std::map<std::string, std::pair<std::string, std::string>> created;
    std::istringstream in(added);
    std::string entry;
    while (std::getline(in, entry, ';')) {
        const auto w = splitWords(entry);
        if (w.size() == 3) created[w[0]] = {w[1], w[2]};
    }
    std::set<std::string> rewritten;     // canvas x y of the boxes whose text changed
    for (const auto& op : ops)
        if (op[0] == "retype") rewritten.insert(op[1].get<std::string>() + " " + op[3].get<std::string>() + " " + op[4].get<std::string>());
    json out = json::array();
    for (size_t i = ops.size(); i-- > 0;) {
        std::vector<std::string> v;
        for (const auto& f : ops[i]) v.push_back(f.get<std::string>());
        // a box of a connection as it is after the correction
        auto after = [&](size_t at) {
            if (v[at] == "-1") {
                const auto it = created.find(v[at + 3]);
                if (it == created.end()) return false;
                v[at] = "-2"; v[at + 1] = it->second.first; v[at + 2] = it->second.second; v[at + 3] = "";
            } else if (rewritten.count(v[1] + " " + v[at + 1] + " " + v[at + 2])) {
                v[at] = "-2"; v[at + 3] = "";
            }
            return true;
        };
        if (v[0] == "retype") {
            std::string old = v[5];
            out.push_back({"restore", v[1], "-2", v[3], v[4], "", escapePd(old), v[7]});
        } else if (v[0] == "add") {
            const auto it = created.find(v[2]);
            if (it != created.end()) out.push_back({"delete", v[1], it->second.first, it->second.second, ""});
        } else if (v[0] == "connect" || v[0] == "disconnect") {
            if (!after(2) || !after(7)) continue;
            v[0] = v[0] == "connect" ? "disconnect" : "connect";
            out.push_back(v);
        }
    }
    return out;
}

} // namespace gragent
