/**
 * @file gr_cue_core.h
 * @brief Self-contained YAML cue score parser, serializer, playback engine, and editor opener
 *
 * Pure C++17 header-only implementation with zero external dependencies.
 * Compatible with the yamlseq YAML score format:
 *   piece, targets (named / list, prefix, params, defaults), events (id, desc, do: at/target/raw),
 *   values (Jump, Ramp2 [to, ms], Ramp3 [from, to, ms], Symbol, {random: [min, max]}), sequence.
 */
#ifndef GR_CUE_CORE_H
#define GR_CUE_CORE_H

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace gramsci {
namespace cue {

// --------------------------------------------------------------------------- Data model

struct Atom {
    bool isSymbol = false;
    double f = 0.0;
    std::string s;

    static Atom number(double v) {
        Atom a;
        a.f = v;
        return a;
    }
    static Atom symbol(std::string v) {
        Atom a;
        a.isSymbol = true;
        a.s = std::move(v);
        return a;
    }
};

struct Num {
    bool random = false;
    double a = 0.0;  // literal value, or random minimum
    double b = 0.0;  // random maximum
};

struct Value {
    enum class Kind {
        Jump,    // 0.5            -> immediate value
        Ramp2,   // [to, ms]       -> ramp from current value (line/line~)
        Ramp3,   // [from, to, ms] -> jump to "from", then ramp to "to"
        Symbol   // word           -> symbol
    };
    Kind kind = Kind::Jump;
    std::vector<Num> n;
    std::string sym;
};

enum class Format { Named, List };

struct Target {
    std::string name;
    std::string recv;
    Format format = Format::Named;
    std::vector<Atom> prefix;
    std::vector<std::string> params;
    std::map<std::string, double> defaults;
};

struct Action {
    enum class Kind { Set, Raw };
    Kind kind = Kind::Set;
    double at_ms = 0.0;

    // Set
    int target = -1;
    std::vector<std::pair<std::string, Value>> sets;

    // Raw
    std::string rawRecv;
    std::vector<Atom> rawMsg;
};

struct Event {
    std::string id;
    std::string desc;
    std::vector<Action> actions;
};

struct Diagnostic {
    bool error = false;  // false = warning
    std::string text;
};

struct Score {
    std::string piece;
    std::vector<Target> targets;
    std::vector<Event> events;
    std::vector<int> sequence;  // indices into events
    std::vector<Diagnostic> diagnostics;

    bool ok() const {
        for (const auto& d : diagnostics)
            if (d.error) return false;
        return true;
    }

    int findTarget(const std::string& name) const {
        for (size_t i = 0; i < targets.size(); ++i)
            if (targets[i].name == name) return static_cast<int>(i);
        return -1;
    }

    int findEvent(const std::string& id) const {
        for (size_t i = 0; i < events.size(); ++i)
            if (events[i].id == id) return static_cast<int>(i);
        return -1;
    }
};

// --------------------------------------------------------------------------- Formatting helpers

inline std::string formatNum(double v) {
    if (std::fabs(v) < 1e-12) v = 0.0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.10g", v);
    return std::string(buf);
}

inline std::string formatNumCompact(double v) {
    if (std::fabs(v) < 1e-12) v = 0.0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.4g", v);
    return std::string(buf);
}

inline std::string formatNumObj(const Num& n, bool compact = false) {
    if (!n.random) return compact ? formatNumCompact(n.a) : formatNum(n.a);
    if (compact) return "~[" + formatNumCompact(n.a) + ".." + formatNumCompact(n.b) + "]";
    return "{random: [" + formatNum(n.a) + ", " + formatNum(n.b) + "]}";
}

inline std::string formatValueCompact(const Value& v) {
    switch (v.kind) {
        case Value::Kind::Jump:
            return v.n.empty() ? "0" : formatNumObj(v.n[0], true);
        case Value::Kind::Ramp2:
            if (v.n.size() >= 2)
                return "-> " + formatNumObj(v.n[0], true) + " (" + formatNumObj(v.n[1], true) + "ms)";
            return "-> ?";
        case Value::Kind::Ramp3:
            if (v.n.size() >= 3)
                return formatNumObj(v.n[0], true) + " -> " + formatNumObj(v.n[1], true) + " (" +
                       formatNumObj(v.n[2], true) + "ms)";
            return "? -> ?";
        case Value::Kind::Symbol:
            return v.sym;
    }
    return "";
}

inline std::string formatValueYaml(const Value& v) {
    switch (v.kind) {
        case Value::Kind::Jump:
            return v.n.empty() ? "0" : formatNumObj(v.n[0], false);
        case Value::Kind::Ramp2:
            if (v.n.size() >= 2)
                return "[" + formatNumObj(v.n[0], false) + ", " + formatNumObj(v.n[1], false) + "]";
            return "[0, 0]";
        case Value::Kind::Ramp3:
            if (v.n.size() >= 3)
                return "[" + formatNumObj(v.n[0], false) + ", " + formatNumObj(v.n[1], false) + ", " +
                       formatNumObj(v.n[2], false) + "]";
            return "[0, 0, 0]";
        case Value::Kind::Symbol:
            return v.sym;
    }
    return "0";
}

inline std::string formatAtoms(const std::vector<Atom>& atoms) {
    std::string out;
    for (size_t i = 0; i < atoms.size(); ++i) {
        if (i) out += ' ';
        out += atoms[i].isSymbol ? atoms[i].s : formatNum(atoms[i].f);
    }
    return out;
}

inline bool parseStrictDouble(const std::string& s, double& out) {
    if (s.empty()) return false;
    if (s.find_first_of(" \t\r\n") != std::string::npos) return false;
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return end && *end == '\0' && std::isfinite(out);
}

// --------------------------------------------------------------------------- Minimal YAML parser

namespace detail {

struct YamlNode {
    enum class Type { Null, Scalar, Sequence, Map };
    Type type = Type::Null;
    bool quoted = false;
    std::string scalar;
    std::vector<YamlNode> seq;
    std::vector<std::pair<std::string, YamlNode>> map;

    bool isNull() const { return type == Type::Null; }
    bool isScalar() const { return type == Type::Scalar; }
    bool isSequence() const { return type == Type::Sequence; }
    bool isMap() const { return type == Type::Map; }

    const YamlNode* get(const std::string& key) const {
        if (type != Type::Map) return nullptr;
        for (const auto& kv : map)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }

    static YamlNode makeScalar(std::string s, bool q = false) {
        YamlNode n;
        n.type = Type::Scalar;
        n.quoted = q;
        n.scalar = std::move(s);
        return n;
    }
};

struct Line {
    int num = 0;
    int indent = 0;
    std::string text;  // trimmed leading spaces; trailing comment/spaces stripped where safe
};

inline std::string trimCopy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

// Strip unquoted trailing # comment and trailing spaces from a single line or line tail.
inline std::string stripComment(const std::string& s) {
    bool inSingle = false, inDouble = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inSingle) {
            if (c == '\'') {
                if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
                else inSingle = false;
            }
        } else if (inDouble) {
            if (c == '\\' && i + 1 < s.size()) ++i;
            else if (c == '"') inDouble = false;
        } else {
            if (c == '\'') inSingle = true;
            else if (c == '"') inDouble = true;
            else if (c == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
                return trimCopy(s.substr(0, i));
            }
        }
    }
    return trimCopy(s);
}

inline int flowBalance(const std::string& s) {
    bool inSingle = false, inDouble = false;
    int depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inSingle) {
            if (c == '\'') {
                if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
                else inSingle = false;
            }
        } else if (inDouble) {
            if (c == '\\' && i + 1 < s.size()) ++i;
            else if (c == '"') inDouble = false;
        } else {
            if (c == '\'') inSingle = true;
            else if (c == '"') inDouble = true;
            else if (c == '[' || c == '{') ++depth;
            else if (c == ']' || c == '}') --depth;
        }
    }
    return depth;
}

