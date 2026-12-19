/**
 * @file gr_stb.h
 * @brief stb_truetype (one implementation per binary) and the UTF-8 decoding used with it
 */
#ifndef GR_STB_H
#define GR_STB_H

#include <cstdint>
#include <string>
#include <vector>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb/stb_truetype.h"
#pragma GCC diagnostic pop

namespace gramsci {
namespace utf8 {

inline std::vector<uint32_t> codepoints(const std::string& text) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        uint32_t code = more == 3 ? c & 0x07u : more == 2 ? c & 0x0Fu : more == 1 ? c & 0x1Fu : c;
        ++i;
        for (int k = 0; k < more && i < text.size(); ++k, ++i)
            code = code << 6 | (static_cast<unsigned char>(text[i]) & 0x3Fu);
        out.push_back(code);
    }
    return out;
}

}  // namespace utf8
}  // namespace gramsci

#endif
