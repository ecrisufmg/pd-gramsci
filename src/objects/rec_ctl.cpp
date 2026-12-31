/**
 * @file rec_ctl.cpp
 * @brief gr.rec_ctl - recorder transport control (record/pause toggle button, stop button, position track, time)
 *
 * Two styles (@style bar|classic):
 *   - bar (default): the transport bar of gr.buf~ (black bar, linear icons, colour = state). From 32 px of
 *     height the position track sits above the buttons; below that everything shares one row. The track
 *     is shown only when there is a duration. Default size 240 x 34.
 *   - classic: light (or @dark) background with a slider. Default size 240 x 20.
 *
 * Optional controls (extras that do not fit the width are hidden: speed first, then seek, then loop):
 *   - Loop button: @loopbtn 1, @loop 0|1
 *   - Seek buttons (back & forward): @seekbtn 1, @seek <step_sec>, @seekstep <sec>
 *   - Speed button: @speedbtn 1, @speeds <f1> <f2> ..., @speed <val>
 *   - All extras: @extras 1
 *
 * Inlet 0 (outputs): record|start, pause, stop, 0|1|2 (stop|record|pause), bang, pos 0..1,
 *   sec|s|milis|smp N (set position and output), tsec|tmilis|tsmp N (total duration),
 *   duration S, tmode sec|milis|smp, tout 0|1, sr N (0 = Pd's), internal 0|1, set <cmd> ..., guifps, datafps,
 *   verbose, loop 0|1, loopbtn 0|1, seek <delta_sec>, seekstep <sec>, seekbtn 0|1,
 *   speed <val>, speeds <f1> <f2> ..., speedbtn 0|1, extras 0|1, style bar|classic, dark 0|1, border 0|1,
 *   bgcolor, reccolor, pausecolor, stopcolor, poscolor, posbackcolor, iconcolor (no argument: style default),
 *   theme <name>, properties.
 * Themes (gr_theme.h): @theme, [theme name(, and [; gramsci-theme name(, in both styles; colors given by the
 *   user stay on top of the theme, and [dark 0|1( returns to the style's own colors.
 * Inlet 1 (silent): state, sec, milis, smp, tsec, tmilis, tsmp, tmode, loop, speed.
 * Outlet 0: record / pause / stop, position as "sec x", "ms x" or "smp x", "loop 0|1", "seek <delta>", "speed <val>".
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include <optional>

class GrRecCtl : public gramsci::Object<GrRecCtl> {
public:
    enum State { STOP = 0, RECORD = 1, PAUSE = 2 };
    enum TMode { SEC, MILIS, SMP };
    enum Style { BAR = 0, CLASSIC = 1 };
    static constexpr float kBarHeight = 34.0f;      // the gr.buf~ bar
    static constexpr float kTwoRowsHeight = 32.0f;  // from here on: track above the buttons
    struct Rect { float x = 0, y = 0, w = 0, h = 0; };

    State state = STOP;
    float position = 0.0f;     // 0..1
    float duration = 0.0f;     // seconds
    float sr_override = 0.0f;  // 0: Pd's sample rate
    TMode tmode = SEC;
    bool tout = true;
    bool verbose = false;
    bool dragging = false;

    // internal transport: while recording the time advances with Pd's logical clock
    bool internal = true, loop = false;
    double elapsed_s = 0.0;    // used when duration == 0 (open-ended recording)
    double run_base = 0.0, run_t0 = 0.0, last_emit_t = 0.0;
    t_clock* run_clock = nullptr;

    // optional buttons
    bool show_loop = false;
    bool show_seek = false;
    bool show_speed = false;
    float seek_step = 5.0f;
    float speed = 1.0f;
    std::vector<float> speeds = {0.5f, 1.0f, 1.2f, 1.5f, 2.0f};

    float data_fps = -1.0f;    // <= 0: output immediately
    t_clock* out_clock = nullptr;
    bool out_clock_running = false, out_pending = false;

    Style style = BAR;
    bool dark = false;              // classic style only
    bool show_border = false;
    std::optional<gramsci::theme::Theme> themed;
    // colours chosen by the user; the others come from the theme or the style (see colors())
    std::optional<gramsci::Color> u_rec, u_pause, u_stop, u_pos, u_posback, u_bg, u_icon;

    ~GrRecCtl() {
        if (run_clock) clock_free(run_clock);
        if (out_clock) clock_free(out_clock);
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        if (p.getString("style", "bar") == "classic") style = CLASSIC;
        float w = p.getFloat("width w", p.getPositionalFloat(0, 240.0f));
        float h = p.getFloat("height h", p.getPositionalFloat(1, style == BAR ? kBarHeight : 20.0f));
        duration = std::max(0.0f, p.getFloat("duration d", 0.0f));
        sr_override = std::max(0.0f, p.getFloat("sr", 0.0f));
        std::string tm = p.getString("tmode", "sec");
        tmode = tm == "smp" ? SMP : tm == "milis" ? MILIS : SEC;
        tout = p.getBool("tout", true);
        verbose = p.getBool("verbose verb", false);
        internal = p.getBool("internal", true);
        loop = p.getBool("loop", false);
        data_fps = p.getFloat("datafps datashutter", -1.0f);
        float gfps = p.getFloat("guifps guishutter fps shutter", 60.0f);
        setGuiFps(gfps > 0 ? gfps : 60.0f);

        // optional buttons
        if (p.has("loopbtn")) show_loop = p.getBool("loopbtn", true);
        if (p.has("seek")) { show_seek = true; seek_step = std::max(0.1f, p.getFloat("seek", 5.0f)); }
        if (p.has("seekstep")) seek_step = std::max(0.1f, p.getFloat("seekstep", seek_step));
        if (p.has("seekbtn")) show_seek = p.getBool("seekbtn", true);
        if (p.has("speeds")) {
            if (setSpeeds(p.getFloatList("speeds"))) show_speed = true;
        }
        if (p.has("speed")) speed = std::max(0.01f, p.getFloat("speed", 1.0f));
        if (p.has("speedbtn")) show_speed = p.getBool("speedbtn", true);
        if (p.getBool("extras", false)) { show_loop = true; show_seek = true; show_speed = true; }

        dark = p.getBool("dark", false);
        show_border = p.getBool("border", false);
        useTheme(p);
        optionalColorArg(p, "reccolor", u_rec);
        optionalColorArg(p, "rec_hsb", u_rec);
        optionalColorArg(p, "pausecolor", u_pause);
        optionalColorArg(p, "pause_hsb", u_pause);
        optionalColorArg(p, "stopcolor", u_stop);
        optionalColorArg(p, "stop_hsb", u_stop);
        optionalColorArg(p, "poscolor", u_pos);
        optionalColorArg(p, "pos_hsb", u_pos);
        optionalColorArg(p, "posbackcolor", u_posback);
        optionalColorArg(p, "posback_hsb", u_posback);
        optionalColorArg(p, "bgcolor bg", u_bg);
        optionalColorArg(p, "bg_hsb", u_bg);
        optionalColorArg(p, "iconcolor", u_icon);

        out_clock = clock_new(this, reinterpret_cast<t_method>(&GrRecCtl::onOutTick));
        run_clock = clock_new(this, reinterpret_cast<t_method>(&GrRecCtl::onRunTick));
        createInlets(2);
        createOutlets(1);
        setResizable(true, 40, 16, false);
        setSize(w, h);
    }

    // ------------------------------------------------------------------ colours
    struct Colors { gramsci::Color bg, rec, pause, stop, pos, posback, icon, loop; };

    // Single source of the colours: theme or style defaults (the bar takes them from transport::Look) plus
    // the user's choices
    Colors colors() const {
        using gramsci::Color;
        Colors c;
        if (style == BAR) {
            const gramsci::transport::Look k =
                themed ? gramsci::transport::lookFrom(*themed) : gramsci::transport::Look();
            c = {k.bar, k.rec, k.pause, k.icon, k.rechead, k.icon, k.icon, k.play};
        } else if (themed) {
            const gramsci::theme::Theme& t = *themed;
            c = {t.surface, t.rec, t.pause, t.rec, t.rechead, t.well, t.accent, t.rec};
        } else {
            c.bg      = dark ? Color::fromHSB(0, 0, 0.35f) : Color::fromHSB(0, 0, 0.93f);
            c.rec     = dark ? Color::fromHSB(0.0f, 0.65f, 0.98f) : Color::fromHSB(0.0f, 0.6f, 0.8f);
            c.pause   = dark ? Color::fromHSB(0.11f, 0.82f, 0.96f) : Color::fromHSB(0.11f, 0.85f, 0.82f);
            c.stop    = dark ? Color::fromHSB(0.04f, 0.65f, 0.98f) : Color::fromHSB(0.04f, 0.6f, 0.8f);
            c.pos     = Color::fromHSB(0.6f, 0.6f, 0.8f);
            c.posback = dark ? Color::fromHSB(0, 0, 0.25f) : Color::fromHSB(0, 0, 0.82f);
            c.icon    = c.pos;
        }
        c.bg = u_bg.value_or(c.bg);
        c.rec = u_rec.value_or(c.rec);
        c.pause = u_pause.value_or(c.pause);
        c.icon = u_icon.value_or(c.icon);
        if (style == BAR) {
            c.stop = u_stop.value_or(c.icon);
            c.posback = u_posback.value_or(c.icon);
            // the head takes the colour of the state
            c.pos = u_pos.value_or(state == PAUSE ? c.pause : (state == RECORD || themed) ? c.pos : c.icon);
        } else {
            c.stop = u_stop.value_or(c.stop);
            c.posback = u_posback.value_or(c.posback);
            c.pos = u_pos.value_or(c.pos);
            c.loop = c.rec;
        }
        return c;
    }

    // A theme replaces the style defaults in both styles
    void onTheme(const gramsci::theme::Theme& t) { themed = t; }

    // ----------------------------------------------------------------- layout
    struct Layout {
        float btn = 12.0f;
        float pad = 2.0f;                 // click margin around the buttons
        Rect rec_pause, stop;
        Rect loop, seek_l, seek_r, speed;
        Rect slider, hit, cur, tot;       // hit: click area of the position track
        bool hasLoop = false, hasSeek = false, hasSpeed = false;
        bool showSlider = false, showCur = false, showTot = false;
        bool inlineTimes = true;
        float fs = 8.0f;
        bool shortFmt = true;
        std::string time;                 // bar style: the time readout
    };

    Layout layout() const { return style == BAR ? barLayout() : classicLayout(); }

    std::string speedText(float v) const {
        char b[24];
        std::snprintf(b, sizeof(b), "%gx", static_cast<double>(v));
        return b;
    }

    // Drops the extra buttons that do not fit in `room`: speed first, then seek, then loop
    void fitExtras(Layout& L, float room, float spdW, float gap) const {
        L.hasLoop = show_loop;
        L.hasSeek = show_seek;
        L.hasSpeed = show_speed && !speeds.empty();
        auto need = [&]() {
            const int n = 2 + (L.hasLoop ? 1 : 0) + (L.hasSeek ? 2 : 0);
            return n * L.btn + (n - 1) * gap + (L.hasSpeed ? spdW + gap : 0.0f);
        };
        while (need() > room) {
            if (L.hasSpeed) L.hasSpeed = false;
            else if (L.hasSeek) L.hasSeek = false;
            else if (L.hasLoop) L.hasLoop = false;
            else break;
        }
    }

    // The gr.buf~ bar: buttons in a row, time at the right, position track above them (or between the
    // buttons and the time when the object is low)
    Layout barLayout() const {
        namespace tr = gramsci::transport;
        Layout L;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const bool two = H >= kTwoRowsHeight;
        const float k = two ? std::clamp(H / kBarHeight, 1.0f, 1.6f) : 1.0f;
        const bool hasDur = duration > 0.0f;
        L.btn = two ? std::round(tr::kButtonSize * k) : std::clamp(H - 6.0f, 8.0f, tr::kButtonSize);
        const float margin = W < 56.0f ? 4.0f : 8.0f;
        const float room = W - 2.0f * margin;

        const float spdFs = 8.0f * k;
        float spdW = textWidth(speedText(speed), spdFs);
        for (float v : speeds) spdW = std::max(spdW, textWidth(speedText(v), spdFs));
        spdW = std::ceil(std::max(L.btn * 1.5f, spdW + 8.0f));

        float gap = two ? tr::kButtonGap * k : 6.0f;
        fitExtras(L, room, spdW, two ? 6.0f : 4.0f);
        const int n = 2 + (L.hasLoop ? 1 : 0) + (L.hasSeek ? 2 : 0) + (L.hasSpeed ? 1 : 0);
        const float solid = (n - (L.hasSpeed ? 1 : 0)) * L.btn + (L.hasSpeed ? spdW : 0.0f);
        gap = std::clamp(std::floor((room - solid) / (n - 1)), 2.0f, gap);
        if (solid + (n - 1) * gap > room) L.btn = std::max(6.0f, std::floor((room - gap) * 0.5f));
        L.pad = std::min(3.0f, gap * 0.5f);

        const float top = (H - kBarHeight * k) * 0.5f;
        const float by = std::round(two && hasDur ? top + 15.0f * k : (H - L.btn) * 0.5f);
        float x = margin;
        auto place = [&](Rect& r, float w) { r = {x, by, w, L.btn}; x += w + gap; };
        place(L.rec_pause, L.btn);
        place(L.stop, L.btn);
        if (L.hasLoop) place(L.loop, L.btn);
        if (L.hasSeek) { place(L.seek_l, L.btn); place(L.seek_r, L.btn); }
        if (L.hasSpeed) place(L.speed, spdW);
        const float end = x - gap;
        const float right = W - margin;

        // time: "current / total", only the current one, or nothing, according to the free width
        L.fs = two ? 8.0f * k : std::clamp(std::round(H * 0.4f), 7.5f, 9.0f);
        const float keep = (!two && hasDur) ? 48.0f : 0.0f;     // room left for the track in one row
        for (int brief = 0; brief < 2; ++brief) {
            const std::string t = barTime(brief != 0);
            std::string widest = barTime(brief != 0, true);
            const float tw = std::ceil(std::max(textWidth(widest, L.fs), textWidth(t, L.fs))) + 2.0f;
            if (end + 10.0f + keep + tw > right) continue;
            L.time = t;
            L.showCur = true;
            const float cy = two && hasDur ? top + 23.0f * k : H * 0.5f;
            L.cur = {right - tw, cy - L.fs * 0.5f, tw, L.fs};
            break;
        }

        if (!hasDur) return L;
        if (two) {
            const float x0 = std::min(6.0f, margin), w = W - 2.0f * x0;
            if (w >= 16.0f) {
                const float cy = std::round(top + 8.0f * k);
                L.showSlider = true;
                L.slider = {x0, cy - 3.0f, w, 6.0f};
                L.hit = {0.0f, 0.0f, W, std::max(1.0f, by - 1.0f)};
            }
        } else {
            const float x0 = end + 10.0f;
            const float x1 = L.showCur ? L.cur.x - 8.0f : right;
            if (x1 - x0 >= 16.0f) {
                L.showSlider = true;
                L.slider = {x0, H * 0.5f - 3.0f, x1 - x0, 6.0f};
                L.hit = {x0 - 4.0f, 0.0f, x1 - x0 + 8.0f, H};
            }
        }
        return L;
    }

    Layout classicLayout() const {
        Layout L;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        L.btn = std::clamp(std::round(H * 0.58f), 10.0f, 18.0f);
        L.btn = std::min(L.btn, std::max(6.0f, std::floor((W - 17.0f) * 0.5f)));
        const float cy = H * 0.5f;
        const float gap = 5.0f;

        // 1. Left group: Rec/Pause and Stop
        float lx = 6.0f;
        L.rec_pause = {lx, cy - L.btn * 0.5f, L.btn, L.btn};
        lx += L.btn + gap;
        L.stop       = {lx, cy - L.btn * 0.5f, L.btn, L.btn};
        lx += L.btn + 10.0f; // breathing room before the slider / times

        // 2. Grupo Direito: Loop, Seek L, Seek R, Speed
        float rx = W - 6.0f;
        const float spdW = std::max(L.btn * 1.6f, textWidth(speedText(speed), 8.0f) + 8.0f);
        fitExtras(L, W - 12.0f, spdW, gap);
        if (L.hasSpeed) {
            rx -= spdW;
            L.speed = {rx, cy - L.btn * 0.5f, spdW, L.btn};
            rx -= gap;
        }
        if (L.hasSeek) {
            rx -= L.btn;
            L.seek_r = {rx, cy - L.btn * 0.5f, L.btn, L.btn};
            rx -= gap;
            rx -= L.btn;
            L.seek_l = {rx, cy - L.btn * 0.5f, L.btn, L.btn};
            rx -= gap;
        }
        if (L.hasLoop) {
            rx -= L.btn;
            L.loop = {rx, cy - L.btn * 0.5f, L.btn, L.btn};
            rx -= gap;
        }
        if (L.hasSpeed || L.hasSeek || L.hasLoop) {
            rx -= 5.0f; // breathing room before the right-hand buttons
        }

        // 3. Zona Central: Tempos e Slider
        const float avail_w = rx - lx;
        L.inlineTimes = (H <= 28.0f);
        L.fs = std::clamp(std::round(H * 0.38f), 7.5f, 11.5f);
        L.shortFmt = avail_w < 150.0f;

        if (avail_w >= 28.0f) {
            L.showSlider = true;
            const std::string probe = L.shortFmt ? "00'00" : "00'00.00";
            const float longest = textWidth(fmtTime(std::max(duration, static_cast<float>(curSeconds())), L.shortFmt), L.fs);
            const float timeW = std::max(textWidth(probe, L.fs), longest) + 4.0f;

            if (L.inlineTimes) {
                // Continuous inline layout: [Current time] [==== Slider ====] [Total time]
                float sx = lx;
                float sw = avail_w;

                L.showCur = (sw >= timeW + 36.0f);
                if (L.showCur) {
                    L.cur = {sx, cy - L.fs * 0.5f, timeW, L.fs};
                    sx += timeW + 6.0f;
                    sw -= timeW + 6.0f;
                }

                L.showTot = (sw >= timeW + 36.0f);
                if (L.showTot) {
                    sw -= timeW + 6.0f;
                    L.tot = {sx + sw + 6.0f, cy - L.fs * 0.5f, timeW, L.fs};
                }

                const float slh = std::clamp(std::round(H * 0.22f), 3.0f, 6.0f);
                L.slider = {sx, cy - slh * 0.5f, std::max(8.0f, sw), slh};
            } else {
                // Stacked layout (for taller sizes): times on top, slider at the bottom
                const float slh = std::clamp(std::round(H * 0.22f), 4.0f, 8.0f);
                const float sly = H - slh - 4.0f;
                L.slider = {lx, sly, avail_w, slh};

                const float top_cy = sly * 0.5f;
                L.showCur = (avail_w >= timeW);
                L.cur = {lx, top_cy - L.fs * 0.5f, timeW, L.fs};

                L.showTot = (avail_w >= 2.0f * timeW + 8.0f);
                if (L.showTot) {
                    L.tot = {rx - timeW, top_cy - L.fs * 0.5f, timeW, L.fs};
                }
            }
            L.hit = {L.slider.x - 6.0f, L.slider.y - 6.0f, L.slider.w + 12.0f, L.slider.h + 12.0f};
        }
        return L;
    }

    // ---------------------------------------------------------------- drawing
    gramsci::Color shade(const gramsci::Color& c, bool active) const {
        if (active) return c;
        if (themed) return themed->textDim;     // classic button at rest
        float h, s, v;
        gramsci::Color::rgbToHsb(c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, h, s, v);
        return gramsci::Color::fromHSB(h, s * 0.18f, v * 0.85f);
    }

    // Bar readout, as in gr.buf~ ("1.20 / 30.00 s"); ms for very short durations and m:ss.cc from one
    // minute on. `widest` replaces every digit by 0 and the current time by the longest one (stable layout).
    std::string barTime(bool brief, bool widest = false) const {
        const double dur = duration, cur = curSeconds(), ref = std::max(cur, dur);
        const bool ms = dur > 0.0 && dur < 2.0, clock = ref >= 60.0;
        auto num = [&](double t) {
            char b[48];
            if (ms) std::snprintf(b, sizeof(b), "%.1f", t * 1000.0);
            else if (clock) {
                const long long cs = static_cast<long long>(t * 100.0 + 1e-3);
                std::snprintf(b, sizeof(b), "%lld:%02lld.%02lld", cs / 6000, (cs / 100) % 60, cs % 100);
            } else std::snprintf(b, sizeof(b), "%.2f", t);
            return std::string(b);
        };
        std::string s = num(widest ? ref : cur);
        if (dur > 0.0 && !brief) s += " / " + num(dur);
        if (ms) s += " ms";
        else if (!clock) s += " s";
        if (widest) for (char& c : s) if (c >= '0' && c <= '9') c = '0';
        return s;
    }

    std::string fmtTime(float s, bool shortFmt) const {
        const int m = static_cast<int>(s / 60.0f);
        const int sec = static_cast<int>(std::fmod(s, 60.0f));
        char b[48];
        if (shortFmt) std::snprintf(b, sizeof(b), "%02d'%02d", m, sec);
        else std::snprintf(b, sizeof(b), "%02d'%02d.%02d", m, sec, static_cast<int>(std::fmod(s * 100.0f, 100.0f)));
        return b;
    }

    void drawBorder(gramsci::Graphics& g, float radius) {
        if (!show_border || isPlugDataBackend()) return;
        g.setColor(themed ? themed->border : gramsci::Color(200, 200, 200, 255));
        g.strokeRoundedRect(0.5f, 0.5f, static_cast<float>(width()) - 1.0f, static_cast<float>(height()) - 1.0f,
                            radius, 1.0f);
    }

    // classic only: the bar is painted by draw(), in the same layer as its translucent icons and lines
    // (translucent colours painted on an empty layer come out too dark in the Vanilla rasterizer)
    void drawBackground(gramsci::Graphics& g) {
        if (style != CLASSIC) return;
        g.setColor(colors().bg);
        g.fillAll();
        drawBorder(g, 0.0f);
    }

    void draw(gramsci::Graphics& g) {
        const Layout L = layout();
        if (style == BAR) drawBarStyle(g, L);
        else drawClassic(g, L);
    }

    void drawSpeed(gramsci::Graphics& g, const Rect& r, const gramsci::Color& col, float fs) {
        const std::string t = speedText(speed);
        const float tw = textWidth(t, fs);
        g.setColor(col);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, r.h * 0.3f, 1.0f);
        drawTextCY(g, t, r.x + std::max(0.0f, (r.w - tw) * 0.5f), r.y + r.h * 0.5f, tw + 4.0f, fs);
    }

    void drawBarStyle(gramsci::Graphics& g, const Layout& L) {
        namespace tr = gramsci::transport;
        const Colors c = colors();
        tr::Look look;
        look.bar = c.bg;
        look.icon = c.icon;
        look.play = c.loop;
        look.pause = c.pause;
        look.rec = c.rec;
        look.head = c.pos;
        tr::drawBar(g, 0.0f, 0.0f, static_cast<float>(width()), static_cast<float>(height()), look);
        drawBorder(g, look.radius);
        const tr::State st{state == RECORD, false, state == PAUSE, loop};
        auto button = [&](tr::Button id, const Rect& r, const tr::Look& k) {
            tr::drawButton(g, {id, r.x, r.y, r.w, true}, st, k);
        };
        // Record: filled red circle while recording, amber outline when paused
        tr::Look record = look;
        if (state == PAUSE) record.icon = c.pause;
        button(tr::Button::Record, L.rec_pause, record);
        tr::Look stop = look;
        if (state == STOP) stop.icon = c.stop;       // @stopcolor marks the stopped state
        button(tr::Button::Stop, L.stop, stop);
        if (L.hasLoop) button(tr::Button::Loop, L.loop, look);
        if (L.hasSeek) {
            button(tr::Button::Back, L.seek_l, look);
            button(tr::Button::Forward, L.seek_r, look);
        }
        if (L.hasSpeed) {
            const float fs = std::min(L.speed.h * 0.72f, 8.0f * std::max(1.0f, L.btn / tr::kButtonSize));
            drawSpeed(g, L.speed, speed == 1.0f ? look.icon.withAlpha(0.85f) : look.play, fs);
        }
        if (L.showSlider) {
            tr::Look track = look;
            track.icon = c.posback;
            tr::drawTrack(g, L.slider.x, L.slider.y + L.slider.h * 0.5f, L.slider.w, position, track);
        }
        if (L.showCur) {
            const float x = L.cur.x + L.cur.w - textWidth(L.time, L.fs) - 1.0f;
            g.setColor(themed ? look.icon : look.icon.withAlpha(0.8f));     // theme: full textDim
            // generous text width: PlugData's font metrics are only estimated and it would wrap the readout
            drawTextCY(g, L.time, x, L.cur.y + L.cur.h * 0.5f, static_cast<float>(width()) - x, L.fs);
        }
    }

    void drawClassic(gramsci::Graphics& g, const Layout& L) {
        const Colors c = colors();
        float bh, bs, bv;
        gramsci::Color::rgbToHsb(c.bg.r / 255.0f, c.bg.g / 255.0f, c.bg.b / 255.0f, bh, bs, bv);
        if (bv < 0.5f) {        // dark background: repaint it in this layer, or the thin text vanishes (see below)
            g.setColor(c.bg);
            g.fillRect(0.0f, 0.0f, static_cast<float>(width()), static_cast<float>(height()));
            drawBorder(g, 0.0f);
        }

        // 1. Record / Pause (estilo Lucide uniforme)
        if (state == RECORD) {
            g.setColor(c.rec);
            g.drawLucideIcon("circle", L.rec_pause.x, L.rec_pause.y, L.btn, 1.4f, true);
        } else if (state == PAUSE) {
            g.setColor(c.pause);
            g.drawLucideIcon("pause", L.rec_pause.x, L.rec_pause.y, L.btn, 1.4f, true);
        } else {
            g.setColor(shade(c.rec, false));
            g.drawLucideIcon("circle", L.rec_pause.x, L.rec_pause.y, L.btn, 1.4f, false);
        }

        // 2. Stop (estilo Lucide uniforme)
        if (state == STOP) {
            g.setColor(c.stop);
            g.drawLucideIcon("square", L.stop.x, L.stop.y, L.btn, 1.4f, true);
        } else {
            g.setColor(shade(c.stop, false));
            g.drawLucideIcon("square", L.stop.x, L.stop.y, L.btn, 1.4f, false);
        }

        // 3. Optional buttons on the right (uniform Lucide style)
        if (L.hasLoop) {
            g.setColor(loop ? c.rec : shade(c.rec, false));
            g.drawLucideIcon("repeat-2", L.loop.x, L.loop.y, L.btn, 1.4f, false);
        }
        if (L.hasSeek) {
            g.setColor(shade(c.pos, false));
            g.drawLucideIcon("rewind", L.seek_l.x, L.seek_l.y, L.btn, 1.4f, false);
            g.drawLucideIcon("fast-forward", L.seek_r.x, L.seek_r.y, L.btn, 1.4f, false);
        }
        if (L.hasSpeed) {
            drawSpeed(g, L.speed, speed == 1.0f ? shade(c.pos, false) : c.rec, std::min(L.speed.h * 0.72f, 9.0f));
        }

        if (!L.showSlider) return;

        // 4. Position slider
        const Rect& sl = L.slider;
        g.setColor(c.posback);
        g.fillRoundedRect(sl.x, sl.y, sl.w, sl.h, sl.h * 0.5f);
        const float px = sl.x + position * sl.w;
        g.setColor(c.pos);
        if (px > sl.x) {
            g.fillRoundedRect(sl.x, sl.y, px - sl.x, sl.h, sl.h * 0.5f);
        }
        // Smooth rounded handle
        const float hd = std::clamp(sl.h + 5.0f, 6.0f, 11.0f);
        g.setColor(gramsci::Color(static_cast<uint8_t>(std::max(0, c.pos.r - 25)),
                                  static_cast<uint8_t>(std::max(0, c.pos.g - 25)),
                                  static_cast<uint8_t>(std::max(0, c.pos.b - 25)), 255));
        g.fillEllipse(px - hd * 0.5f, sl.y + sl.h * 0.5f - hd * 0.5f, hd, hd);

        // 5. Tempos (atual e total)
        // light text on dark backgrounds (the plain inverse of @dark's grey was hard to read)
        const bool inks = themed && !u_bg;      // the theme's inks go with the theme's surface only
        const gramsci::Color tc = inks ? themed->text
                                       : gramsci::Color::fromHSB(bh, bs, bv < 0.5f ? 0.95f : 1.0f - bv);
        const gramsci::Color faint = inks ? themed->textDim : gramsci::Color::lerp(c.bg, tc, 0.6f);

        if (L.showCur) {
            const std::string s1 = fmtTime(static_cast<float>(curSeconds()), L.shortFmt);
            g.setColor(tc);
            const float cy = L.cur.y + L.cur.h * 0.5f;
            drawTextCY(g, s1, L.cur.x, cy, L.cur.w, L.fs);
        }
        if (L.showTot) {
            const std::string s2 = fmtTime(duration, L.shortFmt);
            g.setColor(faint);
            const float cy = L.tot.y + L.tot.h * 0.5f;
            drawTextCY(g, s2, L.tot.x, cy, L.tot.w, L.fs);
        }
    }

    // ------------------------------------------------------------------ mouse
    static bool inRect(const Rect& r, float x, float y, float pad = 2.0f) {
        return x >= r.x - pad && x <= r.x + r.w + pad && y >= r.y - pad && y <= r.y + r.h + pad;
    }

    void mousePressed(float x, float y, int, int) {
        const Layout L = layout();
        dragging = false;
        if (inRect(L.rec_pause, x, y, L.pad)) {
            if (state == RECORD) setState(PAUSE, true);
            else setState(RECORD, true);
        } else if (inRect(L.stop, x, y, L.pad)) {
            stopCmd();
        } else if (L.hasLoop && inRect(L.loop, x, y, L.pad)) {
            setLoop(!loop);
            t_atom a; SETFLOAT(&a, loop ? 1.0f : 0.0f);
            outletAnything(0, gensym("loop"), 1, &a);
        } else if (L.hasSeek && inRect(L.seek_l, x, y, L.pad)) {
            doSeek(-seek_step);
            t_atom a; SETFLOAT(&a, -seek_step);
            outletAnything(0, gensym("seek"), 1, &a);
        } else if (L.hasSeek && inRect(L.seek_r, x, y, L.pad)) {
            doSeek(seek_step);
            t_atom a; SETFLOAT(&a, seek_step);
            outletAnything(0, gensym("seek"), 1, &a);
        } else if (L.hasSpeed && inRect(L.speed, x, y, L.pad)) {
            cycleSpeed();
        } else if (L.showSlider && inRect(L.hit, x, y, 0.0f)) {
            dragging = true;
            sliderFromMouse(x);
        }
    }

    void mouseDragged(float x, float, float, float, int) {
        if (dragging) sliderFromMouse(x);
    }

    void mouseReleased(float, float, int) { dragging = false; }

    // --------------------------------------------------------------- messages
    void onBang(int) { outputPosition(); }

    void onFloat(int, float f) { stateFromNumber(static_cast<int>(f), true); }

    void onList(int, int argc, t_atom* argv) {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) onFloat(0, atom_getfloat(&argv[0]));
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        const bool hasNum = argc >= 1 && argv[0].a_type == A_FLOAT;

        if (sel == "record" || sel == "start") setState(RECORD, true);
        else if (sel == "pause") setState(PAUSE, true);
        else if (sel == "stop") stopCmd();
        else if (sel == "pos") { if (hasNum) setFraction(num(0)); }
        else if (sel == "tsec") { if (hasNum) setDuration(num(0)); }
        else if (sel == "tmilis") { if (hasNum) setDuration(num(0) / 1000.0f); }
        else if (sel == "tsmp") { if (hasNum) setDuration(num(0) / sampleRate()); }
        else if (sel == "sec" || sel == "s") { if (hasNum) { setPositionSeconds(num(0)); outputPosition(); } }
        else if (sel == "milis") { if (hasNum) { setPositionSeconds(num(0) / 1000.0f); outputPosition(); } }
        else if (sel == "smp") { if (hasNum) { setPositionSeconds(num(0) / sampleRate()); outputPosition(); } }
        else if (sel == "seek") { if (hasNum) doSeek(num(0)); }
        else if (sel == "set") setCommand(argc, argv);
        else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_ALL);
            if (sel == "speeds") show_speed = true;          // the message also shows the button
            if (sel == "speed" && hasNum && num(0) > 0.0f) {
                t_atom a; SETFLOAT(&a, speed);
                outletAnything(0, gensym("speed"), 1, &a);
            }
        }
    }

    // Parameters shared by the messages, the silent inlet and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        const bool hasNum = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = hasNum ? atom_getfloat(&argv[0]) : 0.0f;
        const bool on = !hasNum || v != 0.0f;               // a switch without a value means on

        if (sel == "style") {
            style = static_cast<Style>(gramsci::choiceIndex(argc, argv, {"bar", "classic"}, style));
        } else if (sel == "duration") { if (hasNum) setDuration(v); }
        else if (sel == "tmode") {
            tmode = static_cast<TMode>(gramsci::choiceIndex(argc, argv, {"sec", "milis", "smp"}, tmode));
        } else if (sel == "tout") { if (hasNum) tout = v != 0.0f; }
        else if (sel == "sr") { if (hasNum) sr_override = std::max(0.0f, v); }
        else if (sel == "internal") setInternal(on);
        else if (sel == "loop") setLoop(on);
        else if (sel == "loopbtn") show_loop = on;
        else if (sel == "seekbtn") show_seek = on;
        else if (sel == "seekstep") { if (hasNum && v > 0.0f) seek_step = v; }
        else if (sel == "speed") { if (hasNum && v > 0.0f) setSpeed(v); }
        else if (sel == "speeds") return setSpeeds(parseNumbers(argc, argv));
        else if (sel == "speedbtn") show_speed = on;
        else if (sel == "extras") show_loop = show_seek = show_speed = on;
        else if (sel == "dark") {                           // back to the style's own colors
            dark = on;
            themed.reset();
            clearThemeName();
        }
        else if (sel == "border") show_border = on;
        else if (sel == "reccolor") setColor(u_rec, argc, argv);
        else if (sel == "pausecolor") setColor(u_pause, argc, argv);
        else if (sel == "stopcolor") setColor(u_stop, argc, argv);
        else if (sel == "poscolor") setColor(u_pos, argc, argv);
        else if (sel == "posbackcolor") setColor(u_posback, argc, argv);
        else if (sel == "bgcolor" || sel == "bg") setColor(u_bg, argc, argv);
        else if (sel == "iconcolor") setColor(u_icon, argc, argv);
        else if (sel == "verbose" || sel == "verb") verbose = on;
        else if (sel == "guifps" || sel == "guishutter" || sel == "fps" || sel == "shutter") { if (hasNum && v > 0.0f) setGuiFps(v); }
        else if (sel == "datafps" || sel == "datashutter") { if (hasNum) data_fps = v; }
        else return false;
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        const Colors c = colors();

        b.section("General");
        b.addCombo("Style", "style", style, {"bar", "classic"});
        b.addFloat("Duration (s)", "duration", duration, 0.0f, 1e9f);
        b.addBool("Internal transport", "internal", internal);
        b.addBool("Loop", "loop", loop);
        b.addFloat("Speed", "speed", speed, 0.01f, 100.0f);

        b.section("Buttons");
        b.addBool("Loop button", "loopbtn", show_loop);
        b.addBool("Seek buttons", "seekbtn", show_seek);
        b.addFloat("Seek step (s)", "seekstep", seek_step, 0.001f, 1e6f);
        b.addBool("Speed button", "speedbtn", show_speed);
        std::string list;
        for (float v : speeds) {
            char n[24];
            std::snprintf(n, sizeof(n), "%g", static_cast<double>(v));
            list += (list.empty() ? "" : " ") + std::string(n);
        }
        b.addText("Speed list", "speeds", list.c_str());

        b.section("Output");
        b.addBool("Send position", "tout", tout);
        b.addCombo("Position unit", "tmode", tmode, {"sec", "milis", "smp"});
        b.addFloat("Sample rate (0 = Pure Data)", "sr", sr_override, 0.0f, 1e7f);
        b.addFloat("Data fps (-1 = free)", "datafps", data_fps, -1.0f, 1000.0f);
        b.addFloat("GUI fps", "guifps", guiFps(), 1.0f, 120.0f);
        b.addBool("Verbose", "verbose", verbose);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark (classic)", "dark", dark);
        b.addBool("Border (Vanilla)", "border", show_border);
        b.addColor("Background", "bgcolor", c.bg.toHex().c_str());
        b.addColor("Icons (bar)", "iconcolor", c.icon.toHex().c_str());
        b.addColor("Record", "reccolor", c.rec.toHex().c_str());
        b.addColor("Pause", "pausecolor", c.pause.toHex().c_str());
        b.addColor("Stop", "stopcolor", c.stop.toHex().c_str());
        b.addColor("Position", "poscolor", c.pos.toHex().c_str());
        b.addColor("Track", "posbackcolor", c.posback.toHex().c_str());
    }

    // ------------------------------------------------------------------ presets (loop and speed)
    void savePreset(StateWriter& w) {
        w.msg("loop", {loop ? 1.0f : 0.0f});
        w.msg("speed", {speed});
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s, argc, argv); }
    void presetOutput() {
        t_atom a;
        SETFLOAT(&a, loop ? 1.0f : 0.0f);
        outletAnything(0, gensym("loop"), 1, &a);
        SETFLOAT(&a, speed);
        outletAnything(0, gensym("speed"), 1, &a);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // second inlet: silent
    void onInlet(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (idx != 1) return;
        const std::string sel = s ? s->s_name : "";
        const bool hasNum = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = hasNum ? atom_getfloat(&argv[0]) : 0.0f;

        if (sel == "tsec") { if (hasNum) setDuration(v); }
        else if (sel == "tmilis") { if (hasNum) setDuration(v / 1000.0f); }
        else if (sel == "tsmp") { if (hasNum) setDuration(v / sampleRate()); }
        else if (sel == "sec") { if (hasNum) setPositionSeconds(v); }
        else if (sel == "milis") { if (hasNum) setPositionSeconds(v / 1000.0f); }
        else if (sel == "smp") { if (hasNum) setPositionSeconds(v / sampleRate()); }
        else if (sel == "tmode" || sel == "speed" || sel == "loop") {
            if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_MAIN);
        } else if (sel == "state") {
            if (!hasNum) return;
            const int st = static_cast<int>(v);
            if (st == 0) stopSilent();
            else if (st == 1) setState(RECORD, false);
            else if (st == 2) setState(PAUSE, false);
        } else if (verbose) {
            pd_error(&hdr.pd, "gr.rec_ctl: no method for '%s' at inlet 2", sel.c_str());
        }
    }

private:
    static std::string atomText(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char b[48];
        std::snprintf(b, sizeof(b), "%g", static_cast<double>(a.a_w.w_float));
        return b;
    }

    // numbers from atoms; the native properties panel sends the whole list as one symbol
    static std::vector<float> parseNumbers(int argc, const t_atom* argv) {
        std::istringstream in(gramsci::atomsToText(argc, argv));
        std::vector<float> out;
        float f = 0.0f;
        while (in >> f) out.push_back(f);
        return out;
    }

    bool setSpeeds(const std::vector<float>& list) {
        std::vector<float> sp;
        for (float f : list) if (f > 0.0f) sp.push_back(f);
        if (sp.empty()) return false;
        speeds = sp;
        return true;
    }

    // no argument (or an emptied field): back to the style's colour; invalid input is ignored
    static void setColor(std::optional<gramsci::Color>& c, int argc, t_atom* argv) {
        if (argc < 1) { c.reset(); return; }
        if (argv[0].a_type == A_SYMBOL) {
            const std::string s = atom_getsymbol(&argv[0])->s_name;
            if (s.empty()) { c.reset(); return; }
            const bool hex = s.size() >= 7 && s[0] == '#';
            if (!hex && !((s == "rgb" || s == "hsb") && argc >= 4)) return;
        } else if (argc < 3) return;
        c = gramsci::Color::fromParam(argc, argv, gramsci::Color());
    }

    // creation attribute -> same parser as the message
    void optionalColorArg(const gramsci::ArgParser& p, const char* names, std::optional<gramsci::Color>& c) {
        const auto vals = p.getValues(names);
        if (vals.empty()) return;
        markManualColors();
        std::vector<t_atom> a(vals.size());
        for (size_t i = 0; i < vals.size(); ++i) {
            if (vals[i].is_symbol) SETSYMBOL(&a[i], gensym(vals[i].raw.c_str()));
            else SETFLOAT(&a[i], vals[i].f);
        }
        setColor(c, static_cast<int>(a.size()), a.data());
    }

    float sampleRate() const { return sr_override > 0.0f ? sr_override : std::max(1.0f, sys_getsr()); }

    // brings the time up to date with the logical clock, before anything that changes the running transport
    void sync() {
        if (state != RECORD || !internal) return;
        double s = run_base + (clock_gettimesince(run_t0) / 1000.0) * static_cast<double>(speed);
        if (duration > 0.0f) {
            if (s >= duration) s = loop ? std::fmod(s, static_cast<double>(duration)) : duration;
            position = static_cast<float>(s / duration);
        }
        elapsed_s = run_base = s;
        run_t0 = clock_getlogicaltime();
    }

    void setSpeed(float s) {
        if (s <= 0.0f) return;
        sync();
        speed = s;
        repaint(gramsci::LAYER_MAIN);
    }

    void setLoop(bool on) {
        sync();
        loop = on;
        repaint(gramsci::LAYER_MAIN);
    }

    void setInternal(bool on) {
        if (on == internal) return;
        sync();
        internal = on;
        if (state != RECORD) return;
        if (on) startRun();
        else clock_unset(run_clock);
    }

    void setFraction(float f) {
        position = std::clamp(f, 0.0f, 1.0f);
        rebase();
        repaint(gramsci::LAYER_MAIN);
    }

    void cycleSpeed() {
        int cur_idx = -1;
        for (size_t i = 0; i < speeds.size(); ++i) {
            if (std::abs(speeds[i] - speed) < 0.001f) { cur_idx = static_cast<int>(i); break; }
        }
        int next_idx = (cur_idx + 1) % speeds.size();
        setSpeed(speeds[static_cast<size_t>(next_idx)]);
        t_atom a; SETFLOAT(&a, speed);
        outletAnything(0, gensym("speed"), 1, &a);
    }

    void doSeek(float delta) {
        sync();
        if (duration > 0.0f) {
            float s = static_cast<float>(curSeconds()) + delta;
            position = std::clamp(s / duration, 0.0f, 1.0f);
        } else {
            elapsed_s = std::max(0.0, elapsed_s + static_cast<double>(delta));
        }
        rebase();
        repaint(gramsci::LAYER_MAIN);
        outputPosition();
    }

    // the time in seconds is kept while running, and when a duration appears or disappears
    void setDuration(float v) {
        const bool running = state == RECORD && internal;
        sync();
        const double cur = curSeconds();
        const float d = std::max(0.0f, v);
        if (d > 0.0f && (running || (duration <= 0.0f && cur > 0.0))) {
            position = static_cast<float>(std::clamp(cur / d, 0.0, 1.0));
        } else if (d <= 0.0f && duration > 0.0f) {
            elapsed_s = cur;
        }
        duration = d;
        rebase();
        repaint(gramsci::LAYER_MAIN);
    }

    void setPositionSeconds(float sec) {
        if (duration <= 0.0f) return;
        position = std::clamp(sec / duration, 0.0f, 1.0f);
        rebase();
        repaint(gramsci::LAYER_MAIN);
    }

    void sliderFromMouse(float x) {
        const Layout L = layout();
        position = std::clamp((x - L.slider.x) / std::max(1.0f, L.slider.w), 0.0f, 1.0f);
        rebase();
        repaint(gramsci::LAYER_MAIN);
        outputPosition();
    }

    // ------------------------------------------------------------------ state
    void sendCommand(const char* name) { outletAnything(0, gensym(name), 0, nullptr); }

    double curSeconds() const { return duration > 0.0f ? static_cast<double>(position) * duration : elapsed_s; }

    void rebase() {
        if (state == RECORD && internal) { run_base = curSeconds(); run_t0 = clock_getlogicaltime(); }
    }

    void startRun() {
        if (!internal) return;
        run_base = curSeconds();
        run_t0 = clock_getlogicaltime();
        last_emit_t = run_t0;
        clock_delay(run_clock, 0.0);
    }

    static void onRunTick(GrRecCtl* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->state != RECORD || !self->internal) return;
        double dt = (clock_gettimesince(self->run_t0) / 1000.0) * static_cast<double>(self->speed);
        double s = self->run_base + dt;
        bool wrapped = false;
        if (self->duration > 0.0f && s >= self->duration) {
            if (self->loop) {
                self->run_base = 0.0;
                self->run_t0 = clock_getlogicaltime();
                s = 0.0;
                wrapped = true;
            } else {
                self->position = 1.0f;
                self->elapsed_s = self->duration;
                self->emitPosition();
                self->stopCmd();
                return;
            }
        }
        self->elapsed_s = s;
        if (self->duration > 0.0f) self->position = static_cast<float>(s / self->duration);
        self->repaint(gramsci::LAYER_MAIN);
        const double period = 1000.0 / (self->data_fps > 0.0f ? self->data_fps : 10.0f);
        // the next tick is scheduled before the output, so that a message fed back by the patch prevails
        // (it falls on the next output even when @datafps is faster than the redraws)
        const double since = clock_gettimesince(self->last_emit_t);
        const bool due = wrapped || since >= period - 0.5;
        clock_delay(self->run_clock, std::min(1000.0 / static_cast<double>(self->guiFps()), due ? period : period - since));
        if (due) {
            self->last_emit_t = clock_getlogicaltime();
            self->emitPosition();
        }
    }

    void setState(State st, bool notify) {
        const State prev = state;
        if (st == STOP) { if (notify) stopCmd(); else stopSilent(); return; }
        if (st != RECORD) sync();
        state = st;
        if (st == RECORD && prev != RECORD) startRun();
        else if (st != RECORD) clock_unset(run_clock);
        repaint(gramsci::LAYER_MAIN);
        if (notify) sendCommand(st == RECORD ? "record" : "pause");
    }

    void stopSilent() {
        state = STOP;
        clock_unset(run_clock);
        position = 0.0f;
        elapsed_s = 0.0;
        repaint(gramsci::LAYER_MAIN);
    }

    void stopCmd() {
        stopSilent();
        outputPosition();
        sendCommand("stop");
    }

    void stateFromNumber(int n, bool notify) {
        if (n >= 0 && n <= 2) setState(static_cast<State>(n), notify);
    }

    // set <cmd> ...: change state / position / duration without output
    void setCommand(int argc, t_atom* argv) {
        if (argc < 1) return;
        const std::string cmd = atomText(argv[0]);
        const bool hasVal = argc >= 2 && argv[1].a_type == A_FLOAT;
        const float v = hasVal ? atom_getfloat(&argv[1]) : 0.0f;

        if (cmd == "record" || cmd == "start" || cmd == "1") setState(RECORD, false);
        else if (cmd == "pause" || cmd == "2") setState(PAUSE, false);
        else if (cmd == "stop" || cmd == "0") stopSilent();
        else if (cmd == "sec" || cmd == "s") { if (hasVal) setPositionSeconds(v); }
        else if (cmd == "milis" || cmd == "ms") { if (hasVal) setPositionSeconds(v / 1000.0f); }
        else if (cmd == "smp") { if (hasVal) setPositionSeconds(v / sampleRate()); }
        else if (cmd == "pos") { if (hasVal) setFraction(v); }
        else if (cmd == "tsec") { if (hasVal) setDuration(v); }
        else if (cmd == "tmilis") { if (hasVal) setDuration(v / 1000.0f); }
        else if (cmd == "tsmp") { if (hasVal) setDuration(v / sampleRate()); }
        else if (cmd == "speed") { if (hasVal && v > 0.0f) setSpeed(v); }
        else if (cmd == "loop") setLoop(!hasVal || v != 0.0f);
    }

    // ----------------------------------------------------------------- output
    void emitPosition() {
        if (!tout) return;
        const float sec = static_cast<float>(curSeconds());
        t_atom a;
        if (tmode == SEC) { SETFLOAT(&a, sec); outletAnything(0, gensym("sec"), 1, &a); }
        else if (tmode == MILIS) { SETFLOAT(&a, sec * 1000.0f); outletAnything(0, gensym("ms"), 1, &a); }
        else { SETFLOAT(&a, std::floor(sec * sampleRate())); outletAnything(0, gensym("smp"), 1, &a); }
    }

    void outputPosition() {
        if (data_fps <= 0.0f) { emitPosition(); return; }
        if (out_clock_running) { out_pending = true; return; }
        emitPosition();
        out_clock_running = true;
        clock_delay(out_clock, 1000.0 / static_cast<double>(data_fps));
    }

    static void onOutTick(GrRecCtl* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->out_clock_running = false;
        if (self->out_pending) { self->out_pending = false; self->outputPosition(); }
    }
};

extern "C" void setup_gr0x2erec_ctl(void) {
    GrRecCtl::registerClass("gr.rec_ctl");
}