class Parser {
public:
    bool parseDocument(const std::string& text, YamlNode& out, std::string& err) {
        lines_.clear();
        std::istringstream in(text);
        std::string raw;
        int lineNo = 0;
        std::string pending;
        int pendingIndent = 0;
        int pendingLine = 0;
        int balance = 0;

        auto flushPending = [&]() {
            if (!pending.empty()) {
                lines_.push_back({pendingLine, pendingIndent, trimCopy(pending)});
                pending.clear();
            }
            balance = 0;
        };

        while (std::getline(in, raw)) {
            ++lineNo;
            if (!raw.empty() && raw.back() == '\r') raw.pop_back();
            if (lineNo == 1 && raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
                static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) {
                raw.erase(0, 3);
            }
            int indent = 0;
            size_t pos = 0;
            while (pos < raw.size() && raw[pos] == ' ') {
                ++indent;
                ++pos;
            }
            if (pos < raw.size() && raw[pos] == '\t') {
                err = "line " + std::to_string(lineNo) + ": tabs are not allowed in YAML indentation (use spaces)";
                return false;
            }
            std::string body = stripComment(raw.substr(pos));
            if (body.empty()) continue;
            if (balance == 0 && (body == "---" || body == "...")) continue;

            if (balance > 0) {
                pending += " " + body;
                balance += flowBalance(body);
                if (balance <= 0) flushPending();
            } else {
                const int b = flowBalance(body);
                if (b > 0) {
                    pending = body;
                    pendingIndent = indent;
                    pendingLine = lineNo;
                    balance = b;
                } else if (b < 0) {
                    err = "line " + std::to_string(lineNo) + ": unexpected closing bracket/brace";
                    return false;
                } else {
                    lines_.push_back({lineNo, indent, body});
                }
            }
        }
        if (balance != 0) {
            err = "line " + std::to_string(pendingLine) + ": unclosed '[' or '{'";
            return false;
        }
        if (lines_.empty()) {
            out = YamlNode{};
            out.type = YamlNode::Type::Map;
            return true;
        }
        size_t idx = 0;
        if (!parseBlock(idx, lines_[0].indent, out, err)) return false;
        if (idx < lines_.size()) {
            err = "line " + std::to_string(lines_[idx].num) + ": unexpected indentation";
            return false;
        }
        return true;
    }

    bool parseInlineValueNode(const std::string& text, YamlNode& out, std::string& err) {
        const std::string s = trimCopy(text);
        if (s.empty()) {
            out = YamlNode{};
            return true;
        }
        size_t pos = 0;
        if (!parseFlowValue(s, pos, out, 0, err)) return false;
        skipWs(s, pos);
        if (pos < s.size()) {
            err = "unexpected trailing characters '" + s.substr(pos) + "'";
            return false;
        }
        return true;
    }

private:
    std::vector<Line> lines_;

    static void skipWs(const std::string& s, size_t& pos) {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
    }

    static bool isSequenceDash(const std::string& t) {
        return t == "-" || (t.size() >= 2 && t[0] == '-' && (t[1] == ' ' || t[1] == '\t'));
    }

    // Find unquoted ": " (or trailing ":") in a block line
    static size_t findMappingColon(const std::string& t) {
        bool inSingle = false, inDouble = false;
        int flow = 0;
        for (size_t i = 0; i < t.size(); ++i) {
            const char c = t[i];
            if (inSingle) {
                if (c == '\'') {
                    if (i + 1 < t.size() && t[i + 1] == '\'') ++i;
                    else inSingle = false;
                }
            } else if (inDouble) {
                if (c == '\\' && i + 1 < t.size()) ++i;
                else if (c == '"') inDouble = false;
            } else {
                if (c == '\'') inSingle = true;
                else if (c == '"') inDouble = true;
                else if (c == '[' || c == '{') ++flow;
                else if (c == ']' || c == '}') --flow;
                else if (flow == 0 && c == ':' && (i + 1 == t.size() || t[i + 1] == ' ' || t[i + 1] == '\t')) {
                    return i;
                }
            }
        }
        return std::string::npos;
    }

    bool parseQuoted(const std::string& s, size_t& pos, std::string& out, int lineNo, std::string& err) {
        const char quote = s[pos++];
        out.clear();
        while (pos < s.size()) {
            const char c = s[pos++];
            if (quote == '\'') {
                if (c == '\'') {
                    if (pos < s.size() && s[pos] == '\'') {
                        out += '\'';
                        ++pos;
                    } else {
                        return true;
                    }
                } else {
                    out += c;
                }
            } else {
                if (c == '"') return true;
                if (c == '\\') {
                    if (pos >= s.size()) break;
                    const char e = s[pos++];
                    switch (e) {
                        case 'n': out += '\n'; break;
                        case 'r': out += '\r'; break;
                        case 't': out += '\t'; break;
                        case '\\': out += '\\'; break;
                        case '"': out += '"'; break;
                        case '/': out += '/'; break;
                        case '0': out += '\0'; break;
                        default: out += e; break;
                    }
                } else {
                    out += c;
                }
            }
        }
        err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") + std::string("unterminated string");
        return false;
    }

    bool parseFlowKey(const std::string& s, size_t& pos, std::string& key, int lineNo, std::string& err) {
        skipWs(s, pos);
        if (pos < s.size() && (s[pos] == '\'' || s[pos] == '"')) {
            return parseQuoted(s, pos, key, lineNo, err);
        }
        const size_t start = pos;
        while (pos < s.size() && s[pos] != ':' && s[pos] != ',' && s[pos] != '}') ++pos;
        key = trimCopy(s.substr(start, pos - start));
        if (key.empty()) {
            err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") + std::string("empty key in flow map");
            return false;
        }
        return true;
    }

