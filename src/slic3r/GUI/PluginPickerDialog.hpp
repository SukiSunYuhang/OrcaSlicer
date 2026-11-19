#pragma once

#include <string>
#include <vector>

#include <wx/string.h>

#include "GUI_Utils.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"

class ComboBox;
class wxStaticText;

namespace Slic3r { namespace GUI {

class PluginPickerDialog : public DPIDialog
{
public:
    struct CapabilityEntry
    {
        std::string capability_name;
        wxString    label;
        wxString    description;
    };

    PluginPickerDialog(wxWindow* parent, const wxString& plugin_type_label, const std::vector<Slic3r::PluginDescriptor>& plugins);
    PluginPickerDialog(wxWindow* parent, const wxString& plugin_type_label, std::vector<CapabilityEntry> capabilities);

    std::string      selected_plugin_key() const;
    CapabilityEntry  selected_capability() const;

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    void build_ui(const wxString& plugin_type_label);
    void build_capability_ui(const wxString& plugin_type_label);
    void update_description(int selection);
    void update_capability_description(int selection);

    ComboBox*                       m_choice{nullptr};
    wxStaticText*                   m_description{nullptr};
    std::vector<PluginDescriptor>   m_plugins;
    std::vector<CapabilityEntry>    m_capabilities;
};

}} // namespace Slic3r::GUI
