#pragma once

#include <string>

namespace Slic3r { namespace Automation {

enum class Agent
{
    ClaudeCode,
    Codex,
    OpenCode,
    OtherApps
};

enum class Transport
{
    Http,
    Stdio
};

std::string agent_setup(Agent agent, Transport transport, const std::string& url, const std::string& token, const std::string& exe);

}} // namespace Slic3r::Automation