    bool parseFlowValue(const std::string& s, size_t& pos, YamlNode& out, int lineNo, std::string& err) {
        skipWs(s, pos);
        if (pos >= s.size()) {
            out = YamlNode{};
            return true;
        }
        if (s[pos] == '[') {
            ++pos;
            out = YamlNode{};
            out.type = YamlNode::Type::Sequence;
            skipWs(s, pos);
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                return true;
            }
            while (pos < s.size()) {
                YamlNode elem;
                if (!parseFlowValue(s, pos, elem, lineNo, err)) return false;
                out.seq.push_back(std::move(elem));
                skipWs(s, pos);
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    skipWs(s, pos);
                    if (pos < s.size() && s[pos] == ']') {
                        ++pos;
                        return true;
                    }
                } else if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    return true;
                } else {
                    err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") +
                          std::string("expected ',' or ']' in sequence");
                    return false;
                }
            }
            err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") + std::string("unclosed '['");
            return false;
        }
        if (s[pos] == '{') {
            ++pos;
            out = YamlNode{};
            out.type = YamlNode::Type::Map;
            skipWs(s, pos);
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                return true;
            }
            while (pos < s.size()) {
                std::string k;
                if (!parseFlowKey(s, pos, k, lineNo, err)) return false;
                skipWs(s, pos);
                if (pos >= s.size() || s[pos] != ':') {
                    err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") +
                          std::string("expected ':' after key '") + k + "'";
                    return false;
                }
                ++pos;
                YamlNode v;
                skipWs(s, pos);
                if (pos < s.size() && (s[pos] == ',' || s[pos] == '}')) {
                    v = YamlNode{};
                } else if (!parseFlowValue(s, pos, v, lineNo, err)) {
                    return false;
                }
                out.map.emplace_back(std::move(k), std::move(v));
                skipWs(s, pos);
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    skipWs(s, pos);
                    if (pos < s.size() && s[pos] == '}') {
                        ++pos;
                        return true;
                    }
                } else if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    return true;
                } else {
                    err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") +
                          std::string("expected ',' or '}' in map");
                    return false;
                }
            }
            err = (lineNo > 0 ? "line " + std::to_string(lineNo) + ": " : "") + std::string("unclosed '{'");
            return false;
        }
        if (s[pos] == '\'' || s[pos] == '"') {
            std::string str;
            if (!parseQuoted(s, pos, str, lineNo, err)) return false;
            out = YamlNode::makeScalar(std::move(str), true);
            return true;
        }
        const size_t start = pos;
        while (pos < s.size() && s[pos] != ',' && s[pos] != ']' && s[pos] != '}') ++pos;
        std::string sc = trimCopy(s.substr(start, pos - start));
        if (sc == "null" || sc == "~") out = YamlNode{};
        else out = YamlNode::makeScalar(std::move(sc), false);
        return true;
    }

    bool parseInlineScalarOrFlow(const std::string& s, YamlNode& out, int lineNo, std::string& err) {
        const std::string t = trimCopy(s);
        if (t.empty()) {
            out = YamlNode{};
            return true;
        }
        if (t[0] == '[' || t[0] == '{' || t[0] == '\'' || t[0] == '"') {
            size_t pos = 0;
            if (!parseFlowValue(t, pos, out, lineNo, err)) return false;
            skipWs(t, pos);
            if (pos < t.size()) {
                err = "line " + std::to_string(lineNo) + ": unexpected trailing characters '" + t.substr(pos) + "'";
                return false;
            }
            return true;
        }
        if (t == "null" || t == "~") out = YamlNode{};
        else out = YamlNode::makeScalar(t, false);
        return true;
    }

    bool parseKeyString(const std::string& rawKey, std::string& out, int lineNo, std::string& err) {
        const std::string t = trimCopy(rawKey);
        if (t.empty()) {
            err = "line " + std::to_string(lineNo) + ": empty mapping key";
            return false;
        }
        if (t[0] == '\'' || t[0] == '"') {
            size_t pos = 0;
            if (!parseQuoted(t, pos, out, lineNo, err)) return false;
            skipWs(t, pos);
            if (pos < t.size()) {
                err = "line " + std::to_string(lineNo) + ": invalid mapping key";
                return false;
            }
            return true;
        }
        out = t;
        return true;
    }

    bool parseBlock(size_t& idx, int expectedIndent, YamlNode& out, std::string& err) {
        if (idx >= lines_.size()) {
            out = YamlNode{};
            return true;
        }
        if (lines_[idx].indent != expectedIndent) {
            err = "line " + std::to_string(lines_[idx].num) + ": unexpected indentation";
            return false;
        }
        if (isSequenceDash(lines_[idx].text)) {
            return parseBlockSeq(idx, expectedIndent, out, err);
        }
        if (findMappingColon(lines_[idx].text) != std::string::npos) {
            return parseBlockMap(idx, expectedIndent, out, err);
        }
        // Single flow or scalar block
        const int ln = lines_[idx].num;
        const std::string txt = lines_[idx].text;
        ++idx;
        return parseInlineScalarOrFlow(txt, out, ln, err);
    }

    bool parseBlockSeq(size_t& idx, int seqIndent, YamlNode& out, std::string& err) {
        out = YamlNode{};
        out.type = YamlNode::Type::Sequence;
        while (idx < lines_.size() && lines_[idx].indent == seqIndent && isSequenceDash(lines_[idx].text)) {
            const int ln = lines_[idx].num;
            std::string rest = trimCopy(lines_[idx].text.substr(1));
            const size_t afterDashIndent =
                lines_[idx].text.size() > 1 ? lines_[idx].text.find_first_not_of(" \t", 1) : std::string::npos;
            const int elemIndent =
                afterDashIndent == std::string::npos ? seqIndent + 2 : seqIndent + static_cast<int>(afterDashIndent);
            ++idx;

            if (rest.empty()) {
                if (idx < lines_.size() && lines_[idx].indent > seqIndent) {
                    YamlNode child;
                    if (!parseBlock(idx, lines_[idx].indent, child, err)) return false;
                    out.seq.push_back(std::move(child));
                } else {
                    out.seq.push_back(YamlNode{});
                }
                continue;
            }

            if (isSequenceDash(rest)) {
                // Nested sequence starting on the same line: "- - x"
                YamlNode nested;
                nested.type = YamlNode::Type::Sequence;
                YamlNode firstElem;
                const std::string subRest = trimCopy(rest.substr(1));
                if (!parseInlineScalarOrFlow(subRest, firstElem, ln, err)) return false;
                nested.seq.push_back(std::move(firstElem));
                if (idx < lines_.size() && lines_[idx].indent == elemIndent && isSequenceDash(lines_[idx].text)) {
                    YamlNode more;
                    if (!parseBlockSeq(idx, elemIndent, more, err)) return false;
                    for (auto& m : more.seq) nested.seq.push_back(std::move(m));
                }
                out.seq.push_back(std::move(nested));
                continue;
            }

            const size_t colon = findMappingColon(rest);
            if (colon != std::string::npos) {
                YamlNode item;
                item.type = YamlNode::Type::Map;
                std::string k;
                if (!parseKeyString(rest.substr(0, colon), k, ln, err)) return false;
                std::string valPart = trimCopy(rest.substr(colon + 1));
                YamlNode v;
                if (!valPart.empty()) {
                    if (!parseInlineScalarOrFlow(valPart, v, ln, err)) return false;
                } else if (idx < lines_.size() && lines_[idx].indent > elemIndent) {
                    if (!parseBlock(idx, lines_[idx].indent, v, err)) return false;
                }
                item.map.emplace_back(std::move(k), std::move(v));

                // Remaining keys of this inline map at elemIndent
                if (idx < lines_.size() && lines_[idx].indent == elemIndent && !isSequenceDash(lines_[idx].text)) {
                    YamlNode tailMap;
                    if (!parseBlockMap(idx, elemIndent, tailMap, err)) return false;
                    for (auto& kv : tailMap.map) item.map.push_back(std::move(kv));
                }
                out.seq.push_back(std::move(item));
                continue;
            }

            YamlNode item;
            if (!parseInlineScalarOrFlow(rest, item, ln, err)) return false;
            out.seq.push_back(std::move(item));
        }
        return true;
    }

    bool parseBlockMap(size_t& idx, int mapIndent, YamlNode& out, std::string& err) {
        out = YamlNode{};
        out.type = YamlNode::Type::Map;
        while (idx < lines_.size() && lines_[idx].indent == mapIndent) {
            if (isSequenceDash(lines_[idx].text)) break;
            const int ln = lines_[idx].num;
            const size_t colon = findMappingColon(lines_[idx].text);
            if (colon == std::string::npos) {
                err = "line " + std::to_string(ln) + ": expected 'key: value' mapping entry";
                return false;
            }
            std::string k;
            if (!parseKeyString(lines_[idx].text.substr(0, colon), k, ln, err)) return false;
            const std::string valPart = trimCopy(lines_[idx].text.substr(colon + 1));
            ++idx;

            YamlNode v;
            if (!valPart.empty()) {
                if (!parseInlineScalarOrFlow(valPart, v, ln, err)) return false;
            } else if (idx < lines_.size() && lines_[idx].indent > mapIndent) {
                if (!parseBlock(idx, lines_[idx].indent, v, err)) return false;
            } else if (idx < lines_.size() && lines_[idx].indent == mapIndent && isSequenceDash(lines_[idx].text)) {
                // Allow zero-indented block sequence under a mapping key (valid YAML style)
                if (!parseBlockSeq(idx, mapIndent, v, err)) return false;
            }
            out.map.emplace_back(std::move(k), std::move(v));
        }
        return true;
    }
};

