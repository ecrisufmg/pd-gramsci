/**
 * @file gr_oscui.h
 * @brief Controls shared by gr.osc.send and gr.osc.receive: the UDP port box (drag or type) and the network LED
 *        button that switches the object on and off.
 *
 * The object owns a PortBox, calls init() in setup(), forwards the mouse events that start on the box, forwards
 * onInlet() to onInlet() and provides: int portValue() const, void applyPort(int).
 */
#ifndef GR_OSCUI_H
#define GR_OSCUI_H

#include "gramsci.hpp"
#include "gr_keymon.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace gramsci {
namespace oscui {

constexpr float kButtonW = 22.0f, kBoxH = 20.0f, kPortW = 52.0f;

// A network icon in a small box lit as a LED, as the power button of gr.dac~
inline void drawNetButton(Graphics& g, const theme::Theme& t, float x, float y, bool on, bool fault) {
    const Color lit = fault ? t.rec : t.ledOn;
    g.setColor(t.surface2);
    g.fillRoundedRect(x, y, kButtonW, kBoxH, 4.0f);
    if (on) {
        g.setColor(lit.withAlpha(0.16f));
        g.fillRoundedRect(x, y, kButtonW, kBoxH, 4.0f);
    }
    g.setColor(on ? lit.withAlpha(0.7f) : t.border);
    g.strokeRoundedRect(x + 0.5f, y + 0.5f, kButtonW - 1.0f, kBoxH - 1.0f, 4.0f, 1.0f);
    g.setColor(on ? lit : t.ledOff);
    g.drawLucideIcon("network", x + (kButtonW - 13.0f) * 0.5f, y + (kBoxH - 13.0f) * 0.5f, 13.0f, 1.6f, false);
}

// A press without movement types a new number (digits, Backspace, Enter confirms, Esc cancels, a pause confirms);
// a vertical drag changes it by 1 per pixel, by 100 with Shift. The value is applied at the end of either.
template <class O>
class PortBox {
public:
    static constexpr int kKeys = 110, kLuaKeys = 111;

    ~PortBox() {
        stopCapture();
        if (clock_) clock_free(clock_);
        if (typingBox() == this) typingBox() = nullptr;
    }

    void init(O* owner, int lowest) {
        o_ = owner;
        lowest_ = lowest;
        o_->bindExtra("#key", kKeys);
        o_->bindExtra("luakeys", kLuaKeys);
        clock_ = clock_new(this, reinterpret_cast<t_method>(&PortBox::onTick));
    }

    bool typing() const { return typing_; }
    bool active() const { return typing_ || dragging_; }
    std::string text() const {
        if (typing_) return buffer_ + "_";
        return std::to_string(dragging_ ? preview_ : o_->portValue());
    }

    void press(float y) {
        if (typing_) return;
        pressed_ = true;
        dragging_ = false;
        from_y_ = y;
        from_ = preview_ = o_->portValue();
    }

    bool drag(float y, int mods) {
        if (!pressed_) return false;
        const float d = from_y_ - y;
        if (!dragging_ && std::fabs(d) < 3.0f) return true;
        dragging_ = true;
        const int step = (mods & 1) ? 100 : 1;
        preview_ = clamp(from_ + static_cast<int>(std::lround(d)) * step);
        redraw();
        return true;
    }

    bool release() {
        if (!pressed_) return false;
        pressed_ = false;
        if (dragging_) {
            dragging_ = false;
            apply(preview_);
        } else {
            startTyping();
        }
        return true;
    }

    void startTyping() {
        if (PortBox* other = typingBox()) {
            if (other != this) other->confirm();
        }
        typingBox() = this;
        typing_ = true;
        fresh_ = true;
        buffer_ = std::to_string(o_->portValue());
        idle_ms_ = 0.0;
        capture_ = o_->needsKeyCapture() && gr_keymon::start(true);
        clock_delay(clock_, kPeriodMs);
        redraw();
    }

    void confirm() {
        if (!typing_) return;
        const bool has = !buffer_.empty();
        const long v = has ? std::strtol(buffer_.c_str(), nullptr, 10) : 0;
        finish();
        if (has) apply(clamp(static_cast<int>(std::min(v, 65535L))));
    }

