#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r_automation/JobRegistry.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpEndpoint.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Operations/PreferenceOps.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>
#include <wx/glcanvas.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::vector<std::string> log_tail(std::istream& in, const std::string& min_level, std::size_t lines)
{
    static const std::vector<std::string> levels{"trace", "debug", "info", "warning", "error", "fatal"};
    const auto                            level_of = [](const std::string& line) {
        for (std::size_t i = 0; i < levels.size(); ++i) {
            const std::string field = "[" + levels[i] + "]\t";
            if (line.compare(0, field.size(), field) == 0)
                return static_cast<int>(i);
        }
        return -1;
    };
    const auto min_it = std::find(levels.begin(), levels.end(), min_level);
    const int  min    = min_it != levels.end() ? static_cast<int>(min_it - levels.begin()) : 0;

    std::deque<std::vector<std::string>> entries;
    std::size_t                          held    = 0;
    bool                                 keeping = (min == 0);
    std::string                          line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (const int level = level_of(line); level >= 0) {
            keeping = (level >= min);
            if (keeping)
                entries.emplace_back();
        } else if (keeping && entries.empty()) {
            entries.emplace_back();
        }
        if (!keeping)
            continue;
        entries.back().push_back(std::move(line));
        ++held;
        while (held > lines && entries.size() > 1) {
            held -= entries.front().size();
            entries.pop_front();
        }
    }

    std::vector<std::string> out;
    out.reserve(std::min(held, lines));
    for (const auto& entry : entries) {
        for (const std::string& l : entry) {
            if (out.size() == lines)
                return out;
            out.push_back(l);
        }
    }
    return out;
}

std::string normalize_log_path(const boost::filesystem::path& p)
{
    return p.string();
}

} // namespace

