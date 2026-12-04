// 活动日志：每天一个文件，保留今天 + 前 6 天；写入失败静默降级，不影响主功能。
#include "activity.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "util.h"

namespace {

constexpr int kRetentionDays = 7;         // 含今天
constexpr size_t kTailBytesPerFile = 512 * 1024;

std::mutex gMu;
bool gInit = false;
std::string gDir;
std::string gDay;
FILE *gFile = nullptr;

std::string todayStr() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

std::string cutoffDayStr() {
    time_t t = time(nullptr);
    t -= (kRetentionDays - 1) * 24 * 3600;
    tm lt{};
    tm *p = localtime(&t);
    if (p) lt = *p;
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return buf;
}

std::string nowStamp() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d", st.wYear, st.wMonth,
                  st.wDay, st.wHour, st.wMinute, st.wSecond, (int)st.wMilliseconds);
    return buf;
}

bool dirWritable(const std::string &dir) {
    std::wstring probe = util::w(dir + "\\activity-write-test.tmp");
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    return true;
}

std::string ensureDir(const std::string &path) {
    std::wstring wp = util::w(path);
    CreateDirectoryW(wp.c_str(), nullptr);
    DWORD a = GetFileAttributesW(wp.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return {};
    if (!dirWritable(path)) return {};
    return path;
}

std::string chooseDir() {
    std::string primary = ensureDir(util::exeDir() + "\\logs");
    if (!primary.empty()) return primary;
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string fallback = ensureDir(util::u8(std::wstring(buf, n)) + "\\DNSPilot\\logs");
        if (!fallback.empty()) return fallback;
    }
    return util::exeDir() + "\\logs";
}

