#pragma once

#include "CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r { namespace Automation {

struct ReplayStepResult
{
    std::size_t    index          = 0;
    std::string    tool;
    bool           ok             = false;
    bool           expected_error = false;
    bool           actual_error   = false;
    std::int64_t   duration_ms    = 0;
    std::string    error;
    nlohmann::json result = nlohmann::json::object();
};

struct ReplayReport
{
    std::size_t                   total  = 0;
    std::size_t                   passed = 0;
    std::size_t                   failed = 0;
    std::vector<ReplayStepResult> steps;

    nlohmann::json to_json() const;
};

ReplayReport run_replay(ToolCaller& caller, const nlohmann::json& spec, const CallOrigin& origin);

}} // namespace Slic3r::Automation
