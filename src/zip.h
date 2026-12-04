// 无第三方依赖的 ZIP 写入（store 方式，不压缩），用于一键导出诊断日志。
#pragma once
#include <string>
#include <vector>

namespace zip {

struct Entry {
    std::string name;  // 归档内文件名（UTF-8）
    std::string data;
};

bool write(const std::string &path, const std::vector<Entry> &entries, std::string &err);

}  // namespace zip
