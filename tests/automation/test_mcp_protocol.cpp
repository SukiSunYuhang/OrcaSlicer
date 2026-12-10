#include <catch2/catch_test_macros.hpp>

#include "libslic3r_automation/ActivityLog.hpp"
#include "libslic3r_automation/CommandCatalog.hpp"
#include "libslic3r_automation/CommandTypes.hpp"
#include "libslic3r_automation/JobRegistry.hpp"
#include "libslic3r_automation/McpArguments.hpp"
#include "libslic3r_automation/McpCore.hpp"
#include "libslic3r_automation/McpHttpServer.hpp"
#include "libslic3r_automation/McpJournal.hpp"
#include "libslic3r_automation/McpOptions.hpp"
#include "libslic3r_automation/McpPaths.hpp"
#include "libslic3r_automation/McpProtocol.hpp"
#include "libslic3r_automation/McpReplay.hpp"
#include "libslic3r_automation/McpSetup.hpp"
#include "libslic3r_automation/McpStdioBridge.hpp"
#include "libslic3r_automation/McpToken.hpp"
#include "libslic3r_automation/UiInvoker.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/filesystem.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace Slic3r::Automation;
using nlohmann::json;
namespace fs    = boost::filesystem;
namespace beast = boost::beast;
namespace http  = beast::http;
namespace net   = boost::asio;
using tcp       = net::ip::tcp;

namespace {

class MockUiDispatcher : public UiDispatcher
{
public:
    void post(std::function<void()> fn) override
    {
        if (drop_posts)
            return;
        std::thread([this, fn = std::move(fn)]() {
            m_ui_thread_id = std::this_thread::get_id();
            fn();
        }).detach();
    }

    bool is_ui_thread() const override { return std::this_thread::get_id() == m_ui_thread_id; }
    bool is_closing() const override { return closing.load(); }
    GuardState guard_state() const override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return state;
    }

    void set_modal(bool open, std::vector<std::string> titles = {}, nlohmann::json dialogs = nlohmann::json::array())
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state.modal_open   = open;
        state.modal_titles = std::move(titles);
        state.dialogs      = std::move(dialogs);
    }

    bool               drop_posts = false;
    std::atomic<bool>  closing{false};
    mutable std::mutex m_mutex;
    GuardState         state;
    std::atomic<std::thread::id> m_ui_thread_id{};
};

class DynamicEchoSource : public CommandSource
{
public:
    std::vector<std::shared_ptr<const NativeCommand>> list() const override { return {make_cmd()}; }
    std::shared_ptr<const NativeCommand> find(const std::string& key) const override
    {
        if (key == "plugin.demo.ping")
            return make_cmd();
        return nullptr;
    }

private:
    static std::shared_ptr<const NativeCommand> make_cmd()
    {
        auto c         = std::make_shared<NativeCommand>();
        c->key         = "plugin.demo.ping";
        c->title       = "Plugin Ping";
        c->group       = "Plugins";
        c->description = "Dynamic plugin command";
        c->read_only   = true;
        c->guard       = CommandGuard::Inspect;
        c->run         = [](const json&, ToolContext&) { return ToolResult::ok({{"pong", true}}); };
        return c;
    }
};

std::pair<int, std::string> raw_http_request(int port, http::verb method, const std::string& target, const std::string& host,
                                             const std::string& origin, const std::string& auth, const std::string& body,
                                             const std::map<std::string, std::string>& extra = {})
{
    net::io_context                   ioc;
    beast::tcp_stream                 stream(ioc);
    beast::flat_buffer                buffer;
    http::response<http::string_body> res;
    stream.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), static_cast<std::uint16_t>(port)));

    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, host);
    if (!origin.empty())
        req.set(http::field::origin, origin);
    if (!auth.empty())
        req.set(http::field::authorization, auth);
    req.set(http::field::content_type, "application/json");
    for (const auto& [k, v] : extra)
        req.set(k, v);
    req.body() = body;
    req.prepare_payload();

    http::write(stream, req);
    http::read(stream, buffer, res);
    beast::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    return {static_cast<int>(res.result_int()), res.body()};
}

} // namespace

