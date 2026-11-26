// Minimal WAV reader/writer for the offline tools (PCM16/24/32, float32).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wav {

struct Audio {
    int sampleRate = 48000;
    int channels = 1;
    std::vector<float> data;  // interleaved
    size_t frames() const { return channels ? data.size() / (size_t)channels : 0; }
};

inline bool read(const std::string& path, Audio& a) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    auto rd = [&](void* p, size_t n) { return std::fread(p, 1, n, f) == n; };
    char id[4];
    uint32_t sz;
    if (!rd(id, 4) || std::memcmp(id, "RIFF", 4) || !rd(&sz, 4) || !rd(id, 4) || std::memcmp(id, "WAVE", 4)) { std::fclose(f); return false; }
    uint16_t fmt = 0, ch = 0, bits = 0;
    uint32_t sr = 0;
    std::vector<uint8_t> raw;
    while (rd(id, 4) && rd(&sz, 4)) {
        if (!std::memcmp(id, "fmt ", 4)) {
            std::vector<uint8_t> b(sz);
            rd(b.data(), sz);
            std::memcpy(&fmt, &b[0], 2); std::memcpy(&ch, &b[2], 2); std::memcpy(&sr, &b[4], 4); std::memcpy(&bits, &b[14], 2);
            if (fmt == 0xFFFE && sz >= 26) std::memcpy(&fmt, &b[24], 2);
        } else if (!std::memcmp(id, "data", 4)) {
            raw.resize(sz);
            rd(raw.data(), sz);
            break;
        } else {
            std::fseek(f, (long)(sz + (sz & 1)), SEEK_CUR);
        }
    }
    std::fclose(f);
    if (!ch || raw.empty()) return false;
    a.sampleRate = (int)sr;
    a.channels = ch;
    const size_t bps = bits / 8, n = raw.size() / bps;
    a.data.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = &raw[i * bps];
        if (fmt == 3 && bits == 32) { float v; std::memcpy(&v, p, 4); a.data[i] = v; }
        else if (bits == 16) { int16_t v; std::memcpy(&v, p, 2); a.data[i] = v / 32768.0f; }
        else if (bits == 24) { int32_t v = (p[0] << 8) | (p[1] << 16) | (p[2] << 24); a.data[i] = (float)(v / 2147483648.0); }
        else if (bits == 32) { int32_t v; std::memcpy(&v, p, 4); a.data[i] = (float)(v / 2147483648.0); }
        else return false;
    }
    return true;
}

inline bool write(const std::string& path, const Audio& a) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const uint32_t dataBytes = (uint32_t)(a.data.size() * 2);
    const uint32_t riff = 36 + dataBytes, fmtSz = 16, sr = (uint32_t)a.sampleRate, br = sr * a.channels * 2;
    const uint16_t pcm = 1, ch = (uint16_t)a.channels, ba = (uint16_t)(a.channels * 2), bits = 16;
    std::fwrite("RIFF", 1, 4, f); std::fwrite(&riff, 4, 1, f); std::fwrite("WAVEfmt ", 1, 8, f);
    std::fwrite(&fmtSz, 4, 1, f); std::fwrite(&pcm, 2, 1, f); std::fwrite(&ch, 2, 1, f); std::fwrite(&sr, 4, 1, f);
    std::fwrite(&br, 4, 1, f); std::fwrite(&ba, 2, 1, f); std::fwrite(&bits, 2, 1, f);
    std::fwrite("data", 1, 4, f); std::fwrite(&dataBytes, 4, 1, f);
    for (float v : a.data) {
        const float c = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
        const int16_t s = (int16_t)(c < 0 ? c * 32768.0f - 0.5f : c * 32767.0f + 0.5f);
        std::fwrite(&s, 2, 1, f);
    }
    std::fclose(f);
    return true;
}

}  // namespace wav
