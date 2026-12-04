// 系统 DNS 接管 / 恢复（netsh + 注册表备份）
#pragma once
#include <string>
#include <vector>

#include "model.h"

struct AdapterInfo {
    std::string alias;
    std::string guid;
    bool up = false;
    bool loopback = false;
    bool hasIpv4 = false;
    bool hasIpv6 = false;
    std::vector<std::string> dns4, dns6;   // 当前生效的 DNS
    std::vector<std::string> static4, static6;  // 注册表中的静态配置
    std::string mode4 = "dhcp", mode6 = "dhcp";
};

struct TakeoverResult {
    bool ok = false;
    std::string message;
    std::vector<std::string> errors;
};

// 当前网卡的实际接管覆盖情况：expected = Up 且有 IPv4 的网卡数，
// taken = 其中 IPv4 DNS 已含 127.0.0.1 的网卡数。
// IPv6 只统计“备份中记录过 IPv6 接管”的网卡，避免把未接管 IPv6 的配置误判为异常。
struct TakeoverState {
    int expected = 0;
    int taken = 0;
    int expected6 = 0;
    int taken6 = 0;
    bool effective() const {
        return expected > 0 && taken == expected &&
               (expected6 == 0 || taken6 == expected6);
    }
    bool partial() const { return taken > 0 && taken < expected; }
};

class SystemDns {
  public:
    static std::vector<AdapterInfo> adapters();
    static std::vector<std::string> detectUpstreams();
    static TakeoverState state(const std::vector<TakeoverBackup> &backup = {});

    static bool apply(bool takeIpv6, std::vector<TakeoverBackup> &backup, TakeoverResult &res);
    // 修复/补齐接管：已指向本机的网卡保留原备份；未指向本机的网卡补充备份后改指 127.0.0.1。
    // 用于系统重启后网卡 DNS 被部分重置、或配置记录为已接管但实际未生效的情况。
    static bool repair(std::vector<TakeoverBackup> &backup, bool takeIpv6, TakeoverResult &res);
    // fallback4：备份无效（仅含环回/为空）时用于 IPv4 的恢复地址，通常取当前 system 配置探测到的 DNS
    static bool restore(const std::vector<TakeoverBackup> &backup, TakeoverResult &res,
                        const std::vector<std::string> &fallback4 = {});
    static void flushDns();
};
