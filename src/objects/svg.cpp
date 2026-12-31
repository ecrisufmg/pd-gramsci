/**
 * @file svg.cpp
 * @brief [gr.svg] - draws the filled shapes of an SVG file inside a Pd patch and, on click, opens a link
 *
 * Supports:
 *  - A local SVG file (first positional argument or @file): the paths (and rect, circle, ellipse,
 *    polygon, polyline) are filled; stroke, text, gradients and filters are ignored.
 *  - Nested <g transform="...">: translate, scale, matrix and rotate are composed.
 *  - @width / @height: the box, resizable (the drawing fits it, keeping the viewBox aspect and centred).
 *  - @scale <f>: extra scale of the drawing inside the box (1 = fit).
 *  - @color <hex>: fill color (default: the theme text color).
 *  - @url <https://...>: a click opens the address in the system browser.
 *  - Messages: open/file <name>, url <address>, scale <f>, color <hex>, bgcolor <hex>, background [0|1],
 *    size <px> [<px>], reload, bang.
 *  - No image raster: the paths are drawn by the object, so they stay sharp at any zoom, in Vanilla and
 *    in PlugData 0.9.4 or later.
 */

#include "gramsci.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

class PxSvg : public gramsci::Object<PxSvg> {
public:
    // affine transform as in SVG (matrix(a b c d e f))
    struct Xf {
        float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    };
    struct Shape {                              // one path of the file, with its own fill
        std::vector<std::vector<gramsci::Point2D>> contours;   // viewBox coordinates
        std::string d;                          // the original path, for PlugData's SVG renderer
        Xf m;                                   // its cumulative transform
        gramsci::Color color;
        bool own = false;                       // the SVG gives a fill (used unless @color overrides)
    };

    std::string file, dark_file, loaded_file, url;
    std::string send_name, send_value;      // a click can also send a value to [receive <name>]
    float vb_x = 0, vb_y = 0, vb_w = 0, vb_h = 0;
    float scale = 1.0f;
    std::vector<Shape> shapes;
    gramsci::Color c_fill, c_bg;
    bool color_override = false;    // @color: one colour for every path (else the SVG fills win)
    bool show_bg = false;
    bool dark = false;