void register_app_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand state_cmd;

    state_cmd.key         = "app_state";
    state_cmd.title       = "Inspect application state";

    state_cmd.group       = "App";
    state_cmd.description = "Inspect current Snapmaker Orca version, data_dir, project name, plate counts, object count, "
                            "slicing busy state, and MCP endpoint info.";
    state_cmd.listed      = true;
    state_cmd.read_only   = true;
    state_cmd.idempotent  = true;
    state_cmd.guard       = Automation::CommandGuard::Inspect;
    state_cmd.run = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            GUI_App& app    = wxGetApp();
            Plater*  plater = app.plater();

            out["version"]  = SLIC3R_VERSION;
            out["data_dir"] = data_dir();
            if (McpEndpoint* ep = app.mcp_endpoint())
                out["mcp"] = ep->describe();
            if (AutomationRuntime* rt = app.automation_runtime()) {
                out["running_jobs"]      = rt->jobs().running_count();
                out["dialogs"]           = rt->modals().snapshot();
                out["auto_answer_rules"] = rt->modals().rules_json();
            }

            if (plater != nullptr) {
                PartPlateList& ppl = plater->get_partplate_list();
                out["project_name"]  = std::string(plater->get_project_filename().ToUTF8().data());
                out["object_count"]  = plater->model().objects.size();
                out["plate_count"]   = ppl.get_plate_count();
                out["current_plate"] = ppl.get_curr_plate_index();
                out["is_slicing"]    = plater->is_background_process_slicing() || plater->is_background_process_update_scheduled();
                out["worker_idle"]   = plater->get_ui_job_worker().is_idle();
                json notes = json::array();
                if (const NotificationManager* nm = plater->get_notification_manager()) {
                    for (const NotificationSummary& n : nm->summaries()) {
                        json item{
                            {"type", n.type},
                            {"level", n.level},
                            {"level_name", n.level_name},
                            {"text", n.text},
                            {"gray", n.gray},
                        };
                        if (!n.ori_text.empty())
                            item["ori_text"] = n.ori_text;
                        if (!n.source_key.empty())
                            item["source_key"] = n.source_key;
                        notes.push_back(std::move(item));
                    }
                }
                out["notifications"] = std::move(notes);
            } else {
                out["plater_ready"] = false;
                out["notifications"] = json::array();
            }
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(state_cmd));

    Automation::NativeCommand wait_cmd;
    wait_cmd.key         = "app_wait";
    wait_cmd.title       = "Wait for background job or idle";
    wait_cmd.group       = "App";
    wait_cmd.description = "Wait for a background MCP `job` id (when `for=\"job\"`) or until slicing/UI worker becomes idle "
                           "(when `for=\"idle\"`).";
    wait_cmd.listed      = true;
    wait_cmd.read_only   = true;
    wait_cmd.guard       = Automation::CommandGuard::Recover;
    wait_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"for"})},
        {"properties",
         {
             {"for", {{"type", "string"}, {"enum", json::array({"job", "idle"})}, {"description", "Wait target: 'job' or 'idle'."}}},
             {"job", {{"type", "string"}, {"description", "Job ID returned by an earlier background call when for='job'."}}},
             {"timeout_s", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 600}, {"description", "Maximum seconds to wait. Default 30."}}},
         }},
    };
    wait_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string target    = args.at("for").get<std::string>();
        const double      timeout_s = args.value("timeout_s", 30.0);
        const auto        timeout   = std::chrono::milliseconds(static_cast<long long>(timeout_s * 1000.0));

        if (target == "job") {
            const std::string job_id = args.value("job", std::string{});
            if (job_id.empty())
                return Automation::ToolResult::error("app_wait with for='job' requires 'job'", {{"code", "invalid_arguments"}});
            AutomationRuntime* rt = wxGetApp().automation_runtime();
            if (rt == nullptr)
                return Automation::ToolResult::error("Automation runtime is not active");
            const auto rec = rt->jobs().wait_for(job_id, timeout);
            if (!rec)
                return Automation::ToolResult::error("Unknown or expired job: " + job_id, {{"code", "unknown_job"}});
            if (rec->status == Automation::JobStatus::Working || rec->status == Automation::JobStatus::InputRequired) {
                return Automation::ToolResult::ok({{"status", Automation::job_status_name(rec->status)}, {"job", rec->id}});
            }
            return rec->result;
        }

        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            bool idle = true;
            ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
                if (Plater* plater = wxGetApp().plater()) {
                    const bool slicing = plater->is_background_process_slicing() || plater->is_background_process_update_scheduled();
                    const bool worker  = !plater->get_ui_job_worker().is_idle();
                    idle               = !slicing && !worker;
                }
            });
            if (idle)
                return Automation::ToolResult::ok({{"idle", true}});
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return Automation::ToolResult::ok({{"idle", false}, {"timed_out", true}});
    };
    catalog.add(std::move(wait_cmd));

    Automation::NativeCommand cancel_cmd;
    cancel_cmd.key         = "job_cancel";
    cancel_cmd.title       = "Cancel a background job";
    cancel_cmd.group       = "App";
    cancel_cmd.description = "Request cancellation of a running MCP background `job` id.";
    cancel_cmd.listed      = true;
    cancel_cmd.guard       = Automation::CommandGuard::Recover;
    cancel_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"job"})},
        {"properties",
         {
             {"job", {{"type", "string"}, {"minLength", 1}, {"description", "Running job ID to cancel."}}},
         }},
    };
    cancel_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string  job_id = args.at("job").get<std::string>();
        AutomationRuntime* rt     = wxGetApp().automation_runtime();
        if (rt == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");
        const bool requested = rt->jobs().cancel(job_id);
        return Automation::ToolResult::ok({{"job", job_id}, {"cancel_requested", requested}});
    };
    catalog.add(std::move(cancel_cmd));

    Automation::NativeCommand undo_cmd;
    undo_cmd.key         = "undo";
    undo_cmd.title       = "Undo last project action";
    undo_cmd.group       = "App";
    undo_cmd.description = "Undo the most recent undoable operation(s) on the active project.";
    undo_cmd.listed      = true;
    undo_cmd.guard       = Automation::CommandGuard::Mutate;
    undo_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 20}, {"description", "Number of undo steps. Default 1."}}}}},
    };
    undo_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int steps = args.value("steps", 1);
        int       done  = 0;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Main window plater is not available", {{"code", "no_plater"}});
            if (!plater->can_undo())
                throw Automation::ToolFailure("Nothing to undo", {{"code", "cannot_undo"}});
            while (done < steps && plater->can_undo()) {
                plater->undo();
                ++done;
            }
        });
        return Automation::ToolResult::ok({{"undone", done}});
    };
    catalog.add(std::move(undo_cmd));

    Automation::NativeCommand redo_cmd;
    redo_cmd.key         = "redo";
    redo_cmd.title       = "Redo undone project action";
    redo_cmd.group       = "App";
    redo_cmd.description = "Redo previously undone operation(s) on the active project.";
    redo_cmd.listed      = true;
    redo_cmd.guard       = Automation::CommandGuard::Mutate;
    redo_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 20}, {"description", "Number of redo steps. Default 1."}}}}},
    };
    redo_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int steps = args.value("steps", 1);
        int       done  = 0;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Main window plater is not available", {{"code", "no_plater"}});
            if (!plater->can_redo())
                throw Automation::ToolFailure("Nothing to redo", {{"code", "cannot_redo"}});
            while (done < steps && plater->can_redo()) {
                plater->redo();
                ++done;
            }
        });
        return Automation::ToolResult::ok({{"redone", done}});
    };
    catalog.add(std::move(redo_cmd));

    Automation::NativeCommand log_cmd;
    log_cmd.key         = "app_log";
    log_cmd.title       = "Read application log or activity log";
    log_cmd.group       = "App";
    log_cmd.description = "Read the tail of Snapmaker Orca's current C++ log file (source=\"app\", default), optionally filtered by severity level, or return recent automation ActivityLog records (source=\"activity\").";
    log_cmd.listed      = true;
    log_cmd.read_only   = true;
    log_cmd.idempotent  = true;
    log_cmd.guard       = Automation::CommandGuard::Inspect;
    log_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"source", {{"type", "string"}, {"enum", json::array({"app", "activity"})}, {"description", "Log source: \"app\" (C++ log file, default) or \"activity\" (automation ActivityLog)."}}},
             {"lines", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2000}, {"description", "Maximum lines from app log (whole entries) or records from activity log. Default 50."}}},
             {"level", {{"type", "string"}, {"enum", json::array({"trace", "debug", "info", "warning", "error", "fatal"})}, {"description", "Minimum severity level for source=\"app\". Default \"trace\"."}}},
             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2000}, {"description", "Alias for lines (used with activity log compatibility)."}}},
         }},
    };
    log_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        std::string source = args.value("source", std::string{});
        if (source.empty())
            source = (args.contains("limit") && !args.contains("lines") && !args.contains("level")) ? "activity" : "app";

        if (source == "activity") {
            AutomationRuntime* rt = wxGetApp().automation_runtime();
            if (rt == nullptr)
                return Automation::ToolResult::error("Automation runtime is not active");
            const std::size_t limit = args.contains("lines") ? args["lines"].get<std::size_t>() : args.value("limit", std::size_t{50});
            const auto        all   = rt->activity().entries();
            const std::size_t start = all.size() > limit ? (all.size() - limit) : 0;
            json              items = json::array();
            for (std::size_t i = start; i < all.size(); ++i) {
                const auto& e = all[i];
                items.push_back(json{
                    {"id", e.id},
                    {"timestamp", e.timestamp},
                    {"source", e.source},
                    {"client", e.client},
                    {"tool", e.tool},
                    {"status", e.status},
                    {"duration_ms", e.duration_ms},
                    {"summary", e.summary},
                });
            }
            return Automation::ToolResult::ok({{"source", "activity"}, {"count", items.size()}, {"entries", std::move(items)}});
        }

        const boost::filesystem::path file = get_log_file_name();
        if (file.empty())
            return Automation::ToolResult::error("No log file is open", {{"code", "no_log_file"}});
        flush_logs();
        const std::string level = args.value("level", std::string{"trace"});
        const std::size_t lines = args.contains("lines") ? args["lines"].get<std::size_t>() : args.value("limit", std::size_t{50});
        const std::string file_u8 = normalize_log_path(file);
        boost::nowide::ifstream in(file_u8.c_str());
        if (!in.is_open())
            return Automation::ToolResult::error("Failed to open log file: " + file_u8, {{"code", "log_open_failed"}});
        const std::vector<std::string> tail = log_tail(in, level, lines);
        return Automation::ToolResult::ok({
            {"source", "app"},
            {"file", file_u8},
            {"level", level},
            {"count", tail.size()},
            {"lines", json(tail)},
        });
    };
    catalog.add(std::move(log_cmd));

    Automation::NativeCommand set_log_cmd;
    set_log_cmd.key         = "app_set_log_level";
    set_log_cmd.title       = "Set application log level";
    set_log_cmd.group       = "App";
    set_log_cmd.description = "Dynamically adjust Boost.Log minimum severity level for the running Snapmaker Orca process.";
    set_log_cmd.listed      = true;
    set_log_cmd.idempotent  = true;
    set_log_cmd.guard       = Automation::CommandGuard::Mutate;
    set_log_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"level"})},
        {"properties",
         {{"level", {{"type", "string"}, {"enum", json::array({"fatal", "error", "warning", "info", "debug", "trace"})}, {"description", "Target Boost.Log severity threshold."}}}}},
    };
    set_log_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        const std::string target = args.at("level").get<std::string>();
        const std::string prev   = get_string_logging_level(get_logging_level());
        const unsigned    lvl    = level_string_to_boost(target);
        set_logging_level(lvl);
        const std::string current = get_string_logging_level(get_logging_level());
        return Automation::ToolResult::ok({
            {"previous_level", prev},
            {"level", current},
            {"numeric_level", lvl},
        });
    };
    catalog.add(std::move(set_log_cmd));

    Automation::NativeCommand pref_get_cmd;
    pref_get_cmd.key         = "preferences_get";
    pref_get_cmd.title       = "Read application preferences";
    pref_get_cmd.group       = "App";
    pref_get_cmd.description = "Read keys from an AppConfig preferences section (default 'app'). Secret values (tokens/passwords) are masked.";
    pref_get_cmd.listed      = true;
    pref_get_cmd.read_only   = true;
    pref_get_cmd.idempotent  = true;
    pref_get_cmd.guard       = Automation::CommandGuard::Inspect;
    pref_get_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"section", {{"type", "string"}, {"description", "AppConfig section name. Default 'app'."}}},
             {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Optional list of keys. Omit to list the section."}}},
         }},
    };
    pref_get_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string        sec = args.value("section", std::string{"app"});
        std::vector<std::string> keys;
        if (args.contains("keys") && args["keys"].is_array()) {
            for (const auto& k : args["keys"]) {
                if (k.is_string() && !k.get<std::string>().empty())
                    keys.push_back(k.get<std::string>());
            }
        }
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::get_preferences(sec, keys);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json values = json::object();
            for (const auto& [k, v] : res.value().values)
                values[k] = v;
            out = json{{"section", res.value().section}, {"values", std::move(values)}, {"missing", res.value().missing}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(pref_get_cmd));

    Automation::NativeCommand pref_set_cmd;
    pref_set_cmd.key         = "preferences_set";
    pref_set_cmd.title       = "Update application preferences";
    pref_set_cmd.group       = "App";
    pref_set_cmd.description = "Update keys in an AppConfig preferences section (default 'app') and persist them. Sensitive credential keys are protected.";
    pref_set_cmd.listed      = true;
    pref_set_cmd.guard       = Automation::CommandGuard::Mutate;
    pref_set_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"values"})},
        {"properties",
         {
             {"section", {{"type", "string"}, {"description", "AppConfig section name. Default 'app'."}}},
             {"values",
              {{"type", "object"},
               {"additionalProperties", true},
               {"description", "Object mapping preference keys to string, number, or boolean values."}}},
         }},
    };
    pref_set_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string sec = args.value("section", std::string{"app"});
        const auto&       obj = args.at("values");
        if (!obj.is_object() || obj.empty())
            return Automation::ToolResult::error("'values' must be a non-empty object", {{"code", "invalid_arguments"}});
        std::vector<std::pair<std::string, std::string>> pairs;
        for (const auto& [k, v] : obj.items()) {
            if (v.is_string())
                pairs.emplace_back(k, v.get<std::string>());
            else if (v.is_boolean())
                pairs.emplace_back(k, v.get<bool>() ? "true" : "false");
            else if (v.is_number())
                pairs.emplace_back(k, v.dump());
            else
                return Automation::ToolResult::error("Preference value for '" + k + "' must be string, number, or boolean",
                                                     {{"code", "invalid_arguments"}});
        }
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::set_preferences(sec, pairs);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json values = json::object();
            for (const auto& [k, v] : res.value().values)
                values[k] = v;
            out = json{{"section", res.value().section}, {"applied", res.value().applied}, {"values", std::move(values)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(pref_set_cmd));

    Automation::NativeCommand bench_cmd;
    bench_cmd.key         = "app_benchmark_3d_scene";
    bench_cmd.title       = "Benchmark 3D viewport rendering throughput";
    bench_cmd.group       = "App";
    bench_cmd.description = "Render N frames on the active 3D OpenGL canvas (optionally orbiting the camera and restoring it afterwards) and report FPS and frame latency statistics.";
    bench_cmd.listed      = true;
    bench_cmd.idempotent  = true;
    bench_cmd.guard       = Automation::CommandGuard::Inspect;
    bench_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"frames", {{"type", "integer"}, {"minimum", 5}, {"maximum", 300}, {"description", "Number of rendered frames. Default 30."}}},
             {"orbit", {{"type", "boolean"}, {"description", "Slightly orbit camera across frames to exercise full redraw. Default true."}}},
         }},
    };
    bench_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const int  frames = std::clamp(args.value("frames", 30), 5, 300);
        const bool orbit  = args.value("orbit", true);

        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                throw Automation::ToolFailure("Main window plater is not available", {{"code", "no_plater"}});
            GLCanvas3D* canvas = plater->get_current_canvas3D();
            if (canvas == nullptr || !canvas->is_initialized())
                throw Automation::ToolFailure("Active 3D canvas is not initialized", {{"code", "canvas_not_ready"}});

            Camera&             cam      = plater->get_camera();
            const Camera        orig_cam = cam;
            const double        step_rad = (2.0 * 3.14159265358979323846) / static_cast<double>(frames);
            std::vector<double> frame_ms;
            frame_ms.reserve(static_cast<std::size_t>(frames));

            const auto total_t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < frames; ++i) {
                if (orbit)
                    cam.rotate_on_sphere(step_rad, 0.0, true);
                const auto f0 = std::chrono::steady_clock::now();
                canvas->set_as_dirty();
                canvas->render();
                const auto f1 = std::chrono::steady_clock::now();
                frame_ms.push_back(std::chrono::duration<double, std::milli>(f1 - f0).count());
            }
            const auto   total_t1 = std::chrono::steady_clock::now();
            const double total_ms = std::chrono::duration<double, std::milli>(total_t1 - total_t0).count();

            cam = orig_cam;
            canvas->set_as_dirty();
            canvas->render();

            std::sort(frame_ms.begin(), frame_ms.end());
            const double sum_ms = std::accumulate(frame_ms.begin(), frame_ms.end(), 0.0);
            const double avg_ms = sum_ms / static_cast<double>(frames);
            const double min_ms = frame_ms.front();
            const double max_ms = frame_ms.back();
            const double p95_ms = frame_ms[std::min(frame_ms.size() - 1, static_cast<std::size_t>(std::floor(0.95 * frames)))];
            const double fps    = total_ms > 0.0 ? (1000.0 * frames / total_ms) : 0.0;

            std::size_t tri_count = 0;
            for (const ModelObject* mo : plater->model().objects) {
                if (mo != nullptr)
                    tri_count += mo->raw_mesh().facets_count() * std::max<std::size_t>(1, mo->instances.size());
            }
            const wxSize csz = canvas->get_wxglcanvas() ? canvas->get_wxglcanvas()->GetClientSize() : wxSize(0, 0);

            out = json{
                {"frames", frames},
                {"orbit", orbit},
                {"total_ms", total_ms},
                {"avg_ms", avg_ms},
                {"min_ms", min_ms},
                {"p95_ms", p95_ms},
                {"max_ms", max_ms},
                {"fps", fps},
                {"object_count", plater->model().objects.size()},
                {"triangle_count", tri_count},
                {"viewport", json::array({csz.x, csz.y})},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(bench_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