// 删除 activity-YYYY-MM-DD.log 中早于保留窗口的文件
void cleanupOldLocked() {
    if (gDir.empty()) return;
    std::string cutoff = cutoffDayStr();
    std::wstring pattern = util::w(gDir + "\\activity-*.log");
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = util::u8(fd.cFileName);
        if (name.size() < 21 || name.compare(0, 9, "activity-") != 0) continue;
        std::string day = name.substr(9, 10);
        if (day.size() != 10) continue;
        if (day < cutoff) {
            DeleteFileW((util::w(gDir + "\\" + name)).c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool openForDayLocked() {
    if (gFile) {
        std::fclose(gFile);
        gFile = nullptr;
    }
    gDay = todayStr();
    std::string path = gDir + "\\activity-" + gDay + ".log";
    gFile = _wfopen(util::w(path).c_str(), L"ab");
    return gFile != nullptr;
}

void initLocked() {
    if (gInit) return;
    gInit = true;
    gDir = chooseDir();
    cleanupOldLocked();
    openForDayLocked();
}

std::string readTail(const std::string &path, size_t maxBytes) {
    HANDLE h = CreateFileW(util::w(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0) {
        CloseHandle(h);
        return {};
    }
    uint64_t total = (uint64_t)size.QuadPart;
    uint64_t start = total > maxBytes ? total - maxBytes : 0;
    LARGE_INTEGER pos{};
    pos.QuadPart = (LONGLONG)start;
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return {};
    }
    size_t want = (size_t)(total - start);
    std::string data(want, '\0');
    size_t got = 0;
    while (got < want) {
        DWORD chunk = (DWORD)std::min<size_t>(want - got, 1u << 20);
        DWORD read = 0;
        if (!ReadFile(h, data.data() + got, chunk, &read, nullptr) || read == 0) break;
        got += read;
    }
    CloseHandle(h);
    data.resize(got);
    if (start > 0) {
        size_t nl = data.find('\n');
        if (nl == std::string::npos) return {};
        data.erase(0, nl + 1);  // 去掉被截断的首行
    }
    return data;
}

std::vector<std::string> splitLines(std::string data) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= data.size()) {
        size_t nl = data.find('\n', pos);
        std::string line = data.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) out.push_back(std::move(line));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

}  // namespace

void activity::init() {
    std::lock_guard<std::mutex> lk(gMu);
    initLocked();
}

void activity::shutdown() {
    std::lock_guard<std::mutex> lk(gMu);
    if (gFile) {
        std::fclose(gFile);
        gFile = nullptr;
    }
    gInit = false;
    gDay.clear();
}

std::string activity::dir() {
    std::lock_guard<std::mutex> lk(gMu);
    if (!gInit) initLocked();
    return gDir;
}

void activity::log(const char *level, const char *category, const std::string &message) {
    std::lock_guard<std::mutex> lk(gMu);
    if (!gInit) initLocked();
    if (!gFile) return;
    std::string day = todayStr();
    if (day != gDay) {
        cleanupOldLocked();
        if (!openForDayLocked()) return;
    }
    std::string line = "[" + nowStamp() + "] [" + level + "] [" + category + "] " + message + "\n";
    std::fwrite(line.data(), 1, line.size(), gFile);
    std::fflush(gFile);
}

std::vector<std::string> activity::recentLines(int maxLines) {
    std::vector<std::string> out;
    if (maxLines <= 0) return out;
    std::lock_guard<std::mutex> lk(gMu);
    if (!gInit) initLocked();
    if (gDir.empty()) return out;

    std::vector<std::string> names;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(util::w(gDir + "\\activity-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = util::u8(fd.cFileName);
        if (name.size() >= 21 && name.compare(0, 9, "activity-") == 0) names.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end(), std::greater<std::string>());  // 新的日期在前

    for (auto &name : names) {
        std::string data = readTail(gDir + "\\" + name, kTailBytesPerFile);
        if (data.empty()) continue;
        std::vector<std::string> lines = splitLines(std::move(data));
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            out.push_back(*it);
            if ((int)out.size() >= maxLines) return out;
        }
    }
    return out;
}

uint64_t activity::stamp() {
    std::lock_guard<std::mutex> lk(gMu);
    if (!gInit) initLocked();
    if (gDir.empty()) return 0;

    struct Entry {
        std::string name;
        uint64_t size = 0;
        uint64_t mtime = 0;
    };
    std::vector<Entry> entries;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(util::w(gDir + "\\activity-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = util::u8(fd.cFileName);
        if (name.size() < 21 || name.compare(0, 9, "activity-") != 0) continue;
        Entry e;
        e.name = std::move(name);
        e.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        e.mtime = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) |
                  fd.ftLastWriteTime.dwLowDateTime;
        // 正在追加写入的文件，目录项里的 size/mtime 会滞后到关闭（或下一次写入）才更新；
        // 用句柄查询才能拿到实时值，否则自动刷新会漏掉新增日志。
        HANDLE fh = CreateFileW(util::w(gDir + "\\" + e.name).c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION bi{};
            if (GetFileInformationByHandle(fh, &bi)) {
                e.size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
                e.mtime = ((uint64_t)bi.ftLastWriteTime.dwHighDateTime << 32) |
                          bi.ftLastWriteTime.dwLowDateTime;
            }
            CloseHandle(fh);
        }
        entries.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    // FindFirstFile 的枚举顺序不保证稳定，先按文件名排序，避免顺序变化被误判为“有新日志”。
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) { return a.name < b.name; });
    uint64_t hash = 1469598103934665603ull;  // FNV-1a 64
    auto mix = [&hash](uint64_t v) {
        for (int i = 0; i < 8; i++) {
            hash ^= (v >> (i * 8)) & 0xFF;
            hash *= 1099511628211ull;
        }
    };
    for (auto &e : entries) {
        for (unsigned char c : e.name) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        mix(e.size);
        mix(e.mtime);
    }
    return hash | 1;  // 0 保留给“没有日志目录”
}

std::vector<activity::ExportFile> activity::exportFiles() {
    std::vector<ExportFile> out;
    std::lock_guard<std::mutex> lk(gMu);
    if (!gInit) initLocked();
    if (gDir.empty()) return out;

    std::vector<std::string> names;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(util::w(gDir + "\\activity-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = util::u8(fd.cFileName);
        if (name.size() >= 21 && name.compare(0, 9, "activity-") == 0) names.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end());  // 旧日期在前，便于按时间阅读

    for (auto &name : names) {
        std::string data = readTail(gDir + "\\" + name, 8 * 1024 * 1024);
        out.push_back({name, std::move(data)});
    }
    return out;
}
