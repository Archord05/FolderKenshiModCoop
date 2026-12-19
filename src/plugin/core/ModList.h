// ModList - active mod-list (data/mods.cfg) loader, deterministic order hash,
// and human-readable set/order differ (protocol 57).
//
// Header-only and plain C++03 (VS2010 v100 compatible) so both Plugin.cpp and
// the standalone CRT-only prototest unit suite compile the exact same logic.

#ifndef KENSHICOOP_MODLIST_H
#define KENSHICOOP_MODLIST_H

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <set>
#include "../../netproto/ContentHash.h"

namespace coop {

namespace modlist_detail {

inline std::string toLowerAscii(const std::string& s) {
    std::string r = s;
    for (size_t i = 0; i < r.size(); ++i) {
        if (r[i] >= 'A' && r[i] <= 'Z')
            r[i] = (char)(r[i] + ('a' - 'A'));
    }
    return r;
}

inline std::string trimLine(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

inline void dedupePreserveOrder(const std::vector<std::string>& in,
                                std::vector<std::string>& out) {
    out.clear();
    std::set<std::string> seen;
    for (size_t i = 0; i < in.size(); ++i) {
        std::string lo = toLowerAscii(in[i]);
        if (lo.empty()) continue;
        if (seen.insert(lo).second)
            out.push_back(in[i]);
    }
}

} // namespace modlist_detail

// Parse the raw text contents of Kenshi's data/mods.cfg into an ordered list
// of active mod filenames. Strips UTF-8 BOM, trims whitespace/CR, ignores
// blank lines or comment lines (# or //), and deduplicates repeated entries
// case-insensitively on first occurrence (matching Kenshi's own loader).
inline void parseModsCfgText(const std::string& content, std::vector<std::string>& outMods) {
    outMods.clear();
    std::set<std::string> seen;
    size_t pos = 0;
    if (content.size() >= 3 &&
        (unsigned char)content[0] == 0xEF &&
        (unsigned char)content[1] == 0xBB &&
        (unsigned char)content[2] == 0xBF) {
        pos = 3; // skip UTF-8 BOM
    }
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        std::string raw = (nl == std::string::npos) ? content.substr(pos)
                                                    : content.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? content.size() : (nl + 1);
        std::string line = modlist_detail::trimLine(raw);
        if (line.empty()) continue;
        if (line[0] == '#') continue;
        if (line.size() >= 2 && line[0] == '/' && line[1] == '/') continue;
        std::string lo = modlist_detail::toLowerAscii(line);
        if (seen.insert(lo).second)
            outMods.push_back(line);
    }
}

// Read a specific mods.cfg file from disk. Returns false if unreadable.
inline bool loadModsCfgFromPath(const std::string& path, std::vector<std::string>& outMods) {
    outMods.clear();
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::string content;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, 0) && got > 0)
        content.append(buf, got);
    CloseHandle(h);
    parseModsCfgText(content, outMods);
    return true;
}

// Locate and read Kenshi's active data\mods.cfg (first relative to the running
// executable directory, then falling back to the current working directory).
inline bool loadActiveModsCfg(std::vector<std::string>& outMods, std::string* outPath) {
    char exePath[MAX_PATH];
    exePath[0] = '\0';
    DWORD n = GetModuleFileNameA(0, exePath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string dir(exePath, n);
        size_t cut = dir.find_last_of("\\/");
        if (cut != std::string::npos) {
            std::string candidate = dir.substr(0, cut + 1) + "data\\mods.cfg";
            if (loadModsCfgFromPath(candidate, outMods)) {
                if (outPath) *outPath = candidate;
                return true;
            }
        }
    }
    if (loadModsCfgFromPath("data\\mods.cfg", outMods)) {
        if (outPath) *outPath = "data\\mods.cfg";
        return true;
    }
    outMods.clear();
    if (outPath) outPath->clear();
    return false;
}

// Order-sensitive, case-insensitive FNV-1a-32 fingerprint of an active mod list.
// Never returns 0 when the list is non-empty (0 reserved for "no mods / unread").
inline unsigned int hashModList(const std::vector<std::string>& mods) {
    if (mods.empty()) return 0u;
    unsigned int h = fnv1aInit();
    for (size_t i = 0; i < mods.size(); ++i) {
        std::string lo = modlist_detail::toLowerAscii(mods[i]);
        h = fnv1aUpdate(h, lo.c_str(), (unsigned int)lo.size());
        unsigned char sep = '\n';
        h = fnv1aUpdate(h, &sep, 1);
    }
    return (h == 0u) ? 1u : h;
}

struct ModDiff {
    bool exactMatch;
    bool sameSetDifferentOrder;
    std::vector<std::string> missingLocally; // peer has it, local does not
    std::vector<std::string> extraLocally;   // local has it, peer does not
    std::vector<std::string> orderMismatches;// shared mods whose relative order differs
    std::string shortSummary;                // compact 1-line warning for F2 panel / banner

