#include "McpSetup.hpp"

#include <nlohmann/json.hpp>

namespace Slic3r { namespace Automation {

std::string agent_setup(Agent agent, Transport transport, const std::string& url, const std::string& token, const std::string& exe)
{
    using nlohmann::ordered_json;
    const bool        http   = transport == Transport::Http;
    const std::string bearer = "Bearer " + token;

    switch (agent) {
    case Agent::ClaudeCode:
        return http ? ("claude mcp add --transport http --scope user snapmaker-orca " + url + " --header \"Authorization: " + bearer + "\"")
                    : ("claude mcp add --scope user snapmaker-orca -- \"" + exe + "\" --mcp-stdio");
    case Agent::Codex:
        return std::string("[mcp_servers.snapmaker_orca]\n") +
               (http ? ("url = \"" + url + "\"\nhttp_headers = { \"Authorization\" = \"" + bearer + "\" }\n")
                     : ("command = " + ordered_json(exe).dump() + "\nargs = [\"--mcp-stdio\"]\n"));
    case Agent::OpenCode:
        return ordered_json{{"mcp", {{"snapmaker-orca",
                                      http ? ordered_json{{"type", "remote"}, {"url", url}, {"headers", {{"Authorization", bearer}}}}
                                           : ordered_json{{"type", "local"}, {"command", ordered_json::array({exe, "--mcp-stdio"})}}}}}}
            .dump(2);
    case Agent::OtherApps:
        return ordered_json{{"mcpServers", {{"snapmaker-orca",
                                             http ? ordered_json{{"type", "http"}, {"url", url}, {"headers", {{"Authorization", bearer}}}}
                                                  : ordered_json{{"command", exe}, {"args", ordered_json::array({"--mcp-stdio"})}}}}}}
            .dump(2);
    }
    return {};
}

}} // namespace Slic3r::Automation
