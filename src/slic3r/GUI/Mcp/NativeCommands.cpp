#include "NativeCommands.hpp"

#include "McpTools.hpp"
#include "slic3r/plugin/PluginOperations.hpp"

#include <memory>
#include <mutex>

namespace Slic3r { namespace GUI { namespace Mcp {

const Automation::CommandCatalog& NativeCommands::instance()
{
    static std::unique_ptr<Automation::CommandCatalog> catalog;
    static std::once_flag                              once;
    std::call_once(once, [] {
        auto cat = std::make_unique<Automation::CommandCatalog>();
        register_catalog_tools(*cat);
        register_app_tools(*cat);
        register_dialog_tools(*cat);
        register_gui_tools(*cat);
        register_project_tools(*cat);
        register_plate_tools(*cat);
        register_object_tools(*cat);
        register_preset_tools(*cat);
        register_filament_tools(*cat);
        register_printer_tools(*cat);
        register_view_tools(*cat);
        register_recording_tools(*cat);
        register_plugin_tools(*cat);
        register_ai_tools(*cat);
        register_ai_model_tools(*cat);
        cat->add_source(PluginOperations::make_command_source());
        cat->seal();
        catalog = std::move(cat);
    });
    return *catalog;
}

}}} // namespace Slic3r::GUI::Mcp
