#include "McpReplay.hpp"

#include <chrono>
#include <utility>

namespace Slic3r { namespace Automation {

nlohmann::json ReplayReport::to_json() const
{
    nlohmann::json step_arr = nlohmann::json::array();
    for (const ReplayStepResult& s : steps) {
        nlohmann::json item{
            {"index", s.index},
            {"tool", s.tool},
            {"ok", s.ok},
            {"expected_error", s.expected_error},
            {"actual_error", s.actual_error},
            {"duration_ms", s.duration_ms},
        };
        if (!s.error.empty())
            item["error"] = s.error;
        if (!s.result.is_null() && !s.result.empty())
            item["result"] = s.result;
        step_arr.push_back(std::move(item));
    }
    return nlohmann::json{
        {"total", total},
        {"passed", passed},
        {"failed", failed},
        {"steps", std::move(step_arr)},
    };
}

ReplayReport run_replay(ToolCaller& caller, const nlohmann::json& spec, const CallOrigin& origin)
{
    ReplayReport report;
    if (!spec.is_object() || !spec.contains("steps") || !spec["steps"].is_array()) {
        ReplayStepResult err;
        err.index        = 0;
        err.actual_error = true;
        err.error        = "Replay spec must be an object with a 'steps' array";
        report.total     = 1;
        report.failed    = 1;
        report.steps.push_back(std::move(err));
        return report;
    }

    const bool  stop_on_error = spec.value("stop_on_error", true);
    const auto& steps_arr     = spec["steps"];
    report.total              = steps_arr.size();

    for (std::size_t i = 0; i < steps_arr.size(); ++i) {
        const auto& step = steps_arr[i];
        ReplayStepResult item;
        item.index = i;

        if (!step.is_object() || !step.contains("tool") || !step["tool"].is_string() || step["tool"].get<std::string>().empty()) {
            item.actual_error = true;
            item.error        = "Each replay step must provide a non-empty string 'tool'";
            ++report.failed;
            report.steps.push_back(std::move(item));
            if (stop_on_error)
                break;
            continue;
        }

        item.tool           = step["tool"].get<std::string>();
        item.expected_error = step.value("expect_error", false);
        nlohmann::json args = step.contains("args") && step["args"].is_object() ? step["args"] : nlohmann::json::object();

        const auto started  = std::chrono::steady_clock::now();
        ToolResult res      = caller.call(item.tool, args, origin);
        item.duration_ms    = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        item.actual_error   = res.is_error;
        item.result         = res.data;
        item.ok             = (item.actual_error == item.expected_error);
        if (res.is_error)
            item.error = res.message;

        if (item.ok)
            ++report.passed;
        else
            ++report.failed;

        const bool failed_step = !item.ok;
        report.steps.push_back(std::move(item));
        if (failed_step && stop_on_error)
            break;
    }

    return report;
}

}} // namespace Slic3r::Automation
