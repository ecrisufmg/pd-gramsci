/**
 * @file gr_numedit.h
 * @brief The editing of a number as in gr.numbox: how it is written, the drag of one decimal place and the
 *        typing with digit selection. Used by gr.numbox and by the number rows of gr.ctl.
 *
 * No drawing and no output here: the object lays the text out, repaints and sends.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace gramsci {

struct NumEdit {
    float min_val = -1e9f, max_val = 1e9f;
    float value = 0.0f;
    int digits = 7;                           // digits shown (a float holds about 7)
    bool zeros = false;                       // keep the trailing zeros
    int quantize = 0, decimals = 2;           // 0 off, 1 truncate, 2 round: to `decimals` places
    float big_step = 10.0f, small_step = 0.1f;    // Shift / Alt with Up and Down

    // drag of one place
    bool locked = false;                      // a decimal place was chosen for this drag
    int lock_power = 0;                       // the step is 10^lock_power
    bool cut_pending = false;                 // cut at the chosen place on the first move
    double drag_anchor = 0.0, drag_pixels = 0.0;   // value = anchor + whole pixels * step (no drift)

    // typing
    std::string buffer;
    int caret = 0;                            // selected character; buffer.size(): appending
    bool replace_on_type = false;             // the whole number is selected
    bool edited = false;                      // untouched text does not change the value

    static int quantizeIndex(const std::string& n) {
        return (n == "truncate" || n == "trunc" || n == "1") ? 1 : (n == "round" || n == "2") ? 2 : 0;
    }

    // min and max may be given in either order
    float limit(float v) const { return std::clamp(v, std::min(min_val, max_val), std::max(min_val, max_val)); }

    // v with every place below 10^power zeroed
    static float cutAt(float v, int power) {
        const double unit = std::pow(10.0, power), t = static_cast<double>(v) / unit;
        double n = std::round(t);
        if (std::fabs(t - n) > std::fabs(t) * 1.2e-7) n = std::trunc(t);    // what a float cannot tell apart
        return static_cast<float>(n * unit);
    }

    void lock(int power) {
        lock_power = power;
        locked = true;
        drag_anchor = value;
        drag_pixels = 0.0;
        cut_pending = true;
    }

    void dragLocked(float dy) {
        if (cut_pending) {
            cut_pending = false;
            value = limit(cutAt(value, lock_power));
            drag_anchor = value;
        }
        drag_pixels += dy;
        const double step = std::pow(10.0, lock_power);
        const double wanted = drag_anchor + std::round(drag_pixels) * step;
        value = limit(static_cast<float>(wanted));
        if (value != static_cast<float>(wanted)) {      // at a limit: turning back acts at once
            drag_anchor = value;
            drag_pixels = 0.0;
        }
    }

    // the power of ten of character idx of text (which has a point); right of the text, finer places
    int powerOfIndex(const std::string& text, int idx) const {
        const int dot = static_cast<int>(text.find('.'));
        const int power = idx < dot ? dot - 1 - idx : idx == dot ? 0 : dot - idx;
        return quantize ? std::max(power, -decimals) : power;       // a finer step would not show
    }

    // the value as sent: untouched, or cut / rounded to `decimals` places
    float outValue() const {
        if (!quantize) return value;
        const double p = std::pow(10.0, decimals), t = static_cast<double>(value) * p;
        double n = std::round(t);
        // truncating: 0.7f is 0.69999999, which a float cannot tell from 0.7
        if (quantize == 1 && std::fabs(t - n) > std::fabs(t) * 1.2e-7) n = std::trunc(t);
        return static_cast<float>(n / p);
    }

    // a fixed count of digits, trailing zeros kept, so the places do not move while the value changes
    int places() const {
        if (quantize) return decimals;
        const double a = std::fabs(static_cast<double>(value));
        const int whole = a < 1.0 ? 1 : static_cast<int>(std::floor(std::log10(a))) + 1;
        int n = std::max(0, digits - whole);
        if (locked && lock_power < 0) n = std::max(n, -lock_power);     // a finer place was chosen
        return n;
    }

    std::string display() const {
        char b[64];
        const float v = outValue();
        if (!quantize && v != 0.0f && std::fabs(v) < 1e-4f && !(locked && lock_power < 0))
            std::snprintf(b, sizeof(b), "%.*e", std::max(0, digits - 1), static_cast<double>(v));
        else
            return trimmed(fixed(v, places()));
        return b;
    }

    // without the trailing zeros, except down to the place chosen for the drag
    std::string trimmed(std::string t) const {
        const size_t dot = t.find('.');
        if (zeros || dot == std::string::npos) return t;
        const size_t keep = locked && lock_power < 0 ? dot + 1 + static_cast<size_t>(-lock_power) : dot;
        while (t.size() > keep && t.back() == '0') t.pop_back();
        if (!t.empty() && t.back() == '.') t.pop_back();
        return t;
    }

    // v with n places, extra digits CUT, not rounded. The digits are those the float really holds (7), so
    // 0.7f reads 0.70000 and not 0.69999.
    static std::string fixed(float v, int n) {
        char b[96];
        const double a = std::fabs(static_cast<double>(v));
        const int whole = a == 0.0 ? 1 : static_cast<int>(std::floor(std::log10(a))) + 1;
        const int held = std::max(0, 7 - whole);
        std::snprintf(b, sizeof(b), "%.*f", held, static_cast<double>(v));
        std::string t = b;
        size_t dot = t.find('.');
        if (dot == std::string::npos) {
            dot = t.size();
            t += '.';
        }
        t.resize(dot + 1 + static_cast<size_t>(n), '0');    // cut or pad
        if (n == 0) t.resize(dot);
        return t;
    }

    // position of the digit worth 10^power in a fixed-point text, -1 if it is not there
    static int indexOfPower(const std::string& t, int power) {
        const size_t found = t.find('.');
        const int dot = static_cast<int>(found == std::string::npos ? t.size() : found);
        const int i = power >= 0 ? dot - 1 - power : dot - power;
        const int first = !t.empty() && t[0] == '-' ? 1 : 0;
        return i >= first && i < static_cast<int>(t.size()) ? i : -1;
    }

    void beginTyping() {
        buffer = display();
        replace_on_type = true;
        edited = false;
        caret = static_cast<int>(buffer.size());
    }

    // takes what was typed; false when nothing was
    bool commit() {
        char* end = nullptr;
        const double v = std::strtod(buffer.c_str(), &end);
        if (!edited || end == buffer.c_str() || buffer.empty()) return false;
        value = limit(static_cast<float>(v));
        return true;
    }

    static bool isDigit(char c) { return c >= '0' && c <= '9'; }

    // the next digit from i in direction `by`; the end counts as a place, the point and sign do not
    int digitFrom(int i, int by) const {
        const int n = static_cast<int>(buffer.size());
        for (int k = i + by; k >= 0 && k <= n; k += by)
            if (k == n || isDigit(buffer[static_cast<size_t>(k)])) return k;
        return i;
    }

    // "Left", "Right", "Home", "End"; with Command (Control) the arrows jump
    void moveCaret(std::string key, bool command) {
        if ((key == "Left" || key == "Right") && command) key = key == "Left" ? "Home" : "End";
        const int n = static_cast<int>(buffer.size());
        const int last = digitFrom(n, -1);          // digitFrom(n, -1) == n only with no digit at all
        if (key == "Home") caret = digitFrom(-1, 1);
        else if (key == "End") caret = last;
        else if (replace_on_type) caret = key == "Left" ? digitFrom(-1, 1) : last;     // leaving the selection
        else caret = digitFrom(caret, key == "Left" ? -1 : 1);       // past the last digit: appending
        replace_on_type = false;
    }

    // Up / Down: 1, or the large step with Shift, or the small one with Alt / Option
    void step(int direction, bool shift, bool alt) {
        double from = value;
        if (edited && !buffer.empty()) {            // what was typed so far counts
            char* end = nullptr;
            const double typed = std::strtod(buffer.c_str(), &end);
            if (end != buffer.c_str()) from = typed;
        }
        const double by = shift ? big_step : alt ? small_step : 1.0;
        char clean[48];                             // to what a float holds, so that 0.1 steps stay round
        std::snprintf(clean, sizeof(clean), "%.7g", from + direction * by);
        value = limit(static_cast<float>(std::strtod(clean, nullptr)));
        beginTyping();
    }

    void typeChar(char c) {
        if (replace_on_type) { buffer.clear(); caret = 0; replace_on_type = false; }
        edited = true;
        const size_t at = static_cast<size_t>(std::clamp(caret, 0, static_cast<int>(buffer.size())));
        if (at >= buffer.size()) { buffer += c; caret = static_cast<int>(buffer.size()); }
        else if (c == '.' && isDigit(buffer[at])) {
            const bool last = digitFrom(static_cast<int>(at), 1) == static_cast<int>(buffer.size());
            const bool has_point = buffer.find('.') != std::string::npos;
            if (last) {                                     // takes the digit's place, decimals follow
                buffer.erase(at);
                if (!has_point) buffer += '.';
                caret = static_cast<int>(buffer.size());
            } else if (!has_point) {
                buffer.insert(at, 1, c);
                caret = static_cast<int>(at) + 1;
            }                                               // a second point elsewhere: ignored
        }
        else if (isDigit(c) && isDigit(buffer[at])) {       // replace this digit, go to the next
            buffer[at] = c;
            caret = digitFrom(caret, 1);
        } else {
            buffer.insert(at, 1, c);
            caret = static_cast<int>(at) + 1;
        }
    }

    // removes the selected character, or the last one when appending
    void backspace() {
        edited = true;
        if (replace_on_type) { buffer.clear(); caret = 0; replace_on_type = false; }
        else if (caret < static_cast<int>(buffer.size())) buffer.erase(static_cast<size_t>(caret), 1);
        else if (!buffer.empty()) { buffer.pop_back(); caret = static_cast<int>(buffer.size()); }
    }
};

}  // namespace gramsci