    void cancel() {
        if (typing_) finish();
        pressed_ = dragging_ = false;
    }

    // the keyboard, from #key (number of the key) or from luakeys (down name)
    bool onInlet(int id, int argc, t_atom* argv) {
        if (id != kKeys && id != kLuaKeys) return false;
        if (!typing_) return true;
        int code = 0;
        if (id == kKeys) {
            if (argc < 1 || argv[0].a_type != A_FLOAT) return true;
            code = static_cast<int>(atom_getfloat(&argv[0]));
        } else {
            if (argc < 2 || atom_getfloat(&argv[0]) == 0.0f) return true;
            if (argv[1].a_type == A_FLOAT) code = '0' + static_cast<int>(atom_getfloat(&argv[1]));
            else {
                const std::string n = argv[1].a_w.w_symbol->s_name;
                if (n == "Return" || n == "Enter") code = 10;
                else if (n == "Escape") code = 27;
                else if (n == "BackSpace") code = 8;
                else if (n.size() == 1) code = n[0];
            }
        }
        const double now = clock_getlogicaltime();
        const bool echo = id != echo_id_ && code == echo_code_ && now == echo_time_;
        echo_id_ = id;
        echo_code_ = code;
        echo_time_ = now;
        if (!echo) key(code);
        return true;
    }

private:
    static constexpr double kPeriodMs = 20.0, kIdleMs = 10000.0;

    O* o_ = nullptr;
    int lowest_ = 0, from_ = 0, preview_ = 0, echo_id_ = 0, echo_code_ = 0;
    double echo_time_ = -1.0, idle_ms_ = 0.0;
    float from_y_ = 0.0f;
    bool pressed_ = false, dragging_ = false, typing_ = false, fresh_ = false, capture_ = false;
    std::string buffer_;
    t_clock* clock_ = nullptr;

    static PortBox*& typingBox() {
        static PortBox* box = nullptr;
        return box;
    }

    int clamp(int v) const { return std::clamp(v, lowest_, 65535); }
    void redraw() { o_->repaint(LAYER_ALL); }

    void apply(int v) {
        o_->beginEdit();
        o_->applyPort(v);
        redraw();
    }

    void stopCapture() {
        if (capture_) gr_keymon::stop();
        capture_ = false;
    }

    void finish() {
        typing_ = false;
        stopCapture();
        clock_unset(clock_);
        if (typingBox() == this) typingBox() = nullptr;
        redraw();
    }

    void key(int code) {
        idle_ms_ = 0.0;
        if (code == 10 || code == 13) confirm();
        else if (code == 27) cancel();
        else if (code == 8 || code == 127 || code == gr_keymon::ForwardDelete) {
            if (fresh_) buffer_.clear();
            else if (!buffer_.empty()) buffer_.pop_back();
            fresh_ = false;
            redraw();
        } else if (code == gr_keymon::ClearLine) {
            buffer_.clear();
            redraw();
        } else if (code == gr_keymon::Click) {
            confirm();
        } else if (code >= '0' && code <= '9') {
            if (fresh_) buffer_.clear();
            fresh_ = false;
            if (buffer_.size() < 5) buffer_.push_back(static_cast<char>(code));
            redraw();
        }
    }

    static void onTick(PortBox* self) {
        StateLock lk(self->o_->stateMutex());
        if (!self->typing_) return;
        int code;
        while (self->capture_ && gr_keymon::pop(code)) self->key(code);
        if (!self->typing_) return;
        self->idle_ms_ += kPeriodMs;
        if (self->idle_ms_ > kIdleMs) self->confirm();
        else clock_delay(self->clock_, kPeriodMs);
    }
};

// One line of text typed on the object (an OSC address or pattern: printable ASCII, no spaces). Enter or a click
// elsewhere confirms, Esc cancels, a long pause confirms. The owner forwards onInlet() and provides
// void applyText(int row, const std::string&).
template <class O>
class TextBox {
public:
    static constexpr int kKeys = 112, kLuaKeys = 113;

    ~TextBox() {
        stopCapture();
        if (clock_) clock_free(clock_);
    }

