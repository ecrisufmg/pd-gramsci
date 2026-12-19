/**
 * @file gr_textedit.h
 * @brief Shared single/multi-line UTF-8 text editing with selection and clipboard support.
 */
#ifndef GR_TEXTEDIT_H
#define GR_TEXTEDIT_H

#include "gr_keymon.h"
#include <algorithm>
#include <string>

namespace gramsci {

struct TextEdit {
    std::string text;
    size_t caret = 0;
    size_t anchor = 0;

    void reset(const std::string& initial, bool selectAll = false) {
        text = initial;
        caret = text.size();
        anchor = selectAll ? 0 : caret;
    }

    bool hasSelection() const { return caret != anchor; }
    size_t selStart() const { return std::min(caret, anchor); }
    size_t selEnd() const { return std::max(caret, anchor); }
    size_t selLen() const { return selEnd() - selStart(); }
    std::string selectedText() const { return hasSelection() ? text.substr(selStart(), selLen()) : std::string(); }

    void selectAll() { anchor = 0; caret = text.size(); }
    void clearSelection() { anchor = caret; }

    size_t stepLeft(size_t at) const {
        if (at == 0) return 0;
        --at;
        while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) --at;
        return at;
    }
    size_t stepRight(size_t at) const {
        if (at >= text.size()) return text.size();
        ++at;
        while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) ++at;
        return at;
    }

    void replaceSelection(const std::string& ins) {
        const size_t s = selStart(), n = selLen();
        text.replace(s, n, ins);
        caret = s + ins.size();
        anchor = caret;
    }

    static std::string encodeUtf8(int code) {
        std::string t;
        if (code < 0x80) t += static_cast<char>(code);
        else if (code < 0x800) {
            t += static_cast<char>(0xC0 | (code >> 6));
            t += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            t += static_cast<char>(0xE0 | ((code >> 12) & 0x0F));
            t += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            t += static_cast<char>(0x80 | (code & 0x3F));
        }
        return t;
    }

    // Returns true if the key was handled (text/selection/clipboard changed).
    bool handleKey(int code, bool allowNewline = false) {
        using namespace gr_keymon;
        if (code == SelectAll) { selectAll(); return true; }
        if (code == Copy) {
            if (hasSelection()) clipboardSet(selectedText());
            return true;
        }
        if (code == Cut) {
            if (hasSelection()) {
                clipboardSet(selectedText());
                replaceSelection("");
            }
            return true;
        }
        if (code == Paste) {
            std::string clip = clipboardGet();
            if (!allowNewline) {
                for (char& c : clip) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            }
            replaceSelection(clip);
            return true;
        }
        if (code == ClearLine) { text.clear(); caret = anchor = 0; return true; }
        if (code == 8 || code == 127 || code == ForwardDelete) {
            if (hasSelection()) replaceSelection("");
            else if (code == ForwardDelete) {
                if (caret < text.size()) text.erase(caret, stepRight(caret) - caret);
            } else if (caret > 0) {
                const size_t from = stepLeft(caret);
                text.erase(from, caret - from);
                caret = anchor = from;
            }
            return true;
        }
        if (code == Left) { caret = hasSelection() ? selStart() : stepLeft(caret); anchor = caret; return true; }
        if (code == Right) { caret = hasSelection() ? selEnd() : stepRight(caret); anchor = caret; return true; }
        if (code == Home) { caret = anchor = 0; return true; }
        if (code == End) { caret = anchor = text.size(); return true; }
        if (code == ShiftLeft) { caret = stepLeft(caret); return true; }
        if (code == ShiftRight) { caret = stepRight(caret); return true; }
        if (code == ShiftHome) { caret = 0; return true; }
        if (code == ShiftEnd) { caret = text.size(); return true; }
        if (code >= 32) {
            replaceSelection(encodeUtf8(code));
            return true;
        }
        return false;
    }

    // Find closest UTF-8 byte index for a pixel offset `relX` inside a single-line string.
    template <typename MeasureFn>
    size_t indexFromX(float relX, MeasureFn measure, size_t lineStart = 0, size_t lineEnd = std::string::npos) const {
        if (lineEnd == std::string::npos || lineEnd > text.size()) lineEnd = text.size();
        if (relX <= 0.0f || lineStart >= lineEnd) return lineStart;
        size_t best = lineStart;
        float prevW = 0.0f;
        size_t i = lineStart;
        while (i < lineEnd) {
            const size_t next = std::min(lineEnd, stepRight(i));
            const float w = measure(text.substr(lineStart, next - lineStart));
            if (relX < (prevW + w) * 0.5f) return i;
            prevW = w;
            best = next;
            i = next;
        }
        return best;
    }
};

} // namespace gramsci

#endif