// --------------------------------------------------------------------------- Score semantic builder

struct Ctx {
    Score& sc;
    void err(const std::string& m) { sc.diagnostics.push_back({true, m}); }
    void warn(const std::string& m) { sc.diagnostics.push_back({false, m}); }
};

inline bool toNumber(const YamlNode& n, double& out) {
    if (!n.isScalar() || n.quoted) return false;
    return parseStrictDouble(n.scalar, out);
}

inline bool toNumberLoose(const YamlNode& n, double& out) {
    if (!n.isScalar()) return false;
    return parseStrictDouble(n.scalar, out);
}

// Number or {random: [a, b]}
inline bool parseNumNode(const YamlNode& n, Num& out) {
    double v = 0.0;
    if (toNumberLoose(n, v)) {
        out = Num{false, v, 0.0};
        return true;
    }
    if (n.isMap() && n.map.size() == 1 && n.map[0].first == "random") {
        const YamlNode& r = n.map[0].second;
        if (r.isSequence() && r.seq.size() == 2) {
            double a = 0.0, b = 0.0;
            if (toNumberLoose(r.seq[0], a) && toNumberLoose(r.seq[1], b)) {
                out = Num{true, a, b};
                return true;
            }
        }
    }
    return false;
}

inline Atom parseAtomNode(const YamlNode& n) {
    double v = 0.0;
    if (!n.quoted && toNumber(n, v)) return Atom::number(v);
    return Atom::symbol(n.scalar);
}

inline bool parseValueNode(const YamlNode& n, Value& out, std::string& why) {
    Num one;
    if (n.isScalar()) {
        if (!n.quoted && parseNumNode(n, one)) {
            out.kind = Value::Kind::Jump;
            out.n = {one};
        } else {
            out.kind = Value::Kind::Symbol;
            out.sym = n.scalar;
        }
        return true;
    }
    if (n.isMap()) {
        if (parseNumNode(n, one)) {
            out.kind = Value::Kind::Jump;
            out.n = {one};
            return true;
        }
        why = "invalid map value (expected {random: [min, max]})";
        return false;
    }
    if (n.isSequence()) {
        if (n.seq.size() != 2 && n.seq.size() != 3) {
            why = "ramp must have 2 ([to, ms]) or 3 ([from, to, ms]) elements";
            return false;
        }
        out.n.clear();
        for (size_t i = 0; i < n.seq.size(); ++i) {
            Num x;
            if (!parseNumNode(n.seq[i], x)) {
                why = "ramp element " + std::to_string(i + 1) + " is not a number";
                return false;
            }
            out.n.push_back(x);
        }
        out.kind = (n.seq.size() == 2) ? Value::Kind::Ramp2 : Value::Kind::Ramp3;
        return true;
    }
    why = "empty value";
    return false;
}

inline void parseTargets(const YamlNode& root, Ctx& c) {
    const YamlNode* t = root.get("targets");
    if (!t || t->isNull()) return;
    if (!t->isMap()) {
        c.err("'targets' must be a map of name -> definition");
        return;
    }
    for (const auto& kv : t->map) {
        Target tg;
        tg.name = kv.first;
        const YamlNode& d = kv.second;
        const std::string ctx = "target '" + tg.name + "': ";
        if (!d.isMap()) {
            c.err(ctx + "definition must be a map");
            continue;
        }
        const YamlNode* recvN = d.get("recv");
        if (!recvN || !recvN->isScalar() || recvN->scalar.empty()) {
            c.err(ctx + "missing 'recv' ([receive] name)");
            continue;
        }
        tg.recv = recvN->scalar;

        if (const YamlNode* fmtN = d.get("format")) {
            const std::string f = fmtN->scalar;
            if (f == "named") tg.format = Format::Named;
            else if (f == "list") tg.format = Format::List;
            else c.err(ctx + "'format' must be 'named' or 'list' (got '" + f + "')");
        }
        if (const YamlNode* prefN = d.get("prefix")) {
            if (prefN->isScalar()) tg.prefix.push_back(parseAtomNode(*prefN));
            else if (prefN->isSequence())
                for (const auto& a : prefN->seq) tg.prefix.push_back(parseAtomNode(a));
            else if (!prefN->isNull())
                c.err(ctx + "'prefix' must be a value or a list");
        }
        if (const YamlNode* parN = d.get("params")) {
            if (!parN->isSequence()) {
                if (!parN->isNull()) c.err(ctx + "'params' must be a list of names");
            } else {
                std::set<std::string> seen;
                for (const auto& p : parN->seq) {
                    const std::string pn = p.scalar;
                    if (!seen.insert(pn).second) c.err(ctx + "duplicate parameter '" + pn + "'");
                    tg.params.push_back(pn);
                }
            }
        }
        if (const YamlNode* defN = d.get("defaults")) {
            if (!defN->isMap()) {
                if (!defN->isNull()) c.err(ctx + "'defaults' must be a map");
            } else {
                for (const auto& di : defN->map) {
                    double v = 0.0;
                    if (!toNumberLoose(di.second, v)) {
                        c.err(ctx + "default for '" + di.first + "' is not a number");
                        continue;
                    }
                    tg.defaults[di.first] = v;
                }
            }
        }
        if (tg.format == Format::List && tg.params.empty())
            c.err(ctx + "format 'list' requires 'params' (order of list values)");
        if (!tg.params.empty()) {
            for (const auto& dv : tg.defaults) {
                if (std::find(tg.params.begin(), tg.params.end(), dv.first) == tg.params.end())
                    c.err(ctx + "default '" + dv.first + "' is not listed in 'params'");
            }
        }
        if (c.sc.findTarget(tg.name) >= 0) {
            c.err(ctx + "duplicate target name");
            continue;
        }
        c.sc.targets.push_back(std::move(tg));
    }
}

