// gr_host.hpp - which program the external is running in
//
//   Pd Vanilla               drawing with Tcl/Tk
//   PlugData up to 0.9.3     the executable exports `plugdata_register_class`: the class is registered
//                            by name and becomes a graphical object (LuaObject)
//   PlugData 0.9.4 and later the registration no longer exists. A class is a graphical object when its
//                            free method (freemethod) is PlugData's own `pdlua_free`; the exported
//                            function `pdlua_is_lua_object` performs that test
//
// `pdlua_free` is a local symbol of the executable. On macOS it is looked up in the symbol table of the
// loaded Mach-O image; on Windows and Linux (x86_64) the address is read from the instructions of
// `pdlua_is_lua_object`. In the other cases the objects have no interface on 0.9.4.

#pragma once

#include <cstddef>
#include <cstdint>

#include <cstring>
#ifndef _WIN32
#include <dlfcn.h>
#else
#include <windows.h>
#endif
#ifdef __APPLE__
#include <cstring>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif

namespace gramsci {

#ifdef __APPLE__
namespace macho {

// Safe read of the process' own memory: an invalid pointer results in false.
inline bool rd(uintptr_t addr, void* out, size_t n) {
    if (!addr) return false;
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)addr, (vm_size_t)n,
                             (vm_address_t)out, &got) == KERN_SUCCESS && got == n;
}
template <class T>
inline bool rdT(uintptr_t addr, T& v) { return rd(addr, &v, sizeof(T)); }

// Looks up symbols in the LC_SYMTAB table of the loaded Mach-O image that contains `anyAddr` (without
// reopening the file; gets the right slice of a universal binary). The first of each name wins.
inline void findSymbols(const void* anyAddr, const char* const* names, uintptr_t* out, size_t n) {
    for (size_t i = 0; i < n; ++i) out[i] = 0;
    Dl_info info;
    if (!dladdr(anyAddr, &info) || !info.dli_fbase) return;
    const auto* mh = static_cast<const mach_header_64*>(info.dli_fbase);
    mach_header_64 hdrCopy;
    if (!rdT((uintptr_t)mh, hdrCopy) || hdrCopy.magic != MH_MAGIC_64) return;

    uint64_t textVm = 0;
    bool haveText = false;
    uint64_t leVm = 0, leFileoff = 0;
    bool haveLe = false;
    symtab_command st{};
    bool haveSt = false;

    uintptr_t p = (uintptr_t)mh + sizeof(mach_header_64);
    for (uint32_t i = 0; i < hdrCopy.ncmds; ++i) {
        load_command lc;
        if (!rdT(p, lc) || lc.cmdsize < sizeof(load_command)) return;
        if (lc.cmd == LC_SEGMENT_64) {
            segment_command_64 sc;
            if (!rdT(p, sc)) return;
            if (!std::strncmp(sc.segname, "__TEXT", 16)) { textVm = sc.vmaddr; haveText = true; }
            else if (!std::strncmp(sc.segname, "__LINKEDIT", 16)) {
                leVm = sc.vmaddr; leFileoff = sc.fileoff; haveLe = true;
            }
        } else if (lc.cmd == LC_SYMTAB) {
            if (!rdT(p, st)) return;
            haveSt = true;
        }
        p += lc.cmdsize;
    }
    if (!haveText || !haveLe || !haveSt || st.symoff < leFileoff || st.stroff < leFileoff) return;

    const uint64_t slide = (uint64_t)(uintptr_t)mh - textVm;
    const uintptr_t symAddr = (uintptr_t)(leVm + slide + (st.symoff - leFileoff));
    const uintptr_t strAddr = (uintptr_t)(leVm + slide + (st.stroff - leFileoff));
    // checks the start and end of the tables before walking them with raw pointers
    char probe;
    if (!rdT(symAddr, probe) || !rdT(symAddr + (size_t)st.nsyms * sizeof(nlist_64) - 1, probe) ||
        !rdT(strAddr, probe) || !rdT(strAddr + st.strsize - 1, probe)) return;

    const auto* syms = reinterpret_cast<const nlist_64*>(symAddr);
    const char* strs = reinterpret_cast<const char*>(strAddr);
    size_t found = 0;
    for (uint32_t i = 0; i < st.nsyms && found < n; ++i) {
        const nlist_64& s = syms[i];
        if ((s.n_type & N_STAB) || (s.n_type & N_TYPE) != N_SECT || s.n_un.n_strx >= st.strsize) continue;
        const char* nm = strs + s.n_un.n_strx;
        for (size_t k = 0; k < n; ++k) {
            if (!out[k] && !std::strncmp(nm, names[k], st.strsize - s.n_un.n_strx) && nm[std::strlen(names[k])] == 0) {
                out[k] = (uintptr_t)(s.n_value + slide);
                ++found;
            }
        }
    }
}

}  // namespace macho
#endif  // __APPLE__

