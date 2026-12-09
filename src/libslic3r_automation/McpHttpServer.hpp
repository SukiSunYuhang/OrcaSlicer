#pragma once

#include "McpProtocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace Slic3r { namespace Automation {

class McpHttpServer
{
public:
    using Handler = std::function<PostReply(const PostRequest&)>;

    McpHttpServer(std::string token, Handler handler);
    ~McpHttpServer();

    McpHttpServer(const McpHttpServer&)            = delete;
    McpHttpServer& operator=(const McpHttpServer&) = delete;

    // Binds 127.0.0.1:`port` (port 0 picks an ephemeral port). False with `err` on failure.
    bool          start(int port, std::string& err, bool& address_in_use);
    void          stop();
    bool          running() const { return m_running.load(); }
    std::uint16_t port() const { return m_port; }

private:
    struct Impl;
    std::string                   m_token;
    Handler                       m_handler;
    std::unique_ptr<Impl>         m_impl;
    std::thread                   m_accept_thread;
    std::atomic<bool>             m_running{false};
    std::atomic<bool>             m_stopping{false};
    std::uint16_t                 m_port = 0;
    mutable std::mutex            m_workers_mutex;
    int                           m_active_workers = 0;
};

bool is_loopback_host(const std::string& host_header);
bool is_loopback_origin(const std::string& origin_header);

}} // namespace Slic3r::Automation
