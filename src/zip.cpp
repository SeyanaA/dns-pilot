// 最小 ZIP 写入器：store（不压缩）+ UTF-8 文件名。日志包体积不大，无需引入 zlib。
#include "zip.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "util.h"

namespace {

void put16(std::string &out, uint16_t v) {
    out.push_back((char)(v & 0xFF));
    out.push_back((char)((v >> 8) & 0xFF));
}

void put32(std::string &out, uint32_t v) {
    out.push_back((char)(v & 0xFF));
    out.push_back((char)((v >> 8) & 0xFF));
    out.push_back((char)((v >> 16) & 0xFF));
    out.push_back((char)((v >> 24) & 0xFF));
}

uint32_t crc32(const std::string &data) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : data) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

}  // namespace

bool zip::write(const std::string &path, const std::vector<Entry> &entries, std::string &err) {
    err.clear();
    SYSTEMTIME st{};
    GetLocalTime(&st);
    uint16_t dosTime = (uint16_t)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
    uint16_t dosDate =
        (uint16_t)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);

    std::string out;
    out.reserve(1024 * 1024);
    struct CDEntry {
        std::string name;
        uint32_t crc;
        uint32_t size;
        uint32_t offset;
    };
    std::vector<CDEntry> cd;

    for (const auto &e : entries) {
        if (e.name.empty()) continue;
        uint32_t size = (uint32_t)e.data.size();
        uint32_t crc = crc32(e.data);
        uint32_t offset = (uint32_t)out.size();

        put32(out, 0x04034b50);  // local file header
        put16(out, 20);          // version needed
        put16(out, 0x0800);      // UTF-8 name
        put16(out, 0);           // method: store
        put16(out, dosTime);
        put16(out, dosDate);
        put32(out, crc);
        put32(out, size);
        put32(out, size);
        put16(out, (uint16_t)e.name.size());
        put16(out, 0);  // extra
        out += e.name;
        out += e.data;

        cd.push_back({e.name, crc, size, offset});
    }

    uint32_t cdOffset = (uint32_t)out.size();
    for (const auto &c : cd) {
        put32(out, 0x02014b50);  // central directory
        put16(out, 20);          // version made by
        put16(out, 20);          // version needed
        put16(out, 0x0800);
        put16(out, 0);
        put16(out, dosTime);
        put16(out, dosDate);
        put32(out, c.crc);
        put32(out, c.size);
        put32(out, c.size);
        put16(out, (uint16_t)c.name.size());
        put16(out, 0);  // extra
        put16(out, 0);  // comment
        put16(out, 0);  // disk
        put16(out, 0);  // internal attrs
        put32(out, 0);  // external attrs
        put32(out, c.offset);
        out += c.name;
    }
    uint32_t cdSize = (uint32_t)out.size() - cdOffset;

    put32(out, 0x06054b50);  // end of central directory
    put16(out, 0);
    put16(out, 0);
    put16(out, (uint16_t)cd.size());
    put16(out, (uint16_t)cd.size());
    put32(out, cdSize);
    put32(out, cdOffset);
    put16(out, 0);

    if (!util::fileWrite(path, out)) {
        err = "写入 ZIP 失败";
        return false;
    }
    return true;
}