TEST_CASE("CommandCatalog add, seal, lookup, similarity, and dynamic sources", "[automation][CommandCatalog]")
{
    CommandCatalog cat;
    NativeCommand  a;
    a.key         = "plate_slice";
    a.title       = "Slice plate";
    a.group       = "Plates";
    a.description = "Slice active plate";
    a.listed      = true;
    cat.add(a);

    NativeCommand b;
    b.key         = "plate_arrange";
    b.title       = "Arrange plate";
    b.group       = "Plates";
    b.description = "Arrange active plate";
    b.listed      = false;
    cat.add(b);

    cat.add_source(std::make_unique<DynamicEchoSource>());
    cat.seal();

    REQUIRE(cat.sealed());
    REQUIRE_THROWS_AS(cat.add(a), std::logic_error);
    REQUIRE(cat.find("plate_slice") != nullptr);
    REQUIRE(cat.find("plugin.demo.ping") == nullptr);
    REQUIRE(cat.lookup("plugin.demo.ping") != nullptr);
    REQUIRE(cat.source_commands().size() == 1);

    const auto close = cat.similar("plate_slce");
    REQUIRE(!close.empty());
    REQUIRE(close.front() == "plate_slice");
}

TEST_CASE("McpArguments normalization and schema validation", "[automation][McpArguments]")
{
    NativeCommand cmd;
    cmd.key          = "settings_set";
    cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"layer_height"})},
        {"properties",
         {
             {"layer_height", {{"type", "number"}, {"minimum", 0.01}, {"maximum", 1.0}}},
             {"count", {{"type", "integer"}, {"minimum", 1}}},
             {"enabled", {{"type", "boolean"}}},
             {"mode", {{"type", "string"}, {"enum", json::array({"fast", "fine"})}}},
         }},
    };

    json args = {{"layer_height", "0.2"}, {"count", "3"}, {"enabled", "true"}, {"mode", "fine"}};
    normalize_arguments(cmd, args);
    REQUIRE(args["layer_height"].is_number());
    REQUIRE(args["count"].get<int>() == 3);
    REQUIRE(args["enabled"].get<bool>() == true);
    REQUIRE(validate_arguments(cmd, args).empty());

    json missing = {{"mode", "fast"}};
    REQUIRE(validate_arguments(cmd, missing).find("layer_height") != std::string::npos);

    json unknown = {{"layer_height", 0.2}, {"bogus", 1}};
    REQUIRE(validate_arguments(cmd, unknown).find("bogus") != std::string::npos);

    json out_of_range = {{"layer_height", 2.5}};
    REQUIRE(validate_arguments(cmd, out_of_range).find("<=") != std::string::npos);
}

