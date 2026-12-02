#pragma once

#include <atomic>
#include <memory>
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
    int port() const { return port_; }
    std::string host() const { return host_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    engines::EngineManager& mgr_;
    std::string host_;
    int port_;
    std::atomic<bool> running_{false};
};

} // namespace minillama::server
