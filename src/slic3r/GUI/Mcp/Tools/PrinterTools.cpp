#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r_automation/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/OpsAdapter.hpp"
#include "slic3r/GUI/Operations/PrinterOps.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json device_to_json(const Ops::PrinterDeviceInfo& d)
{
    return json{
        {"dev_id", d.dev_id},
        {"name", d.name},
        {"ip", d.ip},
        {"printer_type", d.printer_type},
        {"connection_type", d.connection_type},
        {"online", d.online},
        {"connected", d.connected},
        {"selected", d.selected},
    };
}

} // namespace

void register_printer_tools(Automation::CommandCatalog& catalog)
{
    Automation::NativeCommand models_cmd;
    models_cmd.key         = "printer_list_models";
    models_cmd.title       = "List available printer models & presets";
    models_cmd.group       = "Printer";
    models_cmd.description = "Search and list configured printer presets/models by vendor and substring query with pagination.";
    models_cmd.listed      = true;
    models_cmd.read_only   = true;
    models_cmd.idempotent  = true;
    models_cmd.guard       = Automation::CommandGuard::Inspect;
    models_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"vendor", {{"type", "string"}, {"description", "Optional vendor filter (case-insensitive substring)."}}},
             {"query", {{"type", "string"}, {"description", "Optional substring query matched against printer preset name or vendor."}}},
             {"offset", {{"type", "integer"}, {"minimum", 0}, {"description", "Pagination offset. Default 0."}}},
             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 200}, {"description", "Maximum results returned. Default 50."}}},
         }},
    };
    models_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string vendor = args.value("vendor", std::string{});
        const std::string query  = args.value("query", std::string{});
        const std::size_t offset = args.value("offset", std::size_t{0});
        const std::size_t limit  = args.value("limit", std::size_t{50});

        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_printer_models(vendor, query, offset, limit);
            if (!res)
                throw refusal_to_failure(res.refusal());
            json items = json::array();
            for (const auto& m : res.value().items) {
                items.push_back(json{
                    {"name", m.name},
                    {"model_id", m.model_id},
                    {"vendor", m.vendor},
                    {"technology", m.technology},
                    {"nozzle_diameter", m.nozzle_diameter},
                    {"is_system", m.is_system},
                    {"is_visible", m.is_visible},
                });
            }
            out = json{{"total", res.value().total}, {"offset", offset}, {"limit", limit}, {"models", std::move(items)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(models_cmd));

    Automation::NativeCommand dev_list_cmd;
    dev_list_cmd.key         = "printer_list_devices";
    dev_list_cmd.title       = "List discovered/bound printer devices";
    dev_list_cmd.group       = "Printer";
    dev_list_cmd.description = "List LAN and bound cloud printer devices known to DeviceManager.";
    dev_list_cmd.listed      = true;
    dev_list_cmd.read_only   = true;
    dev_list_cmd.idempotent  = true;
    dev_list_cmd.guard       = Automation::CommandGuard::Inspect;
    dev_list_cmd.run         = [](const json&, Automation::ToolContext& ctx) -> Automation::ToolResult {
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::list_printer_devices();
            if (!res)
                throw refusal_to_failure(res.refusal());
            json items = json::array();
            for (const auto& d : res.value())
                items.push_back(device_to_json(d));
            out = json{{"count", items.size()}, {"devices", std::move(items)}};
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(dev_list_cmd));

    Automation::NativeCommand sel_dev_cmd;
    sel_dev_cmd.key         = "printer_select_device";
    sel_dev_cmd.title       = "Select active printer device";
    sel_dev_cmd.group       = "Printer";
    sel_dev_cmd.description = "Select the active printer device in DeviceManager by dev_id.";
    sel_dev_cmd.listed      = true;
    sel_dev_cmd.guard       = Automation::CommandGuard::Mutate;
    sel_dev_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"dev_id"})},
        {"properties", {{"dev_id", {{"type", "string"}, {"minLength", 1}, {"description", "Printer device ID from printer_list_devices."}}}}},
    };
    sel_dev_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::string dev_id = args.at("dev_id").get<std::string>();
        json              out;
        ctx.run_ui(Automation::CommandGuard::Mutate, [&] {
            auto res = Ops::select_printer_device(dev_id);
            if (!res)
                throw refusal_to_failure(res.refusal());
            out = device_to_json(res.value());
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(sel_dev_cmd));

    Automation::NativeCommand status_cmd;
    status_cmd.key         = "printer_status";
    status_cmd.title       = "Read printer telemetry status";
    status_cmd.group       = "Printer";
    status_cmd.description = "Read live telemetry (online/connected state, print progress, layers, bed/chamber temperatures) for the selected or specified printer.";
    status_cmd.listed      = true;
    status_cmd.read_only   = true;
    status_cmd.idempotent  = true;
    status_cmd.guard       = Automation::CommandGuard::Inspect;
    status_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"dev_id", {{"type", "string"}, {"description", "Optional device ID. Default: currently selected machine."}}}}},
    };
    status_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<std::string> dev_id =
            args.contains("dev_id") && args["dev_id"].is_string() ? std::optional<std::string>(args["dev_id"].get<std::string>()) : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::get_printer_status(dev_id);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const auto& s = res.value();
            out           = json{
                {"dev_id", s.dev_id},
                {"name", s.name},
                {"printer_type", s.printer_type},
                {"connection_type", s.connection_type},
                {"online", s.online},
                {"connected", s.connected},
                {"printing", s.printing},
                {"print_stage", s.print_stage},
                {"progress_percent", s.progress_percent},
                {"remaining_seconds", s.remaining_seconds},
                {"current_layer", s.current_layer},
                {"total_layers", s.total_layers},
                {"bed_temp", s.bed_temp},
                {"bed_temp_target", s.bed_temp_target},
                {"chamber_temp", s.chamber_temp},
                {"chamber_temp_target", s.chamber_temp_target},
                {"nozzle_diameter", s.nozzle_diameter},
                {"print_error", s.print_error},
                {"subtask_name", s.subtask_name},
                {"sdcard_state", s.sdcard_state},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(status_cmd));

    Automation::NativeCommand host_cmd;
    host_cmd.key         = "printer_test_host";
    host_cmd.title       = "Inspect printer host configuration";
    host_cmd.group       = "Printer";
    host_cmd.description = "Inspect active printer preset host settings (host_type, print_host, physical_printer) and selected device connectivity.";
    host_cmd.listed      = true;
    host_cmd.read_only   = true;
    host_cmd.idempotent  = true;
    host_cmd.guard       = Automation::CommandGuard::Inspect;
    host_cmd.input_schema = json{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"dev_id", {{"type", "string"}, {"description", "Optional device ID. Default: currently selected machine."}}}}},
    };
    host_cmd.run = [](const json& args, Automation::ToolContext& ctx) -> Automation::ToolResult {
        const std::optional<std::string> dev_id =
            args.contains("dev_id") && args["dev_id"].is_string() ? std::optional<std::string>(args["dev_id"].get<std::string>()) : std::nullopt;
        json out;
        ctx.run_ui(Automation::CommandGuard::Inspect, [&] {
            auto res = Ops::inspect_printer_host(dev_id);
            if (!res)
                throw refusal_to_failure(res.refusal());
            const auto& h = res.value();
            out           = json{
                {"selected_printer_preset", h.selected_printer_preset},
                {"physical_printer", h.physical_printer},
                {"host_type", h.host_type},
                {"print_host", h.print_host},
                {"dev_id", h.dev_id},
                {"dev_ip", h.dev_ip},
                {"device_online", h.device_online},
                {"device_connected", h.device_connected},
            };
        });
        return Automation::ToolResult::ok(std::move(out));
    };
    catalog.add(std::move(host_cmd));
}

}}} // namespace Slic3r::GUI::Mcp
