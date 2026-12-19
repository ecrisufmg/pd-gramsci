// gr_balloon.h - how the text of a gr.text balloon is stored in a patch file
//
// Balloon texts may hold anything ("$0", commas, semicolons, numbers), which Pd would read as syntax.
// Each word is stored as one symbol with the characters that matter written as %XX; a word that looks
// like a number is marked with "%n" so that it is not rewritten, and very long words are split ("%+"
// marks a continuation). A line break is the word "<br>". Used by gr.text and by whoever writes
// balloons into a patch (gr.agent).
#ifndef GR_BALLOON_H
#define GR_BALLOON_H

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace gramsci {
namespace balloon {

constexpr const char* kBreak = "<br>";

inline std::vector<std::string> splitText(const std::string& text) {
    std::vector<std::string> words;
    std::string word;
    auto end = [&] {
        if (!word.empty()) words.push_back(word);
        word.clear();
    };
    for (char c : text) {
        if (c == '\n') {
            end();
            words.push_back(kBreak);
        } else if (c == ' ' || c == '\t' || c == '\r') {
            end();
        } else {
            word += c;
        }
    }
    end();
    return words;
}

// the words of a text, ready to be written as symbols
inline std::vector<std::string> encode(const std::string& text) {
    std::vector<std::string> out;
    for (const std::string& word : splitText(text)) {
        std::string e;
        char* end = nullptr;
        std::strtof(word.c_str(), &end);
        if (end && *end == '\0') e = "%n";
        size_t length = 0;
        for (size_t i = 0; i < word.size(); ++i) {
            const char c = word[i];
            // split only between characters, never inside a UTF-8 sequence
            if (length >= 200 && (static_cast<unsigned char>(c) & 0xC0) != 0x80) {
                out.push_back(e);
                e = "%+";
                length = 0;
            }
            if (c == '%' || c == ',' || c == ';' || c == '$' || c == '\\') {
                char hex[4];
                std::snprintf(hex, sizeof hex, "%%%02X", static_cast<unsigned char>(c));
                e += hex;
            } else {
                e += c;
            }
            ++length;
        }
        out.push_back(e);
    }
    return out;
}

inline std::string decode(const std::vector<std::string>& words) {
    std::string text;
    bool lineStart = true;
    for (const std::string& w : words) {
        if (w == kBreak) {
            text += '\n';
            lineStart = true;
            continue;
        }
        size_t i = 0;
        bool joined = false;
        if (w.rfind("%+", 0) == 0) { i = 2; joined = true; }
        else if (w.rfind("%n", 0) == 0) i = 2;
        if (!joined && !lineStart) text += ' ';
        lineStart = false;
        for (; i < w.size(); ++i) {
            if (w[i] == '%' && i + 2 < w.size()) {
                char* end = nullptr;
                const std::string hex = w.substr(i + 1, 2);
                const long v = std::strtol(hex.c_str(), &end, 16);
                if (end == hex.c_str() + 2) {
                    text += static_cast<char>(v);
                    i += 2;
                    continue;
                }
            }
            text += w[i];
        }
    }
    return text;
}

}  // namespace balloon
}  // namespace gramsci

#endif
