#include "McpProtocol.hpp"

#include "McpArguments.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <utility>

namespace Slic3r { namespace Automation {

using nlohmann::json;

namespace {

constexpr int kParseError     = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams  = -32602;
constexpr int kHeaderMismatch = -32020;
constexpr int kUnsupportedVer = -32022;

constexpr const char* kMetaVersion = "io.modelcontextprotocol/protocolVersion";
constexpr const char* kMetaServer  = "io.modelcontextprotocol/serverInfo";
constexpr int         kListTtlMs   = 300000;

json error_body(const json& id, int code, const std::string& message, json data = json())
{
    json err{{"code", code}, {"message", message}};
    if (!data.is_null())
        err["data"] = std::move(data);
    return json{{"jsonrpc", "2.0"}, {"id", id.is_null() ? json(nullptr) : id}, {"error", std::move(err)}};
}

json result_body(const json& id, json result)
{
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

std::string base64_decode(const std::string& in)
{
    static const std::array<int, 256> kTable = [] {
        std::array<int, 256> t{};
        t.fill(-1);
        const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i)
            t[static_cast<unsigned char>(chars[i])] = i;
        return t;
    }();

    std::string out;
    int         val  = 0;
    int         valb = -8;
    for (unsigned char c : in) {
        if (c == '=')
            break;
        const int d = kTable[c];
        if (d == -1)
            continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

json supported_versions_json()
{
    json arr = json::array();
    arr.push_back(kModernVersion);
    for (const auto& v : legacy_versions())
        arr.push_back(v);
    return arr;
}

bool is_supported_legacy(const std::string& v)
{
    const auto& list = legacy_versions();
    return std::find(list.begin(), list.end(), v) != list.end();
}

std::string negotiate_legacy_version(const std::string& requested)
{
    if (is_supported_legacy(requested))
        return requested;
    return legacy_versions().front();
}

} // namespace

std::string decode_header_value(const std::string& value)
{
    // Support RFC-style sentinel "=?UTF-8?B?<base64>?=" or "=?base64?... ?="
    if (value.size() >= 6 && value.rfind("=?", 0) == 0 && value.substr(value.size() - 2) == "?=") {
        const std::size_t q1 = value.find('?', 2);
        if (q1 != std::string::npos) {
            const std::size_t q2 = value.find('?', q1 + 1);
            if (q2 != std::string::npos) {
                std::string enc = value.substr(q1 + 1, q2 - q1 - 1);
                for (auto& c : enc)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (enc == "b" || enc == "base64")
                    return base64_decode(value.substr(q2 + 1, value.size() - q2 - 3));
            }
            if (value.rfind("=?base64?", 0) == 0)
                return base64_decode(value.substr(9, value.size() - 11));
        }
    }
    return value;
}

std::string default_server_instructions()
{
    return "Snapmaker Orca MCP server controls a running Snapmaker Orca slicer instance. "
           "Only high-frequency tools appear in tools/list; call tool_list to discover all available tools and "
           "tool_describe to read full schemas and examples. "
           "Indices are 0-based. Paths must be absolute UTF-8 paths. "
           "If a mutating tool returns {status: \"running\", job}, do not re-run it; poll with app_wait.";
}

McpProtocol::McpProtocol(const CommandCatalog& catalog, ToolCaller& caller, ServerInfo info)
    : m_catalog(catalog), m_caller(caller), m_info(std::move(info))
{
    if (m_info.instructions.empty())
        m_info.instructions = default_server_instructions();
}

nlohmann::json McpProtocol::tool_to_json(const NativeCommand& def)
{
    json t{
        {"name", def.key},
        {"description", def.description},
        {"inputSchema", def.input_schema.is_object() ? def.input_schema : json{{"type", "object"}, {"properties", json::object()}}},
        {"annotations",
         {
             {"readOnlyHint", def.read_only},
             {"destructiveHint", def.destructive},
             {"idempotentHint", def.idempotent},
             {"openWorldHint", def.open_world},
         }},
    };
    if (!def.title.empty())
        t["title"] = def.title;
    return t;
}

nlohmann::json McpProtocol::result_to_json(const ToolResult& result)
{
    json payload = result.data.is_null() ? json::object() : result.data;
    if (result.is_error) {
        if (!payload.is_object())
            payload = json{{"details", payload}};
        payload["error"] = result.message.empty() ? "Tool call failed" : result.message;
    } else if (!result.message.empty() && payload.is_object() && !payload.contains("message")) {
        payload["message"] = result.message;
    }

    json content = json::array({json{{"type", "text"}, {"text", payload.dump()}}});
    for (const ImageContent& img : result.images) {
        if (img.base64_data.empty())
            continue;
        content.push_back(json{
            {"type", "image"},
            {"data", img.base64_data},
            {"mimeType", img.mime_type.empty() ? std::string("image/png") : img.mime_type},
        });
    }

    json out{
        {"content", std::move(content)},
        {"isError", result.is_error},
    };
    if (payload.is_object())
        out["structuredContent"] = std::move(payload);
    return out;
}

nlohmann::json McpProtocol::tools_list() const
{
    json arr = json::array();
    for (const NativeCommand& cmd : m_catalog.commands()) {
        if (cmd.listed)
            arr.push_back(tool_to_json(cmd));
    }
    return arr;
}

void McpProtocol::client_seen(const nlohmann::json& params)
{
    if (!params.is_object() || !params.contains("clientInfo") || !params["clientInfo"].is_object())
        return;
    const std::string name = params["clientInfo"].value("name", std::string{});
    if (name.empty())
        return;
    std::lock_guard<std::mutex> lock(m_clients_mutex);
    m_clients.insert(name);
}

std::string McpProtocol::client_label() const
{
    std::lock_guard<std::mutex> lock(m_clients_mutex);
    if (m_clients.size() == 1)
        return *m_clients.begin();
    return {};
}

nlohmann::json McpProtocol::call_tool(const nlohmann::json& message, const std::string& client, bool& unknown_tool,
                                      std::string& unknown_name)
{
    unknown_tool = false;
    unknown_name.clear();

    const json   params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();
    const std::string name = params.value("name", std::string{});
    json         args   = params.contains("arguments") ? params["arguments"] : json::object();
    if (args.is_null())
        args = json::object();

    const CallOrigin origin{"agent", client, message};
    const auto       cmd = m_catalog.lookup(name);
    if (!cmd) {
        unknown_tool = true;
        unknown_name = name;
        const ToolResult err = ToolResult::error(
            m_catalog.unknown_command(name, true),
            {{"code", "unknown_tool"}, {"did_you_mean", m_catalog.similar(name)}});
        if (m_on_refused) {
            try {
                m_on_refused(name, origin, err);
            } catch (...) {}
        }
        return result_to_json(err);
    }

    normalize_arguments(*cmd, args);
    if (const std::string err_msg = validate_arguments(*cmd, args); !err_msg.empty()) {
        const ToolResult err = ToolResult::error(err_msg, {{"code", "invalid_arguments"}});
        if (m_on_refused) {
            try {
                m_on_refused(name, origin, err);
            } catch (...) {}
        }
        return result_to_json(err);
    }

    return result_to_json(m_caller.call(name, args, origin));
}

PostReply McpProtocol::handle_modern(const nlohmann::json& message, const std::string& version, const PostRequest& request)
{
    const json        id     = message.contains("id") ? message["id"] : json(nullptr);
    const std::string method = message.value("method", std::string{});
    const json        params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();

    if (!version.empty() && version != kModernVersion) {
        return {200, error_body(id, kUnsupportedVer, "Unsupported protocol version: " + version,
                                {{"supportedVersions", supported_versions_json()}})
                         .dump()};
    }
    if (!request.method_header.empty() && request.method_header != method) {
        return {400, error_body(id, kHeaderMismatch, "Header mismatch: Mcp-Method does not match JSON-RPC method").dump()};
    }
    if (method == "tools/call" && !request.name_header.empty()) {
        const std::string decoded   = decode_header_value(request.name_header);
        const std::string body_name = params.value("name", std::string{});
        if (decoded != body_name)
            return {400, error_body(id, kHeaderMismatch, "Header mismatch: Mcp-Name does not match params.name").dump()};
    }

    if (method == "server/discover") {
        json res{
            {"supportedVersions", supported_versions_json()},
            {"capabilities", {{"tools", json::object()}}},
            {"_meta", {{kMetaServer, {{"name", m_info.name}, {"title", m_info.title}, {"version", m_info.version}}}}},
            {"instructions", m_info.instructions},
            {"ttlMs", kListTtlMs},
            {"cacheScope", "public"},
        };
        return {200, result_body(id, std::move(res)).dump()};
    }

    auto complete = [&](json r) {
        if (!r.contains("_meta"))
            r["_meta"] = json::object();
        r["_meta"][kMetaVersion] = kModernVersion;
        return r;
    };

    if (method == "ping")
        return {200, result_body(id, complete(json::object())).dump()};

    if (method == "tools/list") {
        return {200, result_body(id, complete({{"tools", tools_list()}, {"ttlMs", kListTtlMs}, {"cacheScope", "public"}})).dump()};
    }

    if (method == "tools/call") {
        bool        unknown = false;
        std::string unknown_name;
        json        res = call_tool(message, {}, unknown, unknown_name);
        return {200, result_body(id, complete(std::move(res))).dump()};
    }

    return {200, error_body(id, kMethodNotFound, "Method not found: " + method).dump()};
}

PostReply McpProtocol::handle_legacy(const nlohmann::json& message, const PostRequest& request)
{
    const json        id     = message.contains("id") ? message["id"] : json(nullptr);
    const std::string method = message.value("method", std::string{});
    const json        params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();

    if (!request.method_header.empty() && request.method_header != method) {
        return {400, error_body(id, kHeaderMismatch, "Header mismatch: Mcp-Method does not match JSON-RPC method").dump()};
    }

    if (method == "initialize") {
        client_seen(params);
        const std::string requested  = params.value("protocolVersion", std::string{});
        const std::string negotiated = negotiate_legacy_version(requested);
        json              server_info{{"name", m_info.name}, {"version", m_info.version}};
        if (!m_info.title.empty())
            server_info["title"] = m_info.title;
        return {200, result_body(id, {
                                         {"protocolVersion", negotiated},
                                         {"capabilities", {{"tools", {{"listChanged", false}}}}},
                                         {"serverInfo", std::move(server_info)},
                                         {"instructions", m_info.instructions},
                                     })
                         .dump()};
    }

    if (method == "ping")
        return {200, result_body(id, json::object()).dump()};

    if (method == "tools/list")
        return {200, result_body(id, {{"tools", tools_list()}}).dump()};

    if (method == "tools/call") {
        if (!request.name_header.empty()) {
            const std::string decoded   = decode_header_value(request.name_header);
            const std::string body_name = params.value("name", std::string{});
            if (decoded != body_name)
                return {400, error_body(id, kHeaderMismatch, "Header mismatch: Mcp-Name does not match params.name").dump()};
        }
        bool        unknown = false;
        std::string unknown_name;
        json        res = call_tool(message, client_label(), unknown, unknown_name);
        return {200, result_body(id, std::move(res)).dump()};
    }

    return {200, error_body(id, kMethodNotFound, "Method not found: " + method).dump()};
}

PostReply McpProtocol::handle_post(const PostRequest& request)
{
    const json message = json::parse(request.body, nullptr, false);
    if (message.is_discarded() || !message.is_object())
        return {200, error_body(nullptr, kParseError, "Parse error").dump()};

    if (message.value("jsonrpc", std::string{}) != "2.0")
        return {200, error_body(message.contains("id") ? message["id"] : json(nullptr), kInvalidRequest, "Invalid Request: jsonrpc must be 2.0").dump()};

    if (!message.contains("method") || !message["method"].is_string() || message["method"].get<std::string>().empty())
        return {200, error_body(message.contains("id") ? message["id"] : json(nullptr), kInvalidRequest, "Invalid Request: missing method").dump()};

    // Notifications carry no id -> 202 Accepted with empty body.
    if (!message.contains("id"))
        return {202, {}};

    const json&       id     = message["id"];
    const std::string method = message["method"].get<std::string>();
    const json        params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();

    if (message.contains("params") && !message["params"].is_object() && !message["params"].is_null())
        return {200, error_body(id, kInvalidParams, "params must be an object").dump()};

    const char* const text_key = (method == "resources/read") ? "uri" : (method == "tools/call" || method == "prompts/get") ? "name" : nullptr;
    if (text_key != nullptr && (!params.contains(text_key) || !params[text_key].is_string() || params[text_key].get<std::string>().empty()))
        return {200, error_body(id, kInvalidParams, std::string(text_key) + " must be a non-empty string").dump()};

    std::string meta_ver;
    if (params.contains("_meta") && params["_meta"].is_object() && params["_meta"].contains(kMetaVersion)
        && params["_meta"][kMetaVersion].is_string()) {
        meta_ver = params["_meta"][kMetaVersion].get<std::string>();
    }

    if (method == "server/discover" || !meta_ver.empty() || request.protocol_version == kModernVersion) {
        const std::string ver = !meta_ver.empty() ? meta_ver : request.protocol_version;
        return handle_modern(message, ver, request);
    }

    return handle_legacy(message, request);
}

}} // namespace Slic3r::Automation
