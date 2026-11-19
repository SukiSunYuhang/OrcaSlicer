#include "PluginsConfigDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/WebView.hpp"
#include "format.hpp"

#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginResolver.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <algorithm>
#include <utility>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <wx/sizer.h>
#include <wx/webview.h>

namespace Slic3r { namespace GUI {
namespace {

wxString preset_type_title(Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT: return _L("Process plugins");
    case Preset::TYPE_FILAMENT: return _L("Filament plugins");
    case Preset::TYPE_PRINTER: return _L("Printer plugins");
    default: return _L("Plugins");
    }
}

std::string css_color(const wxColour& color)
{
    return color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
}

std::string theme_user_script()
{
    GUI_App& app = wxGetApp();
    std::string font = app.normal_font().GetFaceName().ToUTF8().data();
    font.erase(std::remove_if(font.begin(), font.end(), [](char c) {
                   return c == '\'' || c == '"' || c == '<' || c == '>' || c == '{' || c == '}' || c == ';';
               }),
               font.end());
    const std::string theme = app.dark_mode() ? "dark" : "light";
    std::string css = ":root{";
    css += "--orca-bg:" + css_color(app.get_window_default_clr()) + ";";
    css += "--orca-fg:" + css_color(app.get_label_clr_default()) + ";";
    css += "--orca-muted:" + css_color(app.get_label_clr_sys()) + ";";
    css += "--orca-border:" + css_color(app.get_highlight_default_clr()) + ";";
    css += "--orca-accent:" + css_color(StateColor::darkModeColorFor(wxColour("#009688"))) + ";";
    css += "--orca-accent-fg:#ffffff;";
    css += "--orca-font:" + (font.empty() ? std::string() : "'" + font + "',") +
           "system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;";
    css += "color-scheme:" + theme + ";}";

    const std::string style = "<style id=\"orca-host-theme-vars\">" + css + "</style>";
    const std::string literal = nlohmann::json(style).dump();
    std::string script = "(function(){if(window.top!==window.self)return;";
    script += "window.__orcaHostThemed=true;var theme=\"" + theme + "\";var css=" + literal + ";";
    script += "function inject(){var root=document.head||document.documentElement;if(!root)return false;";
    script += "if(!document.getElementById('orca-host-theme-vars'))root.insertAdjacentHTML('afterbegin',css);";
    script += "if(document.documentElement)document.documentElement.setAttribute('data-orca-theme',theme);return true;}";
    script += "if(inject())return;var obs=new MutationObserver(function(){if(inject())obs.disconnect();});";
    script += "obs.observe(document,{childList:true});})();";
    return script;
}

nlohmann::json page_strings()
{
    auto text = [](const char* key) { return _u8L(key); };
    return {
        {"no_capabilities", text("This preset does not use any plugin capabilities")},
        {"capabilities_label", text("Capabilities used by this preset")},
        {"config_json_label", text("Capability configuration (JSON)")},
        {"config_frame_title", text("Plugin configuration")},
        {"restore_title", text("Discard this preset's override and use the global configuration again")},
        {"restore_defaults", text("Restore defaults")},
        {"save", text("Save")},
        {"invalid_json", text("Invalid JSON")},
    };
}

} // namespace

PluginsConfigDialog::PluginsConfigDialog(wxWindow* parent, Preset::Type type, const std::string& overrides_json)
    : DPIDialog(parent, wxID_ANY, preset_type_title(type), wxDefaultPosition, wxDefaultSize,
                wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER | wxMAXIMIZE_BOX)
    , m_type(type)
{
    if (!parse_plugin_overrides(overrides_json, m_overrides, m_parse_error))
        BOOST_LOG_TRIVIAL(error) << "Plugins Config dialog: " << m_parse_error;

    wxString path = from_u8((boost::filesystem::path(resources_dir()) / "web/dialog/PluginsConfigDialog/index.html").string());
#ifdef __WIN32__
    path.Replace("\\", "/");
#endif
    m_browser = WebView::CreateWebView(this, wxEmptyString);

    auto* root = new wxBoxSizer(wxVERTICAL);
    if (m_browser != nullptr) {
        root->Add(m_browser, 1, wxEXPAND);
        m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PluginsConfigDialog::on_script_message, this);
        const nlohmann::json strings = page_strings();
        m_browser->AddUserScript(wxString::FromUTF8(theme_user_script()));
        m_browser->AddUserScript(wxString::FromUTF8("window.ORCA_UI_STRINGS = " + strings.dump() + ";"));
        m_browser->LoadURL("file://" + path);
    }
    SetSizer(root);
    SetSize(FromDIP(wxSize(820, 660)));
    SetMinSize(FromDIP(wxSize(640, 520)));
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
}

PluginsConfigDialog::~PluginsConfigDialog()
{
    m_alive->store(false, std::memory_order_release);
}

void PluginsConfigDialog::on_dpi_changed(const wxRect&)
{
    SetMinSize(FromDIP(wxSize(640, 520)));
    Layout();
}

const Preset* PluginsConfigDialog::current_preset() const
{
    const PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return nullptr;

    switch (m_type) {
    case Preset::TYPE_PRINT: return &bundle->prints.get_edited_preset();
    case Preset::TYPE_PRINTER: return &bundle->printers.get_edited_preset();
    case Preset::TYPE_FILAMENT: return &bundle->filaments.get_edited_preset();
    default: return nullptr;
    }
}

PluginCapabilityId PluginsConfigDialog::identifier_from(const nlohmann::json& payload) const
{
    return {plugin_capability_type_from_string(payload.value("capability_type", "")),
            payload.value("capability_name", ""),
            payload.value("plugin_key", "")};
}

