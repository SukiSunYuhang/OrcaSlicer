#include <catch2/catch_test_macros.hpp>

#include "libslic3r_automation/CommandCatalog.hpp"
#include "libslic3r_automation/McpArguments.hpp"
#include "slic3r/GUI/Mcp/NativeCommands.hpp"

#include <set>
#include <string>

TEST_CASE("NativeCommands catalog registers full aligned toolset and seals cleanly", "[mcp][catalog]")
{
    const Slic3r::Automation::CommandCatalog& catalog = Slic3r::GUI::Mcp::NativeCommands::instance();

    const std::set<std::string> expected{
        // Catalog (3)
        "tool_list",
        "tool_describe",
        "tool_call",
        // App (8)
        "app_state",
        "app_wait",
        "job_cancel",
        "undo",
        "redo",
        "app_log",
        "preferences_get",
        "preferences_set",
        // Dialogs (2)
        "dialog_answer",
        "dialog_auto_answer",
        // GUI (4)
        "widget_list",
        "widget_click",
        "widget_set_value",
        "keyboard_press",
        // Project (8)
        "project_new",
        "project_open",
        "project_import",
        "project_save",
        "project_export_gcode",
        "project_export",
        "project_get_settings",
        "project_set_settings",
        // Plate (10)
        "plate_list",
        "plate_arrange",
        "plate_slice",
        "plate_add",
        "plate_delete",
        "plate_select",
        "plate_clear",
        "plate_get_settings",
        "plate_set_settings",
        "plate_slice_stats",
        // Objects (16)
        "object_list",
        "object_select",
        "object_add_primitive",
        "object_delete",
        "object_rename",
        "object_clone",
        "object_transform",
        "object_mirror",
        "object_auto_orient",
        "object_split",
        "object_set_printable",
        "object_set_instances",
        "object_set_filament",
        "object_set_height_ranges",
        "object_fix",
        "object_reload_from_disk",
        // Preset (8)
        "preset_list",
        "preset_select",
        "preset_save",
        "preset_delete",
        "settings_get",
        "settings_set",
        "settings_list",
        "settings_reset",
        // Filament (5)
        "filament_list",
        "filament_add",
        "filament_delete",
        "filament_set_colour",
        "filament_set_flushing",
        // Printer (5)
        "printer_list_models",
        "printer_list_devices",
        "printer_select_device",
        "printer_status",
        "printer_test_host",
        // View (4)
        "view_set",
        "view_get",
        "window_list",
        "window_set",
        // Recording (6)
        "window_screenshot",
        "window_save_screenshot",
        "journal_get",
        "replay_export",
        "replay_run",
        "script_list_api",
        // Plugins (6)
        "plugin_list",
        "plugin_enable",
        "plugin_reload",
        "plugin_uninstall",
        "plugin_refresh",
        "plugin_install_local",
    };

    const auto& listed = catalog.commands();
    REQUIRE(listed.size() >= expected.size());

    std::set<std::string> seen;
    for (const auto& cmd : listed) {
        REQUIRE(!cmd.key.empty());
        REQUIRE(seen.insert(cmd.key).second);
        REQUIRE(!cmd.title.empty());
        REQUIRE(!cmd.group.empty());
        REQUIRE(!cmd.description.empty());
        REQUIRE(cmd.input_schema.is_object());
        REQUIRE(cmd.input_schema.value("type", std::string{}) == "object");
        REQUIRE(cmd.run != nullptr);
    }

    for (const std::string& name : expected) {
        INFO("Checking tool: " << name);
        const auto cmd = catalog.find(name);
        REQUIRE(cmd != nullptr);
        REQUIRE(!cmd->description.empty());
        REQUIRE(cmd->listed);
    }

    const auto read_only = catalog.find("app_state");
    REQUIRE(read_only != nullptr);
    REQUIRE(read_only->read_only);
    REQUIRE(read_only->guard == Slic3r::Automation::CommandGuard::Inspect);

    const auto mutating = catalog.find("plate_slice");
    REQUIRE(mutating != nullptr);
    REQUIRE(!mutating->read_only);
    REQUIRE(mutating->guard == Slic3r::Automation::CommandGuard::Mutate);

    for (const char* key : {"dialog_answer", "dialog_auto_answer", "widget_list", "keyboard_press", "replay_run"}) {
        const auto recover = catalog.find(key);
        REQUIRE(recover != nullptr);
        REQUIRE(recover->guard == Slic3r::Automation::CommandGuard::Recover);
    }
}
