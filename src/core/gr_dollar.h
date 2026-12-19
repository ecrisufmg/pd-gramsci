/**
 * @file gr_dollar.h
 * @brief What gr.m and gr.ctl add to the dollar arguments of a Pd message box:
 *        $a (all the arguments), #$0 #$1 ... and #@name (the arguments of the abstraction).
 */
#pragma once

#include "m_pd.h"

#include <cctype>
#include <cstring>
#include <vector>

namespace gramsci {
namespace dollar {

inline bool isIdentChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || u == '_';
}

// the values after "@key" in the creation arguments (1 for a bare flag)
inline bool findNamedArg(int cargc, const t_atom* cargv, const char* key, std::vector<t_atom>& out) {
    out.clear();
    if (!cargv || cargc <= 0 || !key || !*key) return false;
    for (int k = 0; k < cargc; ++k) {
        if (cargv[k].a_type == A_SYMBOL && cargv[k].a_w.w_symbol && cargv[k].a_w.w_symbol->s_name) {
            const char* sym = cargv[k].a_w.w_symbol->s_name;
            if (sym[0] == '@' && std::strcmp(sym + 1, key) == 0) {
                for (int m = k + 1; m < cargc; ++m) {
                    if (cargv[m].a_type == A_SYMBOL && cargv[m].a_w.w_symbol &&
                        cargv[m].a_w.w_symbol->s_name && cargv[m].a_w.w_symbol->s_name[0] == '@') {
                        break;
                    }
                    out.push_back(cargv[m]);
                }
                if (out.empty()) {
                    t_atom flag;
                    SETFLOAT(&flag, 1);
                    out.push_back(flag);
                }
                return true;
            }
        }
    }
    return false;
}

inline bool isAll(const t_atom& a) {
    return (a.a_type == A_SYMBOL || a.a_type == A_DOLLSYM) && a.a_w.w_symbol && !std::strcmp(a.a_w.w_symbol->s_name, "$a");
}

}  // namespace dollar
}  // namespace gramsci
