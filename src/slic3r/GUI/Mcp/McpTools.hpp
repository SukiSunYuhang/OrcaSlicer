#pragma once

#include "libslic3r_automation/CommandCatalog.hpp"

namespace Slic3r { namespace GUI { namespace Mcp {

void register_catalog_tools(Automation::CommandCatalog& catalog);
void register_app_tools(Automation::CommandCatalog& catalog);
void register_dialog_tools(Automation::CommandCatalog& catalog);
void register_gui_tools(Automation::CommandCatalog& catalog);
void register_project_tools(Automation::CommandCatalog& catalog);
void register_plate_tools(Automation::CommandCatalog& catalog);
void register_object_tools(Automation::CommandCatalog& catalog);
void register_preset_tools(Automation::CommandCatalog& catalog);
void register_filament_tools(Automation::CommandCatalog& catalog);
void register_printer_tools(Automation::CommandCatalog& catalog);
void register_view_tools(Automation::CommandCatalog& catalog);
void register_recording_tools(Automation::CommandCatalog& catalog);
void register_plugin_tools(Automation::CommandCatalog& catalog);
void register_ai_tools(Automation::CommandCatalog& catalog);
void register_ai_model_tools(Automation::CommandCatalog& catalog);

}}} // namespace Slic3r::GUI::Mcp
