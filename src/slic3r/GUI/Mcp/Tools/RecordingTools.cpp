#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "libslic3r_automation/McpReplay.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/MkvWriter.hpp"
#include "slic3r/GUI/Mcp/ScreenCapture.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <nlohmann/json.hpp>
#include <wx/dialog.h>
#include <wx/glcanvas.h>
#include <wx/image.h>
#include <wx/stdpaths.h>
#include <wx/timer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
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

wxWindow* resolve_record_window(const std::string& target)
{
    if (target == "canvas") {
        if (Plater* plater = wxGetApp().plater()) {
            if (GLCanvas3D* canvas = plater->get_current_canvas3D())
                return canvas->get_wxglcanvas();
        }
        return nullptr;
    }
    return wxGetApp().mainframe;
}

class MkvSessionRecorder final : public wxEvtHandler
{
public:
    MkvSessionRecorder() : m_timer(this)
    {
        Bind(wxEVT_TIMER, &MkvSessionRecorder::on_timer, this, m_timer.GetId());
    }

    ~MkvSessionRecorder() override
    {
        std::string ignored;
        stop(ignored);
    }

    bool start(const std::string& path_u8, const std::string& target, int fps, int max_dim, int jpeg_quality, int max_seconds,
               bool overwrite, std::string& err)
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_active) {
            err = "A recording is already active";
            return false;
        }
        wxWindow* win = resolve_record_window(target);
        if (win == nullptr) {
            err = "Target window/canvas is not available";
            return false;
        }

        const auto                dst = rec_path_from_u8(path_u8);
        boost::system::error_code ec;
        if (!dst.parent_path().empty() && !boost::filesystem::exists(dst.parent_path(), ec)) {
            err = "Parent directory does not exist";
            return false;
        }
        if (boost::filesystem::exists(dst, ec) && !overwrite) {
            err = "Destination .mkv file already exists (pass overwrite=true)";
            return false;
        }

        wxImage     first_img;
        std::string cap_err;
        if (!capture_window_image(win, max_dim, first_img, cap_err) || !first_img.IsOk()) {
            err = cap_err.empty() ? "Initial frame capture failed" : cap_err;
            return false;
        }

        if (!m_writer.open(path_u8, first_img.GetWidth(), first_img.GetHeight(), static_cast<double>(fps), err))
            return false;

        std::string first_jpeg;
        if (!encode_image_jpeg(first_img, first_jpeg, jpeg_quality)) {
            std::string dummy;
            m_writer.close(0, dummy);
            err = "Failed to encode initial JPEG frame";
            return false;
        }
        if (!m_writer.add_frame(0, reinterpret_cast<const unsigned char*>(first_jpeg.data()), first_jpeg.size(), err)) {
            std::string dummy;
            m_writer.close(0, dummy);
            return false;
        }

        m_active         = true;
        m_path           = path_u8;
        m_target         = target;
        m_fps            = fps;
        m_max_dim        = max_dim;
        m_jpeg_quality   = jpeg_quality;
        m_max_seconds    = max_seconds;
        m_frame_w        = first_img.GetWidth();
        m_frame_h        = first_img.GetHeight();
        m_frames_written = 1;
        m_frames_dropped = 0;
        m_started_at     = std::chrono::steady_clock::now();

        const int interval_ms = std::max(33, 1000 / std::max(1, fps));
        m_timer.Start(interval_ms);
        return true;
    }

    json status()
    {
        std::lock_guard<std::mutex> lk(m_mu);
        double                      elapsed = 0.0;
        if (m_active)
            elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_started_at).count();
        return json{
            {"recording", m_active},
            {"path", m_path},
            {"target", m_target},
            {"fps", m_fps},
            {"width", m_frame_w},
            {"height", m_frame_h},
            {"frames_written", m_frames_written},
            {"frames_dropped", m_frames_dropped},
            {"elapsed_s", elapsed},
            {"bytes_written", m_writer.bytes_written()},
        };
    }

    bool stop(std::string& err, json* out_report = nullptr)
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (!m_active) {
            err = "No active recording";
            return false;
        }
        m_timer.Stop();
        const int64_t elapsed_ms =
            std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_started_at).count());

        if (wxWindow* win = resolve_record_window(m_target)) {
            wxImage     final_img;
            std::string cap_err;
            std::string jpg;
            if (capture_window_image(win, m_max_dim, final_img, cap_err) && final_img.IsOk() &&
                encode_image_jpeg(final_img, jpg, m_jpeg_quality)) {
                std::string add_err;
                if (m_writer.add_frame(elapsed_ms, reinterpret_cast<const unsigned char*>(jpg.data()), jpg.size(), add_err))
                    ++m_frames_written;
                else
                    ++m_frames_dropped;
            }
        }

        const bool     closed = m_writer.close(elapsed_ms, err);
        const uint64_t bytes  = m_writer.bytes_written();
        if (out_report != nullptr) {
            *out_report = json{
                {"stopped", true},
                {"path", m_path},
                {"target", m_target},
                {"width", m_frame_w},
                {"height", m_frame_h},
                {"frames_written", m_frames_written},
                {"frames_dropped", m_frames_dropped},
                {"duration_s", static_cast<double>(elapsed_ms) / 1000.0},
                {"bytes", bytes},
            };
        }
        m_active = false;
        return closed;
    }

