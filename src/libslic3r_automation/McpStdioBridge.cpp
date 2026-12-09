#include "McpStdioBridge.hpp"

#include "McpOptions.hpp"
#include "McpPaths.hpp"
#include "McpProtocol.hpp"
#include "McpToken.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/beast/http/write.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace Slic3r { namespace Automation {

using nlohmann::json;
namespace fs    = boost::filesystem;
namespace beast = boost::beast;
namespace net   = boost::asio;
namespace http  = boost::beast::http;
using tcp       = net::ip::tcp;

namespace {

struct Endpoint
{
    int         port = 0;
    std::string token;
};

class NoAppCaller : public ToolCaller
{
public:
    ToolResult call(const std::string&, const json&, const CallOrigin&) override
    {
        return ToolResult::error("Snapmaker Orca is not running");
    }
};

bool is_plain_ascii(const std::string& s)
{
    for (unsigned char c : s) {
        if (c < 0x20 || c > 0x7E)
            return false;
    }
    return true;
}

std::string base64_encode(const std::string& in)
{
    static constexpr char kChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string           out;
    int                   val  = 0;
    int                   valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kChars[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6)
        out.push_back(kChars[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4)
        out.push_back('=');
    return out;
}

std::string encode_header_value(const std::string& v)
{
    if (is_plain_ascii(v))
        return v;
    return "=?UTF-8?B?" + base64_encode(v) + "?=";
}

std::optional<std::pair<int, std::string>> post_http(const Endpoint& e, const std::string& body,
                                                     const std::map<std::string, std::string>& headers, bool* sent = nullptr)
{
    if (sent != nullptr)
        *sent = false;
    try {
        net::io_context                   ioc;
        beast::tcp_stream                 stream(ioc);
        beast::flat_buffer                buffer;
        http::response<http::string_body> res;
        http::request<http::string_body>  req{http::verb::post, "/mcp", 11};
        req.set(http::field::host, "127.0.0.1:" + std::to_string(e.port));
        req.set(http::field::content_type, "application/json");
        req.set(http::field::authorization, "Bearer " + e.token);
        for (const auto& [k, v] : headers)
            req.set(k, v);
        req.body() = body;
        req.prepare_payload();

        bool ok = false;
        stream.expires_after(std::chrono::milliseconds(1000));
        stream.async_connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), static_cast<std::uint16_t>(e.port)),
                             [&](beast::error_code ec) {
                                 if (ec)
                                     return;
                                 stream.expires_after(std::chrono::seconds(30));
                                 http::async_write(stream, req, [&](beast::error_code write_ec, std::size_t) {
                                     if (write_ec)
                                         return;
                                     if (sent != nullptr)
                                         *sent = true;
                                     stream.expires_after(std::chrono::seconds(120));
                                     http::async_read(stream, buffer, res, [&](beast::error_code read_ec, std::size_t) { ok = !read_ec; });
                                 });
                             });
        ioc.run();
        if (!ok)
            return std::nullopt;
        return std::make_pair(static_cast<int>(res.result_int()), res.body());
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool is_pid_alive(std::uint64_t pid)
{
    if (pid == 0)
        return false;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr)
        return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD      code = 0;
    const BOOL ok   = GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return ok != 0 && code == STILL_ACTIVE;
#else
    return (::kill(static_cast<pid_t>(pid), 0) == 0) || (errno == EPERM);
#endif
}

bool ping_endpoint(const Endpoint& e)
{
    const json ping{{"jsonrpc", "2.0"}, {"id", "bridge-probe"}, {"method", "ping"}};
    const auto r = post_http(e, ping.dump(), {{"Mcp-Method", "ping"}});
    return r && r->first == 200;
}

std::string self_executable(char** argv)
{
#ifdef _WIN32
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return boost::nowide::narrow(exe);
#elif defined(__APPLE__)
    char     exe[4096] = {0};
    uint32_t size      = sizeof(exe);
    return _NSGetExecutablePath(exe, &size) == 0 ? std::string(exe) : (argv[0] ? std::string(argv[0]) : std::string{});
#else
    char    exe[4096] = {0};
    ssize_t n         = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    return n > 0 ? std::string(exe, static_cast<std::size_t>(n)) : (argv[0] ? std::string(argv[0]) : std::string{});
#endif
}

