// hosts.cpp 自包含控制台测试：解析、增删改、启停、备份/恢复、版本冲突与校验
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/hosts.h"
#include "../src/json.h"
#include "../src/util.h"

namespace {

int gPass = 0;
int gFail = 0;

void check(bool ok, const std::string &name, const std::string &detail = std::string()) {
    if (ok) {
        ++gPass;
        std::printf("[PASS] %s\n", name.c_str());
    } else {
        ++gFail;
        if (detail.empty())
            std::printf("[FAIL] %s\n", name.c_str());
        else
            std::printf("[FAIL] %s -- %s\n", name.c_str(), detail.c_str());
    }
}

std::string join(const std::vector<std::string> &v, const char *sep = ",") {
    std::string s;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) s += sep;
        s += v[i];
    }
    return s;
}

bool contains(const std::string &s, const char *needle) { return s.find(needle) != std::string::npos; }

bool isDir(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

void removeTree(const std::wstring &dir) {
    std::wstring pat = dir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name(fd.cFileName);
            if (name == L"." || name == L"..") continue;
            std::wstring full = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                removeTree(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

bool makeTempDir(std::wstring &dir) {
    wchar_t tmp[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (!n || n >= MAX_PATH) return false;
    wchar_t name[80];
    std::swprintf(name, 80, L"dnspilot-hosts-test-%lu-%llu", (unsigned long)GetCurrentProcessId(),
                  (unsigned long long)GetTickCount64());
    dir = std::wstring(tmp, n) + name;
    CreateDirectoryW(dir.c_str(), nullptr);
    return isDir(dir);
}

bool setEnv(const wchar_t *key, const std::wstring &value) {
    return SetEnvironmentVariableW(key, value.c_str()) != 0;
}

void clearEnv(const wchar_t *key) { SetEnvironmentVariableW(key, nullptr); }

bool readFile(const std::string &path, std::string &out) { return util::fileRead(path, out); }
bool writeFile(const std::string &path, const std::string &data) { return util::fileWrite(path, data); }

bool hasBackupName(const std::vector<std::string> &backups) {
    for (auto &b : backups) {
        if (b.rfind("hosts-", 0) == 0 && b.size() > 10 && b.compare(b.size() - 4, 4, ".bak") == 0)
            return true;
    }
    return false;
}

int findLineByIp(const hosts::Info &info, const std::string &ip) {
    for (auto &e : info.entries)
        if (e.ip == ip) return e.line;
    return -1;
}

int findLineByName(const hosts::Info &info, const std::string &name) {
    for (auto &e : info.entries)
        for (auto &n : e.names)
            if (n == name) return e.line;
    return -1;
}

}  // namespace

int main() {
    std::wstring tmpDir;
    if (!makeTempDir(tmpDir)) {
        std::printf("[FAIL] create temp dir\n");
        return 1;
    }
    std::wstring hostsPathW = tmpDir + L"\\hosts";
    std::wstring backupDirW = tmpDir + L"\\backups";
    setEnv(L"DNSPILOT_HOSTS_PATH", hostsPathW);
    setEnv(L"DNSPILOT_HOSTS_BACKUP_DIR", backupDirW);
    std::string hostsPath = util::u8(hostsPathW);
    std::string backupDir = util::u8(backupDirW);

    check(hosts::defaultPath() == hostsPath, "defaultPath honors DNSPILOT_HOSTS_PATH");
    check(hosts::backupDir() == backupDir, "backupDir honors DNSPILOT_HOSTS_BACKUP_DIR");

    // ---------- 1. 解析：BOM、混合行尾、注释、停用标记、无效行 ----------
    std::string orig = "\xEF\xBB\xBF"
                       "# top comment\r\n"
                       "\r\n"
                       "# 102.54.94.97 rhino.acme.com\r\n"
                       "10.0.0.1\tAlpha.Example.com beta.example.com.  # first note\r\n"
                       "::1 v6.example.com\n"
                       "# [dns-pilot-disabled] 10.0.0.2 off.example.com # paused\r\n"
                       "not-a-valid-line\r\n"
                       "10.0.0.3single.example.com\r\n";
    check(writeFile(hostsPath, orig), "write sample hosts file");
    hosts::Info info = hosts::inspect();
    check(info.exists && info.readable && info.writable, "inspect readable/writable under test override");
    check(!info.readonly, "sample not readonly");
    check(info.rev.size() == 16, "rev is 16 hex chars", info.rev);
    check(info.entries.size() == 3, "parsed 3 entries", std::to_string(info.entries.size()));
    if (info.entries.size() == 3) {
        const auto &e0 = info.entries[0];
        check(e0.line == 3 && e0.ip == "10.0.0.1" && e0.enabled, "entry0 line/ip/enabled");
        check(join(e0.names) == "Alpha.Example.com,beta.example.com", "entry0 names", join(e0.names));
        check(e0.comment == "first note", "entry0 comment", e0.comment);
        const auto &e1 = info.entries[1];
        check(e1.line == 4 && e1.ip == "::1" && e1.names.size() == 1 && e1.names[0] == "v6.example.com",
              "entry1 ipv6");
        const auto &e2 = info.entries[2];
        check(e2.line == 5 && e2.ip == "10.0.0.2" && !e2.enabled && e2.comment == "paused",
              "entry2 disabled marker parsed");
    }
    check(info.invalidLines.size() == 2 && info.invalidLines[0] == 7 && info.invalidLines[1] == 8,
          "invalid lines detected (1-based)",
          "n=" + std::to_string(info.invalidLines.size()));
    check(findLineByName(info, "rhino.acme.com") < 0, "plain commented mapping not an entry");
    check(info.backups.empty() && info.lastBackup.empty(), "no backups initially");

    // ---------- 2. 添加：无损追加 + 备份 ----------
    hosts::Result r = hosts::add("10.0.0.5", "Test.Example.com, test2.example.com", "# my note", info.rev);
    check(r.ok && r.status == 200, "add ok", r.error);
    std::string afterAdd;
    check(readFile(hostsPath, afterAdd), "read after add");
    std::string expectedAdd = orig + "10.0.0.5\ttest.example.com test2.example.com  # my note\r\n";
    check(afterAdd == expectedAdd, "add preserves original bytes and appends canonical line");
    check(r.info.entries.size() == 4, "add returns 4 entries");
    check(r.info.rev != info.rev, "rev changed after add");
    check(r.info.backups.size() == 1 && hasBackupName(r.info.backups), "timestamped backup created");
    check(!r.info.lastBackup.empty() && util::fileExists(r.info.lastBackup), "lastBackup exists");
    std::string origBackup;
    check(util::fileExists(backupDir + "\\hosts.original.bak") &&
              readFile(backupDir + "\\hosts.original.bak", origBackup) && origBackup == orig,
          "hosts.original.bak stores original bytes");
    check(!util::fileExists(hostsPath + ".dnspilot.tmp"), "no temp file left after add");

    // ---------- 3. 校验与重复冲突 ----------
    std::string before = afterAdd;
    hosts::Result dup = hosts::add("10.9.9.9", "test.example.com", "", r.info.rev);
    check(!dup.ok && dup.status == 400 && contains(dup.error, "已存在"), "duplicate active name rejected",
          dup.error);
    hosts::Result dup2 = hosts::add("10.9.9.9", "off.example.com", "", r.info.rev);
    check(!dup2.ok && dup2.status == 400 && contains(dup2.error, "已存在"), "duplicate disabled name rejected",
          dup2.error);
    hosts::Result badIp = hosts::add("1.2.3.4:53", "x.example.com", "", r.info.rev);
    check(!badIp.ok && badIp.status == 400, "invalid ip with port rejected");
    hosts::Result badIp2 = hosts::add("999.1.1.1", "x.example.com", "", r.info.rev);
    check(!badIp2.ok && badIp2.status == 400, "invalid ip out of range rejected");
    hosts::Result badName = hosts::add("10.0.0.8", "*.example.com", "", r.info.rev);
    check(!badName.ok && badName.status == 400, "wildcard hostname rejected");
    hosts::Result badName2 = hosts::add("10.0.0.8", "", "", r.info.rev);
    check(!badName2.ok && badName2.status == 400, "empty hostname rejected");
    hosts::Result badComment = hosts::add("10.0.0.8", "ok.example.com", "a\nb", r.info.rev);
    check(!badComment.ok && badComment.status == 400, "comment newline rejected");
    std::string now;
    readFile(hostsPath, now);
    check(now == before, "failed validations leave file unchanged");

    {
        std::string ipOut, cOut, err;
        std::vector<std::string> namesOut;
        bool ok = hosts::normalizeEntry(" 2001:0DB8:0:0::1 ", "A.com. b.com,A.com", " # hello ", ipOut,
                                        namesOut, cOut, err);
        check(ok && ipOut == "2001:db8::1", "normalize IPv6 canonical", ipOut + " " + err);
        check(join(namesOut) == "a.com,b.com", "normalize names lower/dedupe/strip dot", join(namesOut));
        check(cOut == "hello", "normalize comment strips #", cOut);
        bool ok2 = hosts::normalizeEntry("2001:db8::1", "my_host.example.com", "", ipOut, namesOut, cOut, err);
        check(ok2, "underscore hostname allowed", err);
        std::string longComment(201, 'x');
        bool ok3 = hosts::normalizeEntry("10.0.0.1", "ok.com", longComment, ipOut, namesOut, cOut, err);
        check(!ok3, "overlong comment rejected");
    }

    // ---------- 4. 修改条目 ----------
    int addLine = findLineByIp(r.info, "10.0.0.5");
    check(addLine >= 0, "find added entry line");
    std::string revAfterAdd = r.info.rev;
    hosts::Result up = hosts::update(addLine, "2001:0db8::1", "test.example.com", "changed", revAfterAdd);
    check(up.ok && up.status == 200, "update ok", up.error);
    std::string afterUpdate;
    readFile(hostsPath, afterUpdate);
    std::string expectedUpdate = orig + "2001:db8::1\ttest.example.com  # changed\r\n";
    check(afterUpdate == expectedUpdate, "update only rewrites target line (canonical ipv6 + lowercase)");
    hosts::Result upBadComment = hosts::update(addLine, "10.0.0.5", "test.example.com", "a\r\nb", up.info.rev);
    check(!upBadComment.ok && upBadComment.status == 400, "update rejects CRLF comment");
    hosts::Result upMissing = hosts::update(0, "10.0.0.5", "test.example.com", "", up.info.rev);
    check(!upMissing.ok && upMissing.status == 404, "update non-entry line returns 404");
    hosts::Result upDup = hosts::update(addLine, "10.0.0.5", "v6.example.com", "", up.info.rev);
    check(!upDup.ok && upDup.status == 400 && contains(upDup.error, "已存在"), "update duplicate name rejected");

    // ---------- 5. 启停 ----------
    int offLine = findLineByIp(up.info, "10.0.0.2");
    hosts::Result tg = hosts::toggle(offLine, up.info.rev);
    check(tg.ok, "toggle disabled -> enabled", tg.error);
    std::string tgContent;
    readFile(hostsPath, tgContent);
    check(contains(tgContent, "\n10.0.0.2\toff.example.com  # paused\r\n"), "enabled line has no marker");
    hosts::Result tg2 = hosts::toggle(offLine, tg.info.rev);
    check(tg2.ok, "toggle enabled -> disabled", tg2.error);
    readFile(hostsPath, tgContent);
    check(contains(tgContent, "\n# [dns-pilot-disabled] 10.0.0.2\toff.example.com  # paused\r\n"),
          "disabled line has marker");
    hosts::Result tgComment = hosts::toggle(0, tg2.info.rev);
    check(!tgComment.ok && tgComment.status == 404, "toggle comment line returns 404");

    // ---------- 6. rev 冲突 ----------
    hosts::Result stale = hosts::add("10.0.0.9", "stale.example.com", "", revAfterAdd);
    check(!stale.ok && stale.status == 409, "stale rev rejected with 409",
          stale.error + " " + std::to_string(stale.status));
    std::string extContent;
    readFile(hostsPath, extContent);
    extContent += "# external edit\r\n";
    writeFile(hostsPath, extContent);
    hosts::Result conflict = hosts::toggle(offLine, tg2.info.rev);
    check(!conflict.ok && conflict.status == 409, "external edit causes 409");
    hosts::Info fresh = hosts::inspect();
    check(fresh.entries.size() == 4, "external edit preserved entries");
    hosts::Result afterConflict = hosts::toggle(offLine, fresh.rev);
    check(afterConflict.ok, "toggle with fresh rev succeeds", afterConflict.error);
    std::string afterConflictContent;
    readFile(hostsPath, afterConflictContent);
    check(contains(afterConflictContent, "# external edit\r\n"), "external line preserved after toggle");

    // ---------- 7. 删除与恢复上次备份 ----------
    std::string beforeDelete = afterConflictContent;
    int delLine = findLineByName(afterConflict.info, "test.example.com");
    check(delLine >= 0, "find added entry for delete");
    size_t beforeBackups = afterConflict.info.backups.size();
    hosts::Result del = hosts::remove(delLine, afterConflict.info.rev);
    check(del.ok, "remove ok", del.error);
    std::string afterDelete;
    readFile(hostsPath, afterDelete);
    check(!contains(afterDelete, "test.example.com"), "deleted line removed from file");
    check(afterDelete.find(beforeDelete) == std::string::npos, "file changed by delete");
    hosts::Result delMissing = hosts::remove(999, del.info.rev);
    check(!delMissing.ok && delMissing.status == 404, "remove out of range returns 404");
    hosts::Result restored = hosts::restoreLast(del.info.rev);
    check(restored.ok, "restoreLast ok", restored.error);
    std::string afterRestore;
    readFile(hostsPath, afterRestore);
    check(afterRestore == beforeDelete, "restoreLast restores previous content exactly");
    check(restored.info.backups.size() == beforeBackups + 2, "restore created backup of current state",
          std::to_string(restored.info.backups.size()) + " vs " + std::to_string(beforeBackups));
    check(!util::fileExists(hostsPath + ".dnspilot.tmp"), "no temp file left after mutations");

    // ---------- 8. 文件不存在时可创建 ----------
    std::wstring hosts2W = tmpDir + L"\\hosts2";
    std::wstring backups2W = tmpDir + L"\\backups2";
    setEnv(L"DNSPILOT_HOSTS_PATH", hosts2W);
    setEnv(L"DNSPILOT_HOSTS_BACKUP_DIR", backups2W);
    std::string hosts2 = util::u8(hosts2W);
    hosts::Info missing = hosts::inspect();
    check(!missing.exists && missing.readable && missing.writable && missing.entries.empty(),
          "missing hosts file is readable/writable and empty");
    hosts::Result created = hosts::add("10.0.0.7", "host.local", "", missing.rev);
    check(created.ok, "add creates missing hosts file", created.error);
    std::string createdContent;
    readFile(hosts2, createdContent);
    check(createdContent == "10.0.0.7\thost.local\r\n", "created file canonical content", createdContent);
    std::string emptyOrig;
    check(util::fileExists(util::u8(backups2W) + "\\hosts.original.bak") &&
              readFile(util::u8(backups2W) + "\\hosts.original.bak", emptyOrig) && emptyOrig.empty(),
          "original backup captures empty/missing original");

    // ---------- 9. UTF-16 拒绝 ----------
    std::string utf16 = "\xFF\xFE" "1\x00.\x00";
    writeFile(hosts2, utf16);
    hosts::Info u16 = hosts::inspect();
    check(!u16.readable && contains(u16.error, "UTF-16"), "UTF-16 hosts rejected on inspect", u16.error);
    hosts::Result u16add = hosts::add("10.0.0.8", "u16.example.com", "", u16.rev);
    check(!u16add.ok && u16add.status == 400, "UTF-16 hosts write rejected");
    std::string u16now;
    readFile(hosts2, u16now);
    check(u16now == utf16, "UTF-16 file unchanged after rejected write");

    // ---------- 10. 只读属性拒绝写入 ----------
    std::string normal = "10.0.0.1\ta.example.com\r\n";
    writeFile(hosts2, normal);
    SetFileAttributesW(hosts2W.c_str(), FILE_ATTRIBUTE_READONLY);
    hosts::Info ro = hosts::inspect();
    check(ro.readonly && !ro.writable, "readonly hosts detected");
    hosts::Result roAdd = hosts::add("10.0.0.9", "b.example.com", "", ro.rev);
    check(!roAdd.ok && roAdd.status == 403 && contains(roAdd.error, "只读"), "readonly hosts write rejected",
          roAdd.error);
    std::string roNow;
    readFile(hosts2, roNow);
    check(roNow == normal, "readonly file unchanged");
    SetFileAttributesW(hosts2W.c_str(), FILE_ATTRIBUTE_NORMAL);

    // ---------- 11. 备份轮换（最多 20 份 + 初始备份不轮换） ----------
    std::wstring hosts3W = tmpDir + L"\\hosts3";
    std::wstring backups3W = tmpDir + L"\\backups3";
    setEnv(L"DNSPILOT_HOSTS_PATH", hosts3W);
    setEnv(L"DNSPILOT_HOSTS_BACKUP_DIR", backups3W);
    std::string hosts3 = util::u8(hosts3W);
    std::string rotOrig = "10.0.0.1\trot.example.com\r\n";
    writeFile(hosts3, rotOrig);
    hosts::Info rot = hosts::inspect();
    for (int i = 0; i < 22; i++) {
        hosts::Result tr = hosts::toggle(0, rot.rev);
        if (!tr.ok) {
            check(false, "rotation toggle " + std::to_string(i), tr.error);
            break;
        }
        rot = tr.info;
    }
    check(rot.backups.size() == 20, "backup rotation keeps 20 timestamped backups",
          std::to_string(rot.backups.size()));
    std::string rotOrigBk;
    check(util::fileExists(util::u8(backups3W) + "\\hosts.original.bak") &&
              readFile(util::u8(backups3W) + "\\hosts.original.bak", rotOrigBk) && rotOrigBk == rotOrig,
          "hosts.original.bak survives rotation");
    check(hasBackupName(rot.backups) && util::fileExists(rot.lastBackup), "rotation lastBackup valid");
    std::string beforeRestoreRot;
    readFile(hosts3, beforeRestoreRot);
    hosts::Result trLast = hosts::toggle(0, rot.rev);
    check(trLast.ok, "toggle before restore", trLast.error);
    hosts::Result rotRestore = hosts::restoreLast(trLast.info.rev);
    check(rotRestore.ok, "restore after rotation ok", rotRestore.error);
    std::string afterRestoreRot;
    readFile(hosts3, afterRestoreRot);
    check(afterRestoreRot == beforeRestoreRot, "restore after rotation restores exact content");
    check(rotRestore.info.backups.size() == 20, "rotation still caps at 20 after restore");

    // ---------- 12. 没有任何备份时恢复 ----------
    std::wstring hosts4W = tmpDir + L"\\hosts4";
    std::wstring backups4W = tmpDir + L"\\backups4";
    setEnv(L"DNSPILOT_HOSTS_PATH", hosts4W);
    setEnv(L"DNSPILOT_HOSTS_BACKUP_DIR", backups4W);
    writeFile(util::u8(hosts4W), "10.0.0.1\tnobackup.example.com\r\n");
    hosts::Info nb = hosts::inspect();
    hosts::Result nbRestore = hosts::restoreLast(nb.rev);
    check(!nbRestore.ok && nbRestore.status == 404, "restore without backups returns 404");

    // ---------- 13. 导出 JSON ----------
    std::wstring hosts5W = tmpDir + L"\\hosts5";
    std::wstring backups5W = tmpDir + L"\\backups5";
    setEnv(L"DNSPILOT_HOSTS_PATH", hosts5W);
    setEnv(L"DNSPILOT_HOSTS_BACKUP_DIR", backups5W);
    std::string hosts5 = util::u8(hosts5W);
    std::string exportSrc = "# c\r\n"
                            "10.0.0.1 exp1.example.com exp2.example.com # note\r\n"
                            "# [dns-pilot-disabled] 10.0.0.2 exp3.example.com\r\n"
                            "bad-line\r\n";
    writeFile(hosts5, exportSrc);
    hosts::ExportResult er = hosts::exportBundle("test-ver");
    check(er.ok && er.count == 2, "exportBundle ok/count", er.error);
    check(contains(er.text, "\"format\": \"dnspilot-hosts-export\"") &&
              contains(er.text, "\"appVersion\": \"test-ver\""),
          "export JSON header fields");
    check(!contains(er.text, "bad-line") && !contains(er.text, "# c"), "export excludes comments/invalid lines");
    js::Value ej;
    std::string ejerr;
    check(js::Value::parse(er.text, ej, ejerr), "export JSON parses", ejerr);
    const js::Value *earr = ej.get("entries");
    check(earr && earr->isArr() && earr->arr.size() == 2, "export entries array size 2");
    if (earr && earr->arr.size() == 2) {
        const auto &e0 = earr->arr[0];
        check(e0.s("ip") == "10.0.0.1" && e0.bv("enabled", false), "export entry enabled/ip");
        const js::Value *en = e0.get("names");
        check(en && en->isArr() && en->arr.size() == 2 && en->arr[0].str == "exp1.example.com",
              "export entry names");
        check(e0.s("comment") == "note", "export entry comment");
        check(earr->arr[1].bv("enabled", true) == false, "export preserves disabled state");
    }

    // ---------- 14. 导入 JSON：合并、去重、停用与无效 ----------
    std::wstring hosts6W = tmpDir + L"\\hosts6";
    std::wstring backups6W = tmpDir + L"\\backups6";
    setEnv(L"DNSPILOT_HOSTS_PATH", hosts6W);
    setEnv(L"DNSPILOT_HOSTS_BACKUP_DIR", backups6W);
    std::string hosts6 = util::u8(hosts6W);
    std::string base6 = "\xEF\xBB\xBF# base\r\n10.0.0.9 existing.example.com\r\n";
    writeFile(hosts6, base6);
    hosts::Info imp0 = hosts::inspect();
    std::string importJson =
        "{\"format\":\"dnspilot-hosts-export\",\"version\":1,\"appVersion\":\"test\","
        "\"entries\":["
        "{\"ip\":\"10.0.0.10\",\"names\":[\"new1.example.com\",\"new2.example.com\"],\"comment\":\"from json\",\"enabled\":true},"
        "{\"ip\":\"10.0.0.11\",\"names\":\"off.example.com\",\"comment\":\"off note\",\"enabled\":false},"
        "{\"ip\":\"10.0.0.12\",\"names\":[\"existing.example.com\"],\"enabled\":true},"
        "{\"ip\":\"bad-ip\",\"names\":[\"bad.example.com\"],\"enabled\":true},"
        "{\"ip\":\"10.0.0.13\",\"names\":[\"new1.example.com\"],\"enabled\":true}]}";
    hosts::Result ij = hosts::importText(importJson, imp0.rev);
    check(ij.ok, "import JSON ok", ij.error);
    check(ij.importStats.added == 2 && ij.importStats.skipped == 2 && ij.importStats.invalid == 1 &&
              ij.importStats.disabled == 1,
          "import JSON stats",
          "a=" + std::to_string(ij.importStats.added) + " s=" + std::to_string(ij.importStats.skipped) +
              " i=" + std::to_string(ij.importStats.invalid) + " d=" + std::to_string(ij.importStats.disabled));
    check(ij.importStats.details.size() >= 2, "import details recorded");
    std::string afterImport;
    readFile(hosts6, afterImport);
    std::string base6Body = base6.substr(3);  // BOM 后
    check(afterImport.rfind("\xEF\xBB\xBF" + base6Body, 0) == 0, "import preserves BOM + original bytes");
    check(contains(afterImport, "10.0.0.10\tnew1.example.com new2.example.com  # from json\r\n"),
          "import appends enabled entry");
    check(contains(afterImport, "# [dns-pilot-disabled] 10.0.0.11\toff.example.com  # off note\r\n"),
          "import preserves disabled state");
    check(!contains(afterImport, "10.0.0.12"), "duplicate existing skipped");
    check(!contains(afterImport, "10.0.0.13"), "duplicate within import skipped");
    check(ij.info.entries.size() == 3, "import final entries 3");
    check(ij.info.backups.size() == 1, "import created one backup");

    // ---------- 15. 导入普通 hosts 文本 ----------
    std::string rawImport = "# comment\n"
                            "10.0.0.20 raw1.example.com\n"
                            "10.0.0.21 raw2.example.com # raw note\n"
                            "10.0.0.20 raw1.example.com\n"
                            "bad line here\n";
    hosts::Info beforeRaw = ij.info;
    hosts::Result ir = hosts::importText(rawImport, ij.info.rev);
    check(ir.ok, "import raw hosts ok", ir.error);
    check(ir.importStats.added == 2 && ir.importStats.skipped == 1 && ir.importStats.invalid == 1,
          "import raw stats",
          "a=" + std::to_string(ir.importStats.added) + " s=" + std::to_string(ir.importStats.skipped) +
              " i=" + std::to_string(ir.importStats.invalid));
    std::string afterRaw;
    readFile(hosts6, afterRaw);
    check(contains(afterRaw, "10.0.0.20\traw1.example.com\r\n") &&
              contains(afterRaw, "10.0.0.21\traw2.example.com  # raw note\r\n"),
          "raw import appends canonical entries");
    check(ir.info.backups.size() == beforeRaw.backups.size() + 1, "raw import one backup");

    // ---------- 16. 全部重复：成功但不写文件、不新增备份 ----------
    std::string beforeDup = afterRaw;
    size_t backupsBeforeDup = ir.info.backups.size();
    hosts::Result dupImport = hosts::importText("10.0.0.20 raw1.example.com\n", ir.info.rev);
    check(dupImport.ok && dupImport.importStats.added == 0 && dupImport.importStats.skipped == 1,
          "duplicate-only import succeeds with 0 added");
    std::string afterDup;
    readFile(hosts6, afterDup);
    check(afterDup == beforeDup, "duplicate-only import does not write file");
    check(dupImport.info.backups.size() == backupsBeforeDup, "duplicate-only import creates no backup");

    // ---------- 17. 导入错误与 rev 冲突 ----------
    std::string beforeErr = afterDup;
    hosts::Result conflictImport = hosts::importText("10.0.0.30 new.example.com\n", imp0.rev);
    check(!conflictImport.ok && conflictImport.status == 409, "import stale rev 409");
    hosts::Result wrongJson = hosts::importText("{\"format\":\"dnspilot-export\",\"profiles\":[]}", ir.info.rev);
    check(!wrongJson.ok && wrongJson.status == 400, "import wrong JSON format 400");
    hosts::Result emptyImport = hosts::importText("# only comments\n\n", ir.info.rev);
    check(!emptyImport.ok && emptyImport.status == 400, "import empty/comment-only 400");
    std::string afterErr;
    readFile(hosts6, afterErr);
    check(afterErr == beforeErr, "failed imports leave file unchanged");

    // ---------- 清理 ----------
    clearEnv(L"DNSPILOT_HOSTS_PATH");
    clearEnv(L"DNSPILOT_HOSTS_BACKUP_DIR");
    removeTree(tmpDir);
    std::printf("\n%d passed, %d failed\n", gPass, gFail);
    return gFail ? 1 : 0;
}
