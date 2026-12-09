#include "McpHttpServer.hpp"

#include "McpToken.hpp"

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <exception>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Slic3r { namespace Automation {

namespace beast = boost::beast;
namespace http  = beast::http;
namespace net   = boost::asio;
using tcp       = net::ip::tcp;

namespace {

constexpr std::size_t kMaxBodyBytes   = 4u << 20; // 4 MiB
constexpr int         kMaxConnections = 32;

std::string to_lower_ascii(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_ascii(const std::string& s)
{
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

std::string strip_port_from_host(const std::string& host)
{
    std::string h = trim_ascii(host);
    if (h.empty())
        return {};
    if (h.front() == '[') {
        const std::size_t close = h.find(']');
        if (close == std::string::npos)
            return {};
        return to_lower_ascii(h.substr(0, close + 1));
    }
    const std::size_t colon = h.find(':');
    if (colon != std::string::npos)
        h.resize(colon);
    return to_lower_ascii(h);
}

bool is_loopback_hostname(const std::string& host_no_port)
{
    return host_no_port == "127.0.0.1" || host_no_port == "localhost" || host_no_port == "[::1]" || host_no_port == "::1";
}

void disable_handle_inherit(tcp::acceptor& acceptor)
{
#ifdef _WIN32
    SetHandleInformation(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(acceptor.native_handle())), HANDLE_FLAG_INHERIT, 0);
#else
    (void) acceptor;
#endif
}

http::response<http::string_body> make_json_response(http::status status, const std::string& body, unsigned version, bool keep_alive)
{
    http::response<http::string_body> res{status, version};
    res.set(http::field::content_type, "application/json; charset=utf-8");
    res.set(http::field::cache_control, "no-store");
    res.keep_alive(keep_alive);
    res.body() = body;
    res.prepare_payload();
    return res;
}

std::string http_error_json(const std::string& msg)
{
    return nlohmann::json{{"error", msg}}.dump();
}

} // namespace

bool is_loopback_host(const std::string& host_header)
{
    return is_loopback_hostname(strip_port_from_host(host_header));
}

bool is_loopback_origin(const std::string& origin_header)
{
    const std::string orig = to_lower_ascii(trim_ascii(origin_header));
    if (orig.empty())
        return true;
    std::size_t pos = orig.find("://");
    if (pos == std::string::npos)
        return false;
    const std::string scheme = orig.substr(0, pos);
    if (scheme != "http" && scheme != "https")
        return false;
    pos += 3;
    const std::size_t slash = orig.find('/', pos);
    const std::string authority = (slash == std::string::npos) ? orig.substr(pos) : orig.substr(pos, slash - pos);
    if (authority.find('@') != std::string::npos)
        return false;
    return is_loopback_hostname(strip_port_from_host(authority));
}

struct McpHttpServer::Impl
{
    net::io_context         ioc{1};
    tcp::acceptor           acceptor{ioc};
    std::condition_variable workers_cv;
};

McpHttpServer::McpHttpServer(std::string token, Handler handler)
    : m_token(std::move(token)), m_handler(std::move(handler)), m_impl(std::make_unique<Impl>())
{}

McpHttpServer::~McpHttpServer()
{
    stop();
}

bool McpHttpServer::start(int port, std::string& err, bool& address_in_use)
{
    address_in_use = false;
    if (m_running.load())
        return true;
    if (port < 0 || port > 65535) {
        err = "Invalid port: " + std::to_string(port);
        return false;
    }

    try {
        m_impl->ioc.restart();
        m_impl->acceptor = tcp::acceptor(m_impl->ioc);
        const tcp::endpoint ep(net::ip::make_address("127.0.0.1"), static_cast<std::uint16_t>(port));

        beast::error_code ec;
        m_impl->acceptor.open(ep.protocol(), ec);
        if (ec) {
            err = ec.message();
            return false;
        }
        disable_handle_inherit(m_impl->acceptor);
#ifdef _WIN32
        {
            const BOOL exclusive = TRUE;
            ::setsockopt(m_impl->acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                         reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        }
#else
        m_impl->acceptor.set_option(net::socket_base::reuse_address(true), ec);
#endif
        m_impl->acceptor.bind(ep, ec);
        if (ec) {
            address_in_use = (ec == net::error::address_in_use || ec == net::error::access_denied);
            err            = ec.message();
            m_impl->acceptor.close(ec);
            return false;
        }
        m_impl->acceptor.listen(net::socket_base::max_listen_connections, ec);
        if (ec) {
            err = ec.message();
            m_impl->acceptor.close(ec);
            return false;
        }
        m_port = m_impl->acceptor.local_endpoint().port();
    } catch (const std::exception& ex) {
        err = ex.what();
        return false;
    }

    m_stopping.store(false);
    m_running.store(true);

    m_accept_thread = std::thread([this]() {
        while (!m_stopping.load()) {
            beast::error_code ec;
            tcp::socket       sock{m_impl->ioc};
            m_impl->acceptor.accept(sock, ec);
            if (ec) {
                if (m_stopping.load())
                    break;
                continue;
            }
#ifdef _WIN32
            SetHandleInformation(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(sock.native_handle())), HANDLE_FLAG_INHERIT, 0);
#endif
            {
                std::lock_guard<std::mutex> lock(m_workers_mutex);
                if (m_active_workers >= kMaxConnections || m_stopping.load()) {
                    beast::error_code close_ec;
                    sock.close(close_ec);
                    continue;
                }
                ++m_active_workers;
            }

            std::thread([this, sock = std::move(sock)]() mutable {
                struct WorkerGuard
                {
                    McpHttpServer* self;
                    ~WorkerGuard()
                    {
                        std::lock_guard<std::mutex> lock(self->m_workers_mutex);
                        --self->m_active_workers;
                        self->m_impl->workers_cv.notify_all();
                    }
                } guard{this};

                try {
                    beast::tcp_stream stream(std::move(sock));
                    beast::flat_buffer buffer;
                    for (;;) {
                        if (m_stopping.load())
                            break;
                        stream.expires_after(std::chrono::seconds(60));
                        http::request_parser<http::string_body> parser;
                        parser.body_limit(kMaxBodyBytes);
                        beast::error_code read_ec;
                        http::read(stream, buffer, parser, read_ec);
                        if (read_ec == http::error::end_of_stream || read_ec == net::error::eof || read_ec)
                            break;

                        const auto& req = parser.get();
                        const unsigned ver = req.version();
                        const bool     ka  = req.keep_alive();

                        auto send_reply = [&](http::response<http::string_body> res) -> bool {
                            beast::error_code write_ec;
                            http::write(stream, res, write_ec);
                            return !write_ec && ka;
                        };

                        // Target check
                        const std::string target = std::string(req.target());
                        if (target != "/mcp") {
                            if (!send_reply(make_json_response(http::status::not_found, http_error_json("Not found"), ver, ka)))
                                break;
                            continue;
                        }

                        // Method check
                        if (req.method() != http::verb::post) {
                            auto res = make_json_response(http::status::method_not_allowed, http_error_json("Method not allowed"), ver, ka);
                            res.set(http::field::allow, "POST");
                            if (!send_reply(std::move(res)))
                                break;
                            continue;
                        }

                        // DNS rebinding protection: Host must be loopback
                        const auto host_it = req.find(http::field::host);
                        if (host_it == req.end() || !is_loopback_host(std::string(host_it->value()))) {
                            if (!send_reply(make_json_response(http::status::forbidden, http_error_json("Forbidden Host"), ver, ka)))
                                break;
                            continue;
                        }

                        // Cross-origin protection: Origin (if present) must be loopback
                        const auto origin_it = req.find(http::field::origin);
                        if (origin_it != req.end() && !is_loopback_origin(std::string(origin_it->value()))) {
                            if (!send_reply(make_json_response(http::status::forbidden, http_error_json("Forbidden Origin"), ver, ka)))
                                break;
                            continue;
                        }

                        // Bearer token check in constant time
                        const auto auth_it = req.find(http::field::authorization);
                        bool       auth_ok = false;
                        if (auth_it != req.end()) {
                            const std::string auth = std::string(auth_it->value());
                            if (auth.size() > 7 && to_lower_ascii(auth.substr(0, 7)) == "bearer ")
                                auth_ok = constant_time_equals(trim_ascii(auth.substr(7)), m_token);
                        }
                        if (!auth_ok) {
                            auto res = make_json_response(http::status::unauthorized, http_error_json("Unauthorized"), ver, ka);
                            res.set(http::field::www_authenticate, "Bearer");
                            if (!send_reply(std::move(res)))
                                break;
                            continue;
                        }

                        PostRequest pr;
                        pr.body = req.body();
                        if (auto it = req.find("MCP-Protocol-Version"); it != req.end())
                            pr.protocol_version = std::string(it->value());
                        if (auto it = req.find("Mcp-Method"); it != req.end())
                            pr.method_header = std::string(it->value());
                        if (auto it = req.find("Mcp-Name"); it != req.end())
                            pr.name_header = std::string(it->value());

                        const PostReply reply = m_handler ? m_handler(pr) : PostReply{500, http_error_json("No handler")};
                        if (reply.status == 202) {
                            http::response<http::string_body> res{http::status::accepted, ver};
                            res.keep_alive(ka);
                            res.prepare_payload();
                            if (!send_reply(std::move(res)))
                                break;
                        } else {
                            if (!send_reply(make_json_response(static_cast<http::status>(reply.status), reply.body, ver, ka)))
                                break;
                        }
                    }
                    beast::error_code sec;
                    stream.socket().shutdown(tcp::socket::shutdown_both, sec);
                } catch (const std::exception&) {}
            }).detach();
        }
    });

    return true;
}

void McpHttpServer::stop()
{
    m_stopping.store(true);
    m_running.store(false);
    beast::error_code ec;
    m_impl->acceptor.close(ec);
    if (m_accept_thread.joinable())
        m_accept_thread.join();

    std::unique_lock<std::mutex> lock(m_workers_mutex);
    m_impl->workers_cv.wait_for(lock, std::chrono::seconds(2), [&] { return m_active_workers == 0; });
}

}} // namespace Slic3r::Automation
