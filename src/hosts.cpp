#include "hosts.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>

#include "activity.h"
#include "json.h"
#include "systemdns.h"
#include "util.h"

namespace hosts {
namespace {

const char *kDisabledMarker = "# [dns-pilot-disabled]";
const size_t kMaxFileBytes = 8 * 1024 * 1024;
const size_t kMaxBackups = 20;

std::mutex g_mu;

std::wstring envW(const wchar_t *name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n) return {};
    std::wstring buf(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, buf.data(), n);
    if (!got) return {};
    buf.resize(got);
    return buf;
}

bool customPathActive() { return !envW(L"DNSPILOT_HOSTS_PATH").empty(); }

std::string joinNames(const std::vector<std::string> &names) {
    std::string s;
    for (size_t i = 0; i < names.size(); i++) {
        if (i) s += ' ';
        s += names[i];
    }
    return s;
}

std::string joinNamesComma(const std::vector<std::string> &names) {
    std::string s;
    for (size_t i = 0; i < names.size(); i++) {
        if (i) s += ',';
        s += names[i];
    }
    return s;
}

bool isIpLiteral(const std::string &s) {
    if (s.empty() || s.find_first_of(" \t\r\n#") != std::string::npos) return false;
    unsigned char buf[16];
    return InetPtonA(AF_INET, s.c_str(), buf) == 1 || InetPtonA(AF_INET6, s.c_str(), buf) == 1;
}

std::string canonicalIp(const std::string &s) {
    sockaddr_storage ss{};
    socklen_t len = 0;
    if (!util::makeSockaddr(s, 53, ss, len)) return s;
    return util::sockaddrToIp((const sockaddr *)&ss, len);
}

bool validHostname(const std::string &name) {
    if (name.empty() || name.size() > 253) return false;
    size_t label = 0;
    for (char ch : name) {
        unsigned char c = (unsigned char)ch;
        if (c == '.') {
            if (label == 0 || label > 63) return false;
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
              c == '_'))
            return false;
        if (++label > 63) return false;
    }
    return label > 0;
}

bool normalizeHostToken(const std::string &token, std::string &out) {
    std::string s = util::trim(token);
    while (!s.empty() && s.back() == '.') s.pop_back();
    s = util::lowerAscii(s);
    if (!validHostname(s)) return false;
    out = s;
    return true;
}

bool parseEntryText(const std::string &rawLine, Entry &out) {
    std::string t = util::trim(rawLine);
    if (t.empty()) return false;
    bool enabled = true;
    if (t.front() == '#') {
        std::string marker = kDisabledMarker;
        if (t.size() >= marker.size() && util::lowerAscii(t.substr(0, marker.size())) == marker) {
            if (t.size() == marker.size()) return false;
            char boundary = t[marker.size()];
            if (boundary != ' ' && boundary != '\t') return false;
            t = util::trim(t.substr(marker.size()));
            enabled = false;
        } else {
            return false;
        }
    }
    if (t.empty()) return false;
    std::string main = t, comment;
    size_t hash = t.find('#');
    if (hash != std::string::npos) {
        main = util::trim(t.substr(0, hash));
        comment = util::trim(t.substr(hash + 1));
    }
    if (main.empty()) return false;
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < main.size()) {
        while (i < main.size() && (main[i] == ' ' || main[i] == '\t')) i++;
        size_t j = i;
        while (j < main.size() && main[j] != ' ' && main[j] != '\t') j++;
        if (j > i) toks.push_back(main.substr(i, j - i));
        i = j;
    }
    if (toks.size() < 2) return false;
    if (!isIpLiteral(toks[0])) return false;
    Entry e;
    e.ip = toks[0];
    e.enabled = enabled;
    e.comment = comment;
    for (size_t k = 1; k < toks.size(); k++) {
        std::string name = toks[k];
        while (!name.empty() && name.back() == '.') name.pop_back();
        if (!validHostname(name)) return false;
        e.names.push_back(name);
    }
    out = std::move(e);
    return true;
}

struct Line {
    std::string raw;
    std::string eol;
    bool isEntry = false;
    bool dirty = false;
    Entry entry;
};

struct Doc {
    bool bom = false;
    std::string eol = "\r\n";
    std::vector<Line> lines;
    std::vector<int> invalidLines;
};

