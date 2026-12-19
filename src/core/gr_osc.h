/**
 * @file gr_osc.h
 * @brief Open Sound Control 1.0 codec: messages, bundles, typed arguments and address patterns.
 *
 * Pure C++ (no Pd, no sockets), so it can be tested offline. OSC strings are terminated and padded to a multiple of
 * 4 bytes; numbers are big-endian. Args are kept in their OSC type: i (int32), f (float32), s (string), b (blob),
 * h (int64), t (timetag), d (double), T/F/N (no payload).
 */
#ifndef GR_OSC_H
#define GR_OSC_H

#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

namespace gramsci {
namespace osc {

enum class Type : char {
    Int = 'i', Float = 'f', String = 's', Blob = 'b', Int64 = 'h', Double = 'd',
    Timetag = 't', True = 'T', False = 'F', Nil = 'N', ArrayBegin = '[', ArrayEnd = ']'
};

struct Arg {
    Type type = Type::Nil;
    double num = 0.0;              // i, f, d and t (seconds since 1900 as a double, see kOscEpoch)
    int64_t integer = 0;           // i and h
    std::string text;              // s
    std::vector<uint8_t> blob;     // b
};

struct Message {
    std::string address;
    std::vector<Arg> args;
    uint64_t timetag = 1;          // 1 = immediately (a bundle without a delay)
};

// ---------------------------------------------------------------- byte order
inline uint32_t readU32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline uint64_t readU64(const uint8_t* p) {
    return (static_cast<uint64_t>(readU32(p)) << 32) | readU32(p + 4);
}
inline void writeU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}
inline void writeU64(std::vector<uint8_t>& v, uint64_t x) {
    writeU32(v, static_cast<uint32_t>(x >> 32));
    writeU32(v, static_cast<uint32_t>(x));
}
inline void writeFloat(std::vector<uint8_t>& v, float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, sizeof x);
    writeU32(v, x);
}
inline void writeDouble(std::vector<uint8_t>& v, double d) {
    uint64_t x = 0;
    std::memcpy(&x, &d, sizeof x);
    writeU64(v, x);
}

// padded string: the bytes, a null, then zeros up to a multiple of 4
inline void writeString(std::vector<uint8_t>& v, const std::string& s) {
    v.insert(v.end(), s.begin(), s.end());
    v.push_back(0);
    while (v.size() % 4) v.push_back(0);
}

inline bool readString(const uint8_t* data, size_t n, size_t& pos, std::string& out) {
    size_t end = pos;
    while (end < n && data[end] != 0) ++end;
    if (end >= n) return false;
    out.assign(reinterpret_cast<const char*>(data + pos), end - pos);
    pos = (end + 4) & ~static_cast<size_t>(3);
    return pos <= n;
}

// ---------------------------------------------------------------- encode
inline void encodeArg(std::vector<uint8_t>& v, std::string& tags, const Arg& a) {
    tags.push_back(static_cast<char>(a.type));
    switch (a.type) {
        case Type::Int: writeU32(v, static_cast<uint32_t>(static_cast<int32_t>(a.integer))); break;
        case Type::Float: writeFloat(v, static_cast<float>(a.num)); break;
        case Type::String: writeString(v, a.text); break;
        case Type::Blob: {
            writeU32(v, static_cast<uint32_t>(a.blob.size()));
            v.insert(v.end(), a.blob.begin(), a.blob.end());
            while (v.size() % 4) v.push_back(0);
            break;
        }
        case Type::Int64: writeU64(v, static_cast<uint64_t>(a.integer)); break;
        case Type::Double: writeDouble(v, a.num); break;
        case Type::Timetag: writeU64(v, static_cast<uint64_t>(a.num)); break;
        case Type::True: case Type::False: case Type::Nil: case Type::ArrayBegin: case Type::ArrayEnd: break;
    }
}