bool launch_app(const std::string& exe, const std::string& datadir, int port)
{
#ifdef _WIN32
    std::wstring cmd = L"\"" + boost::nowide::widen(exe) + L"\" --mcp";
    if (!datadir.empty())
        cmd += L" --datadir \"" + boost::nowide::widen(datadir) + L"\"";
    if (port > 0)
        cmd += L" --mcp-port " + std::to_wstring(port);
    STARTUPINFOW        si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof(si);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi))
        return false;
    const DWORD wait = WaitForSingleObject(pi.hProcess, 4000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    // If it stayed alive past 4s (or timed out waiting for exit), it is running; if it exited immediately
    // because an existing non-MCP single-instance took over, WaitForSingleObject returns WAIT_OBJECT_0.
    return wait == WAIT_TIMEOUT;
#else
    const pid_t pid = ::fork();
    if (pid < 0)
        return false;
    if (pid == 0) {
        ::setsid();
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                ::close(devnull);
        }
        std::vector<std::string> args{exe, "--mcp"};
        if (!datadir.empty()) {
            args.push_back("--datadir");
            args.push_back(datadir);
        }
        if (port > 0) {
            args.push_back("--mcp-port");
            args.push_back(std::to_string(port));
        }
        std::vector<char*> c_args;
        for (auto& a : args)
            c_args.push_back(a.data());
        c_args.push_back(nullptr);
        ::execv(exe.c_str(), c_args.data());
        ::_exit(127);
    }
    return true;
#endif
}

json error_reply(const json& id, int code, const std::string& msg)
{
    return json{{"jsonrpc", "2.0"}, {"id", id.is_null() ? json(nullptr) : id}, {"error", {{"code", code}, {"message", msg}}}};
}

void write_line(const std::string& s)
{
    std::cout << s << '\n';
    std::cout.flush();
}

} // namespace

std::map<std::string, std::string> bridge_headers(const nlohmann::json& message, const std::string& negotiated_version)
{
    std::map<std::string, std::string> headers;
    std::string                        proto_ver = negotiated_version;
    const json                         params    = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();
    if (params.contains("_meta") && params["_meta"].is_object() &&
        params["_meta"].contains("io.modelcontextprotocol/protocolVersion") &&
        params["_meta"]["io.modelcontextprotocol/protocolVersion"].is_string()) {
        proto_ver = params["_meta"]["io.modelcontextprotocol/protocolVersion"].get<std::string>();
    }
    if (!proto_ver.empty())
        headers["MCP-Protocol-Version"] = proto_ver;

    const std::string method = message.value("method", std::string{});
    if (!method.empty())
        headers["Mcp-Method"] = method;

    if (method == "tools/call" || method == "prompts/get") {
        const std::string name = params.value("name", std::string{});
        if (!name.empty())
            headers["Mcp-Name"] = encode_header_value(name);
    } else if (method == "resources/read") {
        const std::string uri = params.value("uri", std::string{});
        if (!uri.empty())
            headers["Mcp-Name"] = encode_header_value(uri);
    }
    return headers;
}

