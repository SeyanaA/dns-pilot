// HOSTS 文件内容管理：解析、校验、增删改、启停、备份与恢复
#pragma once
#include <string>
#include <vector>

namespace hosts {

struct Entry {
    int line = -1;      // 0 起始行号（在 hosts 文件行列表中的位置）
    std::string ip;
    std::vector<std::string> names;
    std::string comment;  // 行尾 # 注释内容（不含 #）
    bool enabled = true;
};

struct Info {
    std::string path;
    bool exists = false;
    bool readable = false;
    bool writable = false;
    bool admin = false;
    bool readonly = false;
    std::string error;
    std::string rev;  // 文件内容哈希，用于并发修改检测
    std::vector<Entry> entries;
    std::vector<int> invalidLines;     // 无法识别且非注释的行号（1 起始）
    std::vector<std::string> backups;  // 时间戳备份文件名（最新在前）
    std::string lastBackup;            // 最新时间戳备份的完整路径
};

struct Result {
    bool ok = false;
    int status = 200;  // 200 / 400 / 403 / 404 / 409 / 500
    std::string error;
    Info info;
};

// 默认 hosts 路径（可用环境变量 DNSPILOT_HOSTS_PATH 覆盖，用于测试）
std::string defaultPath();
// 备份目录（可用环境变量 DNSPILOT_HOSTS_BACKUP_DIR 覆盖，用于测试）
std::string backupDir();

// 读取当前 hosts 状态（不修改文件）
Info inspect();

// 校验并归一化输入：IP 字面量、空格/逗号分隔的主机名、备注
bool normalizeEntry(const std::string &ip, const std::string &namesText,
                    const std::string &comment, std::string &ipOut,
                    std::vector<std::string> &namesOut, std::string &commentOut,
                    std::string &err);

// 写操作：expectRev 为空表示不校验版本；否则文件内容变化时返回 409
Result add(const std::string &ip, const std::string &namesText, const std::string &comment,
           const std::string &expectRev, Info *out = nullptr);
Result update(int line, const std::string &ip, const std::string &namesText,
              const std::string &comment, const std::string &expectRev, Info *out = nullptr);
Result remove(int line, const std::string &expectRev, Info *out = nullptr);
Result toggle(int line, const std::string &expectRev, Info *out = nullptr);
Result restoreLast(const std::string &expectRev, Info *out = nullptr);

}  // namespace hosts
