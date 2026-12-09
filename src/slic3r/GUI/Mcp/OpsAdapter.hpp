#pragma once

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"

#include <nlohmann/json.hpp>

namespace Slic3r { namespace GUI { namespace Mcp {

inline nlohmann::json refusal_details(const Ops::Refusal& refusal)
{
    nlohmann::json details{{"code", refusal.code ? refusal.code : "failed"}};
    if (!refusal.names.empty())
        details["candidates"] = refusal.names;
    return details;
}

inline Automation::ToolFailure refusal_to_failure(const Ops::Refusal& refusal)
{
    return Automation::ToolFailure(refusal.english(), refusal_details(refusal));
}

inline Automation::ToolResult refusal_to_result(const Ops::Refusal& refusal)
{
    return Automation::ToolResult::error(refusal.english(), refusal_details(refusal));
}

}}} // namespace Slic3r::GUI::Mcp