inline std::vector<uint8_t> encode(const Message& m) {
    std::vector<uint8_t> v;
    writeString(v, m.address);
    std::string tags = ",";
    std::vector<uint8_t> body;
    for (const Arg& a : m.args) encodeArg(body, tags, a);
    writeString(v, tags);
    v.insert(v.end(), body.begin(), body.end());
    return v;
}

// A bundle with one message: "#bundle", the timetag, then the size-prefixed message. timetag 1 = immediately.
inline std::vector<uint8_t> encodeBundle(const std::vector<uint8_t>& payload, uint64_t timetag) {
    std::vector<uint8_t> v;
    writeString(v, "#bundle");
    writeU64(v, timetag);
    writeU32(v, static_cast<uint32_t>(payload.size()));
    v.insert(v.end(), payload.begin(), payload.end());
    return v;
}

// ---------------------------------------------------------------- decode
inline bool decodeOne(const uint8_t* data, size_t n, Message& m) {
    size_t pos = 0;
    if (!readString(data, n, pos, m.address)) return false;
    if (m.address.empty() || m.address[0] != '/') return false;
    std::string tags;
    if (!readString(data, n, pos, tags)) return false;
    if (tags.empty() || tags[0] != ',') return false;
    m.args.clear();
    for (size_t k = 1; k < tags.size(); ++k) {
        Arg a;
        a.type = static_cast<Type>(tags[k]);
        switch (a.type) {
            case Type::Int:
                if (pos + 4 > n) return false;
                a.integer = static_cast<int32_t>(readU32(data + pos));
                a.num = static_cast<double>(a.integer);
                pos += 4;
                break;
            case Type::Float: {
                if (pos + 4 > n) return false;
                const uint32_t x = readU32(data + pos);
                float f = 0.0f;
                std::memcpy(&f, &x, sizeof f);
                a.num = f;
                a.integer = static_cast<int64_t>(std::lround(f));
                pos += 4;
                break;
            }
            case Type::String:
                if (!readString(data, n, pos, a.text)) return false;
                break;
            case Type::Blob: {
                if (pos + 4 > n) return false;
                const uint32_t sz = readU32(data + pos);
                pos += 4;
                if (pos + sz > n) return false;
                a.blob.assign(data + pos, data + pos + sz);
                pos += (sz + 3) & ~static_cast<uint32_t>(3);
                break;
            }
            case Type::Int64:
                if (pos + 8 > n) return false;
                a.integer = static_cast<int64_t>(readU64(data + pos));
                a.num = static_cast<double>(a.integer);
                pos += 8;
                break;
            case Type::Double: {
                if (pos + 8 > n) return false;
                const uint64_t x = readU64(data + pos);
                double d = 0.0;
                std::memcpy(&d, &x, sizeof d);
                a.num = d;
                pos += 8;
                break;
            }
            case Type::Timetag:
                if (pos + 8 > n) return false;
                a.num = static_cast<double>(readU64(data + pos));
                pos += 8;
                break;
            case Type::True: a.num = 1.0; break;
            case Type::False: a.num = 0.0; break;
            case Type::Nil: break;
            default: return false;                 // unknown type: refuse the datagram
        }
        m.args.push_back(a);
    }
    return true;
}

// A datagram is a message or a bundle ("#bundle", timetag, then size-prefixed elements). Bundles are flattened.
inline bool decode(const uint8_t* data, size_t n, std::vector<Message>& out) {
    out.clear();
    if (n >= 8 && std::memcmp(data, "#bundle", 7) == 0 && data[7] == 0) {
        if (n < 16) return false;
        const uint64_t tag = readU64(data + 8);
        size_t pos = 16;
        while (pos + 4 <= n) {
            const uint32_t sz = readU32(data + pos);
            pos += 4;
            if (sz == 0 || pos + sz > n) break;
            std::vector<Message> inner;
            if (decode(data + pos, sz, inner)) {
                for (Message& m : inner) {
                    m.timetag = tag;
                    out.push_back(std::move(m));
                }
            }
            pos += sz;
        }
        return !out.empty();
    }
    Message m;
    if (!decodeOne(data, n, m)) return false;
    out.push_back(std::move(m));
    return true;
}

