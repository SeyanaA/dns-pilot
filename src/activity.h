// 活动日志：按天写入 logs\activity-YYYY-MM-DD.log，保留 7 天。
// 只记录主机名/进程名/配置名/上游地址，不记录完整 URL 或凭据。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace activity {

void init();
void shutdown();

// 日志目录（绝对路径；未初始化时为空）
std::string dir();

void log(const char *level, const char *category, const std::string &message);
inline void info(const char *category, const std::string &m) { log("INFO", category, m); }
inline void warn(const char *category, const std::string &m) { log("WARN", category, m); }
inline void error(const char *category, const std::string &m) { log("ERROR", category, m); }

// 最近 maxLines 条记录（最新在前），跨当天/前几天的文件读取。
std::vector<std::string> recentLines(int maxLines);

// 日志文件集合的轻量指纹（文件名 + 大小 + 修改时间）；用于页面自动刷新前判断是否需要重读。
uint64_t stamp();

struct ExportFile {
    std::string name;
    std::string data;
};

// 导出全部 activity-*.log（按日期升序，单文件最多读末尾 8MB）。
std::vector<ExportFile> exportFiles();

}  // namespace activity