void PluginsConfigDialog::on_script_message(wxWebViewEvent& event)
{
    nlohmann::json payload = nlohmann::json::parse(into_u8(event.GetString()), nullptr, false);
    if (payload.is_discarded() || !payload.is_object())
        return;

    wxGetApp().CallAfter([this, alive = m_alive, payload = std::move(payload)]() {
        if (alive->load(std::memory_order_acquire))
            handle_web_command(payload);
    });
}

void PluginsConfigDialog::handle_web_command(const nlohmann::json& payload)
{
    const std::string command = payload.value("command", "");
    if (command == "request_capabilities") {
        send_capabilities();
        return;
    }

    const PluginCapabilityId id = identifier_from(payload);

    if (command == "get_capability_config") {
        send_capability_config(id);
    } else if (command == "save_capability_config") {
        if (!m_parse_error.empty()) {
            send_save_error(id, m_parse_error);
            return;
        }

        nlohmann::json value = payload.contains("config") ? payload.at("config") : nlohmann::json::object();
        if (value.is_string()) {
            value = nlohmann::json::parse(value.get<std::string>(), nullptr, false);
            if (value.is_discarded()) {
                send_save_error(id, into_u8(_L("The configuration is not valid JSON. Your changes were not saved.")));
                return;
            }
        }

        const MutationResult result = m_service.set_preset_override(m_overrides, id, value);
        if (!result.ok) {
            send_save_error(id, result.error);
            return;
        }
        send_capability_config(id);
        show_status(_L("Configuration updated. Save the preset to persist it."), "success");
    } else if (command == "remove_preset_override") {
        if (!m_parse_error.empty()) {
            send_save_error(id, m_parse_error);
            return;
        }

        MessageDialog dialog(this,
                             wxString::Format(_L("Restore the default configuration for \"%s\"?\n\n"
                                                 "This discards the preset's override and uses the global configuration."),
                                              from_u8(id.name)),
                             _L("Restore defaults"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
        if (dialog.ShowModal() != wxID_YES)
            return;

        const MutationResult result = m_service.remove_preset_override(m_overrides, id);
        if (!result.ok) {
            send_save_error(id, result.error);
            return;
        }
        send_capability_config(id);
        show_status(_L("Using global configuration. Save the preset to persist it."), "success");
    }
}

void PluginsConfigDialog::send_json(const nlohmann::json& payload)
{
    if (m_browser == nullptr)
        return;
    const wxString text = wxString::FromUTF8(payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::ignore));
    const wxString script = wxT("HandleStudio(") + text + wxT(")");
    wxGetApp().CallAfter([alive = m_alive, browser = m_browser, script]() {
        if (alive->load(std::memory_order_acquire))
            WebView::RunScript(browser, script);
    });
}

void PluginsConfigDialog::send_capabilities()
{
    const Preset* preset = current_preset();
    if (preset == nullptr)
        return;

    nlohmann::json response;
    response["command"]     = "list_capabilities";
    response["preset_type"] = static_cast<int>(m_type);
    response["preset_name"] = preset->name;
    response["data"]        = PluginConfig::capabilities_payload(capabilities_in_use(m_type, *preset));
    send_json(response);
}

void PluginsConfigDialog::send_capability_config(const PluginCapabilityId& id)
{
    const Preset* preset = current_preset();

    nlohmann::json response;
    response["command"]         = "capability_config";
    response["plugin_key"]      = id.plugin_key;
    response["capability_name"] = id.name;
    response["capability_type"] = plugin_capability_type_to_string(id.type);
    response["config"]          = nlohmann::json::object();
    response["custom_html"]     = "";
    response["error"]           = "";

    const auto cap = PluginManager::instance().get_plugin_capability(id, false);
    if (!cap || preset == nullptr) {
        response["error"] = into_u8(_L("This capability is no longer available."));
        send_json(response);
        return;
    }

    const EffectiveCapabilityConfig effective = m_service.get_effective_config(m_overrides, id);
    response["config"]                 = effective.config;
    response["has_preset_override"]    = effective.has_preset_override;
    response["has_base_config"]        = effective.has_base_config;
    response["stored_plugin_version"]  = effective.stored_plugin_version;
    response["running_plugin_version"] = effective.running_plugin_version;
    response["read_only"]              = !m_parse_error.empty();
    if (!m_parse_error.empty())
        response["error"] = m_parse_error;

    if (cap->config_ui_available()) {
        try {
            wxBusyCursor busy;
            PythonGILState gil;
            response["custom_html"] = cap->get_config_ui();
        } catch (const std::exception& ex) {
            response["error"] = into_u8(format_wxstr(_L("The plugin's configuration UI failed to load (%1%). Showing the default editor."),
                                                     from_u8(ex.what())));
        }
    }

    send_json(response);
}

void PluginsConfigDialog::send_save_error(const PluginCapabilityId& id, const std::string& error)
{
    send_json({{"command", "capability_config_saved"},
               {"plugin_key", id.plugin_key},
               {"capability_name", id.name},
               {"capability_type", plugin_capability_type_to_string(id.type)},
               {"ok", false},
               {"error", error}});
}

void PluginsConfigDialog::show_status(const wxString& message, const char* level)
{
    nlohmann::json payload;
    payload["command"] = "status_message";
    payload["level"]   = level != nullptr && level[0] != '\0' ? level : "info";
    payload["message"] = into_u8(message);
    send_json(payload);
}

}} // namespace Slic3r::GUI