int run_stdio_bridge(int argc, char** argv, const std::function<const CommandCatalog&()>& catalog_fn, const std::string& version,
                     const std::string& default_datadir)
{
#ifdef _WIN32
    if (_fileno(stdin) >= 0)
        _setmode(_fileno(stdin), _O_BINARY);
    if (_fileno(stdout) >= 0)
        _setmode(_fileno(stdout), _O_BINARY);
#endif

    std::string datadir = default_datadir;
    int         port    = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--datadir" && i + 1 < argc && argv[i + 1]) {
            datadir = argv[++i];
        } else if (arg.rfind("--datadir=", 0) == 0) {
            datadir = arg.substr(10);
        } else if (arg == "--mcp-port" && i + 1 < argc && argv[i + 1]) {
            try {
                port = std::stoi(argv[++i]);
            } catch (...) {}
        } else if (arg.rfind("--mcp-port=", 0) == 0) {
            try {
                port = std::stoi(arg.substr(11));
            } catch (...) {}
        }
    }

    const std::string exe              = self_executable(argv);
    auto              resolve_endpoint = [&](bool allow_fallback) -> std::optional<Endpoint> {
        if (auto disc = read_discovery_file(datadir)) {
            if (disc->pid != 0 && !is_pid_alive(disc->pid)) {
                remove_discovery_file(datadir, disc->pid);
            } else {
                const std::string tok_path = disc->token_file.empty() ? token_file_path(datadir) : disc->token_file;
                const std::string tok      = read_token_file(tok_path);
                if (!tok.empty())
                    return Endpoint{disc->port, tok};
            }
        }
        if (!allow_fallback)
            return std::nullopt;
        if (port > 0) {
            const std::string tok = read_token_file(token_file_path(datadir));
            if (!tok.empty())
                return Endpoint{port, tok};
        }
        const std::string tok = read_token_file(token_file_path(datadir));
        if (!tok.empty())
            return Endpoint{kDefaultPort, tok};
        return std::nullopt;
    };

    const CommandCatalog*          cached_catalog  = nullptr;
    std::unique_ptr<NoAppCaller>   offline_caller;
    std::unique_ptr<McpProtocol>   offline_proto;
    auto answer_offline = [&](const std::string& line, const std::map<std::string, std::string>& headers) -> PostReply {
        if (cached_catalog == nullptr) {
            cached_catalog = &catalog_fn();
            offline_caller = std::make_unique<NoAppCaller>();
            ServerInfo info;
            info.version  = version;
            offline_proto = std::make_unique<McpProtocol>(*cached_catalog, *offline_caller, std::move(info));
        }
        PostRequest req;
        req.body = line;
        if (auto it = headers.find("MCP-Protocol-Version"); it != headers.end())
            req.protocol_version = it->second;
        if (auto it = headers.find("Mcp-Method"); it != headers.end())
            req.method_header = it->second;
        if (auto it = headers.find("Mcp-Name"); it != headers.end())
            req.name_header = it->second;
        return offline_proto->handle_post(req);
    };

    std::optional<Endpoint> endpoint      = resolve_endpoint(false);
    std::string             negotiated;
    bool                    launch_failed = false;
    std::string             failure_reason;

    auto ensure_connected = [&]() -> bool {
        if (endpoint && ping_endpoint(*endpoint))
            return true;
        if (auto fresh = resolve_endpoint(false)) {
            if (ping_endpoint(*fresh)) {
                endpoint = fresh;
                return true;
            }
        }
        if (auto fb = resolve_endpoint(true)) {
            if (ping_endpoint(*fb)) {
                endpoint = fb;
                return true;
            }
        }
        endpoint.reset();
        if (launch_failed)
            return false;

        if (exe.empty() || !launch_app(exe, datadir, port)) {
            launch_failed  = true;
            failure_reason = "Could not launch Snapmaker Orca with --mcp (or an existing instance without MCP took over). "
                             "Turn on MCP Server in Preferences > General and restart Snapmaker Orca.";
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto fresh = resolve_endpoint(false); fresh && ping_endpoint(*fresh)) {
                endpoint = fresh;
                return true;
            }
            if (auto fb = resolve_endpoint(true); fb && ping_endpoint(*fb)) {
                endpoint = fb;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        launch_failed  = true;
        failure_reason = "Timed out waiting for Snapmaker Orca MCP endpoint to start.";
        return false;
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();
        if (line.empty())
            continue;

        const json msg = json::parse(line, nullptr, false);
        if (msg.is_discarded() || !msg.is_object()) {
            write_line(error_reply(nullptr, -32700, "Parse error").dump());
            continue;
        }

        const bool        is_request = msg.contains("id");
        const json        id         = is_request ? msg["id"] : json(nullptr);
        const std::string method     = msg.value("method", std::string{});
        const bool        needs_app  = (method == "tools/call");
        const auto        headers    = bridge_headers(msg, negotiated);

        std::optional<std::pair<int, std::string>> reply;
        bool                                       sent = false;

        if (endpoint) {
            reply = post_http(*endpoint, line, headers, &sent);
            if (!reply && !sent) {
                auto fresh = resolve_endpoint(false);
                if (fresh && (fresh->port != endpoint->port || fresh->token != endpoint->token)) {
                    endpoint = fresh;
                    reply    = post_http(*endpoint, line, headers, &sent);
                }
                if (!reply && !sent)
                    endpoint.reset();
            }
            if (reply && reply->first == 401) {
                // Token may have been regenerated; re-read once
                auto fresh = resolve_endpoint(true);
                if (fresh && (!endpoint || fresh->token != endpoint->token || fresh->port != endpoint->port)) {
                    endpoint = fresh;
                    sent     = false;
                    reply    = post_http(*endpoint, line, headers, &sent);
                }
            }
        }

        if (!reply && !sent) {
            if (!needs_app) {
                const PostReply off = answer_offline(line, headers);
                reply               = std::make_pair(off.status, off.body);
            } else if (ensure_connected()) {
                reply = post_http(*endpoint, line, headers, &sent);
            } else {
                if (is_request)
                    write_line(error_reply(id, -32603, failure_reason).dump());
                continue;
            }
        }

        if (!reply) {
            if (sent) {
                if (auto fresh = resolve_endpoint(false))
                    endpoint = fresh;
            }
            if (is_request) {
                write_line(error_reply(id, -32603,
                                       sent ? "Snapmaker Orca did not reply; the call may have run. Check app_state before repeating."
                                            : "Snapmaker Orca MCP server is not reachable.")
                               .dump());
            }
            continue;
        }

        if (reply->first == 202 || reply->second.empty())
            continue;

        const json body = json::parse(reply->second, nullptr, false);
        if (body.is_discarded() || !body.contains("jsonrpc")) {
            if (is_request)
                write_line(error_reply(id, -32603, "HTTP " + std::to_string(reply->first) + ": " + reply->second).dump());
            continue;
        }
        if (method == "initialize" && body.contains("result") && body["result"].is_object() && body["result"].contains("protocolVersion")
            && body["result"]["protocolVersion"].is_string()) {
            negotiated = body["result"]["protocolVersion"].get<std::string>();
        }
        write_line(body.dump());
    }

    return 0;
}

}} // namespace Slic3r::Automation