bool buildDoc(const std::string &raw, Doc &doc, std::string &err) {
    doc = Doc();
    if (raw.size() >= 2) {
        unsigned char a = (unsigned char)raw[0], b = (unsigned char)raw[1];
        if ((a == 0xFF && b == 0xFE) || (a == 0xFE && b == 0xFF)) {
            err = "不支持 UTF-16 编码的 hosts 文件，请先另存为 UTF-8 或 ANSI";
            return false;
        }
    }
    size_t start = 0;
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        doc.bom = true;
        start = 3;
    }
    size_t i = start;
    bool eolSet = false;
    while (i < raw.size()) {
        size_t nl = raw.find('\n', i);
        Line ln;
        if (nl == std::string::npos) {
            std::string seg = raw.substr(i);
            if (!seg.empty() && seg.back() == '\r') {
                ln.raw = seg.substr(0, seg.size() - 1);
                ln.eol = "\r";
            } else {
                ln.raw = seg;
                ln.eol = "";
            }
            i = raw.size();
        } else {
            if (nl > i && raw[nl - 1] == '\r') {
                ln.raw = raw.substr(i, nl - i - 1);
                ln.eol = "\r\n";
            } else {
                ln.raw = raw.substr(i, nl - i);
                ln.eol = "\n";
            }
            i = nl + 1;
            if (i > raw.size()) i = raw.size();
        }
        if (!eolSet && !ln.eol.empty()) {
            doc.eol = ln.eol;
            eolSet = true;
        }
        int lineNo = (int)doc.lines.size();
        if (parseEntryText(ln.raw, ln.entry)) {
            ln.isEntry = true;
            ln.entry.line = lineNo;
        } else {
            std::string t = util::trim(ln.raw);
            if (!t.empty() && t.front() != '#') doc.invalidLines.push_back(lineNo + 1);
        }
        doc.lines.push_back(std::move(ln));
    }
    return true;
}

std::string formatEntry(const Entry &e) {
    std::string s;
    if (!e.enabled) {
        s += kDisabledMarker;
        s += ' ';
    }
    s += e.ip;
    s += '\t';
    s += joinNames(e.names);
    if (!e.comment.empty()) {
        s += "  # ";
        s += e.comment;
    }
    return s;
}

std::string serializeDoc(const Doc &doc) {
    std::string out;
    if (doc.bom) out += "\xEF\xBB\xBF";
    for (auto &ln : doc.lines) {
        out += (ln.isEntry && ln.dirty) ? formatEntry(ln.entry) : ln.raw;
        out += ln.eol;
    }
    return out;
}

std::string revOf(const std::string &raw) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : raw) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

bool ensureDirTree(const std::string &dir, std::string &err) {
    if (dir.empty()) {
        err = "目录为空";
        return false;
    }
    std::wstring p = util::w(dir);
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == L'/') p[i] = L'\\';
    }
    size_t pos = 0;
    if (p.size() >= 2 && p[1] == L':') pos = 2;
    if (pos < p.size() && p[pos] == L'\\') pos++;
    for (size_t i = pos; i <= p.size(); i++) {
        if (i != p.size() && p[i] != L'\\') continue;
        std::wstring sub = p.substr(0, i);
        if (sub.empty() || (sub.size() == 2 && sub[1] == L':')) continue;
        if (!CreateDirectoryW(sub.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            DWORD attr = GetFileAttributesW(sub.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                err = "无法创建目录：" + util::u8(sub);
                return false;
            }
        }
    }
    return true;
}

