// Line protocol between the [gr.agent] external and its helper process (C++ or Python): one message
// per line, fields separated by tabs. Backslash, tab, newline and carriage return are escaped.
#pragma once

#include <string>
#include <vector>

namespace gragent {

inline std::string encodeLine(const std::vector<std::string>& fields) {
    std::string out;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i) out += '\t';
        for (char c : fields[i]) {
            if (c == '\\') out += "\\\\";
            else if (c == '\t') out += "\\t";
            else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else out += c;
        }
    }
    out += '\n';
    return out;
}

// `line` without the final newline
inline std::vector<std::string> decodeLine(const std::string& line) {
    std::vector<std::string> fields(1);
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\t') {
            fields.emplace_back();
        } else if (c == '\\' && i + 1 < line.size()) {
            const char n = line[++i];
            fields.back() += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
        } else {
            fields.back() += c;
        }
    }
    return fields;
}

} // namespace gragent