inline void parseAction(const YamlNode& a, Event& ev, Ctx& c) {
    const std::string ctx = "event '" + ev.id + "': ";
    if (!a.isMap()) {
        c.err(ctx + "each item in 'do' must be a map");
        return;
    }
    double at = 0.0;
    if (const YamlNode* atN = a.get("at")) {
        if (!toNumberLoose(*atN, at) || at < 0.0) {
            c.err(ctx + "'at' must be a number >= 0 (ms)");
            at = 0.0;
        }
    }
    for (const auto& kv : a.map) {
        const std::string& key = kv.first;
        if (key == "at") continue;

        Action act;
        act.at_ms = at;

        if (key == "raw") {
            const YamlNode& r = kv.second;
            const YamlNode* toN = r.get("to");
            if (!r.isMap() || !toN || !toN->isScalar() || toN->scalar.empty()) {
                c.err(ctx + "'raw' must be {to: <receive>, msg: [...]}");
                continue;
            }
            act.kind = Action::Kind::Raw;
            act.rawRecv = toN->scalar;
            if (const YamlNode* msgN = r.get("msg")) {
                if (msgN->isSequence()) {
                    for (const auto& m : msgN->seq) act.rawMsg.push_back(parseAtomNode(m));
                } else if (!msgN->isNull()) {
                    act.rawMsg.push_back(parseAtomNode(*msgN));
                }
            }
            ev.actions.push_back(std::move(act));
            continue;
        }

        const int ti = c.sc.findTarget(key);
        if (ti < 0) {
            c.err(ctx + "unknown target '" + key + "' (declare it in 'targets:')");
            continue;
        }
        const Target& tg = c.sc.targets[static_cast<size_t>(ti)];
        act.kind = Action::Kind::Set;
        act.target = ti;
        if (!kv.second.isMap()) {
            c.err(ctx + "'" + key + "' must receive a parameter: value map");
            continue;
        }
        bool bad = false;
        for (const auto& pi : kv.second.map) {
            const std::string& pn = pi.first;
            if (!tg.params.empty() && std::find(tg.params.begin(), tg.params.end(), pn) == tg.params.end()) {
                c.err(ctx + "'" + key + "' has no parameter '" + pn + "'");
                bad = true;
                continue;
            }
            Value v;
            std::string why;
            if (!parseValueNode(pi.second, v, why)) {
                c.err(ctx + key + "." + pn + ": " + why);
                bad = true;
                continue;
            }
            if (tg.format == Format::List &&
                (v.kind == Value::Kind::Ramp2 || v.kind == Value::Kind::Ramp3 || v.kind == Value::Kind::Symbol)) {
                c.err(ctx + key + "." + pn + ": target with format 'list' accepts only numbers (use 'named' for ramps)");
                bad = true;
                continue;
            }
            act.sets.emplace_back(pn, std::move(v));
        }
        if (!bad) ev.actions.push_back(std::move(act));
    }
}

inline void parseEvents(const YamlNode& root, Ctx& c) {
    const YamlNode* evs = root.get("events");
    if (!evs || evs->isNull()) {
        c.err("missing 'events'");
        return;
    }
    if (!evs->isSequence()) {
        c.err("'events' must be a list");
        return;
    }
    for (const auto& e : evs->seq) {
        const YamlNode* idN = e.get("id");
        if (!e.isMap() || !idN || !idN->isScalar() || idN->scalar.empty()) {
            c.err("every event must have an 'id'");
            continue;
        }
        Event ev;
        ev.id = idN->scalar;
        if (const YamlNode* descN = e.get("desc")) {
            if (descN->isScalar()) ev.desc = descN->scalar;
        }
        if (c.sc.findEvent(ev.id) >= 0) {
            c.err("duplicate event id '" + ev.id + "'");
            continue;
        }
        if (const YamlNode* doN = e.get("do")) {
            if (!doN->isNull()) {
                if (!doN->isSequence()) c.err("event '" + ev.id + "': 'do' must be a list");
                else
                    for (const auto& a : doN->seq) parseAction(a, ev, c);
            }
        }
        c.sc.events.push_back(std::move(ev));
    }
}

inline void parseSequence(const YamlNode& root, Ctx& c) {
    const YamlNode* s = root.get("sequence");
    if (!s || s->isNull()) {
        for (size_t i = 0; i < c.sc.events.size(); ++i) c.sc.sequence.push_back(static_cast<int>(i));
        return;
    }
    if (!s->isSequence()) {
        c.err("'sequence' must be a list of event ids");
        return;
    }
    for (const auto& item : s->seq) {
        const int ei = c.sc.findEvent(item.scalar);
        if (ei < 0) c.err("'sequence' references unknown event '" + item.scalar + "'");
        else c.sc.sequence.push_back(ei);
    }
}

inline std::shared_ptr<Score> buildScore(const YamlNode& root) {
    auto sc = std::make_shared<Score>();
    Ctx c{*sc};
    if (!root.isMap()) {
        c.err("file must be a YAML map (piece/targets/events/sequence)");
        return sc;
    }
    if (const YamlNode* p = root.get("piece")) {
        if (p->isScalar()) sc->piece = p->scalar;
    }
    parseTargets(root, c);
    parseEvents(root, c);
    parseSequence(root, c);

    std::set<int> inSeq(sc->sequence.begin(), sc->sequence.end());
    for (size_t i = 0; i < sc->events.size(); ++i) {
        if (!inSeq.count(static_cast<int>(i)))
            c.warn("event '" + sc->events[i].id + "' is not in 'sequence' (triggers only via go/fire)");
    }
    return sc;
}

}  // namespace detail

// Revalidate an in-memory Score after GUI or message edits.
inline void validateScore(Score& sc) {
    sc.diagnostics.clear();
    std::set<std::string> targetNames;
    for (const auto& tg : sc.targets) {
        const std::string ctx = "target '" + tg.name + "': ";
        if (tg.name.empty()) sc.diagnostics.push_back({true, "target with empty name"});
        if (!targetNames.insert(tg.name).second) sc.diagnostics.push_back({true, ctx + "duplicate target name"});
        if (tg.recv.empty()) sc.diagnostics.push_back({true, ctx + "missing 'recv'"});
        if (tg.format == Format::List && tg.params.empty())
            sc.diagnostics.push_back({true, ctx + "format 'list' requires 'params'"});
        std::set<std::string> pset;
        for (const auto& p : tg.params) {
            if (!pset.insert(p).second) sc.diagnostics.push_back({true, ctx + "duplicate parameter '" + p + "'"});
        }
        if (!tg.params.empty()) {
            for (const auto& kv : tg.defaults) {
                if (pset.find(kv.first) == pset.end())
                    sc.diagnostics.push_back({true, ctx + "default '" + kv.first + "' is not in 'params'"});
            }
        }
    }

    std::set<std::string> eventIds;
    for (const auto& ev : sc.events) {
        const std::string ctx = "event '" + ev.id + "': ";
        if (ev.id.empty()) sc.diagnostics.push_back({true, "event with empty id"});
        if (!eventIds.insert(ev.id).second) sc.diagnostics.push_back({true, "duplicate event id '" + ev.id + "'"});
        for (const auto& act : ev.actions) {
            if (act.at_ms < 0.0) sc.diagnostics.push_back({true, ctx + "'at' must be >= 0"});
            if (act.kind == Action::Kind::Raw) {
                if (act.rawRecv.empty()) sc.diagnostics.push_back({true, ctx + "raw action missing 'to'"});
            } else {
                if (act.target < 0 || act.target >= static_cast<int>(sc.targets.size())) {
                    sc.diagnostics.push_back({true, ctx + "action references invalid target"});
                    continue;
                }
                const Target& tg = sc.targets[static_cast<size_t>(act.target)];
                for (const auto& kv : act.sets) {
                    if (!tg.params.empty() &&
                        std::find(tg.params.begin(), tg.params.end(), kv.first) == tg.params.end()) {
                        sc.diagnostics.push_back({true, ctx + "'" + tg.name + "' has no parameter '" + kv.first + "'"});
                    }
                    if (tg.format == Format::List && kv.second.kind != Value::Kind::Jump) {
                        sc.diagnostics.push_back(
                            {true, ctx + tg.name + "." + kv.first + ": list target accepts only numbers"});
                    }
                }
            }
        }
    }

    std::set<int> inSeq;
    for (int idx : sc.sequence) {
        if (idx < 0 || idx >= static_cast<int>(sc.events.size())) {
            sc.diagnostics.push_back({true, "sequence references invalid event index"});
        } else {
            inSeq.insert(idx);
        }
    }
    for (size_t i = 0; i < sc.events.size(); ++i) {
        if (!inSeq.count(static_cast<int>(i))) {
            sc.diagnostics.push_back(
                {false, "event '" + sc.events[i].id + "' is not in 'sequence' (triggers only via go/fire)"});
        }
    }
}

