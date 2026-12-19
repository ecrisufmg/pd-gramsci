/**
 * @file gr_inter_widths.h
 * @brief Advance widths of the Inter typeface (SIL Open Font License), the font PlugData draws the
 *        text of externals with. The requested font size is the em size.
 */
#ifndef GR_INTER_WIDTHS_H
#define GR_INTER_WIDTHS_H

#include <string>

namespace gramsci {
namespace inter {

constexpr float kUnitsPerEm = 2048.0f;

// U+0020 .. U+007E
constexpr unsigned short kAscii[] = {
    576, 589, 954, 1297, 1314, 2011, 1319, 614, 747, 747, 1026, 1355,
    590, 942, 590, 738, 1292, 833, 1249, 1265, 1323, 1215, 1270, 1159,
    1267, 1270, 590, 618, 1355, 1355, 1355, 1047, 1978, 1413, 1340, 1496,
    1478, 1231, 1209, 1528, 1522, 550, 1169, 1376, 1158, 1850, 1543, 1566,
    1308, 1566, 1318, 1314, 1322, 1524, 1413, 2018, 1397, 1390, 1288, 747,
    738, 747, 965, 934, 661, 1150, 1254, 1170, 1254, 1194, 758, 1256,
    1211, 496, 496, 1124, 496, 1794, 1210, 1228, 1254, 1254, 771, 1081,
    670, 1211, 1151, 1676, 1118, 1151, 1131, 873, 681, 873, 1355,
};

// U+00A0 .. U+00FF
constexpr unsigned short kLatin1[] = {
    576, 589, 1170, 1251, 1484, 1126, 553, 1164, 1210, 1872, 929, 1193,
    1355, 1344, 1364, 978, 933, 1355, 905, 913, 661, 1200, 1234, 590,
    549, 623, 988, 1193, 1643, 1735, 1806, 1047, 1413, 1413, 1413, 1413,
    1413, 1413, 2035, 1496, 1231, 1231, 1231, 1231, 550, 550, 550, 550,
    1505, 1543, 1566, 1566, 1566, 1566, 1566, 1355, 1566, 1524, 1524, 1524,
    1524, 1390, 1302, 1262, 1150, 1150, 1150, 1150, 1150, 1150, 1879, 1170,
    1194, 1194, 1194, 1194, 496, 496, 496, 496, 1193, 1210, 1228, 1228,
    1228, 1228, 1228, 1355, 1228, 1211, 1211, 1211, 1211, 1151, 1254, 1151,
};

struct Glyph { unsigned code; unsigned short advance; };
constexpr Glyph kExtra[] = {
    {0x2013, 1024},
    {0x2014, 2048},
    {0x2018, 534},
    {0x2019, 534},
    {0x201C, 902},
    {0x201D, 902},
    {0x2022, 1152},
    {0x2026, 1770},
    {0x20AC, 1365},
    {0x2190, 1954},
    {0x2191, 1708},
    {0x2192, 1954},
    {0x2193, 1708},
    {0x2212, 1355},
    {0x221E, 1917},
    {0x2264, 1355},
    {0x2265, 1355},
};

// Width of one code point, in font units; others are approximated (wide scripts and emoji: one em)
inline float advance(unsigned code) {
    if (code >= 32 && code < 127) return kAscii[code - 32];
    if (code >= 160 && code < 256) return kLatin1[code - 160];
    for (const Glyph& g : kExtra)
        if (g.code == code) return g.advance;
    if (code < 32 || (code >= 0x0300 && code < 0x0370)) return 0.0f;    // controls, combining marks
    return code >= 0x2E80 ? kUnitsPerEm : kUnitsPerEm * 0.6f;
}

// Width in pixels of UTF-8 text at the given font size
inline float textWidth(const std::string& text, float size) {
    float units = 0.0f;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const int extra_bytes = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        unsigned code = extra_bytes == 3 ? c & 0x07u : extra_bytes == 2 ? c & 0x0Fu : extra_bytes == 1 ? c & 0x1Fu : c;
        ++i;
        for (int k = 0; k < extra_bytes && i < text.size(); ++k, ++i)
            code = (code << 6) | (static_cast<unsigned char>(text[i]) & 0x3Fu);
        units += advance(code);
    }
    return units * size / kUnitsPerEm;
}

}  // namespace inter
}  // namespace gramsci

#endif