// ---------------------------------------------------------------- address patterns (OSC 1.0: * ? [] {})
inline bool matchAt(const std::string& pat, size_t& i, const std::string& addr, size_t& ai);

inline bool matchClass(const std::string& pat, size_t& i, char c) {
    // pat[i] is '['; returns true when c is in the class and i moves past ']'
    size_t j = i + 1;
    bool negate = false;
    if (j < pat.size() && (pat[j] == '!' || pat[j] == '^')) { negate = true; ++j; }
    bool hit = false;
    bool first = true;
    while (j < pat.size() && (pat[j] != ']' || first)) {
        char lo = pat[j];
        if (j + 2 < pat.size() && pat[j + 1] == '-' && pat[j + 2] != ']') {
            const char hi = pat[j + 2];
            if (c >= lo && c <= hi) hit = true;
            j += 3;
        } else {
            if (c == lo) hit = true;
            ++j;
        }
        first = false;
    }
    if (j >= pat.size()) return false;           // unterminated: no match
    i = j + 1;
    return hit != negate;
}

inline bool matchAlt(const std::string& pat, size_t& i, const std::string& addr, size_t& ai) {
    // pat[i] is '{'; tries every alternative against addr from ai; on success i and ai move past the match
    size_t j = i + 1;
    size_t start = j;
    while (j <= pat.size()) {
        if (j == pat.size() || pat[j] == ',' || pat[j] == '}') {
            const std::string alt = pat.substr(start, j - start);
            size_t k = 0, a = ai;
            if (matchAt(alt, k, addr, a) && k == alt.size()) {
                size_t close = j;
                while (close < pat.size() && pat[close] != '}') ++close;
                i = close < pat.size() ? close + 1 : pat.size();
                ai = a;
                return true;
            }
            if (j == pat.size() || pat[j] == '}') break;
            start = ++j;
        } else {
            ++j;
        }
    }
    return false;
}

inline bool matchAt(const std::string& pat, size_t& i, const std::string& addr, size_t& ai) {
    while (i < pat.size()) {
        const char p = pat[i];
        if (p == '*') {
            ++i;
            if (i == pat.size()) {
                // '*' matches any run of characters except '/'
                const size_t slash = addr.find('/', ai);
                ai = slash == std::string::npos ? addr.size() : slash;
                return true;
            }
            for (size_t k = ai; k <= addr.size() && (k == ai || addr[k - 1] != '/'); ++k) {
                size_t ii = i, kk = k;
                if (matchAt(pat, ii, addr, kk) && ii == pat.size()) { ai = kk; i = ii; return true; }
            }
            return false;
        }
        if (p == '?') {
            if (ai >= addr.size()) return false;
            ++i; ++ai;
            continue;
        }
        if (p == '[') {
            if (ai >= addr.size() || !matchClass(pat, i, addr[ai])) return false;
            ++ai;
            continue;
        }
        if (p == '{') {
            if (!matchAlt(pat, i, addr, ai)) return false;
            continue;
        }
        if (ai >= addr.size() || addr[ai] != p) return false;
        ++i; ++ai;
    }
    return true;
}

inline bool match(const std::string& pattern, const std::string& address) {
    size_t i = 0, a = 0;
    return matchAt(pattern, i, address, a) && i == pattern.size() && a == address.size();
}

inline const char* typeName(Type t) {
    switch (t) {
        case Type::Int: return "int";
        case Type::Float: return "float";
        case Type::String: return "string";
        case Type::Blob: return "blob";
        case Type::Int64: return "int64";
        case Type::Double: return "double";
        case Type::Timetag: return "timetag";
        case Type::True: return "true";
        case Type::False: return "false";
        default: return "nil";
    }
}

inline std::string typeTags(const Message& m) {
    std::string t;
    for (const Arg& a : m.args) t.push_back(static_cast<char>(a.type));
    return t;
}

}  // namespace osc
}  // namespace gramsci

#endif
