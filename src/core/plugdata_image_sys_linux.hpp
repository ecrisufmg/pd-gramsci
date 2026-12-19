// plugdata_image_sys_linux.hpp - Linux part of plugdata_image.hpp
//
//   * local PlugData symbols: .symtab table of the loaded ELF file (PlugData is distributed without
//     `strip`; without the table the direct upload stays off);
//   * reading PlugData memory: process_vm_readv on the process itself (invalid pointer = false);
//   * code on the interface thread: a JUCE message (juce::MessageManager::MessageBase::post), which
//     does not block the sender.

#pragma once

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace gramsci {
namespace pdimg {
namespace sys {

inline bool rd(uintptr_t addr, void* out, size_t n) {
    if (!addr) return false;
    iovec local{out, n};
    iovec remote{reinterpret_cast<void*>(addr), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
template <class T>
inline bool rdT(uintptr_t addr, T& v) { return rd(addr, &v, sizeof(T)); }

// File (executable or plugin library) that contains an address.
struct Module {
    uintptr_t addr = 0;
    uintptr_t bias = 0;
    const char* path = nullptr;
};

inline int findModuleCb(dl_phdr_info* info, size_t, void* data) {
    auto* m = static_cast<Module*>(data);
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        const uintptr_t start = info->dlpi_addr + ph.p_vaddr;
        if (ph.p_type != PT_LOAD || m->addr < start || m->addr >= start + ph.p_memsz) continue;
        m->bias = info->dlpi_addr;
        // the main program shows up without a name
        m->path = info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "/proc/self/exe";
        return 1;
    }
    return 0;
}

// Looks up symbols in the .symtab of the file that contains `anyAddr`. `anyName` is the name of the
// symbol at that address: if the file on disk does not match what is in memory (program updated while
// open), nothing is returned. The first of each name wins.
inline bool findSymbols(const void* anyAddr, const char* anyName, const char* const* names, uintptr_t* out, size_t n) {
    for (size_t i = 0; i < n; ++i) out[i] = 0;
    Module m;
    m.addr = reinterpret_cast<uintptr_t>(anyAddr);
    if (!m.addr || !dl_iterate_phdr(findModuleCb, &m)) return false;

    const int fd = open(m.path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat sb;
    void* map = MAP_FAILED;
    size_t size = 0;
    if (fstat(fd, &sb) == 0 && sb.st_size > static_cast<off_t>(sizeof(Elf64_Ehdr))) {
        size = static_cast<size_t>(sb.st_size);
        map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    }
    close(fd);
    if (map == MAP_FAILED) return false;

    const auto* base = static_cast<const unsigned char*>(map);
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    bool matches = false;
    auto inside = [size](uint64_t off, uint64_t len) { return off <= size && len <= size - off; };
    if (!std::memcmp(eh->e_ident, ELFMAG, SELFMAG) && eh->e_ident[EI_CLASS] == ELFCLASS64 &&
        eh->e_shentsize == sizeof(Elf64_Shdr) && inside(eh->e_shoff, uint64_t(eh->e_shnum) * sizeof(Elf64_Shdr))) {
        const auto* sh = reinterpret_cast<const Elf64_Shdr*>(base + eh->e_shoff);
        for (unsigned s = 0; s < eh->e_shnum; ++s) {
            if (sh[s].sh_type != SHT_SYMTAB || sh[s].sh_link >= eh->e_shnum) continue;
            const auto& str = sh[sh[s].sh_link];
            if (!inside(sh[s].sh_offset, sh[s].sh_size) || !inside(str.sh_offset, str.sh_size) || !str.sh_size) continue;
            const char* strs = reinterpret_cast<const char*>(base + str.sh_offset);
            if (strs[str.sh_size - 1] != 0) continue;
            const auto* syms = reinterpret_cast<const Elf64_Sym*>(base + sh[s].sh_offset);
            for (size_t i = 0, count = sh[s].sh_size / sizeof(Elf64_Sym); i < count; ++i) {
                const Elf64_Sym& y = syms[i];
                if (y.st_shndx == SHN_UNDEF || !y.st_value || y.st_name >= str.sh_size) continue;
                const char* nm = strs + y.st_name;
                const uintptr_t value = m.bias + y.st_value;
                if (value == m.addr && !std::strcmp(nm, anyName)) matches = true;
                for (size_t k = 0; k < n; ++k)
                    if (!out[k] && !std::strcmp(nm, names[k])) out[k] = value;
            }
        }
    }
    munmap(map, size);
    if (!matches)
        for (size_t i = 0; i < n; ++i) out[i] = 0;
    return matches;
}

// Same layout as juce::MessageManager::MessageBase (ReferenceCountedObject): virtual table with the two
// destructors and messageCallback(), followed by the reference count. JUCE deletes the object when done.
struct GuiMessage {
    std::atomic<int> refs{0};
    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
    virtual ~GuiMessage() = default;
    virtual void messageCallback() { fn(arg); }
};

using PostFn = bool (*)(GuiMessage*);

inline PostFn postFn() {
    static const PostFn fn = [] {
        static const char* names[1] = {"_ZN4juce14MessageManager11MessageBase4postEv"};
        uintptr_t a[1];
        findSymbols(plugDataLuaTestSymbol(), "pdlua_is_lua_object", names, a, 1);
        return reinterpret_cast<PostFn>(a[0]);
    }();
    return fn;
}

// False if the message could not be posted (`fn` will not be called).
inline bool postGui(void (*fn)(void*), void* arg) {
    const PostFn post = postFn();
    if (!post) return false;
    auto* msg = new GuiMessage;
    msg->fn = fn;
    msg->arg = arg;
    return post(msg);          // on failure JUCE itself deletes the message
}

inline void runInBackground(void (*fn)(void*), void* arg) { std::thread(fn, arg).detach(); }

// Pixels per patch unit. The system is not queried: GDK_SCALE, if set, or 1.
inline double displayScale() {
    const char* v = std::getenv("GDK_SCALE");
    return std::clamp(v ? std::atof(v) : 1.0, 1.0, 2.0);
}

inline bool symbolNames(const char* const* names, uintptr_t* out, size_t n) {
    return findSymbols(plugDataLuaTestSymbol(), "pdlua_is_lua_object", names, out, n) && postFn();
}

}  // namespace sys
}  // namespace pdimg
}  // namespace gramsci
