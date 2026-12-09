// Minimal ZIP writer for the diagnostics bundle: STORE (no compression), ZIP32, UTF-8 entry names.
// Small enough to audit; no third-party code.
#pragma once
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace qs {

// Standard CRC-32 (reflected polynomial 0xEDB88320). crc32Update(0, data, size) is the CRC of the buffer.
std::uint32_t crc32Update(std::uint32_t crc, const void* data, std::size_t size);

class ZipWriter {
public:
    ZipWriter() = default;
    ~ZipWriter();  // closes the file without a central directory when still open
    ZipWriter(const ZipWriter&) = delete;
    ZipWriter& operator=(const ZipWriter&) = delete;

    bool open(const std::string& utf8Path);                      // creates or truncates
    bool add(const std::string& name, const std::string& data);  // name: '/'-separated, no leading '/', no "..", no
                                                                 // control characters or backslashes; empty data allowed
    bool close();                                                // central directory + end record; false on IO error
    bool ok() const;                                             // no IO error and no rejected entry so far
    std::size_t entries() const;

private:
    struct Entry {
        std::string name;
        std::uint32_t crc = 0, size = 0, offset = 0;
        std::uint16_t time = 0, date = 0;
    };
    std::ofstream out_;
    std::vector<Entry> entries_;
    std::uint32_t pos_ = 0;  // bytes written so far
    bool ok_ = false;
    bool open_ = false;
};

}  // namespace qs
