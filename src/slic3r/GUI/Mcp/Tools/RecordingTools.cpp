#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "libslic3r_automation/McpReplay.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/ScreenCapture.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <nlohmann/json.hpp>
#include <wx/dialog.h>

#include <atomic>
#include <fstream>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::atomic<bool> g_replay_in_progress{false};

wxWindow* resolve_capture_target(const std::string& target)
{
    if (target == "dialog") {
        if (AutomationRuntime* rt = wxGetApp().automation_runtime()) {
            if (wxDialog* top = rt->modals().top())
                return top;
        }
        return nullptr;
    }
    return wxGetApp().mainframe;
}

boost::filesystem::path rec_path_from_u8(const std::string& p)
{
#ifdef _WIN32
    return boost::filesystem::path(boost::nowide::widen(p));
#else
    return boost::filesystem::path(p);
#endif
}

} // namespace

void register_recording_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand shot_cmd;
    shot_cmd.key         = "window_screenshot";
    shot_cmd.title       = "Capture window screenshot";
    shot_cmd.group       = "Recording";
    shot_cmd.description = "Capture the main window or topmost modal dialog as PNG (optionally returning MCP image content and/or saving to disk).";
    shot_cmd.listed      = true;
    shot_cmd.read_only   = true;
    shot_cmd.idempotent  = true;
    shot_cmd.guard       = Automation::CommandGuard::Inspect;
    shot_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"target", {{"type", "string"}, {"enum", json::array({"main", "dialog"})}, {"description", "Capture target window. Default 'main'."}}},
             {"max_dim", {{"type", "integer"}, {"minimum", 64}, {"maximum", 4096}, {"description", "Scale longest edge down to max_dim pixels. Default 1280."}}},
             {"include_image", {{"type", "boolean"}, {"description", "Return base64 PNG image block in MCP content. Default true."}}},
             {"save_path", {{"type", "string"}, {"description", "Optional absolute .png file path to also save screenshot."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite save_path if it exists. Default false."}}},
         }},
    };
    shot_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string target        = args.value("target", std::string{"main"});
        const int         max_dim       = args.value("max_dim", 1280);
        const bool        include_image = args.value("include_image", true);
        const std::string save_path     = args.value("save_path", std::string{});
        const bool        overwrite     = args.value("overwrite", false);

        CapturedScreenshot cap;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            wxWindow* win = resolve_capture_target(target);
            if (win == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not open", {{"code", "window_not_found"}});
            std::string err;
            if (!capture_window_png(win, max_dim, cap, err))
                throw Automation::ToolFailure(err, {{"code", "capture_failed"}});
        });

        json payload{
            {"target", target},
            {"width", cap.width},
            {"height", cap.height},
            {"bytes", cap.bytes},
        };
        if (!save_path.empty()) {
            std::string err;
            if (!save_png_bytes(save_path, cap.raw_png, overwrite, err))
                return Automation::ToolResult::error(err, {{"code", "save_failed"}});
            payload["saved_path"] = save_path;
        }
        if (include_image)
            return Automation::ToolResult::ok_with_image(std::move(payload), "image/png", std::move(cap.png_base64));
        return Automation::ToolResult::ok(std::move(payload));
    };
    catalog.add(std::move(shot_cmd));

    Automation::NativeCommand save_shot_cmd;
    save_shot_cmd.key         = "window_save_screenshot";
    save_shot_cmd.title       = "Save window screenshot to PNG file";
    save_shot_cmd.group       = "Recording";
    save_shot_cmd.description = "Capture the main window or topmost modal dialog and save it to an absolute PNG path.";
    save_shot_cmd.listed      = true;
    save_shot_cmd.guard       = Automation::CommandGuard::Mutate;
    save_shot_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"path"})},
        {"properties",
         {
             {"path", {{"type", "string"}, {"minLength", 1}, {"description", "Absolute .png output path."}}},
             {"target", {{"type", "string"}, {"enum", json::array({"main", "dialog"})}, {"description", "Capture target window. Default 'main'."}}},
             {"max_dim", {{"type", "integer"}, {"minimum", 64}, {"maximum", 4096}, {"description", "Max pixel dimension. Default 1280."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite existing file. Default false."}}},
         }},
    };
    save_shot_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string path      = args.at("path").get<std::string>();
        const std::string target    = args.value("target", std::string{"main"});
        const int         max_dim   = args.value("max_dim", 1280);
        const bool        overwrite = args.value("overwrite", false);

        CapturedScreenshot cap;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            wxWindow* win = resolve_capture_target(target);
            if (win == nullptr)
                throw Automation::ToolFailure("Target window or dialog is not open", {{"code", "window_not_found"}});
            std::string err;
            if (!capture_window_png(win, max_dim, cap, err))
                throw Automation::ToolFailure(err, {{"code", "capture_failed"}});
        });

        std::string err;
        if (!save_png_bytes(path, cap.raw_png, overwrite, err))
            return Automation::ToolResult::error(err, {{"code", "save_failed"}});

        return Automation::ToolResult::ok({{"path", path}, {"target", target}, {"width", cap.width}, {"height", cap.height}, {"bytes", cap.bytes}});
    };
    catalog.add(std::move(save_shot_cmd));

    Automation::NativeCommand journal_cmd;
    journal_cmd.key         = "journal_get";
    journal_cmd.title       = "Read MCP call journal";
    journal_cmd.group       = "Recording";
    journal_cmd.description = "Return recorded MCP tool call journal entries (args masked for secrets), optionally clearing afterwards.";
    journal_cmd.listed      = true;
    journal_cmd.read_only   = true;
    journal_cmd.guard       = Automation::CommandGuard::Inspect;
    journal_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 500}, {"description", "Max recent entries. Default 100."}}},
             {"clear", {{"type", "boolean"}, {"description", "Clear journal after reading. Default false."}}},
         }},
    };
    journal_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        AutomationRuntime* rt = wxGetApp().automation_runtime();
        if (rt == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");
        const std::size_t limit   = args.value("limit", std::size_t{100});
        const bool        clear   = args.value("clear", false);
        json              entries = rt->journal().entries_json(limit);
        if (clear)
            rt->journal().clear();
        return Automation::ToolResult::ok({{"count", entries.size()}, {"entries", std::move(entries)}});
    };
    catalog.add(std::move(journal_cmd));

    Automation::NativeCommand export_rep_cmd;
    export_rep_cmd.key         = "replay_export";
    export_rep_cmd.title       = "Export session journal as replay JSON";
    export_rep_cmd.group       = "Recording";
    export_rep_cmd.description = "Export recorded McpJournal tool calls as a deterministic replay JSON document (optionally saving to path).";
    export_rep_cmd.listed      = true;
    export_rep_cmd.read_only   = true;
    export_rep_cmd.guard       = Automation::CommandGuard::Inspect;
    export_rep_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"path", {{"type", "string"}, {"description", "Optional absolute .json file path to write the replay script."}}},
             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 500}, {"description", "Max trailing steps to export."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite existing file. Default false."}}},
             {"clear", {{"type", "boolean"}, {"description", "Clear journal after exporting. Default false."}}},
         }},
    };
    export_rep_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        AutomationRuntime* rt = wxGetApp().automation_runtime();
        if (rt == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");
        const std::size_t limit     = args.value("limit", std::size_t{0});
        const std::string path      = args.value("path", std::string{});
        const bool        overwrite = args.value("overwrite", false);
        const bool        clear     = args.value("clear", false);

        json replay = rt->journal().export_replay_json(limit);
        if (!path.empty()) {
            const auto                dst = rec_path_from_u8(path);
            boost::system::error_code ec;
            if (!dst.parent_path().empty() && !boost::filesystem::exists(dst.parent_path(), ec))
                return Automation::ToolResult::error("Parent directory does not exist", {{"code", "invalid_path"}});
            if (boost::filesystem::exists(dst, ec) && !overwrite)
                return Automation::ToolResult::error("Destination file already exists", {{"code", "already_exists"}});
            std::ofstream ofs(dst.string(), std::ios::binary | std::ios::trunc);
            if (!ofs.is_open())
                return Automation::ToolResult::error("Failed to open destination file for writing", {{"code", "save_failed"}});
            ofs << replay.dump(2);
            if (!ofs.good())
                return Automation::ToolResult::error("Failed writing replay JSON", {{"code", "save_failed"}});
        }
        if (clear)
            rt->journal().clear();

        json out{{"replay", std::move(replay)}};
        if (!path.empty())
            out["path"] = path;
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(export_rep_cmd));

    Automation::NativeCommand run_rep_cmd;
    run_rep_cmd.key         = "replay_run";
    run_rep_cmd.title       = "Execute a replay step sequence";
    run_rep_cmd.group       = "Recording";
    run_rep_cmd.description = "Execute a JSON list of tool call steps [{tool, args?, expect_error?}] sequentially and return pass/fail step report.";
    run_rep_cmd.listed      = true;
    // Recover allows inner Mutate steps to acquire McpCore's mutation lock without self-deadlock.
    run_rep_cmd.guard        = Automation::CommandGuard::Recover;
    run_rep_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"steps"})},
        {"properties",
         {
             {"steps",
              {{"type", "array"},
               {"minItems", 1},
               {"items",
                {{"type", "object"},
                 {"additionalProperties", false},
                 {"required", json::array({"tool"})},
                 {"properties",
                  {
                      {"tool", {{"type", "string"}, {"minLength", 1}}},
                      {"args", {{"type", "object"}, {"additionalProperties", true}}},
                      {"expect_error", {{"type", "boolean"}}},
                  }}}}}},
             {"stop_on_error", {{"type", "boolean"}, {"description", "Abort on first unexpected result. Default true."}}},
         }},
    };
    run_rep_cmd.run = [](const json& args, Automation::ToolContext&) -> Automation::ToolResult {
        for (const auto& step : args.at("steps")) {
            if (step.contains("tool") && step["tool"] == "replay_run")
                return Automation::ToolResult::error("Nested replay_run steps are forbidden", {{"code", "recursive_replay"}});
        }
        bool expected = false;
        if (!g_replay_in_progress.compare_exchange_strong(expected, true))
            return Automation::ToolResult::error("Another replay_run is already executing", {{"code", "busy"}});

        struct ResetFlag
        {
            ~ResetFlag() { g_replay_in_progress.store(false); }
        } reset;

        AutomationRuntime* rt = wxGetApp().automation_runtime();
        if (rt == nullptr)
            return Automation::ToolResult::error("Automation runtime is not active");

        const Automation::CallOrigin     origin{"replay", "mcp-replay", json::object()};
        const Automation::ReplayReport report = Automation::run_replay(rt->core(), args, origin);
        json                           out    = report.to_json();
        if (report.failed > 0)
            return Automation::ToolResult::error("Replay completed with failed step(s)", std::move(out));
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(run_rep_cmd));

    Automation::NativeCommand api_cmd;
    api_cmd.key         = "script_list_api";
    api_cmd.title       = "List Python plugin host API namespaces";
    api_cmd.group       = "Recording";
    api_cmd.description = "Inspect the exposed embedded Python `orca` and `orca.host.*` API modules and key entrypoints.";
    api_cmd.listed      = true;
    api_cmd.read_only   = true;
    api_cmd.idempotent  = true;
    api_cmd.guard       = Automation::CommandGuard::Inspect;
    api_cmd.run         = [](const json&, Automation::ToolContext&) -> Automation::ToolResult {
        return Automation::ToolResult::ok(json{
            {"modules",
             json::array({
                 {{"module", "orca"}, {"functions", json::array({"register_capability", "register_operation", "request_permissions"})}},
                 {{"module", "orca.host.presets"}, {"functions", json::array({"list_presets", "select_preset", "get_settings", "set_settings"})}},
                 {{"module", "orca.host.scene"}, {"functions", json::array({"list_objects", "list_plates", "import_models", "add_cube"})}},
                 {{"module", "orca.host.ui"}, {"functions", json::array({"notify", "open_panel", "close_panel"})}},
                 {{"module", "orca.host.data"}, {"functions", json::array({"get_data_dir", "get_plugin_data_dir"})}},
                 {{"module", "orca.host.tools"}, {"functions", json::array({"list", "describe", "call"})}},
             })},
        });
    };
    catalog.add(std::move(api_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
