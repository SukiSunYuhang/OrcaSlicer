#pragma once

#include "CommandCatalog.hpp"
#include "CommandTypes.hpp"
#include "McpOptions.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace Automation {

struct ServerInfo
{
    std::string name    = kServerName;
    std::string title   = kServerTitle;
    std::string version;
    std::string instructions;
};

struct PostRequest
{
    std::string body;
    std::string protocol_version; // MCP-Protocol-Version
    std::string method_header;    // Mcp-Method
    std::string name_header;      // Mcp-Name
};

struct PostReply
{
    int         status = 200;
    std::string body;
};

using RefusedCall = std::function<void(const std::string& tool, const CallOrigin& origin, const ToolResult& error)>;

class McpProtocol
{
public:
    McpProtocol(const CommandCatalog& catalog, ToolCaller& caller, ServerInfo info);

    PostReply handle_post(const PostRequest& request);
    void      set_on_refused(RefusedCall on_refused) { m_on_refused = std::move(on_refused); }

    static nlohmann::json tool_to_json(const NativeCommand& command);
    static nlohmann::json result_to_json(const ToolResult& result);

private:
    PostReply      handle_legacy(const nlohmann::json& message, const PostRequest& request);
    PostReply      handle_modern(const nlohmann::json& message, const std::string& version, const PostRequest& request);
    nlohmann::json call_tool(const nlohmann::json& message, const std::string& client, bool& unknown_tool, std::string& unknown_name);
    nlohmann::json tools_list() const;
    void           client_seen(const nlohmann::json& params);
    std::string    client_label() const;

    const CommandCatalog& m_catalog;
    ToolCaller&           m_caller;
    ServerInfo            m_info;
    RefusedCall           m_on_refused;
    mutable std::mutex    m_clients_mutex;
    std::set<std::string> m_clients;
};

std::string decode_header_value(const std::string& value);
std::string default_server_instructions();

}} // namespace Slic3r::Automation