private:
    void on_timer(wxTimerEvent&)
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (!m_active)
            return;
        const int64_t elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_started_at).count();
        if (elapsed_ms >= static_cast<int64_t>(m_max_seconds) * 1000) {
            m_timer.Stop();
            std::string err;
            m_writer.close(elapsed_ms, err);
            m_active = false;
            return;
        }
        wxWindow* win = resolve_record_window(m_target);
        if (win == nullptr) {
            ++m_frames_dropped;
            return;
        }
        wxImage     img;
        std::string cap_err;
        std::string jpg;
        std::string wr_err;
        if (capture_window_image(win, m_max_dim, img, cap_err) && img.IsOk() &&
            encode_image_jpeg(img, jpg, m_jpeg_quality) &&
            m_writer.add_frame(elapsed_ms, reinterpret_cast<const unsigned char*>(jpg.data()), jpg.size(), wr_err)) {
            ++m_frames_written;
        } else {
            ++m_frames_dropped;
        }
    }

    std::mutex                            m_mu;
    wxTimer                               m_timer;
    MkvWriter                             m_writer;
    bool                                  m_active = false;
    std::string                           m_path;
    std::string                           m_target = "main";
    int                                   m_fps          = 10;
    int                                   m_max_dim      = 1920;
    int                                   m_jpeg_quality = 80;
    int                                   m_max_seconds  = 3600;
    int                                   m_frame_w      = 0;
    int                                   m_frame_h      = 0;
    uint64_t                              m_frames_written = 0;
    uint64_t                              m_frames_dropped = 0;
    std::chrono::steady_clock::time_point m_started_at;
};

MkvSessionRecorder& session_recorder()
{
    static MkvSessionRecorder inst;
    return inst;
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

    Automation::NativeCommand rec_start;
    rec_start.key         = "recording_start";
    rec_start.title       = "Start MJPEG Matroska screen recording";
    rec_start.group       = "Recording";
    rec_start.description = "Record the main window or 3D canvas as real-timestamped MJPEG frames in a Matroska (.mkv) video until recording_stop.";
    rec_start.listed      = true;
    rec_start.guard       = Automation::CommandGuard::Mutate;
    rec_start.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"save_path", {{"type", "string"}, {"minLength", 1}, {"description", "Output .mkv file path (default temporary timestamped .mkv)."}}},
             {"target", {{"type", "string"}, {"enum", json::array({"main", "canvas"})}, {"description", "Capture surface: 'main' (default) or 'canvas'."}}},
             {"fps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 30}, {"description", "Target frames per second (default 10)."}}},
             {"max_dim", {{"type", "integer"}, {"minimum", 320}, {"maximum", 3840}, {"description", "Max video edge in pixels (default 1280)."}}},
             {"jpeg_quality", {{"type", "integer"}, {"minimum", 30}, {"maximum", 95}, {"description", "JPEG quality 30..95 (default 80)."}}},
             {"max_seconds", {{"type", "integer"}, {"minimum", 1}, {"maximum", 3600}, {"description", "Auto-stop timeout in seconds (default 600)."}}},
             {"overwrite", {{"type", "boolean"}, {"description", "Overwrite existing save_path. Default false."}}},
         }},
    };
    rec_start.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        std::string       path      = args.value("save_path", std::string{});
        const std::string target    = args.value("target", std::string{"main"});
        const int         fps       = std::clamp(args.value("fps", 10), 1, 30);
        const int         max_dim   = std::clamp(args.value("max_dim", 1280), 320, 3840);
        const int         quality   = std::clamp(args.value("jpeg_quality", 80), 30, 95);
        const int         max_secs  = std::clamp(args.value("max_seconds", 600), 1, 3600);
        const bool        overwrite = args.value("overwrite", false);

        if (path.empty()) {
            const std::string tmp_dir = into_u8(wxStandardPaths::Get().GetTempDir());
            const auto        ts      = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            path = (rec_path_from_u8(tmp_dir) / ("orca_recording_" + std::to_string(ts) + ".mkv")).string();
        } else if (!boost::algorithm::iends_with(path, ".mkv")) {
            return Automation::ToolResult::error("save_path must end with .mkv", {{"code", "invalid_arguments"}});
        }

        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            std::string err;
            if (!session_recorder().start(path, target, fps, max_dim, quality, max_secs, overwrite, err))
                throw Automation::ToolFailure(err, {{"code", "recording_start_failed"}});
            out = session_recorder().status();
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(rec_start));

    Automation::NativeCommand rec_stop;
    rec_stop.key         = "recording_stop";
    rec_stop.title       = "Stop active Matroska screen recording";
    rec_stop.group       = "Recording";
    rec_stop.description = "Finalize the active .mkv recording, patch Matroska duration/cluster sizes, and return frame/byte statistics.";
    rec_stop.listed      = true;
    rec_stop.guard       = Automation::CommandGuard::Mutate;
    rec_stop.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            std::string err;
            if (!session_recorder().stop(err, &out))
                throw Automation::ToolFailure(err, {{"code", "recording_stop_failed"}});
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(rec_stop));

    Automation::NativeCommand rec_status;
    rec_status.key         = "recording_status";
    rec_status.title       = "Inspect current screen recording status";
    rec_status.group       = "Recording";
    rec_status.description = "Return whether a Matroska recording is currently active along with frame count, elapsed time, and bytes written.";
    rec_status.listed      = true;
    rec_status.read_only   = true;
    rec_status.idempotent  = true;
    rec_status.guard       = Automation::CommandGuard::Inspect;
    rec_status.run         = [](const json&, Automation::ToolContext&) -> Automation::ToolResult {
        return Automation::ToolResult::ok(session_recorder().status());
    };
    catalog.add(std::move(rec_status));
}

}}} // namespace Slic3r::GUI::Mcp
