#include "zipwriter.h"
#include <array>
#include <ctime>
#include <filesystem>
#include "platform.h"

namespace qs {

namespace {

namespace fs = std::filesystem;

fs::path toPath(const std::string& utf8) {
#ifdef _WIN32
    return fs::path(utf8ToWide(utf8));
#else
    return fs::path(utf8);
#endif
}

void put16(std::string& b, std::uint16_t v) {
    b.push_back((char)(v & 0xFF));
    b.push_back((char)(v >> 8));
}

void put32(std::string& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back((char)((v >> (8 * i)) & 0xFF));
}

struct DosTime {
    std::uint16_t time, date;
};

DosTime dosNow() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    DosTime d{};
    d.time = (std::uint16_t)((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
    d.date = (std::uint16_t)(((tm.tm_year + 1900 - 1980) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
    return d;
}

bool validName(const std::string& n) {
    if (n.empty() || n.size() > 0xFFFF || n.front() == '/') return false;
    for (unsigned char c : n)
        if (c < 0x20 || c == 0x7F || c == '\\') return false;
    for (size_t start = 0; start <= n.size();) {
        size_t end = n.find('/', start);
        if (end == std::string::npos) end = n.size();
        if (end - start == 2 && n.compare(start, 2, "..") == 0) return false;
        start = end + 1;
    }
    return true;
}

}  // namespace

std::uint32_t crc32Update(std::uint32_t crc, const void* data, std::size_t size) {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    const unsigned char* p = static_cast<const unsigned char*>(data);
    crc = ~crc;
    for (std::size_t i = 0; i < size; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

ZipWriter::~ZipWriter() {
    if (out_.is_open()) out_.close();  // no central directory: the file is not a valid zip, and nobody reads it
}

bool ZipWriter::open(const std::string& utf8Path) {
    if (open_) return false;
    out_.open(toPath(utf8Path), std::ios::binary | std::ios::trunc);
    open_ = true;
    ok_ = out_.is_open();
    pos_ = 0;
    entries_.clear();
    return ok_;
}

bool ZipWriter::add(const std::string& name, const std::string& data) {
    if (!open_ || !ok_ || !validName(name) || data.size() > 0xFFFFFFFFu || pos_ > 0xFFFFFFFFu - (std::uint32_t)data.size() - 256) {
        ok_ = false;
        return false;
    }
    Entry e;
    e.name = name;
    e.crc = crc32Update(0, data.data(), data.size());
    e.size = (std::uint32_t)data.size();
    e.offset = pos_;
    const DosTime d = dosNow();
    e.time = d.time;
    e.date = d.date;

    std::string h;
    h.reserve(30 + name.size());
    put32(h, 0x04034b50);  // local file header
    put16(h, 20);          // version needed
    put16(h, 0x0800);      // general purpose flags: UTF-8 name
    put16(h, 0);           // method: stored
    put16(h, e.time);
    put16(h, e.date);
    put32(h, e.crc);
    put32(h, e.size);  // compressed size
    put32(h, e.size);  // uncompressed size
    put16(h, (std::uint16_t)name.size());
    put16(h, 0);  // extra field length
    h += name;

    out_.write(h.data(), (std::streamsize)h.size());
    if (!data.empty()) out_.write(data.data(), (std::streamsize)data.size());
    if (!out_.good()) {
        ok_ = false;
        return false;
    }
    pos_ += (std::uint32_t)(h.size() + data.size());
    entries_.push_back(e);
    return true;
}

bool ZipWriter::close() {
    if (!open_) return false;
    bool good = ok_;
    if (good) {
        std::string cd;
        for (const Entry& e : entries_) {
            put32(cd, 0x02014b50);  // central directory file header
            put16(cd, 20);          // version made by
            put16(cd, 20);          // version needed
            put16(cd, 0x0800);
            put16(cd, 0);
            put16(cd, e.time);
            put16(cd, e.date);
            put32(cd, e.crc);
            put32(cd, e.size);
            put32(cd, e.size);
            put16(cd, (std::uint16_t)e.name.size());
            put16(cd, 0);  // extra
            put16(cd, 0);  // comment
            put16(cd, 0);  // disk number start
            put16(cd, 0);  // internal attributes
            put32(cd, 0);  // external attributes
            put32(cd, e.offset);
            cd += e.name;
        }
        std::string end;
        put32(end, 0x06054b50);  // end of central directory
        put16(end, 0);
        put16(end, 0);
        put16(end, (std::uint16_t)entries_.size());
        put16(end, (std::uint16_t)entries_.size());
        put32(end, (std::uint32_t)cd.size());
        put32(end, pos_);
        put16(end, 0);
        out_.write(cd.data(), (std::streamsize)cd.size());
        out_.write(end.data(), (std::streamsize)end.size());
        good = out_.good();
    }
    out_.close();
    open_ = false;
    ok_ = good;
    return good;
}

bool ZipWriter::ok() const { return ok_; }

std::size_t ZipWriter::entries() const { return entries_.size(); }

}  // namespace qs