inline std::shared_ptr<Score> loadScoreText(const std::string& yamlText) {
    detail::YamlNode root;
    std::string err;
    detail::Parser p;
    if (!p.parseDocument(yamlText, root, err)) {
        auto sc = std::make_shared<Score>();
        sc->diagnostics.push_back({true, "invalid YAML: " + err});
        return sc;
    }
    return detail::buildScore(root);
}

inline std::shared_ptr<Score> loadScoreFile(const std::string& path) {
    std::ifstream f(path);
    if (!f.good()) {
        auto sc = std::make_shared<Score>();
        sc->diagnostics.push_back({true, "could not read '" + path + "'"});
        return sc;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return loadScoreText(ss.str());
}

// --------------------------------------------------------------------------- Inline value & atom parsers

inline bool parseInlineValue(const std::string& text, Value& out, std::string& err) {
    const std::string t = detail::trimCopy(text);
    if (t.empty()) {
        err = "empty value";
        return false;
    }

    // YAML-like syntax starting with '[', '{', single or double quote
    if (t[0] == '[' || t[0] == '{' || t[0] == '\'' || t[0] == '"') {
        detail::YamlNode node;
        detail::Parser p;
        if (!p.parseInlineValueNode(t, node, err)) return false;
        return detail::parseValueNode(node, out, err);
    }

    // Shorthand: "~a..b"
    if (t.size() > 3 && t[0] == '~') {
        std::string inner = t.substr(1);
        if (inner.front() == '[' && inner.back() == ']') inner = inner.substr(1, inner.size() - 2);
        const size_t dots = inner.find("..");
        if (dots != std::string::npos) {
            double a = 0.0, b = 0.0;
            if (parseStrictDouble(detail::trimCopy(inner.substr(0, dots)), a) &&
                parseStrictDouble(detail::trimCopy(inner.substr(dots + 2)), b)) {
                out.kind = Value::Kind::Jump;
                out.n = {Num{true, a, b}};
                return true;
            }
        }
    }

    // Shorthand: "rand min max"
    {
        std::istringstream in(t);
        std::string head;
        if (in >> head && (head == "rand" || head == "random")) {
            double a = 0.0, b = 0.0;
            std::string extra;
            if ((in >> a >> b) && !(in >> extra)) {
                out.kind = Value::Kind::Jump;
                out.n = {Num{true, a, b}};
                return true;
            }
        }
    }

    // Shorthand: "-> to ms" or "from -> to ms"
    const size_t arrow = t.find("->");
    if (arrow != std::string::npos) {
        const std::string left = detail::trimCopy(t.substr(0, arrow));
        std::string right = detail::trimCopy(t.substr(arrow + 2));
        for (char& c : right) {
            if (c == '(' || c == ')' || c == ',') c = ' ';
        }
        // Strip optional "ms" suffix
        if (right.size() >= 2) {
            const size_t ms = right.rfind("ms");
            if (ms != std::string::npos && detail::trimCopy(right.substr(ms + 2)).empty()) {
                right = right.substr(0, ms);
            }
        }
        std::istringstream rin(right);
        std::vector<double> rnums;
        std::string tok;
        bool ok = true;
        while (rin >> tok) {
            double v = 0.0;
            if (!parseStrictDouble(tok, v)) {
                ok = false;
                break;
            }
            rnums.push_back(v);
        }
        if (ok && rnums.size() == 2) {
            if (left.empty()) {
                out.kind = Value::Kind::Ramp2;
                out.n = {Num{false, rnums[0], 0.0}, Num{false, rnums[1], 0.0}};
                return true;
            }
            double fromV = 0.0;
            if (parseStrictDouble(left, fromV)) {
                out.kind = Value::Kind::Ramp3;
                out.n = {Num{false, fromV, 0.0}, Num{false, rnums[0], 0.0}, Num{false, rnums[1], 0.0}};
                return true;
            }
        }
        err = "invalid ramp syntax (use 'to ms', 'from -> to ms', or '[from, to, ms]')";
        return false;
    }

    // Space-separated numbers: 1 -> Jump, 2 -> Ramp2, 3 -> Ramp3; otherwise Symbol
    std::istringstream in(t);
    std::vector<std::string> tokens;
    std::string tok;
    while (in >> tok) tokens.push_back(tok);

    if (tokens.size() >= 1 && tokens.size() <= 3) {
        std::vector<double> nums;
        bool allNum = true;
        for (const auto& s : tokens) {
            double v = 0.0;
            if (!parseStrictDouble(s, v)) {
                allNum = false;
                break;
            }
            nums.push_back(v);
        }
        if (allNum) {
            out.n.clear();
            for (double v : nums) out.n.push_back(Num{false, v, 0.0});
            out.kind = (nums.size() == 1) ? Value::Kind::Jump
                       : (nums.size() == 2) ? Value::Kind::Ramp2
                                            : Value::Kind::Ramp3;
            return true;
        }
    }

    out.kind = Value::Kind::Symbol;
    out.n.clear();
    out.sym = t;
    return true;
}

inline std::vector<Atom> parseAtomsLine(const std::string& text) {
    std::vector<Atom> out;
    std::string t = detail::trimCopy(text);
    if (t.empty()) return out;
    if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
        detail::YamlNode n;
        detail::Parser p;
        std::string err;
        if (p.parseInlineValueNode(t, n, err) && n.isSequence()) {
            for (const auto& item : n.seq) out.push_back(detail::parseAtomNode(item));
            return out;
        }
    }
    std::istringstream in(t);
    std::string tok;
    while (in >> tok) {
        double v = 0.0;
        if (parseStrictDouble(tok, v)) out.push_back(Atom::number(v));
        else out.push_back(Atom::symbol(tok));
    }
    return out;
}

// --------------------------------------------------------------------------- YAML serializer

namespace detail {

inline bool needsYamlQuotes(const std::string& s, bool forceQuoteNumericLeadingZero = false) {
    if (s.empty()) return true;
    if (s.front() == ' ' || s.back() == ' ' || s.front() == '-' || s.front() == '?' || s.front() == '!' ||
        s.front() == '&' || s.front() == '*' || s.front() == '@' || s.front() == '`' || s.front() == '|' ||
        s.front() == '>' || s.front() == '%' || s.front() == '\'' || s.front() == '"')
        return true;
    if (s == "null" || s == "~" || s == "true" || s == "false") return true;
    if (forceQuoteNumericLeadingZero && s.size() >= 2 && s[0] == '0' && std::isdigit(static_cast<unsigned char>(s[1])))
        return true;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\n' || c == '\r' || c == '\t' || c == '#' || c == '[' || c == ']' || c == '{' || c == '}' ||
            c == ',')
            return true;
        if (c == ':' && (i + 1 == s.size() || s[i + 1] == ' ')) return true;
    }
    return false;
}

inline std::string quoteYamlScalar(const std::string& s, bool forceQuoteLeadingZero = false) {
    if (!needsYamlQuotes(s, forceQuoteLeadingZero)) return s;
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    out += "\"";
    return out;
}