bool readRaw(const std::string &path, std::string &out, bool &exists, std::string &err) {
    exists = false;
    out.clear();
    HANDLE h = CreateFileW(util::w(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
        err = "无法读取 hosts 文件（错误码 " + std::to_string(e) + "）";
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || (uint64_t)size.QuadPart > kMaxFileBytes) {
        CloseHandle(h);
        err = "hosts 文件过大或无法读取大小";
        return false;
    }
    exists = true;
    out.resize((size_t)size.QuadPart);
    size_t total = 0;
    while (total < out.size()) {
        DWORD got = 0;
        DWORD want = (DWORD)std::min<size_t>(out.size() - total, 1u << 20);
        if (!ReadFile(h, out.data() + total, want, &got, nullptr) || got == 0) {
            CloseHandle(h);
            err = "读取 hosts 文件失败";
            return false;
        }
        total += got;
    }
    CloseHandle(h);
    return true;
}

bool writeBytes(const std::string &path, const std::string &data, std::string &err) {
    HANDLE h = CreateFileW(util::w(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "无法写入文件（错误码 " + std::to_string(GetLastError()) + "）";
        return false;
    }
    bool ok = true;
    size_t total = 0;
    while (total < data.size()) {
        DWORD written = 0;
        DWORD chunk = (DWORD)std::min<size_t>(data.size() - total, 1u << 20);
        if (!WriteFile(h, data.data() + total, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        total += written;
    }
    DWORD werr = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok) err = "写入文件失败（错误码 " + std::to_string(werr) + "）";
    return ok;
}

bool atomicWrite(const std::string &path, const std::string &data, std::string &err) {
    std::wstring wp = util::w(path);
    std::wstring tmp = wp + L".dnspilot.tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED)
            err = "无法写入 hosts 文件（需要管理员权限，或文件被占用/只读，错误码 " +
                  std::to_string(e) + "）";
        else
            err = "无法创建 hosts 临时文件（错误码 " + std::to_string(e) + "）";
        return false;
    }
    bool ok = true;
    size_t total = 0;
    while (total < data.size()) {
        DWORD written = 0;
        DWORD chunk = (DWORD)std::min<size_t>(data.size() - total, 1u << 20);
        if (!WriteFile(h, data.data() + total, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        total += written;
    }
    if (ok) ok = FlushFileBuffers(h) != 0;
    DWORD werr = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        err = "写入 hosts 临时文件失败（错误码 " + std::to_string(werr) + "）";
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), wp.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD e = GetLastError();
        DeleteFileW(tmp.c_str());
        err = "替换 hosts 文件失败（错误码 " + std::to_string(e) + "）";
        return false;
    }
    return true;
}

std::vector<std::string> listBackupFiles(std::string &lastFull) {
    lastFull.clear();
    std::vector<std::string> names;
    std::string dir = backupDir();
    WIN32_FIND_DATAW fd{};
    std::wstring pat = util::w(dir) + L"\\hosts-*.bak";
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return names;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = util::u8(fd.cFileName);
        if (name.size() > 10 && name.rfind("hosts-", 0) == 0 &&
            name.compare(name.size() - 4, 4, ".bak") == 0)
            names.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end(), [](const std::string &a, const std::string &b) { return a > b; });
    if (names.size() > kMaxBackups) names.resize(kMaxBackups);
    if (!names.empty()) lastFull = dir + "\\" + names[0];
    return names;
}

void pruneBackups() {
    std::string dir = backupDir();
    std::string dirW = dir;
    std::vector<std::string> names;
    WIN32_FIND_DATAW fd{};
    std::wstring pat = util::w(dirW) + L"\\hosts-*.bak";
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = util::u8(fd.cFileName);
        if (name.size() > 10 && name.rfind("hosts-", 0) == 0 &&
            name.compare(name.size() - 4, 4, ".bak") == 0)
            names.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end(), [](const std::string &a, const std::string &b) { return a > b; });
    for (size_t i = kMaxBackups; i < names.size(); i++)
        DeleteFileW(util::w(dir + "\\" + names[i]).c_str());
}