    void init(O* owner) {
        o_ = owner;
        o_->bindExtra("#key", kKeys);
        o_->bindExtra("luakeys", kLuaKeys);
        clock_ = clock_new(this, reinterpret_cast<t_method>(&TextBox::onTick));
    }

    int row() const { return row_; }
    std::string text() const { return buffer_ + "_"; }

    // the first key replaces the current text, Backspace or an arrow keeps it for editing
    void start(int row, const std::string& current) {
        confirm();
        row_ = row;
        buffer_ = current;
        fresh_ = true;
        idle_ms_ = 0.0;
        capture_ = o_->needsKeyCapture() && gr_keymon::start(true);
        clock_delay(clock_, kPeriodMs);
        redraw();
    }

    void confirm() {
        if (row_ < 0) return;
        const int row = row_;
        const std::string t = buffer_;
        finish();
        o_->beginEdit();
        o_->applyText(row, t);
        redraw();
    }

    void cancel() {
        if (row_ >= 0) finish();
    }

    bool onInlet(int id, int argc, t_atom* argv) {
        if (id != kKeys && id != kLuaKeys) return false;
        if (row_ < 0) return true;
        int code = 0;
        if (id == kKeys) {
            if (argc < 1 || argv[0].a_type != A_FLOAT) return true;
            code = static_cast<int>(atom_getfloat(&argv[0]));
        } else {
            if (argc < 2 || atom_getfloat(&argv[0]) == 0.0f) return true;
            if (argv[1].a_type == A_FLOAT) code = '0' + static_cast<int>(atom_getfloat(&argv[1]));
            else {
                const std::string n = argv[1].a_w.w_symbol->s_name;
                if (n == "Return" || n == "Enter") code = 10;
                else if (n == "Escape") code = 27;
                else if (n == "BackSpace") code = 8;
                else if (n.size() == 1) code = n[0];
            }
        }
        const double now = clock_getlogicaltime();
        const bool echo = id != echo_id_ && code == echo_code_ && now == echo_time_;
        echo_id_ = id;
        echo_code_ = code;
        echo_time_ = now;
        if (!echo) key(code);
        return true;
    }

private:
    static constexpr double kPeriodMs = 20.0, kIdleMs = 20000.0;

    O* o_ = nullptr;
    int row_ = -1, echo_id_ = 0, echo_code_ = 0;
    double echo_time_ = -1.0, idle_ms_ = 0.0;
    bool fresh_ = false, capture_ = false;
    std::string buffer_;
    t_clock* clock_ = nullptr;

    void redraw() { o_->repaint(LAYER_ALL); }

    void stopCapture() {
        if (capture_) gr_keymon::stop();
        capture_ = false;
    }

    void finish() {
        row_ = -1;
        stopCapture();
        clock_unset(clock_);
        redraw();
    }

    void key(int code) {
        idle_ms_ = 0.0;
        if (code == 10 || code == 13 || code == gr_keymon::Click) { confirm(); return; }
        if (code == 27) { cancel(); return; }
        if (code == 8 || code == 127 || code == gr_keymon::ForwardDelete) {
            if (!buffer_.empty()) buffer_.pop_back();
        } else if (code == gr_keymon::ClearLine) {
            buffer_.clear();
        } else if (code == gr_keymon::Left || code == gr_keymon::Right || code == gr_keymon::End) {
            // keeps the current text
        } else if (code > 32 && code < 127) {
            if (fresh_) buffer_ = "/";
            if (!(fresh_ && code == '/') && buffer_.size() < 255) buffer_.push_back(static_cast<char>(code));
        } else {
            return;
        }
        fresh_ = false;
        redraw();
    }

    static void onTick(TextBox* self) {
        StateLock lk(self->o_->stateMutex());
        if (self->row_ < 0) return;
        int code;
        while (self->capture_ && gr_keymon::pop(code)) self->key(code);
        if (self->row_ < 0) return;
        self->idle_ms_ += kPeriodMs;
        if (self->idle_ms_ > kIdleMs) self->confirm();
        else clock_delay(self->clock_, kPeriodMs);
    }
};

}  // namespace oscui
}  // namespace gramsci

#endif
