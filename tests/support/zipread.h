// Tiny reader for the STORE zips written by qs::ZipWriter, shared by the zip and bundle tests.
// It verifies the structure (end record, central directory, local headers) and every CRC.
#pragma once
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include "../../src/app/platform.h"

namespace qstest {

struct ZipEntry {
    std::string name;
    std::string data;
    std::uint32_t crc = 0;
};

namespace zipdetail {

inline std::uint32_t u32(const std::string& b, size_t at) {
    return (std::uint32_t)(unsigned char)b[at] | ((std::uint32_t)(unsigned char)b[at + 1] << 8) | ((std::uint32_t)(unsigned char)b[at + 2] << 16) |
           ((std::uint32_t)(unsigned char)b[at + 3] << 24);
}

inline std::uint16_t u16(const std::string& b, size_t at) {
    return (std::uint16_t)((unsigned char)b[at] | ((unsigned char)b[at + 1] << 8));
}

inline std::uint32_t crc32(const std::string& b) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char c : b) {
        crc ^= c;
        for (int k = 0; k < 8; ++k) crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return ~crc;
}

}  // namespace zipdetail

inline bool readZipEntries(const std::string& utf8Path, std::vector<ZipEntry>& out, std::string* error = nullptr) {
    auto fail = [&](const char* why) {
        if (error) *error = why;
        return false;
    };
    out.clear();
    std::ifstream in;
#ifdef _WIN32
    in.open(qs::utf8ToWide(utf8Path), std::ios::binary);
#else
    in.open(utf8Path, std::ios::binary);
#endif
    if (!in.is_open()) return fail("cannot open");
    std::string b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (b.size() < 22) return fail("too short");
    size_t eocd = std::string::npos;
    for (size_t at = b.size() - 22 + 1; at-- > 0;) {
        if (zipdetail::u32(b, at) == 0x06054b50) {
            eocd = at;
            break;
        }
        if (b.size() - at > 0xFFFF + 22) break;
    }
    if (eocd == std::string::npos) return fail("no end record");
    const std::uint16_t count = zipdetail::u16(b, eocd + 10);
    const std::uint32_t cdSize = zipdetail::u32(b, eocd + 12), cdOffset = zipdetail::u32(b, eocd + 16);
    if ((size_t)cdOffset + cdSize > eocd) return fail("central directory outside the file");
    size_t at = cdOffset;
    for (std::uint16_t i = 0; i < count; ++i) {
        if (at + 46 > b.size() || zipdetail::u32(b, at) != 0x02014b50) return fail("bad central header");
        if (zipdetail::u16(b, at + 10) != 0) return fail("unsupported method");
        if ((zipdetail::u16(b, at + 8) & 0x0800) == 0) return fail("name not marked UTF-8");
        ZipEntry e;
        e.crc = zipdetail::u32(b, at + 16);
        const std::uint32_t csize = zipdetail::u32(b, at + 20), usize = zipdetail::u32(b, at + 24);
        const std::uint16_t nameLen = zipdetail::u16(b, at + 28), extraLen = zipdetail::u16(b, at + 30), commentLen = zipdetail::u16(b, at + 32);
        const std::uint32_t local = zipdetail::u32(b, at + 42);
        if (csize != usize) return fail("sizes differ");
        if (at + 46 + nameLen + extraLen + commentLen > b.size()) return fail("central entry truncated");
        e.name = b.substr(at + 46, nameLen);
        at += 46 + nameLen + extraLen + commentLen;
        if ((size_t)local + 30 > b.size() || zipdetail::u32(b, local) != 0x04034b50) return fail("bad local header");
        const std::uint16_t lName = zipdetail::u16(b, local + 26), lExtra = zipdetail::u16(b, local + 28);
        const size_t dataAt = (size_t)local + 30 + lName + lExtra;
        if (dataAt + csize > b.size()) return fail("entry data truncated");
        if (b.substr(local + 30, lName) != e.name) return fail("name mismatch");
        e.data = b.substr(dataAt, csize);
        if (zipdetail::crc32(e.data) != e.crc) return fail("crc mismatch");
        out.push_back(e);
    }
    return true;
}

}  // namespace qstest
