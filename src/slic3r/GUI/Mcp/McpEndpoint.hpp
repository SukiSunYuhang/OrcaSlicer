#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class wxTimer;

namespace Slic3r {
namespace Automation {
class McpHttpServer;
class McpProtocol;
} // namespace Automation

namespace GUI {
namespace Mcp {

class AutomationRuntime;
struct RequestGate;

class McpEndpoint
{
public:
    explicit McpEndpoint(AutomationRuntime& runtime, std::function<void(const std::string&)> retry_failed = {});
    ~McpEndpoint();

    McpEndpoint(const McpEndpoint&)            = delete;
    McpEndpoint& operator=(const McpEndpoint&) = delete;

    bool open(int port, std::string& err);
    void close();
    bool drain(std::chrono::milliseconds timeout);

    bool               serving() const;
    std::uint16_t      port() const;
    std::string        url() const;
    const std::string& token() const { return m_token; }
    const std::string& token_source() const { return m_token_source; }
    bool               port_held_by_other_window() const { return m_port_held_by_other; }
    bool               reset_token(std::string& err);
    nlohmann::json     describe() const;

private:
    bool listen(int port, std::string& err);
    void retry();

    AutomationRuntime&                      m_runtime;
    std::function<void(const std::string&)> m_retry_failed;

    std::string m_token;
    std::string m_token_source;
    std::string m_discovery_error;
    bool        m_port_held_by_other = false;
    bool        m_wanted             = false;
    int         m_wanted_port        = 0;

    std::unique_ptr<Automation::McpProtocol>   m_protocol;
    std::shared_ptr<RequestGate>               m_gate;
    std::unique_ptr<Automation::McpHttpServer> m_http;
    std::unique_ptr<wxTimer>                   m_retry_timer;
};

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