using PlugDataRegisterClassFn = void (*)(const char* name);

// PlugData up to 0.9.3 (nullptr otherwise)
inline PlugDataRegisterClassFn getPlugDataRegisterClass() {
#ifndef _WIN32
    static const PlugDataRegisterClassFn fn = [] {
        // In PlugData, plugdata_register_class is a global function pointer variable
        void* sym = dlsym(RTLD_DEFAULT, "plugdata_register_class");
        return sym ? *reinterpret_cast<PlugDataRegisterClassFn*>(sym) : nullptr;
    }();
    return fn;
#else
    return nullptr;
#endif
}

// `pdlua_is_lua_object` of PlugData 0.9.4+ (nullptr otherwise)
inline void* plugDataLuaTestSymbol() {
#ifndef _WIN32
    static void* const sym = dlsym(RTLD_DEFAULT, "pdlua_is_lua_object");
    return sym;
#else
    // on Windows the function is exported by PlugData's Pd.dll (the Pd Vanilla one does not have it)
    static void* const sym = [] () -> void* {
        HMODULE m = GetModuleHandleA("pd.dll");
        return m ? reinterpret_cast<void*>(GetProcAddress(m, "pdlua_is_lua_object")) : nullptr;
    }();
    return sym;
#endif
}

// PlugData 0.9.4 and later
inline bool isPlugDataLuaHost() { return !getPlugDataRegisterClass() && plugDataLuaTestSymbol(); }

inline bool isRunningInPlugData() { return getPlugDataRegisterClass() || plugDataLuaTestSymbol(); }

// Address of `pdlua_free` in PlugData 0.9.4+; nullptr if not found.
inline void* plugDataLuaFreeMethod() {
    static void* const fn = []() -> void* {
#ifdef __APPLE__
        if (!isPlugDataLuaHost()) return nullptr;
        static const char* names[1] = {"_pdlua_free"};
        uintptr_t addr[1];
        macho::findSymbols(plugDataLuaTestSymbol(), names, addr, 1);
        return reinterpret_cast<void*>(addr[0]);
#elif defined(_WIN32)
        // `pdlua_free` is not exported, but `pdlua_is_lua_object` compares c_freemethod with it:
        //   test rcx,rcx; je; mov rax,[rcx]; lea rdx,[rip+disp32]; cmp [rax+0x30],rdx
        // The address comes from the `lea` (48 8D 15 disp32) followed by `cmp [rax+0x30],rdx` (48 39 50 30).
        if (!isPlugDataLuaHost()) return nullptr;
        const auto* p = static_cast<const unsigned char*>(plugDataLuaTestSymbol());
        for (int i = 0; i < 48; ++i) {
            if (p[i] == 0x48 && p[i + 1] == 0x8D && p[i + 2] == 0x15 &&
                p[i + 7] == 0x48 && p[i + 8] == 0x39 && p[i + 9] == 0x50 && p[i + 10] == 0x30) {
                int32_t disp;
                std::memcpy(&disp, p + i + 3, sizeof disp);
                return const_cast<unsigned char*>(p + i + 7) + disp;
            }
        }
        return nullptr;
#elif defined(__linux__) && defined(__x86_64__)
        // Same as on Windows, with the register of the `lea` chosen by the compiler:
        //   lea reg,[rip+disp32] (48/4C 8D modrm disp32); cmp [r+0x30],reg (48/4C 39 modrm 30)
        if (!isPlugDataLuaHost()) return nullptr;
        const auto* p = static_cast<const unsigned char*>(plugDataLuaTestSymbol());
        for (int i = 0; i < 48; ++i) {
            const bool lea = (p[i] & 0xFB) == 0x48 && p[i + 1] == 0x8D && (p[i + 2] & 0xC7) == 0x05;
            if (!lea) continue;
            const bool cmp = p[i + 7] == p[i] && p[i + 8] == 0x39 && (p[i + 9] & 0xC0) == 0x40 &&
                             (p[i + 9] & 0x07) != 0x04 && (p[i + 9] & 0x38) == (p[i + 2] & 0x38) &&
                             p[i + 10] == 0x30;
            if (cmp) {
                int32_t disp;
                std::memcpy(&disp, p + i + 3, sizeof disp);
                return const_cast<unsigned char*>(p + i + 7) + disp;
            }
        }
        return nullptr;
#else
        return nullptr;
#endif
    }();
    return fn;
}

}  // namespace gramsci
