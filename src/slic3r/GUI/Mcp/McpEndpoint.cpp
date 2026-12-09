#include "McpEndpoint.hpp"

#include "AutomationRuntime.hpp"
#include "NativeCommands.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r_automation/McpHttpServer.hpp"
#include "libslic3r_automation/McpOptions.hpp"
#include "libslic3r_automation/McpPaths.hpp"
#include "libslic3r_automation/McpProtocol.hpp"
#include "libslic3r_automation/McpToken.hpp"
#include "slic3r/GUI/GUI_App.hpp"

#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <wx/timer.h>

#include <condition_variable>
#include <mutex>

#ifdef _WIN32
#include <process.h>
#define mcp_getpid _getpid
#else
#include <unistd.h>
#define mcp_getpid getpid
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

struct RequestGate
{
    std::mutex               mutex;
    std::condition_variable  cv;
    Automation::McpProtocol* protocol = nullptr;
    int                      active   = 0;
};

namespace {

std::string shutting_down_reply()
{
    return nlohmann::json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32603}, {"message", "Snapmaker Orca is shutting down"}}}}.dump();
}

} // namespace

McpEndpoint::McpEndpoint(AutomationRuntime& runtime, std::function<void(const std::string&)> retry_failed)
    : m_runtime(runtime), m_retry_failed(std::move(retry_failed))
{}

McpEndpoint::~McpEndpoint()
{
    close();
}

bool McpEndpoint::serving() const
{
    return m_http != nullptr && m_http->running();
}

std::uint16_t McpEndpoint::port() const
{
    return m_http ? m_http->port() : 0;
}

std::string McpEndpoint::url() const
{
    const std::uint16_t p = port();
    if (p == 0)
        return {};
    return "http://127.0.0.1:" + std::to_string(p) + "/mcp";
}

bool McpEndpoint::open(int port, std::string& err)
{
    m_wanted      = true;
    m_wanted_port = port;
    const bool ok = listen(port, err);
    if (!ok && m_port_held_by_other) {
        if (!m_retry_timer) {
            m_retry_timer = std::make_unique<wxTimer>();
            m_retry_timer->Bind(wxEVT_TIMER, [this](wxTimerEvent&) { retry(); });
        }
        if (!m_retry_timer->IsRunning())
            m_retry_timer->Start(3000);
    } else if (m_retry_timer) {
        m_retry_timer->Stop();
    }
    return ok;
}

void McpEndpoint::retry()
{
    if (!m_wanted || serving() || wxGetApp().is_closing()) {
        if (m_retry_timer)
            m_retry_timer->Stop();
        return;
    }
    std::string err;
    if (!open(m_wanted_port, err) && !m_port_held_by_other && m_retry_failed)
        m_retry_failed(err);
}

bool McpEndpoint::listen(int port, std::string& err)
{
    if (serving())
        return true;

    std::string token;
    if (const char* env = boost::nowide::getenv("ORCA_MCP_TOKEN"); env != nullptr && *env != '\0') {
        token          = env;
        m_token_source = "ORCA_MCP_TOKEN";
    } else {
        token          = Automation::load_or_create_token(data_dir(), err);
        m_token_source = "file";
    }
    if (token.empty()) {
        err                  = "MCP server: no token (" + err + ")";
        m_port_held_by_other = false;
        return false;
    }
    m_token = token;

    if (!m_protocol) {
        Automation::ServerInfo info;
        info.version = SLIC3R_VERSION;
        m_protocol   = std::make_unique<Automation::McpProtocol>(NativeCommands::instance(), m_runtime.core(), std::move(info));
        m_protocol->set_on_refused(
            [&runtime = m_runtime](const std::string& tool, const Automation::CallOrigin& origin, const Automation::ToolResult& error) {
                const std::string src = origin.source.empty() ? "agent" : origin.source;
                runtime.activity().record(src, origin.client, tool, "refused", 0, error.message);
            });
        m_gate           = std::make_shared<RequestGate>();
        m_gate->protocol = m_protocol.get();
    }

    auto http_server = std::make_unique<Automation::McpHttpServer>(token, [gate = m_gate](const Automation::PostRequest& r) -> Automation::PostReply {
        Automation::McpProtocol* proto = nullptr;
        {
            std::lock_guard<std::mutex> lock(gate->mutex);
            if (gate->protocol == nullptr)
                return {503, shutting_down_reply()};
            proto = gate->protocol;
            ++gate->active;
        }
        struct ActiveGuard
        {
            std::shared_ptr<RequestGate> gate;
            ~ActiveGuard()
            {
                std::lock_guard<std::mutex> lock(gate->mutex);
                if (--gate->active <= 0)
                    gate->cv.notify_all();
            }
        } active_guard{gate};

        return proto->handle_post(r);
    });

    bool in_use = false;
    if (!http_server->start(port, err, in_use)) {
        m_port_held_by_other = in_use;
        return false;
    }

    m_port_held_by_other = false;
    m_http               = std::move(http_server);
    m_discovery_error.clear();

    const std::string tok_file = Automation::token_file_path(data_dir());
    if (!Automation::write_discovery_file(data_dir(), m_http->port(), static_cast<std::uint64_t>(mcp_getpid()), url(), tok_file,
                                          SLIC3R_VERSION, m_discovery_error)) {
        BOOST_LOG_TRIVIAL(warning) << "MCP: failed to write discovery file: " << m_discovery_error;
    }
    BOOST_LOG_TRIVIAL(info) << "MCP endpoint listening at " << url();
    return true;
}

void McpEndpoint::close()
{
    m_wanted             = false;
    m_port_held_by_other = false;
    if (m_retry_timer) {
        m_retry_timer->Stop();
        m_retry_timer.reset();
    }
    if (m_http) {
        m_http->stop();
        m_http.reset();
    }
    Automation::remove_discovery_file(data_dir(), static_cast<std::uint64_t>(mcp_getpid()));
}

bool McpEndpoint::drain(std::chrono::milliseconds timeout)
{
    if (!m_gate)
        return true;
    std::unique_lock<std::mutex> lock(m_gate->mutex);
    m_gate->protocol = nullptr;
    return m_gate->cv.wait_for(lock, timeout, [&] { return m_gate->active == 0; });
}

bool McpEndpoint::reset_token(std::string& err)
{
    const std::string next = Automation::regenerate_token(data_dir(), err);
    if (next.empty())
        return false;
    const bool was_serving = serving();
    const int  cur_port    = was_serving ? static_cast<int>(port()) : m_wanted_port;
    if (was_serving) {
        close();
        drain(std::chrono::seconds(2));
        return open(cur_port, err);
    }
    m_token        = next;
    m_token_source = "file";
    return true;
}

nlohmann::json McpEndpoint::describe() const
{
    nlohmann::json j{{"serving", serving()}};
    if (serving()) {
        j["port"]           = port();
        j["url"]            = url();
        j["token_source"]   = m_token_source;
        j["token_file"]     = Automation::token_file_path(data_dir());
        j["discovery_file"] = Automation::discovery_file_path(data_dir());
        if (!m_discovery_error.empty())
            j["discovery_error"] = m_discovery_error;
    }
    return j;
}

}}} // namespace Slic3r::GUI::Mcp