    // antialiased image of the shapes, built for the current size, zoom and colour
    std::vector<uint8_t> image;
    std::string svg_cache;      // the same drawing as an SVG string, for PlugData's renderer
    int img_w = 0, img_h = 0;
    float img_scale = 0.0f;
    bool img_valid = false;

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        img_valid = false;
        c_fill = Color::fromHSB(0.0f, 0.0f, dark ? 0.94f : 0.16f);
        c_bg = Color::fromHSB(0.0f, 0.0f, dark ? 0.17f : 0.96f);
    }

    static constexpr bool followsDefaultTheme() { return false; }      // ink on the canvas
    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        img_valid = false;
        if (!color_override) c_fill = t.text;
        c_bg = t.surface;
        reloadIfFileChanged();
    }

    std::string activeFile() const { return (dark && !dark_file.empty()) ? dark_file : file; }

    void reloadIfFileChanged() {
        const std::string want = activeFile();
        if (!want.empty() && want != loaded_file) load();
    }

    gramsci::Color shapeColor(const Shape& sh) const {
        if (color_override || !sh.own) return c_fill;
        if (sh.color.r == gramsci::theme::kBrandRed[0] && sh.color.g == gramsci::theme::kBrandRed[1] &&
            sh.color.b == gramsci::theme::kBrandRed[2]) {
            return gramsci::theme::brandRed(dark);
        }
        return sh.color;
    }

    void setup(const gramsci::ArgParser& parser) {
        for (const auto& v : parser.positional()) {
            if (v.is_symbol) { file = v.s; break; }
        }
        file = parser.getString("file", file);
        dark_file = parser.getString("darkfile dark_file", "");
        url = parser.getString("url href", "");
        send_name = parser.getString("send", "");
        send_value = parser.getText("sendval", "");
        scale = std::clamp(parser.getFloat("scale zoom", 1.0f), 0.05f, 20.0f);

        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        color_override = parser.has("color fill fg textcolor");
        c_fill = colorArg(parser, "color fill fg textcolor", c_fill);
        if (parser.has("bg bgcolor")) {
            show_bg = true;
            c_bg = colorArg(parser, "bg bgcolor", c_bg);
        }

        setSize(parser.getFloat("width w", 58.0f), parser.getFloat("height h", 58.0f));
        setResizable(true, 8, 8, false);
        createInlets(1);
        createOutlets(0);
        if (!activeFile().empty()) load();
    }

    // ---------------------------------------------------------------- file
    static bool readable(const std::string& p) {
        std::ifstream f(p, std::ios::binary);
        return f.good();
    }

    static bool absolute(const std::string& p) {
        if (p.empty()) return false;
#ifdef _WIN32
        if (p.size() > 2 && p[1] == ':') return true;
#endif
        return p[0] == '/' || p[0] == '\\';
    }

    // The patch folder, then the parent patches, then [declare] and Pd's search path
    std::string resolveFile(const std::string& name) {
        if (name.empty()) return "";
        std::string f = name;
        if (f.rfind("~/", 0) == 0) {
#ifdef _WIN32
            if (const char* home = std::getenv("USERPROFILE")) f = std::string(home) + f.substr(1);
#else
            if (const char* home = std::getenv("HOME")) f = std::string(home) + f.substr(1);
#endif
        }
        if (absolute(f)) return readable(f) ? f : "";
        for (t_canvas* c = canvas(); c; c = c->gl_owner) {
            t_symbol* dir = canvas_getdir(c);
            if (dir && dir->s_name && dir->s_name[0] && std::strcmp(dir->s_name, "/") != 0) {
                const std::string candidate = std::string(dir->s_name) + "/" + f;
                if (readable(candidate)) return candidate;
            }
        }
        if (canvas()) {
            char dir[MAXPDSTRING];
            char* base = nullptr;
            const int fd = canvas_open(canvas(), f.c_str(), "", dir, &base, MAXPDSTRING, 1);
            if (fd >= 0) {
                sys_close(fd);
                const std::string candidate = std::string(dir) + "/" + base;
                if (readable(candidate)) return candidate;
            }
        }
        return "";
    }

    void load() {
        shapes.clear();
        const std::string target = activeFile();
        loaded_file = target;
        const std::string path = resolveFile(target);
        if (path.empty()) {
            pd_error(this, "gr.svg: cannot find \"%s\" (looked in the patch folder and Pure Data's search path)", target.c_str());
            repaint(gramsci::LAYER_ALL);
            return;
        }
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        parse(ss.str());
        img_valid = false;
        if (vb_w <= 0.0f || vb_h <= 0.0f) {
            vb_x = vb_y = 0.0f;
            vb_w = static_cast<float>(width());
            vb_h = static_cast<float>(height());
        }
        repaint(gramsci::LAYER_ALL);
    }

    // ---------------------------------------------------------------- SVG
    static Xf mul(const Xf& m, const Xf& n) {
        return {m.a * n.a + m.c * n.b, m.b * n.a + m.d * n.b,
                m.a * n.c + m.c * n.d, m.b * n.c + m.d * n.d,
                m.a * n.e + m.c * n.f + m.e, m.b * n.e + m.d * n.f + m.f};
    }

    static gramsci::Point2D apply(const Xf& m, float x, float y) {
        return {m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f};
    }

    static float num(const std::string& s, size_t& i) {
        while (i < s.size() && (std::isspace(static_cast<unsigned char>(s[i])) || s[i] == ',')) ++i;
        const size_t start = i;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
        while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.')) ++i;
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i == start) return 0.0f;
        return std::strtof(s.substr(start, i - start).c_str(), nullptr);
    }

    // translate(a [b]) scale(a [b]) rotate(a [cx cy]) matrix(a b c d e f), composed left to right
    static Xf parseTransform(const std::string& s) {
        Xf out;
        size_t i = 0;
        while (i < s.size()) {
            const size_t open = s.find('(', i);
            if (open == std::string::npos) break;
            std::string name = s.substr(i, open - i);
            name.erase(std::remove_if(name.begin(), name.end(),
                                      [](unsigned char ch) { return std::isspace(ch) || ch == ','; }), name.end());
            const size_t close = s.find(')', open);
            if (close == std::string::npos) break;
            const std::string args = s.substr(open + 1, close - open - 1);
            std::vector<float> v;
            size_t j = 0;
            while (j < args.size()) {
                const size_t before = j;
                const float f = num(args, j);
                if (j == before) break;
                v.push_back(f);
            }
            Xf t;
            if (name == "translate" && !v.empty()) {
                t.e = v[0];
                t.f = v.size() > 1 ? v[1] : 0.0f;
            } else if (name == "scale" && !v.empty()) {
                t.a = v[0];
                t.d = v.size() > 1 ? v[1] : v[0];
            } else if (name == "matrix" && v.size() >= 6) {
                t = {v[0], v[1], v[2], v[3], v[4], v[5]};
            } else if (name == "rotate" && !v.empty()) {
                const float r = v[0] * 3.14159265358979f / 180.0f;
                Xf rot{std::cos(r), std::sin(r), -std::sin(r), std::cos(r), 0, 0};
                if (v.size() >= 3) {                 // around (cx, cy)
                    Xf to{1, 0, 0, 1, v[1], v[2]}, back{1, 0, 0, 1, -v[1], -v[2]};
                    t = mul(mul(to, rot), back);
                } else {
                    t = rot;
                }
            }
            out = mul(out, t);
            i = close + 1;
        }
        return out;
    }

    static std::string attr(const std::string& tag, const std::string& name) {
        size_t i = 0;
        while ((i = tag.find(name, i)) != std::string::npos) {
            const bool start_ok = i == 0 || std::isspace(static_cast<unsigned char>(tag[i - 1]));
            size_t j = i + name.size();
            while (j < tag.size() && std::isspace(static_cast<unsigned char>(tag[j]))) ++j;
            if (start_ok && j < tag.size() && tag[j] == '=') {
                ++j;
                if (j < tag.size() && (tag[j] == '"' || tag[j] == '\'')) {
                    const char q = tag[j++];
                    const size_t end = tag.find(q, j);
                    if (end != std::string::npos) return tag.substr(j, end - j);
                }
                const size_t end = tag.find_first_of(" \t\r\n/>", j);
                return tag.substr(j, end == std::string::npos ? std::string::npos : end - j);
            }
            i += name.size();
        }
        return "";
    }

    static std::vector<float> numbers(const std::string& s) {
        std::vector<float> v;
        size_t i = 0;
        while (i < s.size()) {
            const size_t before = i;
            const float f = num(s, i);
            if (i == before) break;
            v.push_back(f);
        }
        return v;
    }

    static std::string shapeToPath(const std::string& name, const std::string& tag) {
        const std::vector<float> n = numbers(name == "polygon" || name == "polyline"
                                                 ? attr(tag, "points") : attr(tag, "x") + " " + attr(tag, "y") + " " +
                                                                         attr(tag, "width") + " " + attr(tag, "height") + " " +
                                                                         attr(tag, "cx") + " " + attr(tag, "cy") + " " +
                                                                         attr(tag, "r") + " " + attr(tag, "rx") + " " +
                                                                         attr(tag, "ry"));
        if ((name == "polygon" || name == "polyline") && n.size() >= 4) {
            std::string d = "M" + std::to_string(n[0]) + " " + std::to_string(n[1]);
            for (size_t k = 2; k + 1 < n.size(); k += 2)
                d += " L" + std::to_string(n[k]) + " " + std::to_string(n[k + 1]);
            if (name == "polygon") d += " Z";
            return d;
        }
        if (name == "rect" && n.size() >= 4) {
            const float x = n[0], y = n[1], w = n[2], h = n[3];
            return "M" + std::to_string(x) + " " + std::to_string(y) +
                   " H" + std::to_string(x + w) + " V" + std::to_string(y + h) +
                   " H" + std::to_string(x) + " Z";
        }
        if (name == "circle" && n.size() >= 3) {
            const float cx = n[0], cy = n[1], r = n[2];
            return "M" + std::to_string(cx + r) + " " + std::to_string(cy) +
                   " A" + std::to_string(r) + " " + std::to_string(r) + " 0 1 0 " + std::to_string(cx - r) + " " + std::to_string(cy) +
                   " A" + std::to_string(r) + " " + std::to_string(r) + " 0 1 0 " + std::to_string(cx + r) + " " + std::to_string(cy) + " Z";
        }
        if (name == "ellipse" && n.size() >= 4) {
            const float cx = n[0], cy = n[1], rx = n[2], ry = n[3];
            return "M" + std::to_string(cx + rx) + " " + std::to_string(cy) +
                   " A" + std::to_string(rx) + " " + std::to_string(ry) + " 0 1 0 " + std::to_string(cx - rx) + " " + std::to_string(cy) +
                   " A" + std::to_string(rx) + " " + std::to_string(ry) + " 0 1 0 " + std::to_string(cx + rx) + " " + std::to_string(cy) + " Z";
        }
        return "";
    }

    // the fill of an element: its style, else its fill attribute, else the one inherited from the groups
    static std::string fillOf(const std::string& tag, const std::string& parent) {
        const std::string style = attr(tag, "style");
        size_t p = style.find("fill:");
        if (p == std::string::npos) p = style.find("fill :");
        if (p != std::string::npos) {
            size_t v = style.find(':', p) + 1;
            while (v < style.size() && std::isspace(static_cast<unsigned char>(style[v]))) ++v;
            size_t e = style.find(';', v);
            std::string f = style.substr(v, e == std::string::npos ? std::string::npos : e - v);
            f.erase(f.find_last_not_of(" \t\r\n") + 1);
            return f;
        }
        const std::string f = attr(tag, "fill");
        return f.empty() ? parent : f;
    }

    static gramsci::Color colorOf(const std::string& spec, bool& has) {
        has = spec.size() >= 4 && spec[0] == '#';
        std::string s = spec;
        if (has && s.size() == 4) s = std::string("#") + s[1] + s[1] + s[2] + s[2] + s[3] + s[3];
        return has ? gramsci::Color::fromHex(s.c_str()) : gramsci::Color();
    }

    void addShape(const std::string& d, const Xf& m, const std::string& fill) {
        Shape sh;
        sh.color = colorOf(fill, sh.own);
        sh.d = d;
        sh.m = m;
        for (const auto& path : gramsci::Path::fromSvgPath(d, 0.0f, 0.0f, 1.0f, 1.0f)) {
            const auto& src = path.points();
            if (src.size() < 3) continue;
            std::vector<gramsci::Point2D> c;
            c.reserve(src.size());
            for (const auto& p : src) c.push_back(apply(m, p.x, p.y));
            sh.contours.push_back(std::move(c));
        }
        if (!sh.contours.empty()) shapes.push_back(std::move(sh));
    }

    void parse(const std::string& text) {
        // viewBox of the root, else its width and height
        const size_t root = text.find("<svg");
        if (root != std::string::npos) {
            const size_t end = text.find('>', root);
            const std::string tag = text.substr(root, end == std::string::npos ? std::string::npos : end - root + 1);
            const std::vector<float> vb = numbers(attr(tag, "viewBox"));
            if (vb.size() >= 4) {
                vb_x = vb[0]; vb_y = vb[1]; vb_w = vb[2]; vb_h = vb[3];
            } else {
                const std::vector<float> wh = numbers(attr(tag, "width") + " " + attr(tag, "height"));
                if (wh.size() >= 2 && wh[0] > 0 && wh[1] > 0) { vb_x = 0; vb_y = 0; vb_w = wh[0]; vb_h = wh[1]; }
            }
        }

        std::vector<Xf> stack(1);
        std::vector<std::string> fills(1);
        std::string skip;        // inside <defs>, <clipPath>, <mask>, <symbol>, <pattern>, <marker>
        int skip_depth = 0;
        size_t i = 0;
        while ((i = text.find('<', i)) != std::string::npos) {
            if (text.compare(i, 4, "<!--") == 0) {
                const size_t e = text.find("-->", i);
                if (e == std::string::npos) break;
                i = e + 3;
                continue;
            }
            const size_t end = text.find('>', i);
            if (end == std::string::npos) break;
            const std::string tag = text.substr(i, end - i + 1);
            i = end + 1;
            if (tag.size() < 2 || tag[1] == '?' || tag[1] == '!') continue;
            const bool closing = tag[1] == '/';
            const bool self = tag.size() > 2 && tag[tag.size() - 2] == '/';
            size_t k = closing ? 2 : 1;
            const size_t name_start = k;
            while (k < tag.size() && (std::isalpha(static_cast<unsigned char>(tag[k])) || tag[k] == ':')) ++k;
            const std::string name = tag.substr(name_start, k - name_start);
            const bool container = name == "defs" || name == "clipPath" || name == "mask" || name == "symbol" ||
                                   name == "pattern" || name == "marker";
            if (!skip.empty()) {
                if (closing && name == skip && --skip_depth <= 0) skip.clear();
                else if (!closing && !self && name == skip) ++skip_depth;
                continue;
            }
            if (container) {
                if (!closing && !self) { skip = name; skip_depth = 1; }
                continue;
            }
            if (name == "g") {
                if (closing) {
                    if (stack.size() > 1) { stack.pop_back(); fills.pop_back(); }
                } else if (!self) {
                    stack.push_back(mul(stack.back(), parseTransform(attr(tag, "transform"))));
                    fills.push_back(fillOf(tag, fills.back()));
                }
                continue;
            }
            if (closing) continue;
            if (name != "path" && name != "rect" && name != "circle" && name != "ellipse" &&
                name != "polygon" && name != "polyline") continue;
            std::string d = name == "path" ? attr(tag, "d") : shapeToPath(name, tag);
            if (d.empty()) continue;
            const std::string fill = fillOf(tag, fills.back());
            if (fill == "none") continue;
            addShape(d, mul(stack.back(), parseTransform(attr(tag, "transform"))), fill);
        }
    }

    // ---------------------------------------------------------------- drawing
    static std::string num3(float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%.3f", v);
        return b;
    }

    static std::string hexOf(const gramsci::Color& c) {
        char b[8];
        std::snprintf(b, sizeof b, "#%02x%02x%02x", c.r, c.g, c.b);
        return b;
    }

    // PlugData 0.9.4 and later draw SVG themselves: one string with every path, its own transform and fill,
    // so the fill rule (and the counters) are theirs and the curves stay curves.
    void buildSvg(int W, int H) {
        const float sc = std::max(0.05f, scale);
        const float cx = vb_x + vb_w * 0.5f, cy = vb_y + vb_h * 0.5f;
        svg_cache = "<svg width=\"" + std::to_string(W) + "\" height=\"" + std::to_string(H) +
                    "\" viewBox=\"" + num3(cx - vb_w / (2.0f * sc)) + " " + num3(cy - vb_h / (2.0f * sc)) + " " +
                    num3(vb_w / sc) + " " + num3(vb_h / sc) + "\" preserveAspectRatio=\"xMidYMid meet\">";
        for (const auto& sh : shapes) {
            const gramsci::Color col = shapeColor(sh);
            svg_cache += "<path fill=\"" + hexOf(col) + "\" transform=\"matrix(" + num3(sh.m.a) + "," +
                         num3(sh.m.b) + "," + num3(sh.m.c) + "," + num3(sh.m.d) + "," + num3(sh.m.e) + "," +
                         num3(sh.m.f) + ")\" d=\"" + sh.d + "\"/>";
        }
        svg_cache += "</svg>";
        img_w = W;
        img_h = H;
        img_scale = scale;
        img_valid = true;
    }

    // 3x supersampled coverage per path (even-odd inside it, so counters stay open), box-downsampled to
    // the device pixels and composited with the path colour: antialiased in Vanilla at any zoom
    void buildImage(int W, int H) {
        img_w = W;
        img_h = H;
        img_scale = scale;
        image.assign(static_cast<size_t>(W) * static_cast<size_t>(H) * 4u, 0);
        if (shapes.empty() || vb_w <= 0.0f || vb_h <= 0.0f) { img_valid = true; return; }
        const int S = 3;
        const float fit = std::min(static_cast<float>(W) / vb_w, static_cast<float>(H) / vb_h) * scale;
        const float ox = (static_cast<float>(W) - vb_w * fit) * 0.5f - vb_x * fit;
        const float oy = (static_cast<float>(H) - vb_h * fit) * 0.5f - vb_y * fit;
        const int sw = W * S, sh = H * S;
        std::vector<uint8_t> cov(static_cast<size_t>(sw) * static_cast<size_t>(sh));
        std::vector<float> xs;
        xs.reserve(256);
        for (const auto& shape : shapes) {
            const gramsci::Color col = shapeColor(shape);
            std::fill(cov.begin(), cov.end(), static_cast<uint8_t>(0));
            for (int py = 0; py < sh; ++py) {
                const float fy = (py + 0.5f) / static_cast<float>(S);
                xs.clear();
                for (const auto& c : shape.contours) {
                    const size_t n = c.size();
                    size_t j = n - 1;
                    for (size_t i = 0; i < n; ++i) {
                        const float y1 = c[j].y * fit + oy, y2 = c[i].y * fit + oy;
                        if ((y1 <= fy && y2 > fy) || (y2 <= fy && y1 > fy)) {
                            const float x1 = c[j].x * fit + ox, x2 = c[i].x * fit + ox;
                            xs.push_back(x1 + (fy - y1) / (y2 - y1) * (x2 - x1));
                        }
                        j = i;
                    }
                }
                std::sort(xs.begin(), xs.end());
                for (size_t k = 0; k + 1 < xs.size(); k += 2) {
                    int a = static_cast<int>(std::ceil(xs[k] * S - 0.5f));
                    int b = static_cast<int>(std::floor(xs[k + 1] * S - 0.5f));
                    a = std::max(0, a);
                    b = std::min(sw - 1, b);
                    for (int px = a; px <= b; ++px) cov[static_cast<size_t>(py) * sw + px] = 255;
                }
            }
            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    int sum = 0;
                    for (int dy = 0; dy < S; ++dy)
                        for (int dx = 0; dx < S; ++dx)
                            sum += cov[static_cast<size_t>(y * S + dy) * sw + (x * S + dx)];
                    const int a = sum / (S * S);
                    if (!a) continue;
                    const size_t o = (static_cast<size_t>(y) * W + x) * 4u;
                    const float sa = static_cast<float>(a) / 255.0f;
                    if (!image[o + 3]) {
                        image[o + 0] = col.r; image[o + 1] = col.g; image[o + 2] = col.b;
                        image[o + 3] = static_cast<uint8_t>(a);
                    } else {                                  // over-composite, for overlapping paths
                        const float da = static_cast<float>(image[o + 3]) / 255.0f;
                        const float oa = sa + da * (1.0f - sa);
                        for (int k = 0; k < 3; ++k) {
                            const float src = k == 0 ? col.r : k == 1 ? col.g : col.b;
                            image[o + k] = static_cast<uint8_t>((src * sa + image[o + k] * da * (1.0f - sa)) / oa);
                        }
                        image[o + 3] = static_cast<uint8_t>(oa * 255.0f);
                    }
                }
            }
        }
        img_valid = true;
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        if (show_bg) {
            g.setColor(c_bg);
            g.fillRoundedRect(0.0f, 0.0f, W, H, 3.0f);
        }
        if (shapes.empty() || vb_w <= 0.0f || vb_h <= 0.0f) return;
        if (g.isRaster()) {
            const float ds = std::max(0.5f, g.deviceScale());
            const int dw = std::max(1, static_cast<int>(std::lround(W * ds)));
            const int dh = std::max(1, static_cast<int>(std::lround(H * ds)));
            if (!img_valid || img_w != dw || img_h != dh || img_scale != scale) buildImage(dw, dh);
            if (!image.empty()) {
                g.blitRGBA(image.data(), img_w, img_h, 0.0f, 0.0f, true);
                return;
            }
        }
        // PlugData 0.9.4 and later: hand the whole drawing to its SVG renderer (counters and curves stay right)
        const int w = std::max(1, static_cast<int>(std::lround(W)));
        const int h = std::max(1, static_cast<int>(std::lround(H)));
        if (gramsci::isPlugDataLuaHost()) {
            if (!img_valid || img_w != w || img_h != h || img_scale != scale) buildSvg(w, h);
            g.drawSvg(svg_cache, 0.0f, 0.0f);
            return;
        }
        // older PlugData: one filled contour at a time (counters get filled, as its command allows)
        const float fit = std::min(W / vb_w, H / vb_h) * scale;
        const float ox = (W - vb_w * fit) * 0.5f - vb_x * fit;
        const float oy = (H - vb_h * fit) * 0.5f - vb_y * fit;
        for (const auto& shape : shapes) {
            g.setColor(shapeColor(shape));
            for (const auto& c : shape.contours) {
                gramsci::Path p;
                for (size_t k = 0; k < c.size(); ++k) {
                    const float x = c[k].x * fit + ox;
                    const float y = c[k].y * fit + oy;
                    if (k == 0) p.moveTo(x, y);
                    else p.lineTo(x, y);
                }
                g.fillPath(p);
            }
        }
    }

    // ---------------------------------------------------------------- messages
    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        if (s == gensym("click")) { mousePressed(0.0f, 0.0f, 1, 0); return; }   // same as a click
        if (setParam(s->s_name, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    void onBang(int) {
        if (!file.empty()) load();
    }

    static gramsci::Color colorFrom(const t_atom& a, const gramsci::Color& fallback) {
        if (a.a_type == A_SYMBOL && atom_getsymbol(&a)->s_name[0] == '#')
            return gramsci::Color::fromHex(atom_getsymbol(&a)->s_name);
        return fallback;
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "reload") {
            if (!file.empty()) load();
            return false;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "open" || sel == "file") {
            file = gramsci::atomsToText(argc, argv);
            load();
        } else if (sel == "darkfile") {
            dark_file = gramsci::atomsToText(argc, argv);
            reloadIfFileChanged();
        } else if (sel == "dark") {
            setTheme(v != 0.0f);
            color_override = false;
            reloadIfFileChanged();
        } else if (sel == "url" || sel == "href") {
            if (argv[0].a_type == A_SYMBOL) url = atom_getsymbol(&argv[0])->s_name;
        } else if (sel == "send") {
            send_name = (argv[0].a_type == A_SYMBOL) ? atom_getsymbol(&argv[0])->s_name : "";
        } else if (sel == "sendval") {
            send_value = gramsci::atomsToText(argc, argv);
        } else if (sel == "scale" || sel == "zoom") {
            scale = std::clamp(v, 0.05f, 20.0f);
            img_valid = false;
        } else if (sel == "color" || sel == "fill" || sel == "fg") {
            if (argv[0].a_type == A_SYMBOL &&
                (!std::strcmp(atom_getsymbol(&argv[0])->s_name, "auto") ||
                 !std::strcmp(atom_getsymbol(&argv[0])->s_name, "none"))) {
                color_override = false;
                gramsci::theme::Theme t;
                if (!themeName().empty() && gramsci::theme::find(themeName(), t, canvas())) c_fill = t.text;
                else c_fill = gramsci::Color::fromHSB(0.0f, 0.0f, dark ? 0.94f : 0.16f);
                img_valid = false;
            } else {
                c_fill = colorFrom(argv[0], c_fill);
                color_override = true;
                img_valid = false;
            }
        } else if (sel == "bg" || sel == "bgcolor") {
            c_bg = colorFrom(argv[0], c_bg);
            show_bg = true;
        } else if (sel == "background") {
            show_bg = v != 0.0f;
        } else if (sel == "size") {
            setSize(v, argc > 1 ? atom_getfloat(&argv[1]) : v);
        } else {
            return false;
        }
        return true;
    }

    void mousePressed(float, float, int /*btn*/, int /*mods*/) {
        if (!url.empty()) openUrl();
        if (!send_name.empty()) sendClick();
    }

    // a click can reach a [receive] by name, with a value (so a mark can open a page)
    void sendClick() {
        t_symbol* name = gensym(send_name.c_str());
        if (!name->s_thing) return;
        if (send_value.empty()) { pd_bang(name->s_thing); return; }
        char* end = nullptr;
        const double d = std::strtod(send_value.c_str(), &end);
        if (end && *end == '\0') pd_float(name->s_thing, static_cast<float>(d));
        else pd_symbol(name->s_thing, gensym(send_value.c_str()));
    }

    void openUrl() {
        if (url.empty()) return;
        const std::string u = url;
        if (!(u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0 || u.rfind("mailto:", 0) == 0)) {
            pd_error(this, "gr.svg: only http, https and mailto links are opened (got \"%s\")", u.c_str());
            return;
        }
#ifdef _WIN32
        pdgui_vmess("::pd_menucommands::menu_openfile", "s", u.c_str());
#else
#ifdef __APPLE__
        const char* program = "/usr/bin/open";
#else
        const char* program = "xdg-open";
#endif
        const char* argv[] = {program, u.c_str(), nullptr};
        pid_t pid = 0;
        if (posix_spawnp(&pid, program, nullptr, nullptr, const_cast<char**>(argv), environ) == 0)
            std::thread([pid] { int status = 0; waitpid(pid, &status, 0); }).detach();
#endif
    }

    // ---------------------------------------------------------------- properties
    void declareProperties(PropertyBuilder& b) {
        b.section("SVG");
        b.addText("File", "file", file.c_str());
        b.addText("Dark mode file", "darkfile", dark_file.c_str());
        b.addText("Link", "url", url.c_str());
        b.addText("Click sends to", "send", send_name.c_str());
        b.addText("Click value", "sendval", send_value.c_str());
        b.addFloat("Scale", "scale", scale, 0.05f, 20.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Fill", "color", c_fill.toHex().c_str());
        b.addBool("Background", "background", show_bg);
        b.addColor("Background color", "bgcolor", c_bg.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2esvg(void) {
    PxSvg::registerClass("gr.svg");
}