inline std::string serializeAtomYaml(const Atom& a) {
    return a.isSymbol ? quoteYamlScalar(a.s, true) : formatNum(a.f);
}

inline std::string serializeValueYaml(const Value& v) {
    if (v.kind == Value::Kind::Symbol) return quoteYamlScalar(v.sym, true);
    return formatValueYaml(v);
}

}  // namespace detail

inline std::string serializeScore(const Score& sc) {
    std::ostringstream out;
    if (!sc.piece.empty()) {
        out << "piece: " << detail::quoteYamlScalar(sc.piece) << "\n\n";
    }

    if (!sc.targets.empty()) {
        out << "targets:\n";
        for (const auto& tg : sc.targets) {
            out << "  " << detail::quoteYamlScalar(tg.name) << ":\n";
            out << "    recv: " << detail::quoteYamlScalar(tg.recv) << "\n";
            if (tg.format == Format::List) out << "    format: list\n";
            if (!tg.prefix.empty()) {
                if (tg.prefix.size() == 1) {
                    out << "    prefix: " << detail::serializeAtomYaml(tg.prefix[0]) << "\n";
                } else {
                    out << "    prefix: [";
                    for (size_t i = 0; i < tg.prefix.size(); ++i) {
                        if (i) out << ", ";
                        out << detail::serializeAtomYaml(tg.prefix[i]);
                    }
                    out << "]\n";
                }
            }
            if (!tg.params.empty()) {
                out << "    params: [";
                for (size_t i = 0; i < tg.params.size(); ++i) {
                    if (i) out << ", ";
                    out << detail::quoteYamlScalar(tg.params[i]);
                }
                out << "]\n";
            }
            if (!tg.defaults.empty()) {
                out << "    defaults: {";
                bool first = true;
                for (const auto& kv : tg.defaults) {
                    if (!first) out << ", ";
                    first = false;
                    out << detail::quoteYamlScalar(kv.first) << ": " << formatNum(kv.second);
                }
                out << "}\n";
            }
        }
        out << "\n";
    }

    out << "events:\n";
    if (sc.events.empty()) {
        out << "  []\n";
    } else {
        for (const auto& ev : sc.events) {
            out << "  - id: " << detail::quoteYamlScalar(ev.id, true) << "\n";
            if (!ev.desc.empty()) {
                out << "    desc: " << detail::quoteYamlScalar(ev.desc) << "\n";
            }
            if (!ev.actions.empty()) {
                out << "    do:\n";
                for (const auto& act : ev.actions) {
                    const bool hasAt = act.at_ms > 0.0;
                    if (hasAt) out << "      - at: " << formatNum(act.at_ms) << "\n        ";
                    else out << "      - ";

                    if (act.kind == Action::Kind::Raw) {
                        out << "raw: {to: " << detail::quoteYamlScalar(act.rawRecv);
                        if (!act.rawMsg.empty()) {
                            out << ", msg: [";
                            for (size_t i = 0; i < act.rawMsg.size(); ++i) {
                                if (i) out << ", ";
                                out << detail::serializeAtomYaml(act.rawMsg[i]);
                            }
                            out << "]";
                        }
                        out << "}\n";
                    } else if (act.target >= 0 && act.target < static_cast<int>(sc.targets.size())) {
                        const std::string& tname = sc.targets[static_cast<size_t>(act.target)].name;
                        out << detail::quoteYamlScalar(tname) << ": {";
                        for (size_t i = 0; i < act.sets.size(); ++i) {
                            if (i) out << ", ";
                            out << detail::quoteYamlScalar(act.sets[i].first) << ": "
                                << detail::serializeValueYaml(act.sets[i].second);
                        }
                        out << "}\n";
                    }
                }
            }
        }
    }

    out << "\nsequence: [";
    for (size_t i = 0; i < sc.sequence.size(); ++i) {
        if (i) out << ", ";
        const int ei = sc.sequence[i];
        if (ei >= 0 && ei < static_cast<int>(sc.events.size())) {
            out << detail::quoteYamlScalar(sc.events[static_cast<size_t>(ei)].id, true);
        }
    }
    out << "]\n";
    return out.str();
}

inline bool saveScoreFile(const std::string& path, const Score& sc, std::string& err) {
    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f.good()) {
        err = "could not write '" + path + "'";
        return false;
    }
    f << serializeScore(sc);
    if (!f.good()) {
        err = "write error for '" + path + "'";
        return false;
    }
    return true;
}

// --------------------------------------------------------------------------- Playback engine

struct OutMsg {
    double at_ms = 0.0;
    std::string recv;
    std::vector<Atom> msg;  // empty = bang; first symbol = selector
};

class Engine {
public:
    explicit Engine(std::shared_ptr<const Score> score = nullptr, unsigned seedVal = 0)
        : rng_(seedVal ? seedVal : std::random_device{}()) {
        setScore(std::move(score));
    }

    void setScore(std::shared_ptr<const Score> score) {
        score_ = std::move(score);
        reset();
    }

    // Update the score after an in-place edit while keeping cursor and matching list target state.
    void updateScorePreserveCursor(std::shared_ptr<const Score> newScore, int newCursor) {
        std::map<std::string, std::map<std::string, double>> prevVals;
        if (score_) {
            for (size_t ti = 0; ti < score_->targets.size() && ti < state_.size(); ++ti) {
                const Target& t = score_->targets[ti];
                std::map<std::string, double> pv;
                for (size_t pi = 0; pi < t.params.size() && pi < state_[ti].size(); ++pi) {
                    pv[t.params[pi]] = state_[ti][pi];
                }
                prevVals[t.name] = std::move(pv);
            }
        }
        score_ = std::move(newScore);
        state_.clear();
        if (score_) {
            for (const auto& t : score_->targets) {
                std::vector<double> st(t.params.size(), 0.0);
                auto oldIt = prevVals.find(t.name);
                for (size_t i = 0; i < t.params.size(); ++i) {
                    auto d = t.defaults.find(t.params[i]);
                    if (d != t.defaults.end()) st[i] = d->second;
                    if (oldIt != prevVals.end()) {
                        auto pvIt = oldIt->second.find(t.params[i]);
                        if (pvIt != oldIt->second.end()) st[i] = pvIt->second;
                    }
                }
                state_.push_back(std::move(st));
            }
        }
        cursor_ = newCursor;
    }

    const Score* score() const { return score_.get(); }
    void seed(unsigned s) { rng_.seed(s); }

    void reset() {
        cursor_ = -1;
        state_.clear();
        if (!score_) return;
        for (const auto& t : score_->targets) {
            std::vector<double> st(t.params.size(), 0.0);
            for (size_t i = 0; i < t.params.size(); ++i) {
                auto d = t.defaults.find(t.params[i]);
                if (d != t.defaults.end()) st[i] = d->second;
            }
            state_.push_back(std::move(st));
        }
    }