TEST_CASE("McpProtocol handles 2026-07-28 modern and legacy eras", "[automation][McpProtocol]")
{
    CommandCatalog cat;
    NativeCommand  ping_cmd;
    ping_cmd.key         = "app_state";
    ping_cmd.title       = "App State";
    ping_cmd.group       = "App";
    ping_cmd.description = "Inspect state";
    ping_cmd.listed      = true;
    ping_cmd.read_only   = true;
    ping_cmd.guard       = CommandGuard::Inspect;
    ping_cmd.run         = [](const json&, ToolContext&) { return ToolResult::ok({{"ready", true}}); };
    cat.add(ping_cmd);
    cat.seal();

    MockUiDispatcher disp;
    UiInvoker        invoker(disp);
    JobRegistry      jobs;
    ActivityLog      log;
    McpCore          core(cat, invoker, jobs, &log);
    ServerInfo       info;
    info.version = "1.2.3";
    McpProtocol proto(cat, core, info);

    SECTION("Legacy handshake + notification + tools/list + tools/call")
    {
        const auto init = proto.handle_post({json{{"jsonrpc", "2.0"},
                                                  {"id", 1},
                                                  {"method", "initialize"},
                                                  {"params", {{"protocolVersion", "2025-11-25"}, {"clientInfo", {{"name", "ClaudeCode"}}}}}}
                                                 .dump(),
                                             "", "", ""});
        REQUIRE(init.status == 200);
        const json init_j = json::parse(init.body);
        REQUIRE(init_j["result"]["protocolVersion"] == "2025-11-25");
        REQUIRE(init_j["result"]["serverInfo"]["name"] == kServerName);

        const auto notif = proto.handle_post({json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump(), "", "", ""});
        REQUIRE(notif.status == 202);
        REQUIRE(notif.body.empty());

        const auto list = proto.handle_post({json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}}.dump(), "", "", ""});
        const json list_j = json::parse(list.body);
        REQUIRE(list_j["result"]["tools"].size() == 1);
        REQUIRE(list_j["result"]["tools"][0]["annotations"]["readOnlyHint"] == true);

        const auto call = proto.handle_post(
            {json{{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"}, {"params", {{"name", "app_state"}, {"arguments", json::object()}}}}
                 .dump(),
             "", "tools/call", "app_state"});
        REQUIRE(call.status == 200);
        const json call_j = json::parse(call.body);
        REQUIRE(call_j["result"]["isError"] == false);
        const json parsed_text = json::parse(call_j["result"]["content"][0]["text"].get<std::string>());
        REQUIRE(parsed_text["ready"] == true);
        REQUIRE(call_j["result"]["structuredContent"] == parsed_text);

        const auto unknown = proto.handle_post(
            {json{{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"}, {"params", {{"name", "missing_tool"}, {"arguments", json::object()}}}}
                 .dump(),
             "", "tools/call", "missing_tool"});
        REQUIRE(unknown.status == 200);
        const json unknown_j      = json::parse(unknown.body);
        const json unknown_parsed = json::parse(unknown_j["result"]["content"][0]["text"].get<std::string>());
        REQUIRE(unknown_j["result"]["isError"] == true);
        REQUIRE(unknown_j["result"]["structuredContent"] == unknown_parsed);
        REQUIRE(unknown_j["result"]["structuredContent"]["code"] == "unknown_tool");
    }

    SECTION("Modern 2026-07-28 server/discover and header validation")
    {
        const auto disc = proto.handle_post({json{{"jsonrpc", "2.0"}, {"id", 10}, {"method", "server/discover"}}.dump(), kModernVersion, "server/discover", ""});
        REQUIRE(disc.status == 200);
        const json disc_j = json::parse(disc.body);
        REQUIRE(disc_j["result"]["ttlMs"] == 300000);
        REQUIRE(disc_j["result"]["_meta"]["io.modelcontextprotocol/serverInfo"]["version"] == "1.2.3");

        const auto bad_hdr = proto.handle_post(
            {json{{"jsonrpc", "2.0"},
                  {"id", 11},
                  {"method", "tools/call"},
                  {"params", {{"_meta", {{"io.modelcontextprotocol/protocolVersion", kModernVersion}}}, {"name", "app_state"}, {"arguments", json::object()}}}}
                 .dump(),
             kModernVersion, "tools/call", "wrong_name"});
        REQUIRE(bad_hdr.status == 400);
    }
}

TEST_CASE("McpCore modal guard, background job budget, and ActivityLog secret masking", "[automation][McpCore]")
{
    CommandCatalog cat;

    NativeCommand inspect_cmd;
    inspect_cmd.key       = "app_state";
    inspect_cmd.read_only = true;
    inspect_cmd.guard     = CommandGuard::Inspect;
    inspect_cmd.run       = [](const json&, ToolContext& ctx) {
        std::string thread_ok;
        ctx.run_ui(CommandGuard::Inspect, [&] { thread_ok = "inspected"; });
        return ToolResult::ok({{"res", thread_ok}});
    };
    cat.add(inspect_cmd);

    NativeCommand mutate_cmd;
    mutate_cmd.key   = "plate_slice";
    mutate_cmd.guard = CommandGuard::Mutate;
    mutate_cmd.run   = [](const json& args, ToolContext& ctx) {
        if (args.value("slow", false))
            std::this_thread::sleep_for(std::chrono::milliseconds(180));
        ctx.run_ui(CommandGuard::Mutate, [] {});
        return ToolResult::ok({{"sliced", true}});
    };
    cat.add(mutate_cmd);
    cat.seal();

    MockUiDispatcher disp;
    UiInvoker        invoker(disp, std::chrono::seconds(2));
    JobRegistry      jobs;
    ActivityLog      log;
    McpCore          core(cat, invoker, jobs, &log, std::chrono::milliseconds(50));

    disp.set_modal(true, {"Save Changes?"},
                   json::array({{{"title", "Save Changes?"},
                                 {"class", "MessageDialog"},
                                 {"native", false},
                                 {"message", "Unsaved edits"},
                                 {"buttons", json::array({{{"id", 5103}, {"label", "Yes"}}})}}}));
    const ToolResult ins = core.call("app_state", json::object(), {"agent", "test", {}});
    REQUIRE_FALSE(ins.is_error);
    REQUIRE(ins.data["res"] == "inspected");

    const ToolResult blocked = core.call("plate_slice", json::object(), {"agent", "test", {}});
    REQUIRE(blocked.is_error);
    REQUIRE(blocked.data["code"] == "blocked_by_dialog");
    REQUIRE(blocked.data["dialogs"].is_array());
    REQUIRE(blocked.data["dialogs"].size() == 1);
    REQUIRE(blocked.data["dialogs"][0]["title"] == "Save Changes?");
    REQUIRE(blocked.data["dialogs"][0]["buttons"][0]["label"] == "Yes");

    disp.set_modal(false);
    const ToolResult async_res = core.call("plate_slice", {{"slow", true}}, {"agent", "test", {}});
    REQUIRE_FALSE(async_res.is_error);
    REQUIRE(async_res.data["status"] == "running");
    const std::string job_id = async_res.data["job"].get<std::string>();
    const auto        done   = jobs.wait_for(job_id, std::chrono::seconds(2));
    REQUIRE(done.has_value());
    REQUIRE(done->status == JobStatus::Completed);
    REQUIRE(done->result.data["sliced"] == true);

    log.record("agent", "test", "secret_test", "ok", 5, {{"token", "abc123"}, {"nested", {{"api_key", "xyz"}, {"name", "benchy"}}}});
    const auto entries = log.entries();
    REQUIRE(!entries.empty());
    REQUIRE(entries.back().summary.find("abc123") == std::string::npos);
    REQUIRE(entries.back().summary.find("xyz") == std::string::npos);
    REQUIRE(entries.back().summary.find("benchy") != std::string::npos);

    REQUIRE(core.drain(std::chrono::seconds(2)));
}

TEST_CASE("McpToken, McpPaths, and McpHttpServer security gates", "[automation][McpHttpServer]")
{
    const fs::path tmp = fs::temp_directory_path() / ("snapmaker_orca_mcp_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmp);
    struct Cleanup
    {
        fs::path dir;
        ~Cleanup()
        {
            boost::system::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp};

    std::string err;
    const std::string tok1 = load_or_create_token(tmp.string(), err);
    REQUIRE(err.empty());
    REQUIRE(tok1.size() == 64);
    REQUIRE(load_or_create_token(tmp.string(), err) == tok1);
    REQUIRE(constant_time_equals(tok1, tok1));
    REQUIRE_FALSE(constant_time_equals(tok1, std::string(64, '0')));

    REQUIRE(write_discovery_file(tmp.string(), 13639, 4242, "http://127.0.0.1:13639/mcp", token_file_path(tmp.string()), "1.0.0", err));
    const auto disc = read_discovery_file(tmp.string());
    REQUIRE(disc.has_value());
    REQUIRE(disc->port == 13639);
    REQUIRE(disc->pid == 4242);

    // Repeated overwrites must succeed and leave no orphan *.tmp files (even with a concurrent Windows reader)
    for (int i = 0; i < 5; ++i) {
        std::string ow_err;
        REQUIRE(write_discovery_file(tmp.string(), 13639 + i, 4242, "http://127.0.0.1:" + std::to_string(13639 + i) + "/mcp",
                                     token_file_path(tmp.string()), "1.0.0", ow_err));
        REQUIRE(ow_err.empty());
    }
#ifdef _WIN32
    {
        const std::wstring wdisc = boost::filesystem::path(discovery_file_path(tmp.string())).wstring();
        HANDLE hReader = ::CreateFileW(wdisc.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(hReader != INVALID_HANDLE_VALUE);
        std::string lock_err;
        const bool  ok = write_discovery_file(tmp.string(), 13649, 4242, "http://127.0.0.1:13649/mcp",
                                              token_file_path(tmp.string()), "1.0.0", lock_err);
        ::CloseHandle(hReader);
        REQUIRE(ok);
        REQUIRE(lock_err.empty());
    }
#endif
    for (const auto& entry : fs::directory_iterator(fs::path(mcp_dir(tmp.string())))) {
        REQUIRE(entry.path().extension() != ".tmp");
    }

    remove_discovery_file(tmp.string(), 4242);
    REQUIRE_FALSE(read_discovery_file(tmp.string()).has_value());

    CommandCatalog cat;
    NativeCommand  c;
    c.key   = "app_state";
    c.guard = CommandGuard::Inspect;
    c.run   = [](const json&, ToolContext&) { return ToolResult::ok({{"ok", true}}); };
    cat.add(c);
    cat.seal();

    MockUiDispatcher disp;
    UiInvoker        invoker(disp);
    JobRegistry      jobs;
    McpCore          core(cat, invoker, jobs);
    McpProtocol      proto(cat, core, ServerInfo{});

    McpHttpServer server(tok1, [&](const PostRequest& r) { return proto.handle_post(r); });
    bool          in_use = false;
    REQUIRE(server.start(0, err, in_use));
    const int port = server.port();
    REQUIRE(port > 0);

    const std::string ping_body = json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}}.dump();
    const std::string host      = "127.0.0.1:" + std::to_string(port);

    // Valid Bearer token -> 200
    REQUIRE(raw_http_request(port, http::verb::post, "/mcp", host, "", "Bearer " + tok1, ping_body).first == 200);
    // Missing/wrong token -> 401
    REQUIRE(raw_http_request(port, http::verb::post, "/mcp", host, "", "", ping_body).first == 401);
    REQUIRE(raw_http_request(port, http::verb::post, "/mcp", host, "", "Bearer wrong", ping_body).first == 401);
    // Non-loopback Origin -> 403
    REQUIRE(raw_http_request(port, http::verb::post, "/mcp", host, "https://evil.example", "Bearer " + tok1, ping_body).first == 403);
    // Non-loopback Host -> 403
    REQUIRE(raw_http_request(port, http::verb::post, "/mcp", "evil.example", "", "Bearer " + tok1, ping_body).first == 403);
    // Wrong path -> 404
    REQUIRE(raw_http_request(port, http::verb::post, "/other", host, "", "Bearer " + tok1, ping_body).first == 404);
    // Wrong method -> 405
    REQUIRE(raw_http_request(port, http::verb::get, "/mcp", host, "", "Bearer " + tok1, "").first == 405);

    // Second McpHttpServer on the same port must fail with address_in_use
    {
        McpHttpServer server2(tok1, [&](const PostRequest& r) { return proto.handle_post(r); });
        std::string   err2;
        bool          in_use2 = false;
        REQUIRE_FALSE(server2.start(port, err2, in_use2));
        REQUIRE(in_use2);
    }

    // Colliding with an existing reuse_address listener (like m_page_http_server) must also report address_in_use
    {
        net::io_context ioc;
        tcp::acceptor   existing(ioc);
        const tcp::endpoint ep(net::ip::make_address("127.0.0.1"), 0);
        existing.open(ep.protocol());
        existing.set_option(net::socket_base::reuse_address(true));
        existing.bind(ep);
        existing.listen();
        const int taken_port = existing.local_endpoint().port();

        McpHttpServer server3(tok1, [&](const PostRequest& r) { return proto.handle_post(r); });
        std::string   err3;
        bool          in_use3 = false;
        REQUIRE_FALSE(server3.start(taken_port, err3, in_use3));
        REQUIRE(in_use3);
    }

    server.stop();
}

TEST_CASE("McpSetup and bridge_headers helpers", "[automation][McpSetup]")
{
    REQUIRE(kDefaultPort == 13639);
    REQUIRE(endpoint_port(0, "") == kDefaultPort);
    REQUIRE(endpoint_port(0, "14000") == 14000);
    REQUIRE(endpoint_port(15000, "14000") == 15000);
    REQUIRE(endpoint_port(0, "99999") == kDefaultPort);

    const std::string claude_http = agent_setup(Agent::ClaudeCode, Transport::Http, "http://127.0.0.1:13639/mcp", "tok", "snapmaker-orca.exe");
    REQUIRE(claude_http.find("http://127.0.0.1:13639/mcp") != std::string::npos);
    REQUIRE(claude_http.find("Bearer tok") != std::string::npos);

    const std::string claude_stdio = agent_setup(Agent::ClaudeCode, Transport::Stdio, "", "", "C:\\Orca\\snapmaker-orca.exe");
    REQUIRE(claude_stdio.find("--mcp-stdio") != std::string::npos);

    const auto hdrs = bridge_headers(
        json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", {{"name", "plate_slice"}}}}, "2025-11-25");
    REQUIRE(hdrs.at("MCP-Protocol-Version") == "2025-11-25");
    REQUIRE(hdrs.at("Mcp-Method") == "tools/call");
    REQUIRE(hdrs.at("Mcp-Name") == "plate_slice");
}

TEST_CASE("McpProtocol image content, McpJournal redaction/export, and McpReplay execution", "[automation][McpJournal][McpReplay]")
{
    const ToolResult img_res = ToolResult::ok_with_image({{"width", 10}, {"height", 10}}, "image/png", "AQIDBA==");
    const json       rpc_res = McpProtocol::result_to_json(img_res);
    REQUIRE_FALSE(rpc_res.at("isError").get<bool>());
    REQUIRE(rpc_res.at("content").size() == 2);
    REQUIRE(rpc_res.at("content")[0].at("type") == "text");
    REQUIRE(rpc_res.at("content")[1].at("type") == "image");
    REQUIRE(rpc_res.at("content")[1].at("mimeType") == "image/png");
    REQUIRE(rpc_res.at("content")[1].at("data") == "AQIDBA==");

    CommandCatalog cat;
    NativeCommand  ping;
    ping.key         = "ping_tool";
    ping.title       = "Ping";
    ping.group       = "App";
    ping.description = "Ping test tool";
    ping.listed      = true;
    ping.guard       = CommandGuard::Inspect;
    ping.input_schema = json{{"type", "object"}, {"additionalProperties", true}};
    ping.run          = [](const json& args, ToolContext&) { return ToolResult::ok({{"echo", args.value("msg", std::string{"ok"})}}); };
    cat.add(ping);

    NativeCommand fail_cmd;
    fail_cmd.key         = "fail_tool";
    fail_cmd.title       = "Fail";
    fail_cmd.group       = "App";
    fail_cmd.description = "Failing test tool";
    fail_cmd.listed      = true;
    fail_cmd.guard       = CommandGuard::Inspect;
    fail_cmd.run         = [](const json&, ToolContext&) { return ToolResult::error("boom", {{"code", "boom"}}); };
    cat.add(fail_cmd);
    cat.seal();

    MockUiDispatcher ui_disp;
    UiInvoker        invoker(ui_disp);
    JobRegistry      jobs;
    ActivityLog      activity;
    McpJournal       journal;
    McpCore          core(cat, invoker, jobs, &activity, std::chrono::seconds(2), &journal);

    REQUIRE_FALSE(core.call("ping_tool", {{"msg", "hi"}, {"token", "secret123"}}, {"agent", "test", {}}).is_error);
    REQUIRE(core.call("fail_tool", json::object(), {"agent", "test", {}}).is_error);
    REQUIRE(journal.size() == 2);

    const json jentries = journal.entries_json();
    REQUIRE(jentries[0].at("args").at("token") == "***");
    REQUIRE(jentries[1].at("is_error").get<bool>());

    const json exported = journal.export_replay_json();
    REQUIRE(exported.at("steps").size() == 2);
    REQUIRE(exported.at("steps")[1].at("expect_error").get<bool>());

    const ReplayReport pass_report = run_replay(core, exported, {"replay", "test", {}});
    REQUIRE(pass_report.total == 2);
    REQUIRE(pass_report.passed == 2);
    REQUIRE(pass_report.failed == 0);

    const json bad_spec{
        {"stop_on_error", true},
        {"steps",
         json::array({
             {{"tool", "fail_tool"}, {"args", json::object()}, {"expect_error", false}},
             {{"tool", "ping_tool"}, {"args", json::object()}},
         })},
    };
    const ReplayReport stop_report = run_replay(core, bad_spec, {"replay", "test", {}});
    REQUIRE(stop_report.failed == 1);
    REQUIRE(stop_report.steps.size() == 1);

    journal.clear();
    REQUIRE(journal.size() == 0);
}

TEST_CASE("McpCore mutate observer fires only on successful Mutate calls", "[mcp][protocol]")
{
    MockUiDispatcher dispatcher;
    UiInvoker        invoker(dispatcher);
    JobRegistry      jobs;
    CommandCatalog   cat;

    NativeCommand inspect_cmd;
    inspect_cmd.key   = "inspect_op";
    inspect_cmd.group = "App";
    inspect_cmd.guard = CommandGuard::Inspect;
    inspect_cmd.run   = [](const json&, ToolContext&) { return ToolResult::ok({{"ok", true}}); };
    cat.add(std::move(inspect_cmd));

    NativeCommand mutate_ok_cmd;
    mutate_ok_cmd.key   = "mutate_ok";
    mutate_ok_cmd.group = "Objects";
    mutate_ok_cmd.guard = CommandGuard::Mutate;
    mutate_ok_cmd.run   = [](const json&, ToolContext&) { return ToolResult::ok({{"ok", true}}); };
    cat.add(std::move(mutate_ok_cmd));

    NativeCommand mutate_err_cmd;
    mutate_err_cmd.key   = "mutate_err";
    mutate_err_cmd.group = "Objects";
    mutate_err_cmd.guard = CommandGuard::Mutate;
    mutate_err_cmd.run   = [](const json&, ToolContext&) { return ToolResult::error("boom", {{"code", "failed"}}); };
    cat.add(std::move(mutate_err_cmd));
    cat.seal();

    McpCore core(cat, invoker, jobs);
    std::mutex               mu;
    std::vector<std::string> observed;
    core.set_mutate_observer([&](const std::string& tool, const CallOrigin& origin) {
        std::lock_guard<std::mutex> lock(mu);
        observed.push_back(tool + "@" + origin.source);
    });

    REQUIRE_FALSE(core.call("inspect_op", json::object(), {"agent", "c", {}}).is_error);
    REQUIRE(core.call("mutate_err", json::object(), {"agent", "c", {}}).is_error);
    REQUIRE_FALSE(core.call("mutate_ok", json::object(), {"plugin", "demo", {}}).is_error);
    REQUIRE(core.drain(std::chrono::seconds(2)));

    std::lock_guard<std::mutex> lock(mu);
    REQUIRE(observed.size() == 1);
    REQUIRE(observed[0] == "mutate_ok@plugin");
}

TEST_CASE("McpCore records ai_assistant builtin origin into ActivityLog and McpJournal", "[mcp][protocol]")
{
    MockUiDispatcher dispatcher;
    UiInvoker        invoker(dispatcher);
    JobRegistry      jobs;
    ActivityLog      activity;
    McpJournal       journal;
    CommandCatalog   cat;

    NativeCommand text_cmd;
    text_cmd.key   = "object_text";
    text_cmd.group = "Objects";
    text_cmd.guard = CommandGuard::Mutate;
    text_cmd.run   = [](const json& args, ToolContext&) {
        return ToolResult::ok({{"text", args.value("text", "")}, {"preview", args.value("preview", false)}});
    };
    cat.add(std::move(text_cmd));
    cat.seal();

    McpCore core(cat, invoker, jobs, &activity, std::chrono::seconds(2), &journal);
    const auto res = core.call("object_text", {{"text", "hello"}, {"preview", true}}, {"ai_assistant", "builtin", {}});
    REQUIRE_FALSE(res.is_error);
    REQUIRE(core.drain(std::chrono::seconds(2)));

    const auto entries = activity.entries();
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].source == "ai_assistant");
    CHECK(entries[0].client == "builtin");
    CHECK(entries[0].tool == "object_text");
    CHECK(entries[0].status == "ok");

    const json jentries = journal.entries_json();
    REQUIRE(jentries.size() == 1);
    CHECK(jentries[0].at("source") == "ai_assistant");
    CHECK(jentries[0].at("client") == "builtin");
    CHECK(jentries[0].at("tool") == "object_text");
}
