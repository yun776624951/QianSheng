// Minimal ZIP writer: structure, CRC, names, error paths.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "support/check.h"
#include "support/zipread.h"
#include "app/platform.h"
#include "app/zipwriter.h"

namespace fs = std::filesystem;

namespace {

fs::path toPath(const std::string& utf8) {
#ifdef _WIN32
    return fs::path(qs::utf8ToWide(utf8));
#else
    return fs::path(utf8);
#endif
}

std::string tempRoot() {
    for (const char* name : {"TEMP", "TMPDIR", "TMP"}) {
        const std::string v = qs::environmentVariable(name);
        if (!v.empty()) return v;
    }
    return fs::exists("/tmp") ? "/tmp" : ".";
}

std::string readAll(const std::string& path) {
    std::ifstream in(toPath(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeAll(const std::string& path, const std::string& data) {
    std::ofstream out(toPath(path), std::ios::binary | std::ios::trunc);
    out.write(data.data(), (std::streamsize)data.size());
}

}  // namespace

int main() {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string path = tempRoot() + "/qs-zip-test-" + std::to_string(tick) + ".zip";

    QS_CHECK(qs::crc32Update(0, "123456789", 9) == 0xCBF43926u, "crc32 known vector");
    QS_CHECK(qs::crc32Update(0, "", 0) == 0, "crc32 of nothing");
    {
        const std::string a = "hello";
        const std::uint32_t whole = qs::crc32Update(0, a.data(), a.size());
        const std::uint32_t parts = qs::crc32Update(qs::crc32Update(0, a.data(), 2), a.data() + 2, 3);
        QS_CHECK(whole == parts, "crc32 is incremental");
    }

    std::vector<qstest::ZipEntry> entries;
    std::string error;

    // empty archive
    {
        qs::ZipWriter z;
        QS_CHECK(z.open(path), "open: %s", path.c_str());
        QS_CHECK(z.ok() && z.entries() == 0, "empty writer is ok");
        QS_CHECK(z.close(), "close empty");
        QS_CHECK(qstest::readZipEntries(path, entries, &error) && entries.empty(), "empty zip reads back (%s)", error.c_str());
    }

    // three entries: text, binary with NUL and 0xFF, empty
    std::string binary;
    for (int i = 0; i < 256; ++i) binary.push_back((char)(i == 1 ? 0x00 : (i == 2 ? 0xFF : (i * 7) & 0xFF)));
    {
        qs::ZipWriter z;
        QS_CHECK(z.open(path), "open");
        QS_CHECK(z.add("a.txt", "hello"), "add a.txt");
        QS_CHECK(z.add("dir/with space.bin", binary), "add binary");
        QS_CHECK(z.add("empty", ""), "add empty");
        QS_CHECK(z.entries() == 3 && z.ok(), "3 entries");
        QS_CHECK(z.close(), "close");
        QS_CHECK(qstest::readZipEntries(path, entries, &error), "reads back (%s)", error.c_str());
        QS_CHECK(entries.size() == 3, "3 entries read (%zu)", entries.size());
        if (entries.size() == 3) {
            QS_CHECK(entries[0].name == "a.txt" && entries[0].data == "hello", "entry 0");
            QS_CHECK(entries[1].name == "dir/with space.bin" && entries[1].data == binary, "entry 1");
            QS_CHECK(entries[2].name == "empty" && entries[2].data.empty(), "entry 2");
            QS_CHECK(entries[1].crc == qs::crc32Update(0, binary.data(), binary.size()), "stored crc matches");
        }
    }

    // UTF-8 name round-trips byte for byte
    {
        const std::string name = "\xE6\x97\xA5\xE5\xBF\x97/\xE8\xAF\xB4\xE6\x98\x8E.txt";
        qs::ZipWriter z;
        QS_CHECK(z.open(path) && z.add(name, "x") && z.close(), "utf-8 name");
        QS_CHECK(qstest::readZipEntries(path, entries, &error) && entries.size() == 1 && entries[0].name == name, "utf-8 name read back (%s)", error.c_str());
    }

    // rejected names poison the archive
    for (const std::string& bad : {std::string(), std::string("/abs"), std::string("a\\b"), std::string("a/../b"), std::string(".."), std::string("x\ny")}) {
        qs::ZipWriter z;
        QS_CHECK(z.open(path), "open for bad name");
        QS_CHECK(!z.add(bad, "x"), "add rejects '%s'", bad.c_str());
        QS_CHECK(!z.ok(), "writer is not ok after a rejected name");
        QS_CHECK(!z.close(), "close fails after a rejected name");
    }

    // usage errors
    {
        qs::ZipWriter z;
        QS_CHECK(!z.add("a", "b"), "add before open");
        QS_CHECK(!z.close(), "close before open");
        QS_CHECK(!z.open(tempRoot() + "/qs-zip-missing-" + std::to_string(tick) + "/x.zip"), "open in a missing directory");
        QS_CHECK(!z.ok(), "not ok after a failed open");
    }

    // a truncated file is not a valid zip
    {
        qs::ZipWriter z;
        QS_CHECK(z.open(path) && z.add("a.txt", std::string(300, 'z')) && z.close(), "write for truncation");
        const std::string full = readAll(path);
        writeAll(path, full.substr(0, full.size() / 2));
        QS_CHECK(!qstest::readZipEntries(path, entries, &error), "truncated zip is rejected (%s)", error.c_str());
    }

    std::error_code ec;
    fs::remove(toPath(path), ec);
    return qsTestResult();
}
