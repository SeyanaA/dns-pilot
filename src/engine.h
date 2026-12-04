// 解析引擎：本机 DNS 服务、规则路由、上游优先/回退、缓存
#pragma once
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "dns.h"
#include "model.h"
#include "proc.h"
#include "stats.h"
#include "util.h"

#include <mutex>
#include <unordered_map>

struct UpstreamResult {
    bool ok = false;
    std::vector<uint8_t> pkt;
    std::string server;
    std::string status = "timeout";
    uint16_t rcode = 0;
    bool fallback = false;  // 由默认配置的服务器应答（仅应用规则 fail-open）
};

struct ResolveResult {
    bool ok = false;
    std::vector<uint8_t> pkt;
    std::vector<std::string> ips;
    std::string profileId;
    std::string profileName;
    std::string upstream;
    std::string ruleType = "none";
    std::string ruleMatch;
    std::string status = "error";
    double latencyMs = 0;
    bool cached = false;
    uint16_t rcode = 0;
    uint16_t qtype = 1;
};

class Engine {
  public:
    Engine(ConfigStore &cfg, Stats &stats, ProcTracker &proc, DnsCache &cache);
    ~Engine();

    bool start(std::string &err);
    void stop();
    bool ready() const;
    bool ipv6Ready() const { return udp6_ != INVALID_SOCKET && tcp6_ != INVALID_SOCKET; }
    uint16_t port() const { return port_; }
    bool selfTest(std::string &err);
    void flushCache();
    void applyRuntimeSettings();
    size_t cacheSize() const { return cache_.size(); }

    ResolveResult lookupPacket(const std::vector<uint8_t> &query, const std::string &profileId, bool useCache,
                               bool allowFallback = false);
    ResolveResult lookupName(const std::string &domain, uint16_t qtype, const std::string &profileId,
                             bool useCache, bool allowFallback = false);
    ResolveResult resolveForHost(const std::string &host, const std::string &exe, uint32_t pid, uint16_t qtype);
    ResolveResult resolveTest(const std::string &domain, const std::string &profileId);

  private:
    void udpLoop(SOCKET s, int family);
    void tcpLoop(SOCKET s, int family);
    void handleTcpClient(SOCKET client, int family);
    std::vector<uint8_t> handleQuery(const std::vector<uint8_t> &query, const std::string &clientExe,
                                     uint32_t pid, const char *source);
    UpstreamResult forward(const std::vector<uint8_t> &query, const Profile &p, int timeoutMs,
                           const Profile *fallback);
    void emitDnsEvent(const DnsQuestion &q, const ProfileChoice &choice, const ResolveResult &r,
                      const std::string &exe, uint32_t pid);
    std::string profileNameOf(const std::string &id) const;
    // 同一上游服务器的失败日志限流：60 秒内最多一条
    bool noteUpstreamWarn(const std::string &server);
    // 规则 fail-open 日志限流：同一配置 60 秒内只提示一次
    bool noteFallback(const std::string &profileId);

    ConfigStore &cfg_;
    Stats &stats_;
    ProcTracker &proc_;
    DnsCache &cache_;
    util::WorkerPool pool_;

    std::atomic<bool> running_{false};
    SOCKET udp4_ = INVALID_SOCKET, udp6_ = INVALID_SOCKET, tcp4_ = INVALID_SOCKET, tcp6_ = INVALID_SOCKET;
    std::vector<std::thread> threads_;
    uint16_t port_ = 53;
    std::string listen_ = "127.0.0.1";

    // 日志限流状态；不参与服务器排序（排序会把内网域名错发给公共 DNS）
    std::mutex healthMu_;
    std::unordered_map<std::string, uint64_t> upstreamWarnAt_;
    std::unordered_map<std::string, uint64_t> fallbackWarnAt_;
};

