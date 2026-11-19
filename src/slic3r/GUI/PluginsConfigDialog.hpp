#pragma once

#include "GUI_Utils.hpp"

#include <libslic3r/Preset.hpp>
#include <slic3r/plugin/PluginConfig.hpp>
#include <slic3r/plugin/PythonPluginInterface.hpp>

#include <atomic>
#include <memory>
#include <string>

#include <nlohmann/json_fwd.hpp>
#include <wx/string.h>

class wxWebView;
class wxWebViewEvent;

namespace Slic3r { namespace GUI {

// Lists the plugin capabilities the edited preset uses and edits each one's config, falling back
// to the global config where the preset has no override.
//
// A pure editor over a JSON document: it never writes the preset and never writes the base config
// file. The caller seeds it with the preset's raw override text and reads the edited text back
// from overrides_json(). PluginConfigField owns the value and feeds it through the field pipeline.
class PluginsConfigDialog : public DPIDialog
{
public:
    PluginsConfigDialog(wxWindow* parent, Preset::Type type, const std::string& overrides_json);
    ~PluginsConfigDialog() override;

    // The edited overrides as compact JSON text; "" once no override remains.
    std::string overrides_json() const { return serialize_plugin_overrides(m_overrides); }

private:
    void on_dpi_changed(const wxRect& suggested_rect) override;
    void on_script_message(wxWebViewEvent& event);
    void handle_web_command(const nlohmann::json& payload);

    const Preset* current_preset() const;
    void          send_json(const nlohmann::json& payload);
    void          send_capabilities();
    void          send_capability_config(const PluginCapabilityId& id);
    void          send_save_error(const PluginCapabilityId& id, const std::string& error);
    void          show_status(const wxString& message, const char* level);

    PluginCapabilityId identifier_from(const nlohmann::json& payload) const;

    wxWebView*                m_browser{ nullptr };
    Preset::Type              m_type = Preset::TYPE_INVALID;
    PresetPluginConfigService m_service;
    CapabilityConfigDocument  m_overrides;
    // Set when the preset's stored text could not be parsed: the rows stay read-only rather than
    // silently replacing data we did not understand.
    std::string               m_parse_error;
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
};

}} // namespace Slic3r::GUI
