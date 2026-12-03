#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include "engines.hpp"

namespace minillama::server {

class MiniLlamaServer {
public:
    MiniLlamaServer(engines::EngineManager& mgr, std::string host = "0.0.0.0", int port = 11434);
    ~MiniLlamaServer();

    bool start_blocking();
    bool start_async();
    void stop();
    bool is_running() const;
    void request_rebind(const std::string& new_host);
    int port() const { return port_; }
    std::string host() const {
        std::lock_guard<std::mutex> lk(host_mu_);
        return host_;
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    engines::EngineManager& mgr_;
    mutable std::mutex host_mu_;
    std::string host_;
    int port_;
    std::atomic<bool> running_{false};
    std::atomic<bool> rebind_requested_{false};
    std::atomic<bool> stop_requested_{false};
};

} // namespace minillama::server