    std::vector<OutMsg> fire(int eventIndex) {
        std::vector<OutMsg> out;
        if (!score_ || eventIndex < 0 || eventIndex >= static_cast<int>(score_->events.size())) return out;

        for (const Action& a : score_->events[static_cast<size_t>(eventIndex)].actions) {
            if (a.kind == Action::Kind::Raw) {
                out.push_back({a.at_ms, a.rawRecv, a.rawMsg});
                continue;
            }
            if (a.target < 0 || a.target >= static_cast<int>(score_->targets.size())) continue;
            const Target& t = score_->targets[static_cast<size_t>(a.target)];

            if (t.format == Format::Named) {
                for (const auto& kv : a.sets) {
                    const Value& v = kv.second;
                    auto base = [&]() {
                        OutMsg m;
                        m.at_ms = a.at_ms;
                        m.recv = t.recv;
                        m.msg = t.prefix;
                        m.msg.push_back(Atom::symbol(kv.first));
                        return m;
                    };
                    switch (v.kind) {
                        case Value::Kind::Jump: {
                            OutMsg m = base();
                            m.msg.push_back(Atom::number(resolve(v.n[0])));
                            out.push_back(std::move(m));
                            break;
                        }
                        case Value::Kind::Symbol: {
                            OutMsg m = base();
                            m.msg.push_back(Atom::symbol(v.sym));
                            out.push_back(std::move(m));
                            break;
                        }
                        case Value::Kind::Ramp2: {
                            OutMsg m = base();
                            m.msg.push_back(Atom::number(resolve(v.n[0])));
                            m.msg.push_back(Atom::number(resolve(v.n[1])));
                            out.push_back(std::move(m));
                            break;
                        }
                        case Value::Kind::Ramp3: {
                            OutMsg j = base();
                            j.msg.push_back(Atom::number(resolve(v.n[0])));
                            out.push_back(std::move(j));
                            OutMsg r = base();
                            r.msg.push_back(Atom::number(resolve(v.n[1])));
                            r.msg.push_back(Atom::number(resolve(v.n[2])));
                            out.push_back(std::move(r));
                            break;
                        }
                    }
                }
            } else {
                auto& st = state_[static_cast<size_t>(a.target)];
                for (const auto& kv : a.sets) {
                    auto it = std::find(t.params.begin(), t.params.end(), kv.first);
                    if (it != t.params.end() && !kv.second.n.empty()) {
                        st[static_cast<size_t>(it - t.params.begin())] = resolve(kv.second.n[0]);
                    }
                }
                OutMsg m;
                m.at_ms = a.at_ms;
                m.recv = t.recv;
                m.msg = t.prefix;
                for (double x : st) m.msg.push_back(Atom::number(x));
                out.push_back(std::move(m));
            }
        }
        std::stable_sort(out.begin(), out.end(),
                         [](const OutMsg& x, const OutMsg& y) { return x.at_ms < y.at_ms; });
        return out;
    }

    int cursor() const { return cursor_; }
    void setCursor(int c) { cursor_ = c; }

    int eventAt(int pos) const {
        if (!score_ || pos < 0 || pos >= static_cast<int>(score_->sequence.size())) return -1;
        return score_->sequence[static_cast<size_t>(pos)];
    }

    int positionOf(int eventIndex) const {
        if (!score_) return -1;
        for (size_t i = 0; i < score_->sequence.size(); ++i)
            if (score_->sequence[i] == eventIndex) return static_cast<int>(i);
        return -1;
    }

private:
    double resolve(const Num& n) {
        if (!n.random) return n.a;
        const double lo = std::min(n.a, n.b), hi = std::max(n.a, n.b);
        return std::uniform_real_distribution<double>(lo, hi)(rng_);
    }

    std::shared_ptr<const Score> score_;
    std::vector<std::vector<double>> state_;
    std::mt19937 rng_;
    int cursor_ = -1;
};

// --------------------------------------------------------------------------- External editor opener

inline std::string getenvStr(const char* k) {
    const char* v = std::getenv(k);
    return v ? v : "";
}

inline std::string configFilePath() {
#ifdef _WIN32
    const std::string a = getenvStr("APPDATA");
    return a.empty() ? "" : a + "\\yamlseq\\config.yaml";
#else
    const std::string x = getenvStr("XDG_CONFIG_HOME");
    if (!x.empty()) return x + "/yamlseq/config.yaml";
    const std::string h = getenvStr("HOME");
    return h.empty() ? "" : h + "/.config/yamlseq/config.yaml";
#endif
}

inline std::string defaultEditorCommand() {
#if defined(_WIN32)
    return "start \"\" {file}";
#elif defined(__APPLE__)
    return "open {file} || open -t {file}";  // -t: no application for .yaml
#else
    return "xdg-open {file}";
#endif
}

inline std::string resolveEditorCommand(const std::string& override_cmd, std::string* source = nullptr) {
    auto pick = [&](const std::string& cmd, const char* src) {
        if (source) *source = src;
        return cmd;
    };
    if (!override_cmd.empty()) return pick(override_cmd, "editor message");
    const std::string env = getenvStr("YAMLSEQ_EDITOR");
    if (!env.empty()) return pick(env, "YAMLSEQ_EDITOR");

    const std::string cfg = configFilePath();
    if (!cfg.empty()) {
        std::ifstream f(cfg);
        if (f.good()) {
            std::ostringstream ss;
            ss << f.rdbuf();
            detail::YamlNode root;
            detail::Parser p;
            std::string err;
            if (p.parseDocument(ss.str(), root, err)) {
                if (const detail::YamlNode* ed = root.get("editor")) {
                    if (ed->isScalar() && !ed->scalar.empty()) return pick(ed->scalar, "config file");
                }
            }
        }
    }
    return pick(defaultEditorCommand(), "system default");
}

inline std::string quoteShellPath(const std::string& p) {
#ifdef _WIN32
    return "\"" + p + "\"";
#else
    std::string q = "'";
    for (char c : p) {
        if (c == '\'') q += "'\\''";
        else q += c;
    }
    return q + "'";
#endif
}

inline std::string buildEditorCommand(const std::string& tmpl, const std::string& path) {
    const std::string q = quoteShellPath(path);
    std::string cmd = tmpl;
    const std::string key = "{file}";
    size_t pos = cmd.find(key);
    if (pos == std::string::npos) {
        cmd += " " + q;
    } else {
        while (pos != std::string::npos) {
            cmd.replace(pos, key.size(), q);
            pos = cmd.find(key, pos + q.size());
        }
    }
#ifndef _WIN32
    cmd = "(" + cmd + ") >/dev/null 2>&1 &";
#endif
    return cmd;
}

inline bool openInEditor(const std::string& path, const std::string& override_cmd, std::string& info) {
    std::string src;
    const std::string tmpl = resolveEditorCommand(override_cmd, &src);
    const std::string cmd = buildEditorCommand(tmpl, path);
    info = cmd + "   (source: " + src + ")";
    return std::system(cmd.c_str()) == 0;
}

// --------------------------------------------------------------------------- Hex encoding for Pd state

inline std::vector<std::string> encodeHexChunks(const std::string& data, size_t maxBytesPerAtom = 100) {
    static const char* kHex = "0123456789abcdef";
    std::vector<std::string> chunks;
    std::string cur = "x";
    size_t count = 0;
    for (unsigned char c : data) {
        cur += kHex[c >> 4];
        cur += kHex[c & 0x0F];
        ++count;
        if (count >= maxBytesPerAtom) {
            chunks.push_back(std::move(cur));
            cur = "x";
            count = 0;
        }
    }
    if (cur.size() > 1 || chunks.empty()) chunks.push_back(std::move(cur));
    return chunks;
}

inline bool decodeHexChunk(const std::string& chunk, std::string& out) {
    if (chunk.empty() || chunk[0] != 'x') return false;
    if (chunk.size() == 1) return true;
    if ((chunk.size() - 1) % 2 != 0) return false;
    for (size_t i = 1; i + 1 < chunk.size(); i += 2) {
        auto hexVal = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hexVal(chunk[i]);
        const int lo = hexVal(chunk[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out += static_cast<char>((hi << 4) | lo);
    }
    return true;
}

}  // namespace cue
}  // namespace gramsci

#endif