bool createBackup(const std::string &raw, std::string &backupPath, std::string &err) {
    backupPath.clear();
    std::string dir = backupDir();
    if (!ensureDirTree(dir, err)) return false;
    std::string orig = dir + "\\hosts.original.bak";
    if (!util::fileExists(orig)) {
        std::string oerr;
        if (!writeBytes(orig, raw, oerr)) {
            err = "无法保存初始备份（" + oerr + "）";
            return false;
        }
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char base[64];
    std::snprintf(base, sizeof(base), "hosts-%04d%02d%02d-%02d%02d%02d-%03d", st.wYear, st.wMonth,
                  st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::string name = std::string(base) + ".bak";
    for (int n = 2; n < 100 && util::fileExists(dir + "\\" + name); n++)
        name = std::string(base) + "_" + std::to_string(n) + ".bak";
    backupPath = dir + "\\" + name;
    std::string werr;
    if (!writeBytes(backupPath, raw, werr)) {
        err = "无法写入备份文件（" + werr + "）";
        backupPath.clear();
        return false;
    }
    pruneBackups();
    return true;
}

struct LoadOutcome {
    Info info;
    std::string raw;
    Doc doc;
    bool docOk = false;
};

LoadOutcome loadState(bool withBackups) {
    LoadOutcome lo;
    Info &info = lo.info;
    info.path = defaultPath();
    info.admin = util::isAdmin();
    std::string err;
    bool exists = false;
    if (!readRaw(info.path, lo.raw, exists, err)) {
        info.exists = exists;
        info.readable = false;
        info.error = err;
    } else {
        info.exists = exists;
        info.readable = true;
        DWORD attrs = GetFileAttributesW(util::w(info.path).c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
            info.readonly = true;
        info.rev = revOf(lo.raw);
        std::string perr;
        if (!buildDoc(lo.raw, lo.doc, perr)) {
            info.readable = false;
            info.error = perr;
        } else {
            lo.docOk = true;
            info.invalidLines = lo.doc.invalidLines;
            for (auto &ln : lo.doc.lines)
                if (ln.isEntry) info.entries.push_back(ln.entry);
        }
        bool canWrite = info.admin || customPathActive();
        info.writable = info.readable && canWrite && !info.readonly;
    }
    if (withBackups) info.backups = listBackupFiles(info.lastBackup);
    return lo;
}

Info inspectUnlocked() { return loadState(true).info; }

bool hostConflict(const Doc &doc, int skipLine, const std::vector<std::string> &names,
                  int &conflictLine, std::string &conflictName, std::string &conflictIp) {
    for (auto &ln : doc.lines) {
        if (!ln.isEntry || ln.entry.line == skipLine) continue;
        for (auto &existing : ln.entry.names) {
            std::string low = util::lowerAscii(existing);
            while (!low.empty() && low.back() == '.') low.pop_back();
            for (auto &n : names) {
                if (n == low) {
                    conflictLine = ln.entry.line + 1;
                    conflictName = n;
                    conflictIp = ln.entry.ip;
                    return true;
                }
            }
        }
    }
    return false;
}

Result invalidResult(int status, const std::string &msg, const std::string &action) {
    Result r;
    r.ok = false;
    r.status = status;
    r.error = msg;
    r.info = inspect();
    activity::warn("HOSTS", action + "失败：" + msg);
    util::logWarn("HOSTS " + action + " 失败：" + msg);
    return r;
}

typedef std::function<bool(Doc &doc, std::string &err, int &status, std::string &detail)> DocMutation;

Result mutateDoc(const DocMutation &fn, const std::string &expectRev, const std::string &action) {
    std::lock_guard<std::mutex> lock(g_mu);
    LoadOutcome lo = loadState(false);
    Info &info = lo.info;
    auto fail = [&](int status, const std::string &msg) -> Result {
        Result r;
        r.ok = false;
        r.status = status;
        r.error = msg;
        r.info = inspectUnlocked();
        activity::warn("HOSTS", action + "失败：" + msg);
        util::logWarn("HOSTS " + action + " 失败：" + msg);
        return r;
    };
    bool canWrite = info.admin || customPathActive();
    if (!canWrite)
        return fail(403, "修改 hosts 文件需要管理员权限。请点击“以管理员身份重启”，在 UAC 确认后重试。");
    if (!lo.docOk)
        return fail(400, info.error.empty() ? "hosts 文件无法读取" : info.error);
    if (info.readonly) return fail(403, "hosts 文件为只读属性，请先取消只读属性后再修改");
    if (!expectRev.empty() && expectRev != info.rev)
        return fail(409, "hosts 文件已被外部修改，请刷新后重试");

    Doc doc = lo.doc;
    std::string derr, detail;
    int dstatus = 400;
    if (!fn(doc, derr, dstatus, detail)) return fail(dstatus, derr);

    std::string out = serializeDoc(doc);
    if (out.size() > kMaxFileBytes) return fail(400, "hosts 文件内容过大（超过 8MB），已取消写入");

    std::string bkErr, bkPath;
    if (!createBackup(lo.raw, bkPath, bkErr)) return fail(500, "无法备份 hosts 文件，已取消修改：" + bkErr);
    std::string werr;
    if (!atomicWrite(info.path, out, werr)) return fail(500, werr);

    SystemDns::flushDns();
    activity::info("HOSTS", action + (detail.empty() ? "" : " " + detail));
    util::logInfo("HOSTS " + action + (detail.empty() ? "" : " " + detail));

    Result r;
    r.ok = true;
    r.status = 200;
    r.info = inspectUnlocked();
    return r;
}

Result finishWithInfo(Result r, Info *out) {
    if (out) *out = r.info;
    return r;
}

struct ImportItem {
    std::string ip;
    std::vector<std::string> names;
    std::string comment;
    bool enabled = true;
};

void addImportDetail(ImportStats &stats, const std::string &msg) {
    if (stats.details.size() >= 20) return;
    stats.details.push_back(msg.size() > 200 ? msg.substr(0, 200) : msg);
}

std::string jsonNamesText(const js::Value &e) {
    const js::Value *nv = e.get("names");
    if (!nv) nv = e.get("hosts");
    if (!nv) return "";
    if (nv->isStr()) return nv->str;
    if (nv->isArr()) {
        std::string out;
        for (auto &x : nv->arr) {
            if (!x.isStr()) continue;
            if (!out.empty()) out += ' ';
            out += x.str;
        }
        return out;
    }
    return "";
}

// 导入内容：DNS Pilot HOSTS 导出 JSON，或普通 hosts 文本（逐行解析）
bool parseImportContent(const std::string &rawIn, std::vector<ImportItem> &items, ImportStats &stats,
                        std::string &err) {
    std::string raw = rawIn;
    if (raw.size() >= 2) {
        unsigned char a = (unsigned char)raw[0], b = (unsigned char)raw[1];
        if ((a == 0xFF && b == 0xFE) || (a == 0xFE && b == 0xFF)) {
            err = "不支持 UTF-16 编码的导入文件，请另存为 UTF-8";
            return false;
        }
    }
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF)
        raw.erase(0, 3);
    std::string trimmed = util::trim(raw);
    if (trimmed.empty()) {
        err = "导入文件为空";
        return false;
    }

    if (trimmed.front() == '{') {
        js::Value v;
        std::string perr;
        if (!js::Value::parse(raw, v, perr)) {
            err = "JSON 解析失败：" + perr;
            return false;
        }
        if (!v.isObj()) {
            err = "JSON 根节点不是对象";
            return false;
        }
        std::string fmt = util::trim(v.s("format"));
        if (!fmt.empty() && fmt != "dnspilot-hosts-export") {
            err = "不是 DNS Pilot HOSTS 导出文件";
            return false;
        }
        const js::Value *arr = v.get("entries");
        if (!arr || !arr->isArr()) {
            err = "HOSTS 导出文件缺少 entries 数组";
            return false;
        }
        if (arr->arr.size() > 5000) {
            err = "导入条目过多（最多 5000 条）";
            return false;
        }
        int idx = 0;
        for (auto &e : arr->arr) {
            idx++;
            if (!e.isObj()) {
                stats.invalid++;
                addImportDetail(stats, "第 " + std::to_string(idx) + " 条不是对象");
                continue;
            }
            std::string ipOut, commentOut, nerr;
            std::vector<std::string> namesOut;
            if (!normalizeEntry(e.s("ip"), jsonNamesText(e), e.s("comment"), ipOut, namesOut, commentOut,
                                nerr)) {
                stats.invalid++;
                addImportDetail(stats, "第 " + std::to_string(idx) + " 条：" + nerr);
                continue;
            }
            ImportItem it;
            it.ip = ipOut;
            it.names = namesOut;
            it.comment = commentOut;
            it.enabled = e.bv("enabled", true);
            items.push_back(std::move(it));
        }
        if (items.empty() && stats.invalid == 0) {
            err = "导出文件中没有映射条目";
            return false;
        }
        return true;
    }

    size_t i = 0;
    int lineNo = 0;
    while (i < raw.size()) {
        lineNo++;
        size_t nl = raw.find('\n', i);
        std::string line = nl == std::string::npos ? raw.substr(i) : raw.substr(i, nl - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        i = nl == std::string::npos ? raw.size() : nl + 1;
        if ((int)(items.size() + stats.invalid) > 5000) {
            err = "导入条目过多（最多 5000 条）";
            return false;
        }
        Entry e;
        if (!parseEntryText(line, e)) {
            std::string t = util::trim(line);
            if (!t.empty() && t.front() != '#') {
                stats.invalid++;
                addImportDetail(stats, "第 " + std::to_string(lineNo) + " 行无法识别");
            }
            continue;
        }
        std::string ipOut, commentOut, nerr;
        std::vector<std::string> namesOut;
        if (!normalizeEntry(e.ip, joinNames(e.names), e.comment, ipOut, namesOut, commentOut, nerr)) {
            stats.invalid++;
            addImportDetail(stats, "第 " + std::to_string(lineNo) + " 行：" + nerr);
            continue;
        }
        ImportItem it;
        it.ip = ipOut;
        it.names = namesOut;
        it.comment = commentOut;
        it.enabled = e.enabled;
        items.push_back(std::move(it));
    }
    if (items.empty() && stats.invalid == 0) {
        err = "没有可导入的映射（文件为空或只有注释）";
        return false;
    }
    return true;
}

}  // namespace

std::string defaultPath() {
    std::wstring ov = envW(L"DNSPILOT_HOSTS_PATH");
    if (!ov.empty()) return util::u8(ov);
    wchar_t win[MAX_PATH];
    UINT n = GetSystemWindowsDirectoryW(win, MAX_PATH);
    if (!n || n >= MAX_PATH) n = GetWindowsDirectoryW(win, MAX_PATH);
    std::wstring p(win, n ? n : 0);
    p += L"\\System32\\drivers\\etc\\hosts";
    return util::u8(p);
}

std::string backupDir() {
    std::wstring ov = envW(L"DNSPILOT_HOSTS_BACKUP_DIR");
    if (!ov.empty()) return util::u8(ov);
    std::wstring app = envW(L"APPDATA");
    if (app.empty()) return util::exeDir() + "\\hosts-backups";
    return util::u8(app + L"\\DNSPilot\\hosts-backups");
}

Info inspect() {
    std::lock_guard<std::mutex> lock(g_mu);
    return inspectUnlocked();
}

bool normalizeEntry(const std::string &ipIn, const std::string &namesText,
                    const std::string &commentIn, std::string &ipOut,
                    std::vector<std::string> &namesOut, std::string &commentOut,
                    std::string &err) {
    std::string ip = util::trim(ipIn);
    if (ip.empty()) {
        err = "IP 地址不能为空";
        return false;
    }
    if (ip.find_first_of(" \t\r\n#") != std::string::npos || !isIpLiteral(ip)) {
        err = "IP 地址无效：" + ip + "（仅支持 IPv4/IPv6 字面量，如 10.0.0.5 或 ::1）";
        return false;
    }
    ipOut = canonicalIp(ip);

    namesOut.clear();
    std::string cur;
    auto flush = [&]() -> bool {
        std::string tok = util::trim(cur);
        cur.clear();
        if (tok.empty()) return true;
        std::string norm;
        if (!normalizeHostToken(tok, norm)) {
            err = "主机名无效：" + tok + "（仅允许字母、数字、点、连字符和下划线，不支持通配符）";
            return false;
        }
        if (std::find(namesOut.begin(), namesOut.end(), norm) == namesOut.end())
            namesOut.push_back(norm);
        return true;
    };
    for (char c : namesText) {
        if (c == ' ' || c == '\t' || c == ',' || c == ';' || c == '\r' || c == '\n') {
            if (!flush()) return false;
        } else {
            cur += c;
        }
    }
    if (!flush()) return false;
    if (namesOut.empty()) {
        err = "至少需要一个主机名（域名）";
        return false;
    }
    if (namesOut.size() > 32) {
        err = "一条映射最多包含 32 个主机名";
        return false;
    }

    commentOut = util::trim(commentIn);
    while (!commentOut.empty() && commentOut.front() == '#') {
        commentOut.erase(commentOut.begin());
        commentOut = util::trim(commentOut);
    }
    if (commentOut.find('\n') != std::string::npos || commentOut.find('\r') != std::string::npos) {
        err = "备注不能包含换行";
        return false;
    }
    if (commentOut.size() > 200) {
        err = "备注过长（最多 200 字符）";
        return false;
    }
    return true;
}

Result add(const std::string &ip, const std::string &namesText, const std::string &comment,
           const std::string &expectRev, Info *out) {
    std::string ipNorm, commentNorm, err;
    std::vector<std::string> names;
    if (!normalizeEntry(ip, namesText, comment, ipNorm, names, commentNorm, err))
        return finishWithInfo(invalidResult(400, err, "添加映射"), out);
    Result r = mutateDoc(
        [&](Doc &doc, std::string &e, int &status, std::string &detail) -> bool {
            int cl = 0;
            std::string cname, cip;
            if (hostConflict(doc, -1, names, cl, cname, cip)) {
                e = "主机名 " + cname + " 已存在于第 " + std::to_string(cl) + " 行（映射到 " + cip +
                    "），请先编辑或删除该条目";
                status = 400;
                return false;
            }
            Line ln;
            ln.isEntry = true;
            ln.dirty = true;
            ln.entry.ip = ipNorm;
            ln.entry.names = names;
            ln.entry.comment = commentNorm;
            ln.entry.enabled = true;
            ln.entry.line = (int)doc.lines.size();
            if (!doc.lines.empty() && doc.lines.back().eol.empty()) doc.lines.back().eol = doc.eol;
            ln.eol = doc.eol;
            detail = "IP=" + ipNorm + " 域名=" + joinNamesComma(names) +
                     " 行=" + std::to_string(ln.entry.line + 1);
            doc.lines.push_back(std::move(ln));
            return true;
        },
        expectRev, "添加映射");
    return finishWithInfo(std::move(r), out);
}

Result update(int line, const std::string &ip, const std::string &namesText,
              const std::string &comment, const std::string &expectRev, Info *out) {
    std::string ipNorm, commentNorm, err;
    std::vector<std::string> names;
    if (!normalizeEntry(ip, namesText, comment, ipNorm, names, commentNorm, err))
        return finishWithInfo(invalidResult(400, err, "修改映射"), out);
    Result r = mutateDoc(
        [&](Doc &doc, std::string &e, int &status, std::string &detail) -> bool {
            if (line < 0 || line >= (int)doc.lines.size() || !doc.lines[line].isEntry) {
                e = "条目不存在（hosts 文件可能已变化），请刷新后重试";
                status = 404;
                return false;
            }
            int cl = 0;
            std::string cname, cip;
            if (hostConflict(doc, line, names, cl, cname, cip)) {
                e = "主机名 " + cname + " 已存在于第 " + std::to_string(cl) + " 行（映射到 " + cip +
                    "），请先编辑或删除该条目";
                status = 400;
                return false;
            }
            auto &ln = doc.lines[line];
            ln.entry.ip = ipNorm;
            ln.entry.names = names;
            ln.entry.comment = commentNorm;
            ln.dirty = true;
            detail = "IP=" + ipNorm + " 域名=" + joinNamesComma(names) +
                     " 行=" + std::to_string(line + 1);
            return true;
        },
        expectRev, "修改映射");
    return finishWithInfo(std::move(r), out);
}

Result remove(int line, const std::string &expectRev, Info *out) {
    Result r = mutateDoc(
        [&](Doc &doc, std::string &e, int &status, std::string &detail) -> bool {
            if (line < 0 || line >= (int)doc.lines.size() || !doc.lines[line].isEntry) {
                e = "条目不存在（hosts 文件可能已变化），请刷新后重试";
                status = 404;
                return false;
            }
            const Entry ent = doc.lines[line].entry;
            detail = "IP=" + ent.ip + " 域名=" + joinNamesComma(ent.names);
            doc.lines.erase(doc.lines.begin() + line);
            return true;
        },
        expectRev, "删除映射");
    return finishWithInfo(std::move(r), out);
}

Result toggle(int line, const std::string &expectRev, Info *out) {
    Result r = mutateDoc(
        [&](Doc &doc, std::string &e, int &status, std::string &detail) -> bool {
            if (line < 0 || line >= (int)doc.lines.size() || !doc.lines[line].isEntry) {
                e = "条目不存在（hosts 文件可能已变化），请刷新后重试";
                status = 404;
                return false;
            }
            auto &ln = doc.lines[line];
            ln.entry.enabled = !ln.entry.enabled;
            ln.dirty = true;
            detail = std::string(ln.entry.enabled ? "启用" : "停用") + " IP=" + ln.entry.ip +
                     " 域名=" + joinNamesComma(ln.entry.names);
            return true;
        },
        expectRev, "切换映射");
    return finishWithInfo(std::move(r), out);
}

Result restoreLast(const std::string &expectRev, Info *out) {
    std::lock_guard<std::mutex> lock(g_mu);
    LoadOutcome lo = loadState(true);
    Info &info = lo.info;
    auto fail = [&](int status, const std::string &msg) -> Result {
        Result r;
        r.ok = false;
        r.status = status;
        r.error = msg;
        r.info = inspectUnlocked();
        activity::warn("HOSTS", "恢复备份失败：" + msg);
        util::logWarn("HOSTS 恢复备份失败：" + msg);
        return r;
    };
    bool canWrite = info.admin || customPathActive();
    if (!canWrite)
        return finishWithInfo(
            fail(403, "修改 hosts 文件需要管理员权限。请点击“以管理员身份重启”，在 UAC 确认后重试。"),
            out);
    if (!lo.docOk)
        return finishWithInfo(fail(400, info.error.empty() ? "hosts 文件无法读取" : info.error), out);
    if (info.readonly) return finishWithInfo(fail(403, "hosts 文件为只读属性，请先取消只读属性后再修改"), out);
    if (!expectRev.empty() && expectRev != info.rev)
        return finishWithInfo(fail(409, "hosts 文件已被外部修改，请刷新后重试"), out);

    std::string lastFull;
    std::vector<std::string> bks = listBackupFiles(lastFull);
    if (bks.empty() || lastFull.empty()) return finishWithInfo(fail(404, "没有可恢复的 hosts 备份"), out);

    bool bexists = false;
    std::string braw, berr;
    if (!readRaw(lastFull, braw, bexists, berr) || !bexists)
        return finishWithInfo(fail(500, "无法读取备份文件：" + (berr.empty() ? "文件不存在" : berr)), out);
    Doc bdoc;
    std::string perr;
    if (!buildDoc(braw, bdoc, perr))
        return finishWithInfo(fail(400, "备份文件无法使用：" + perr), out);

    std::string bkErr, bkPath;
    if (!createBackup(lo.raw, bkPath, bkErr))
        return finishWithInfo(fail(500, "无法备份当前 hosts 文件，已取消恢复：" + bkErr), out);
    std::string werr;
    if (!atomicWrite(info.path, braw, werr)) return finishWithInfo(fail(500, werr), out);

    SystemDns::flushDns();
    std::string bname = bks[0];
    activity::info("HOSTS", "恢复备份 文件=" + bname);
    util::logInfo("HOSTS 恢复备份 文件=" + bname);

    Result r;
    r.ok = true;
    r.status = 200;
    r.info = inspectUnlocked();
    return finishWithInfo(std::move(r), out);
}

ExportResult exportBundle(const std::string &appVersion) {
    ExportResult out;
    std::lock_guard<std::mutex> lock(g_mu);
    LoadOutcome lo = loadState(false);
    if (!lo.docOk) {
        out.error = lo.info.error.empty() ? "hosts 文件无法读取" : lo.info.error;
        return out;
    }
    auto v = js::Value::objV();
    v["format"] = js::Value::strV("dnspilot-hosts-export");
    v["version"] = js::Value::numV(1);
    v["appVersion"] = js::Value::strV(appVersion);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char when[32];
    std::snprintf(when, sizeof(when), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond);
    v["exportedAt"] = js::Value::strV(when);
    js::Value arr = js::Value::arrV();
    for (auto &ln : lo.doc.lines) {
        if (!ln.isEntry) continue;
        auto o = js::Value::objV();
        o["ip"] = js::Value::strV(ln.entry.ip);
        js::Value names = js::Value::arrV();
        for (auto &n : ln.entry.names) names.arr.push_back(js::Value::strV(n));
        o["names"] = names;
        o["comment"] = js::Value::strV(ln.entry.comment);
        o["enabled"] = js::Value::boolV(ln.entry.enabled);
        arr.arr.push_back(o);
    }
    out.count = (int)arr.arr.size();
    v["entries"] = arr;
    out.text = v.dump(2) + "\n";
    out.ok = true;
    return out;
}

Result importText(const std::string &content, const std::string &expectRev, Info *out) {
    std::lock_guard<std::mutex> lock(g_mu);
    LoadOutcome lo = loadState(false);
    Info &info = lo.info;
    std::vector<ImportItem> items;
    ImportStats stats;
    auto fail = [&](int status, const std::string &msg) -> Result {
        Result r;
        r.ok = false;
        r.status = status;
        r.error = msg;
        r.info = inspectUnlocked();
        r.importStats = stats;
        activity::warn("HOSTS", "导入映射失败：" + msg);
        util::logWarn("HOSTS 导入映射失败：" + msg);
        return r;
    };
    bool canWrite = info.admin || customPathActive();
    if (!canWrite)
        return finishWithInfo(
            fail(403, "修改 hosts 文件需要管理员权限。请点击“以管理员身份重启”，在 UAC 确认后重试。"), out);
    if (!lo.docOk)
        return finishWithInfo(fail(400, info.error.empty() ? "hosts 文件无法读取" : info.error), out);
    if (info.readonly)
        return finishWithInfo(fail(403, "hosts 文件为只读属性，请先取消只读属性后再修改"), out);
    if (!expectRev.empty() && expectRev != info.rev)
        return finishWithInfo(fail(409, "hosts 文件已被外部修改，请刷新后重试"), out);
    if (content.size() > 4 * 1024 * 1024)
        return finishWithInfo(fail(400, "导入文件过大（最多 4MB）"), out);

    std::string perr;
    if (!parseImportContent(content, items, stats, perr)) return finishWithInfo(fail(400, perr), out);
    if (items.empty()) {
        std::string msg = "文件中没有可导入的有效映射";
        if (stats.invalid > 0) msg += "（无效 " + std::to_string(stats.invalid) + " 条）";
        return finishWithInfo(fail(400, msg), out);
    }

    Doc doc = lo.doc;
    for (auto &it : items) {
        int cl = 0;
        std::string cname, cip;
        if (hostConflict(doc, -1, it.names, cl, cname, cip)) {
            stats.skipped++;
            addImportDetail(stats, "跳过 " + joinNamesComma(it.names) + "：已存在于第 " +
                                       std::to_string(cl) + " 行（映射到 " + cip + "）");
            continue;
        }
        Line ln;
        ln.isEntry = true;
        ln.dirty = true;
        ln.entry.ip = it.ip;
        ln.entry.names = it.names;
        ln.entry.comment = it.comment;
        ln.entry.enabled = it.enabled;
        ln.entry.line = (int)doc.lines.size();
        if (!doc.lines.empty() && doc.lines.back().eol.empty()) doc.lines.back().eol = doc.eol;
        ln.eol = doc.eol;
        doc.lines.push_back(std::move(ln));
        stats.added++;
        if (!it.enabled) stats.disabled++;
    }

    if (stats.added == 0) {
        Result r;
        r.ok = true;
        r.status = 200;
        r.info = inspectUnlocked();
        r.importStats = stats;
        activity::info("HOSTS", "导入映射 新增=0 跳过=" + std::to_string(stats.skipped) +
                                   " 无效=" + std::to_string(stats.invalid));
        util::logInfo("HOSTS 导入映射 新增=0 跳过=" + std::to_string(stats.skipped) +
                      " 无效=" + std::to_string(stats.invalid));
        return finishWithInfo(std::move(r), out);
    }

    std::string outText = serializeDoc(doc);
    if (outText.size() > kMaxFileBytes)
        return finishWithInfo(fail(400, "hosts 文件内容过大（超过 8MB），已取消写入"), out);
    std::string bkErr, bkPath;
    if (!createBackup(lo.raw, bkPath, bkErr))
        return finishWithInfo(fail(500, "无法备份 hosts 文件，已取消导入：" + bkErr), out);
    std::string werr;
    if (!atomicWrite(info.path, outText, werr)) return finishWithInfo(fail(500, werr), out);

    SystemDns::flushDns();
    std::string summary = "导入映射 新增=" + std::to_string(stats.added) +
                          " 跳过=" + std::to_string(stats.skipped) +
                          " 无效=" + std::to_string(stats.invalid) +
                          " 停用=" + std::to_string(stats.disabled);
    activity::info("HOSTS", summary);
    util::logInfo("HOSTS " + summary);

    Result r;
    r.ok = true;
    r.status = 200;
    r.info = inspectUnlocked();
    r.importStats = stats;
    return finishWithInfo(std::move(r), out);
}

}  // namespace hosts