    ModDiff() : exactMatch(true), sameSetDifferentOrder(false) {}
};

// Compare local vs peer active mod lists (case-insensitive names, exact relative
// load order). Order comparison operates on the intersection of shared mods so a
// single missing mod near the top does not falsely flag every downstream mod as
// out of order.
inline void diffModLists(const std::vector<std::string>& rawLocalMods,
                         const std::vector<std::string>& rawPeerMods,
                         ModDiff& out) {
    out = ModDiff();
    std::vector<std::string> localMods, peerMods;
    modlist_detail::dedupePreserveOrder(rawLocalMods, localMods);
    modlist_detail::dedupePreserveOrder(rawPeerMods, peerMods);

    std::map<std::string, size_t> localIdx;
    for (size_t i = 0; i < localMods.size(); ++i) {
        std::string lo = modlist_detail::toLowerAscii(localMods[i]);
        if (localIdx.find(lo) == localIdx.end()) localIdx[lo] = i;
    }
    std::map<std::string, size_t> peerIdx;
    for (size_t i = 0; i < peerMods.size(); ++i) {
        std::string lo = modlist_detail::toLowerAscii(peerMods[i]);
        if (peerIdx.find(lo) == peerIdx.end()) peerIdx[lo] = i;
    }

    // 1) Set differences + ordered common subsequences.
    std::vector<std::string> localCommonLo;
    std::vector<std::string> localCommonOrig;
    for (size_t i = 0; i < localMods.size(); ++i) {
        std::string lo = modlist_detail::toLowerAscii(localMods[i]);
        if (peerIdx.find(lo) == peerIdx.end()) {
            out.extraLocally.push_back(localMods[i]);
        } else {
            localCommonLo.push_back(lo);
            localCommonOrig.push_back(localMods[i]);
        }
    }

    std::vector<std::string> peerCommonLo;
    for (size_t i = 0; i < peerMods.size(); ++i) {
        std::string lo = modlist_detail::toLowerAscii(peerMods[i]);
        if (localIdx.find(lo) == localIdx.end()) {
            out.missingLocally.push_back(peerMods[i]);
        } else {
            peerCommonLo.push_back(lo);
        }
    }

    // 2) Relative-order comparison on the shared mods.
    size_t commonN = (localCommonLo.size() < peerCommonLo.size())
                         ? localCommonLo.size() : peerCommonLo.size();
    for (size_t i = 0; i < commonN; ++i) {
        if (localCommonLo[i] != peerCommonLo[i]) {
            size_t li = localIdx[localCommonLo[i]] + 1;
            size_t pi = peerIdx[localCommonLo[i]] + 1;
            char line[192];
            _snprintf(line, sizeof(line) - 1, "%s (#%u vs peer #%u)",
                      localCommonOrig[i].c_str(), (unsigned)li, (unsigned)pi);
            line[sizeof(line) - 1] = '\0';
            out.orderMismatches.push_back(line);
        }
    }

    bool noSetDiff = out.missingLocally.empty() && out.extraLocally.empty();
    bool noOrdDiff = out.orderMismatches.empty() && (localMods.size() == peerMods.size());
    out.exactMatch = noSetDiff && noOrdDiff;
    out.sameSetDifferentOrder = noSetDiff && !noOrdDiff;

    if (out.exactMatch) {
        out.shortSummary.clear();
        return;
    }

    // Build a concise, actionable 1-line summary for the F2 panel and top-left banner.
    std::string s = "MOD MISMATCH:";
    bool needComma = false;
    if (!out.missingLocally.empty()) {
        char b[128];
        _snprintf(b, sizeof(b) - 1, " missing %u ('%s'%s)",
                  (unsigned)out.missingLocally.size(),
                  out.missingLocally[0].c_str(),
                  out.missingLocally.size() > 1 ? ", ..." : "");
        b[sizeof(b) - 1] = '\0';
        s += b;
        needComma = true;
    }
    if (!out.extraLocally.empty()) {
        char b[128];
        _snprintf(b, sizeof(b) - 1, "%s extra %u ('%s'%s)",
                  needComma ? "," : "",
                  (unsigned)out.extraLocally.size(),
                  out.extraLocally[0].c_str(),
                  out.extraLocally.size() > 1 ? ", ..." : "");
        b[sizeof(b) - 1] = '\0';
        s += b;
        needComma = true;
    }
    if (!out.orderMismatches.empty()) {
        char b[128];
        _snprintf(b, sizeof(b) - 1, "%s load order differs (%u, e.g. %s)",
                  needComma ? "," : "",
                  (unsigned)out.orderMismatches.size(),
                  out.orderMismatches[0].c_str());
        b[sizeof(b) - 1] = '\0';
        s += b;
    }
    out.shortSummary = s;
}

} // namespace coop

#endif // KENSHICOOP_MODLIST_H
