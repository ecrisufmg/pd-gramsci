/**
 * @file gr_adm.h
 * @brief Lightweight BWF ADM (ITU-R BS.2076 axml + chna) and AmbiX metadata reader/writer.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace gramsci {
namespace adm {

enum class Kind { Unknown = 0, DirectSpeakers = 1, Objects = 2, HOA = 3 };

inline const char* kindName(Kind k) {
    switch (k) {
        case Kind::DirectSpeakers: return "DirectSpeakers";
        case Kind::Objects:        return "Objects";
        case Kind::HOA:            return "HOA";
        default:                   return "Unknown";
    }
}

struct Block {
    double rtime = 0.0;
    float az = 0.0f;
    float el = 0.0f;
    float dist = 1.0f;
};

struct Track {
    int channel = 0;           // 0-based
    Kind kind = Kind::Objects;
    std::string name;
    float az = 0.0f;
    float el = 0.0f;
    float dist = 1.0f;
    int hoa_order = -1;
    int hoa_degree = 0;        // ACN = order*(order+1) + degree
    std::vector<Block> blocks;
};

struct AdmScene {
    std::string title;
    Kind primary_kind = Kind::Unknown;
    int hoa_order = -1;        // >= 0 when HOA/AmbiX
    std::vector<Track> tracks;

    bool empty() const { return tracks.empty() && hoa_order < 0; }
    void clear() {
        title.clear();
        primary_kind = Kind::Unknown;
        hoa_order = -1;
        tracks.clear();
    }
};

namespace detail {

inline uint16_t rdU16LE(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t rdU32LE(const uint8_t* p) { return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)); }
inline uint64_t rdU64LE(const uint8_t* p) {
    return static_cast<uint64_t>(rdU32LE(p)) | (static_cast<uint64_t>(rdU32LE(p + 4)) << 32);
}

inline void putU16LE(uint8_t* p, uint16_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }

inline std::string getAttr(const std::string& tag, const std::string& name) {
    const std::string pat1 = name + "=\"";
    size_t pos = tag.find(pat1);
    char quote = '"';
    if (pos == std::string::npos) {
        const std::string pat2 = name + "='";
        pos = tag.find(pat2);
        quote = '\'';
        if (pos == std::string::npos) return "";
        pos += pat2.size();
    } else {
        pos += pat1.size();
    }
    const size_t end = tag.find(quote, pos);
    return (end == std::string::npos) ? "" : tag.substr(pos, end - pos);
}

inline double parseTimecode(const std::string& s) {
    // HH:MM:SS.sssss
    int hh = 0, mm = 0;
    double ss = 0.0;
    if (std::sscanf(s.c_str(), "%d:%d:%lf", &hh, &mm, &ss) == 3) {
        return hh * 3600.0 + mm * 60.0 + ss;
    }
    return std::atof(s.c_str());
}

inline Kind parseKindStr(const std::string& s) {
    if (s == "DirectSpeakers" || s == "0001") return Kind::DirectSpeakers;
    if (s == "Objects" || s == "0003") return Kind::Objects;
    if (s == "HOA" || s == "0004") return Kind::HOA;
    return Kind::Unknown;
}

inline void cartToPolar(float x, float y, float z, float& az, float& el, float& dist) {
    dist = std::sqrt(x * x + y * y + z * z);
    if (dist < 1e-6f) { az = 0.0f; el = 0.0f; return; }
    // ADM cartesian: X=right, Y=front, Z=up -> az=0 front, +left (CCW) = atan2(-x, y)
    constexpr float kRad2Deg = 57.29577951308232f;
    az = std::atan2(-x, y) * kRad2Deg;
    el = std::asin(std::clamp(z / dist, -1.0f, 1.0f)) * kRad2Deg;
}

}  // namespace detail

inline bool parseAdm(const std::vector<uint8_t>& chna, const std::string& axml, AdmScene& out) {
    out.clear();
    if (axml.empty()) return false;

    struct ChnaRow {
        int trackIdx = 0;
        std::string uid;
        std::string chFmtId;
        std::string packFmtId;
    };
    std::vector<ChnaRow> rows;
    if (chna.size() >= 44) {
        const uint16_t numUids = detail::rdU16LE(chna.data() + 2);
        const size_t maxRows = (chna.size() - 4) / 40;
        const size_t count = std::min<size_t>(numUids, maxRows);
        for (size_t i = 0; i < count; ++i) {
            const uint8_t* p = chna.data() + 4 + i * 40;
            ChnaRow r;
            r.trackIdx = static_cast<int>(detail::rdU16LE(p)) - 1;  // 1-based -> 0-based
            auto strAt = [](const uint8_t* s, size_t n) {
                size_t len = 0;
                while (len < n && s[len] != '\0') ++len;
                return std::string(reinterpret_cast<const char*>(s), len);
            };
            r.uid = strAt(p + 2, 12);
            r.chFmtId = strAt(p + 14, 14);
            r.packFmtId = strAt(p + 28, 14);
            if (r.trackIdx >= 0) rows.push_back(std::move(r));
        }
    }

    struct ChFmt {
        std::string id;
        std::string name;
        Kind kind = Kind::Unknown;
        std::vector<Block> blocks;
    };
    std::unordered_map<std::string, ChFmt> chFmts;
    std::unordered_map<std::string, Kind> packKinds;
    std::unordered_map<std::string, std::string> uidToChFmt;
    std::unordered_map<std::string, std::string> uidToPackFmt;

    std::string curChId;
    std::string curUid;
    bool inBlock = false;
    Block curBlock;
    bool hasCart = false;
    float cx = 0.0f, cy = 1.0f, cz = 0.0f;

    size_t pos = 0;
    while (pos < axml.size()) {
        const size_t lt = axml.find('<', pos);
        if (lt == std::string::npos) break;
        const size_t gt = axml.find('>', lt + 1);
        if (gt == std::string::npos) break;
        std::string tag = axml.substr(lt + 1, gt - lt - 1);
        pos = gt + 1;
        if (tag.empty() || tag[0] == '?' || tag[0] == '!') continue;

        const bool isEnd = (tag[0] == '/');
        const bool selfClose = (!isEnd && tag.back() == '/');
        size_t sp = tag.find_first_of(" \t\r\n/");
        const std::string tagName = isEnd ? tag.substr(1, sp == std::string::npos ? std::string::npos : sp - 1)
                                          : tag.substr(0, sp);

        if (!isEnd) {
            if (tagName == "audioProgramme") {
                const std::string nm = detail::getAttr(tag, "audioProgrammeName");
                if (!nm.empty() && out.title.empty()) out.title = nm;
            } else if (tagName == "audioPackFormat") {
                const std::string id = detail::getAttr(tag, "audioPackFormatID");
                Kind k = detail::parseKindStr(detail::getAttr(tag, "typeLabel"));
                if (k == Kind::Unknown) k = detail::parseKindStr(detail::getAttr(tag, "typeDefinition"));
                if (!id.empty() && k != Kind::Unknown) packKinds[id] = k;
            } else if (tagName == "audioChannelFormat") {
                curChId = detail::getAttr(tag, "audioChannelFormatID");
                auto& cf = chFmts[curChId];
                cf.id = curChId;
                cf.name = detail::getAttr(tag, "audioChannelFormatName");
                cf.kind = detail::parseKindStr(detail::getAttr(tag, "typeLabel"));
                if (cf.kind == Kind::Unknown) cf.kind = detail::parseKindStr(detail::getAttr(tag, "typeDefinition"));
            } else if (tagName == "audioBlockFormat" && !curChId.empty()) {
                inBlock = true;
                curBlock = Block{};
                hasCart = false;
                cx = 0.0f; cy = 1.0f; cz = 0.0f;
                const std::string rt = detail::getAttr(tag, "rtime");
                if (!rt.empty()) curBlock.rtime = detail::parseTimecode(rt);
                if (selfClose) {
                    chFmts[curChId].blocks.push_back(curBlock);
                    inBlock = false;
                }
            } else if (tagName == "position" && inBlock) {
                const std::string coord = detail::getAttr(tag, "coordinate");
                const size_t closePos = axml.find("</position>", pos);
                if (closePos != std::string::npos) {
                    const float val = static_cast<float>(std::atof(axml.substr(pos, closePos - pos).c_str()));
                    if (coord == "azimuth") curBlock.az = val;
                    else if (coord == "elevation") curBlock.el = val;
                    else if (coord == "distance") curBlock.dist = val;
                    else if (coord == "X") { cx = val; hasCart = true; }
                    else if (coord == "Y") { cy = val; hasCart = true; }
                    else if (coord == "Z") { cz = val; hasCart = true; }
                    pos = closePos + 11;
                }
            } else if (tagName == "audioTrackUID") {
                curUid = detail::getAttr(tag, "UID");
            } else if (tagName == "audioChannelFormatIDRef" && !curUid.empty()) {
                const size_t closePos = axml.find("</audioChannelFormatIDRef>", pos);
                if (closePos != std::string::npos) {
                    uidToChFmt[curUid] = axml.substr(pos, closePos - pos);
                    pos = closePos + 26;
                }
            } else if (tagName == "audioPackFormatIDRef" && !curUid.empty()) {
                const size_t closePos = axml.find("</audioPackFormatIDRef>", pos);
                if (closePos != std::string::npos) {
                    uidToPackFmt[curUid] = axml.substr(pos, closePos - pos);
                    pos = closePos + 23;
                }
            }
        } else {
            if (tagName == "audioBlockFormat" && inBlock && !curChId.empty()) {
                if (hasCart) detail::cartToPolar(cx, cy, cz, curBlock.az, curBlock.el, curBlock.dist);
                chFmts[curChId].blocks.push_back(curBlock);
                inBlock = false;
            } else if (tagName == "audioChannelFormat") {
                curChId.clear();
            } else if (tagName == "audioTrackUID") {
                curUid.clear();
            }
        }
    }

    for (const auto& r : rows) {
        Track t;
        t.channel = r.trackIdx;
        std::string chId = r.chFmtId;
        if (chId.empty() || chFmts.find(chId) == chFmts.end()) {
            auto it = uidToChFmt.find(r.uid);
            if (it != uidToChFmt.end()) chId = it->second;
        }
        std::string pkId = r.packFmtId;
        if (pkId.empty() || packKinds.find(pkId) == packKinds.end()) {
            auto it = uidToPackFmt.find(r.uid);
            if (it != uidToPackFmt.end()) pkId = it->second;
        }
        auto pkIt = packKinds.find(pkId);
        if (pkIt != packKinds.end()) t.kind = pkIt->second;

        auto cfIt = chFmts.find(chId);
        if (cfIt != chFmts.end()) {
            t.name = cfIt->second.name;
            if (t.kind == Kind::Unknown) t.kind = cfIt->second.kind;
            t.blocks = cfIt->second.blocks;
            if (!t.blocks.empty()) {
                t.az = t.blocks[0].az;
                t.el = t.blocks[0].el;
                t.dist = t.blocks[0].dist;
            }
        }
        if (t.kind == Kind::Unknown) t.kind = Kind::Objects;
        if (out.primary_kind == Kind::Unknown) out.primary_kind = t.kind;
        out.tracks.push_back(std::move(t));
    }

    if (out.primary_kind == Kind::HOA && !out.tracks.empty()) {
        const int n = static_cast<int>(out.tracks.size());
        const int ord = static_cast<int>(std::lround(std::sqrt(static_cast<double>(n)))) - 1;
        if ((ord + 1) * (ord + 1) == n) out.hoa_order = ord;
    }
    return !out.tracks.empty();
}

inline bool parseAdmFromWavMemory(const std::vector<uint8_t>& bytes, AdmScene& out) {
    out.clear();
    if (bytes.size() < 12) return false;
    const bool isRiff = std::memcmp(bytes.data(), "RIFF", 4) == 0;
    const bool isRf64 = std::memcmp(bytes.data(), "RF64", 4) == 0;
    if ((!isRiff && !isRf64) || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) return false;

    std::vector<uint8_t> chna;
    std::string axml;
    uint64_t ds64DataSize = 0;

    for (size_t o = 12; o + 8 <= bytes.size();) {
        const uint32_t len32 = detail::rdU32LE(bytes.data() + o + 4);
        const size_t body = o + 8;
        if (body > bytes.size()) break;
        uint64_t len = len32;
        if (isRf64 && len32 == 0xFFFFFFFFu && std::memcmp(bytes.data() + o, "data", 4) == 0 && ds64DataSize > 0) {
            len = ds64DataSize;
        }
        const size_t avail = static_cast<size_t>(std::min<uint64_t>(len, bytes.size() - body));
        if (std::memcmp(bytes.data() + o, "ds64", 4) == 0 && avail >= 16) {
            ds64DataSize = detail::rdU64LE(bytes.data() + body + 8);
        } else if (std::memcmp(bytes.data() + o, "chna", 4) == 0) {
            chna.assign(bytes.data() + body, bytes.data() + body + avail);
        } else if (std::memcmp(bytes.data() + o, "axml", 4) == 0) {
            axml.assign(reinterpret_cast<const char*>(bytes.data() + body), avail);
        }
        const uint64_t adv = len + (len & 1ULL);
        if (body + adv < body || body + adv > bytes.size()) break;
        o = static_cast<size_t>(body + adv);
    }
    return parseAdm(chna, axml, out);
}

inline void buildAdmChunks(const AdmScene& scene,
                           int numChannels,
                           std::vector<uint8_t>& outChna,
                           std::vector<uint8_t>& outAxml) {
    const int nch = std::max(1, numChannels);
    const bool isHoa = (scene.primary_kind == Kind::HOA || scene.hoa_order >= 0);
    const int count = isHoa ? nch : std::max<int>(nch, static_cast<int>(scene.tracks.size()));

    // chna chunk: numTracks (2B) + numUIDs (2B) + count * 40B
    outChna.assign(4 + static_cast<size_t>(count) * 40, 0);
    detail::putU16LE(outChna.data(), static_cast<uint16_t>(count));
    detail::putU16LE(outChna.data() + 2, static_cast<uint16_t>(count));

    std::string xml;
    xml.reserve(4096);
    const std::string title = scene.title.empty() ? "pd-gramsci" : scene.title;
    xml += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml += "<ebuCoreMain xmlns=\"urn:ebu:metadata-schema:ebuCore_2014\">\n";
    xml += "  <coreMetadata><format><audioFormatExtended>\n";
    xml += "    <audioProgramme audioProgrammeID=\"APR_1001\" audioProgrammeName=\"" + title + "\">\n";
    xml += "      <audioContentIDRef>ACO_1001</audioContentIDRef>\n";
    xml += "    </audioProgramme>\n";
    xml += "    <audioContent audioContentID=\"ACO_1001\" audioContentName=\"Main\">\n";
    xml += "      <audioObjectIDRef>AO_1001</audioObjectIDRef>\n";
    xml += "    </audioContent>\n";
    xml += "    <audioObject audioObjectID=\"AO_1001\" audioObjectName=\"Scene\">\n";
    if (isHoa) xml += "      <audioPackFormatIDRef>AP_00040001</audioPackFormatIDRef>\n";
    for (int i = 0; i < count; ++i) {
        char uid[16];
        std::snprintf(uid, sizeof(uid), "ATU_%08x", static_cast<unsigned>(i + 1));
        xml += std::string("      <audioTrackUIDRef>") + uid + "</audioTrackUIDRef>\n";
    }
    xml += "    </audioObject>\n";

    if (isHoa) {
        xml += "    <audioPackFormat audioPackFormatID=\"AP_00040001\" audioPackFormatName=\"AmbiX\" typeLabel=\"0004\" typeDefinition=\"HOA\">\n";
        for (int i = 0; i < count; ++i) {
            char cfId[16];
            std::snprintf(cfId, sizeof(cfId), "AC_0004%04x", static_cast<unsigned>(i + 1));
            xml += std::string("      <audioChannelFormatIDRef>") + cfId + "</audioChannelFormatIDRef>\n";
        }
        xml += "    </audioPackFormat>\n";
    } else {
        for (int i = 0; i < count; ++i) {
            char pkId[16], cfId[16];
            std::snprintf(pkId, sizeof(pkId), "AP_0003%04x", static_cast<unsigned>(i + 1));
            std::snprintf(cfId, sizeof(cfId), "AC_0003%04x", static_cast<unsigned>(i + 1));
            xml += std::string("    <audioPackFormat audioPackFormatID=\"") + pkId +
                   "\" audioPackFormatName=\"Obj" + std::to_string(i) + "\" typeLabel=\"0003\" typeDefinition=\"Objects\">\n";
            xml += std::string("      <audioChannelFormatIDRef>") + cfId + "</audioChannelFormatIDRef>\n";
            xml += "    </audioPackFormat>\n";
        }
    }

    for (int i = 0; i < count; ++i) {
        Track tr;
        tr.channel = i;
        for (const auto& candidate : scene.tracks) {
            if (candidate.channel == i) { tr = candidate; break; }
        }
        char uid[16], tfId[16], cfId[16], pkId[16], blkId[24];
        std::snprintf(uid, sizeof(uid), "ATU_%08x", static_cast<unsigned>(i + 1));
        const unsigned typeCode = isHoa ? 4u : 3u;
        std::snprintf(tfId, sizeof(tfId), "AT_%04x%04x_01", typeCode, static_cast<unsigned>(i + 1));
        std::snprintf(cfId, sizeof(cfId), "AC_%04x%04x", typeCode, static_cast<unsigned>(i + 1));
        std::snprintf(pkId, sizeof(pkId), "AP_%04x%04x", typeCode, isHoa ? 1u : static_cast<unsigned>(i + 1));
        std::snprintf(blkId, sizeof(blkId), "AB_%04x%04x_00000001", typeCode, static_cast<unsigned>(i + 1));

        uint8_t* p = outChna.data() + 4 + static_cast<size_t>(i) * 40;
        detail::putU16LE(p, static_cast<uint16_t>(i + 1));
        std::memcpy(p + 2, uid, std::min<size_t>(12, std::strlen(uid)));
        std::memcpy(p + 14, tfId, std::min<size_t>(14, std::strlen(tfId)));
        std::memcpy(p + 28, pkId, std::min<size_t>(14, std::strlen(pkId)));

        const std::string chName = !tr.name.empty() ? tr.name : (isHoa ? ("ACN" + std::to_string(i)) : ("Obj" + std::to_string(i)));
        if (isHoa) {
            const int ord = static_cast<int>(std::floor(std::sqrt(static_cast<double>(i))));
            const int deg = i - ord * ord - ord;
            xml += std::string("    <audioChannelFormat audioChannelFormatID=\"") + cfId +
                   "\" audioChannelFormatName=\"" + chName + "\" typeLabel=\"0004\" typeDefinition=\"HOA\">\n";
            xml += std::string("      <audioBlockFormat audioBlockFormatID=\"") + blkId + "\">\n";
            xml += "        <order>" + std::to_string(ord) + "</order>\n";
            xml += "        <degree>" + std::to_string(deg) + "</degree>\n";
            xml += "        <normalization>SN3D</normalization>\n";
            xml += "      </audioBlockFormat>\n";
            xml += "    </audioChannelFormat>\n";
        } else {
            char azBuf[32], elBuf[32], dBuf[32];
            std::snprintf(azBuf, sizeof(azBuf), "%.3f", tr.az);
            std::snprintf(elBuf, sizeof(elBuf), "%.3f", tr.el);
            std::snprintf(dBuf, sizeof(dBuf), "%.3f", tr.dist);
            xml += std::string("    <audioChannelFormat audioChannelFormatID=\"") + cfId +
                   "\" audioChannelFormatName=\"" + chName + "\" typeLabel=\"0003\" typeDefinition=\"Objects\">\n";
            xml += std::string("      <audioBlockFormat audioBlockFormatID=\"") + blkId + "\" rtime=\"00:00:00.00000\">\n";
            xml += std::string("        <position coordinate=\"azimuth\">") + azBuf + "</position>\n";
            xml += std::string("        <position coordinate=\"elevation\">") + elBuf + "</position>\n";
            xml += std::string("        <position coordinate=\"distance\">") + dBuf + "</position>\n";
            xml += "      </audioBlockFormat>\n";
            xml += "    </audioChannelFormat>\n";
        }
        xml += std::string("    <audioStreamFormat audioStreamFormatID=\"AS_") + (isHoa ? "0004" : "0003") +
               "0001\" audioStreamFormatName=\"PCM\" formatLabel=\"0001\" formatDefinition=\"PCM\">\n";
        xml += std::string("      <audioChannelFormatIDRef>") + cfId + "</audioChannelFormatIDRef>\n";
        xml += std::string("      <audioTrackFormatIDRef>") + tfId + "</audioTrackFormatIDRef>\n";
        xml += "    </audioStreamFormat>\n";
        xml += std::string("    <audioTrackFormat audioTrackFormatID=\"") + tfId +
               "\" audioTrackFormatName=\"PCM\" formatLabel=\"0001\" formatDefinition=\"PCM\"/>\n";
        xml += std::string("    <audioTrackUID UID=\"") + uid + "\">\n";
        xml += std::string("      <audioChannelFormatIDRef>") + cfId + "</audioChannelFormatIDRef>\n";
        xml += std::string("      <audioPackFormatIDRef>") + pkId + "</audioPackFormatIDRef>\n";
        xml += "    </audioTrackUID>\n";
    }

    xml += "  </audioFormatExtended></format></coreMetadata>\n";
    xml += "</ebuCoreMain>\n";
    outAxml.assign(xml.begin(), xml.end());
}

}  // namespace adm
}  // namespace gramsci
