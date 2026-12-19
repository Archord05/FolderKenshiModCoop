// SidCodec - Lossless fixed-buffer encoding for arbitrary-length Kenshi
// GameData stringIDs (protocol 58).
//
// Kenshi FCS records carry stringIDs of the form "<num>-<ModFileName.mod>".
// Workshop mods routinely exceed the 47-char wire field capacity (48 bytes
// including NUL), e.g. "154829-Universal Wasteland Expansion - Armours.mod".
// Plain strncpy truncated the tail and broke strcmp lookups silently on the
// receiver.
//
// Encoding for capacity N (uniformly SID_WIRE_CAP = 48 across Wire.h/Engine.h):
//   * len < N  -> copied verbatim (100% identical to legacy short IDs).
//   * len >= N -> "<prefix>~<16-hex FNV-1a-64>" (fills N-1 chars + '\0').
//                 For N = 48: 30 readable prefix chars + '~' + 16 hex digits.
//
// Properties:
//   * Zero wire bloat (all existing char[48] packets keep their exact size and
//     stay within Steam's 1200 B MTU).
//   * Idempotent: packing an already-packed 47-char string returns it verbatim.
//   * SEH-safe: pure C POD operations, no std::string or destructors, C++03/v100.

#ifndef KENSHICOOP_SIDCODEC_H
#define KENSHICOOP_SIDCODEC_H

#include <string.h>

namespace coop {

const size_t SID_WIRE_CAP = 48;

inline unsigned __int64 fnv1a64(const char* s, size_t len) {
    unsigned __int64 h = 14695981039346656037ui64; // 0xcbf29ce484222325
    const unsigned __int64 prime = 1099511628211ui64; // 0x100000001b3
    for (size_t i = 0; i < len; ++i) {
        h ^= (unsigned __int64)(unsigned char)s[i];
        h *= prime;
    }
    return h;
}

// Encode rawSid into dst[dstCap] without losing uniqueness when len >= dstCap.
// Safe inside SEH frames (no C++ objects).
inline void packSid(char* dst, size_t dstCap, const char* rawSid) {
    if (!dst || dstCap == 0) return;
    if (!rawSid || !rawSid[0]) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(rawSid);
    if (len < dstCap) {
        memcpy(dst, rawSid, len + 1);
        return;
    }
    if (dstCap < 20) {
        memcpy(dst, rawSid, dstCap - 1);
        dst[dstCap - 1] = '\0';
        return;
    }
    // 16 hex chars + 1 '~' separator + 1 NUL = 18 bytes reserved at the tail.
    const size_t prefixLen = dstCap - 18;
    memcpy(dst, rawSid, prefixLen);
    dst[prefixLen] = '~';
    unsigned __int64 h = fnv1a64(rawSid, len);
    static const char HEX[17] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        unsigned int nibble = (unsigned int)((h >> ((15 - i) * 4)) & 0xFui64);
        dst[prefixLen + 1 + i] = HEX[nibble];
    }
    dst[dstCap - 1] = '\0';
}

// True iff wireSid has the packed long-SID format ("<prefix>~<16 lowercase hex>").
inline bool isPackedLongSid(const char* wireSid, size_t wireCap = SID_WIRE_CAP) {
    if (!wireSid || wireCap < 20) return false;
    if (strlen(wireSid) != wireCap - 1) return false;
    const size_t tildePos = wireCap - 18;
    if (wireSid[tildePos] != '~') return false;
    for (size_t i = tildePos + 1; i < wireCap - 1; ++i) {
        char c = wireSid[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

// Compare an untruncated engine GameData::stringID against a wire-packed sid.
// Works transparently for both short (<48) verbatim IDs and long (>=48) hashed IDs.
// Safe inside SEH frames (no C++ objects).
inline bool sidMatches(const char* rawEngineSid, const char* wireSid,
                       size_t wireCap = SID_WIRE_CAP) {
    if (!rawEngineSid || !wireSid) return false;
    if (strcmp(rawEngineSid, wireSid) == 0) return true;
    size_t rawLen = strlen(rawEngineSid);
    if (rawLen < wireCap || wireCap > 64) return false;
    char packed[64];
    packSid(packed, wireCap, rawEngineSid);
    return strcmp(packed, wireSid) == 0;
}

} // namespace coop

#endif // KENSHICOOP_SIDCODEC_H
