#include "PluginsDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/WebView.hpp"
#include "format.hpp"

#include "libslic3r/Utils.hpp"
#include "slic3r/plugin/PluginConfig.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/PluginManager.hpp"

#include <algorithm>
#include <cctype>
#include <utility>
#include <vector>

#include <wx/colour.h>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <wx/filedlg.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/webview.h>

namespace Slic3r { namespace GUI {
namespace {

struct PluginRow
{
    std::string plugin_key;
    std::string display_name;
    std::string sort_version;
    std::string type_key;
    PluginSource source = PluginSource::Local;
    PluginStatus status = PluginStatus::Inactive;
};

const char* level_or_info(const char* level)
{
    return level != nullptr && level[0] != '\0' ? level : "info";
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
        {"search_plugins", text("Search plugins")},
        {"clear", text("Clear")},
        {"clear_search", text("Clear search")},
        {"match_case", text("Match case")},
        {"match_whole_word", text("Match whole word")},
        {"refresh", text("Refresh")},
        {"install_options", text("More plugin install options")},
        {"install_plugin", text("Install plugin")},
        {"install_local_plugin", text("Install local plugin")},
        {"activate", text("Activate")},
        {"sort_by_name", text("Sort by name")},
        {"name", text("Name")},
        {"sort_by_version", text("Sort by version")},
        {"plugin_version", text("Plugin Version")},
        {"sort_by_source", text("Sort by source")},
        {"source", text("Source")},
        {"sort_by_status", text("Sort by status")},
        {"status", _CTX_utf8("Status", "Plugin")},
        {"resize_hint", text("Drag to resize; double-click to reset")},
        {"resize_list", text("Resize the plugin list")},
        {"details_label", text("Plugin details")},
        {"tab_info", text("Plugin Info")},
        {"description", text("Description")},
        {"tab_config", text("Config")},
        {"tab_changelog", text("Changelog")},
        {"tab_diagnostics", text("Diagnostics")},
        {"types", text("Types")},
        {"author", text("Author")},
        {"installed_version", text("Installed Version")},
        {"latest_version", text("Latest Version")},
        {"update_available", text("Update available")},
        {"update_title", text("Update to the latest version")},
        {"update", text("Update")},
        {"no_description", text("No description available")},
        {"config_select_plugin", text("Select a plugin to configure its capabilities")},
        {"configurable_capabilities", text("Configurable capabilities")},
        {"config_json_label", text("Capability configuration (JSON)")},
        {"config_frame_title", text("Plugin configuration")},
        {"restore_title", text("Discard the settings saved for this capability and restore the plugin's defaults")},
        {"restore_defaults", text("Restore defaults")},
        {"save", text("Save")},
        {"changelog_label", text("Plugin changelog")},
        {"version", text("Version")},
        {"date", text("Date")},
        {"changes", text("Changes")},
        {"no_changelog", text("No changelog available")},
        {"no_issues", text("No issues detected")},
        {"no_plugins", text("No plugins found")},
        {"no_match", text("No plugins match \"%s\"")},
        {"source_mine", text("Mine")},
        {"source_subscribed", _CTX_utf8("Subscribed", "Plugin")},
        {"source_orphaned", text("Orphaned")},
        {"source_local", _CTX_utf8("Local", "Plugin")},
        {"mixed_capabilities", text("Some plugin capabilities are enabled")},
        {"collapse_named", text("Collapse %s capabilities")},
        {"expand_named", text("Expand %s capabilities")},
        {"collapse", text("Collapse capabilities")},
        {"expand", text("Expand capabilities")},
        {"open_in_browser", text("Open this plugin in your browser")},
        {"capability_count", text("Capabilities: %s")},
        {"capabilities", _CTX_utf8("Capabilities", "Plugin")},
        {"run_named", text("Run \"%s\"")},
        {"enable_named", text("Enable %s")},
        {"not_available", text("N/A")},
        {"unauthorized", text("Unauthorized for updates")},
        {"not_installed", text("Not installed")},
        {"config_loading", text("Loading the plugin…")},
        {"config_no_capabilities", text("This plugin exposes no capabilities")},
        {"config_activate", text("Activate this plugin to configure its capabilities")},
        {"invalid_json", text("Invalid JSON")},
        {"view_on_cloud", text("View on OrcaCloud <a>here</a>")},
        {"status_activated", text("Activated")},
        {"status_loading", text("Loading")},
        {"status_error", text("Error")},
        {"status_runtime_error", text("Runtime error")},
        {"status_inactive", text("Inactive")},
        {"status_activated_desc", text("This plugin is active and ready to be used.")},
        {"status_loading_desc", text("This plugin is still loading.")},
        {"status_error_desc", text("This plugin is blocked until its error is fixed.")},
        {"status_runtime_error_desc", text("This plugin is loaded but a capability reported an error.")},
        {"status_inactive_desc", text("This plugin is inactive. Activate it to install or load it.")},
        {"select_plugin", text("Select a plugin to view its status and details.")},
        {"orphaned_note", text("Orphaned: This plugin is no longer subscribed or available in OrcaCloud. The local copy remains installed and can still be used.")},
        {"newer_version_note", text("A newer plugin version is available.")},
        {"unauthorized_note", text("Cloud updates are unavailable because this plugin is unauthorized for updates.")},
    };
}

PluginSource source_of(const PluginDescriptor& descriptor)
{
    if (!descriptor.is_cloud_plugin() || !descriptor.cloud.has_value())
        return PluginSource::Local;
    if (descriptor.cloud->orphaned)
        return PluginSource::Orphaned;
    if (descriptor.cloud->is_mine)
        return PluginSource::Mine;
    return PluginSource::Subscribed;
}

} // namespace

PluginsDialog::PluginsDialog(wxWindow* parent)
    : DPIDialog(parent, wxID_ANY, _L("Plugins"), wxDefaultPosition, wxDefaultSize,
                wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER | wxMAXIMIZE_BOX)
    , m_poll(this)
{
    wxString path = from_u8((boost::filesystem::path(resources_dir()) / "web/dialog/PluginsDialog/index.html").string());
#ifdef __WIN32__
    path.Replace("\\", "/");
#endif
    m_browser = WebView::CreateWebView(this, wxEmptyString);

    auto* root = new wxBoxSizer(wxVERTICAL);
    if (m_browser != nullptr) {
        root->Add(m_browser, 1, wxEXPAND);
        m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PluginsDialog::on_script_message, this);
        // Theme variables and translated strings have to be in place before the page scripts run.
        // Upstream does this with document-start user scripts on the web view host.
        const nlohmann::json strings = page_strings();
        m_browser->AddUserScript(wxString::FromUTF8(theme_user_script()));
        m_browser->AddUserScript(wxString::FromUTF8("window.ORCA_UI_STRINGS = " + strings.dump() + ";"));
        m_browser->LoadURL("file://" + path);
    }
    SetSizer(root);
    SetSize(FromDIP(wxSize(1100, 760)));
    SetMinSize(FromDIP(wxSize(760, 560)));
    CenterOnParent();

    Bind(wxEVT_TIMER, &PluginsDialog::on_poll, this);
    Bind(wxEVT_CLOSE_WINDOW, &PluginsDialog::on_close, this);
    wxGetApp().UpdateDlgDarkUI(this);
}

PluginsDialog::~PluginsDialog()
{
    m_alive->store(false);
    if (m_poll.IsRunning())
        m_poll.Stop();
}

void PluginsDialog::on_dpi_changed(const wxRect&)
{
    SetMinSize(FromDIP(wxSize(760, 560)));
    Layout();
}

void PluginsDialog::on_close(wxCloseEvent& event)
{
    if (m_script_running) {
        event.Veto();
        return;
    }
    if (m_poll.IsRunning())
        m_poll.Stop();
    Destroy();
}

void PluginsDialog::send_json(const nlohmann::json& payload)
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

void PluginsDialog::show_status(const wxString& message, const char* level)
{
    nlohmann::json payload;
    payload["command"] = "status_message";
    payload["message"] = into_u8(message);
    payload["level"]   = level_or_info(level);
    send_json(payload);
}

void PluginsDialog::send_plugins()
{
    PluginManager& manager = PluginManager::instance();
    const std::vector<PluginDescriptor> descriptors = manager.get_plugin_descriptors(true);

    struct Listed
    {
        PluginRow row;
        nlohmann::json item;
    };
    std::vector<Listed> listed;
    listed.reserve(descriptors.size());

    for (const PluginDescriptor& descriptor : descriptors) {
        if (descriptor.plugin_key.empty())
            continue;

        const bool loaded  = manager.is_plugin_loaded(descriptor.plugin_key);
        const bool loading = manager.is_plugin_load_in_progress(descriptor.plugin_key);
        const std::string load_error = manager.get_plugin_load_error(descriptor.plugin_key);
        const bool has_error = descriptor.has_error() || !load_error.empty();
        const auto capabilities = manager.get_plugin_capabilities(descriptor.plugin_key, PluginCapabilityType::Unknown, false);

        Listed listed_row;
        listed_row.row.plugin_key   = descriptor.plugin_key;
        listed_row.row.display_name = descriptor.name.empty() ? descriptor.plugin_key : descriptor.name;
        listed_row.row.sort_version = descriptor.installed_version.empty() ? descriptor.latest_available_version() : descriptor.installed_version;
        listed_row.row.source       = source_of(descriptor);
        listed_row.row.status       = resolve_plugin_status(loading, has_error, loaded);

        nlohmann::json caps = nlohmann::json::array();
        std::vector<std::string> type_labels;
        std::vector<PluginCapabilityId> config_ids;
        bool has_script = false;
        bool has_enabled_script = false;
        for (const auto& capability : capabilities) {
            if (!capability)
                continue;
            const std::string type_label = PluginConfig::capability_type_label(capability->type());
            if (std::find(type_labels.begin(), type_labels.end(), type_label) == type_labels.end())
                type_labels.push_back(type_label);
            if (listed_row.row.type_key.empty())
                listed_row.row.type_key = plugin_capability_type_to_string(capability->type());

            const bool is_script = capability->type() == PluginCapabilityType::Script;
            has_script = has_script || is_script;
            has_enabled_script = has_enabled_script || (is_script && capability->is_enabled());

            nlohmann::json cap;
            cap["name"]          = capability->name();
            cap["type"]          = type_label;
            cap["type_key"]      = plugin_capability_type_to_string(capability->type());
            cap["enabled"]       = capability->is_enabled();
            cap["can_toggle"]    = loaded && !loading;
            cap["can_run"]       = loaded && !loading && is_script && capability->is_enabled() && !has_error;
            cap["has_config_ui"] = capability->config_ui_available();
            caps.push_back(std::move(cap));
            config_ids.push_back(capability->identity());
        }

        nlohmann::json changelog = nlohmann::json::array();
        for (const PluginChangelog& entry : descriptor.changelog) {
            nlohmann::json change;
            change["version"]      = entry.version;
            change["changelog"]    = entry.changelog;
            change["created_time"] = entry.created_time;
            changelog.push_back(std::move(change));
        }

        nlohmann::json actions = nlohmann::json::array();
        auto add_action = [&actions](const char* id, const wxString& label, bool danger) {
            nlohmann::json action;
            action["id"]      = id;
            action["label"]   = into_u8(label);
            action["enabled"] = true;
            action["danger"]  = danger;
            actions.push_back(std::move(action));
        };
        if (descriptor.has_local_package()) {
            add_action("delete_plugin", _L("Delete"), true);
            add_action("open_folder", _L("Show in folder"), false);
            add_action("reload_plugin", _L("Reload"), false);
            add_action("clear_cache_reload_plugin", _L("Delete cache and reload"), false);
        }

        const std::string error_text = !load_error.empty() ? load_error : descriptor.normalized_error();
        nlohmann::json item;
        item["plugin_key"]            = descriptor.plugin_key;
        item["plugin_id"]             = descriptor.plugin_key;
        item["name"]                  = listed_row.row.display_name;
        item["label"]                 = listed_row.row.display_name;
        item["description"]           = descriptor.description.empty() ? std::string(into_u8(_L("No description."))) : descriptor.description;
        item["author"]                = descriptor.author;
        item["version"]               = descriptor.version;
        item["installed_version"]     = descriptor.has_local_package() ? listed_row.row.sort_version : std::string{};
        item["latest_version"]        = descriptor.latest_available_version();
        item["type"]                  = listed_row.row.type_key;
        item["type_key"]              = listed_row.row.type_key;
        item["types"]                 = type_labels;
        item["capabilities"]          = std::move(caps);
        item["config_capabilities"]   = PluginConfig::capabilities_payload(config_ids);
        item["changelog"]             = std::move(changelog);
        item["source"]                = to_string(listed_row.row.source);
        item["status"]                = to_string(listed_row.row.status);
        item["is_loaded"]             = loaded;
        item["error"]                 = error_text;
        item["update_status"]         = "normal";
        item["unauthorized"]          = false;
        item["context_actions"]       = std::move(actions);
        item["update_available"]      = false;
        item["can_toggle"]            = descriptor.has_local_package() && !loading;
        item["has_script_capability"] = has_script;
        item["can_run_script"]        = loaded && !loading && has_enabled_script && !has_error;
        item["sharing_token"]         = descriptor.sharing_token;
        item["thumbnail_url"]         = descriptor.thumbnail_url;
        item["installed"]             = descriptor.has_local_package();
        item["orphaned"]              = descriptor.cloud.has_value() && descriptor.cloud->orphaned;
        listed_row.item               = std::move(item);
        listed.push_back(std::move(listed_row));
    }

    std::vector<PluginRow> order;
    order.reserve(listed.size());
    for (const Listed& row : listed)
        order.push_back(row.row);
    sort_plugin_items_for_dialog(order, m_sort_key, m_sort_order);

    nlohmann::json response;
    response["command"]        = "list_plugins";
    response["install_action"] = m_install_action;
    response["sort_key"]       = to_string(m_sort_key);
    response["sort_order"]     = to_string(m_sort_order);
    response["data"]           = nlohmann::json::array();
    for (const PluginRow& row : order) {
        const auto found = std::find_if(listed.begin(), listed.end(), [&row](const Listed& item) {
            return item.row.plugin_key == row.plugin_key;
        });
        if (found != listed.end())
            response["data"].push_back(found->item);
    }
    send_json(response);
}

void PluginsDialog::watch_load(const std::string& plugin_key)
{
    m_watch_key = plugin_key;
    if (!m_poll.IsRunning())
        m_poll.Start(200);
}

void PluginsDialog::on_poll(wxTimerEvent&)
{
    if (m_watch_key.empty() || !PluginManager::instance().is_plugin_load_in_progress(m_watch_key)) {
        const std::string key = m_watch_key;
        m_watch_key.clear();
        if (m_poll.IsRunning())
            m_poll.Stop();
        send_plugins();
        if (!key.empty()) {
            const std::string error = PluginManager::instance().get_plugin_load_error(key);
            if (!error.empty())
                show_status(format_wxstr(_L("Failed to activate \"%1%\"."), from_u8(key)), "error");
            else if (PluginManager::instance().is_plugin_loaded(key))
                show_status(format_wxstr(_L("Activated \"%1%\"."), from_u8(key)), "success");
        }
    }
}

void PluginsDialog::on_script_message(wxWebViewEvent& event)
{
    nlohmann::json payload = nlohmann::json::parse(into_u8(event.GetString()), nullptr, false);
    if (payload.is_discarded() || !payload.is_object())
        return;

    wxGetApp().CallAfter([this, alive = m_alive, payload = std::move(payload)]() {
        if (alive->load(std::memory_order_acquire))
            handle_command(payload);
    });
}

void PluginsDialog::handle_command(const nlohmann::json& payload)
{
    const std::string command = payload.value("command", "");
    if (command == "request_plugins") {
        send_plugins();
    } else if (command == "refresh_plugins") {
        PluginManager::instance().rescan_plugins();
        send_plugins();
        show_status(_L("Plugins refreshed."), "success");
    } else if (command == "set_plugin_sort") {
        m_sort_key   = plugin_sort_key_from_string(payload.value("sort_key", ""), m_sort_key);
        m_sort_order = plugin_sort_order_from_string(payload.value("sort_order", ""), m_sort_order);
        send_plugins();
    } else if (command == "set_plugin_install_action") {
        const std::string action = payload.value("action", "");
        if (action == "explore" || action == "install-local")
            m_install_action = action;
    } else if (command == "toggle_plugin") {
        const std::string key = payload.value("plugin_key", "");
        const bool enabled = payload.value("enabled", false);
        if (key.empty())
            return;
        PluginManager& manager = PluginManager::instance();
        if (enabled) {
            if (!manager.is_plugin_loaded(key) && !manager.is_plugin_load_in_progress(key))
                manager.load_plugin(key, false);
            watch_load(key);
        } else if (manager.is_plugin_loaded(key)) {
            manager.unload_plugin(key);
            send_plugins();
        } else {
            send_plugins();
        }
    } else if (command == "toggle_plugin_capability") {
        const PluginCapabilityId id{plugin_capability_type_from_string(payload.value("capability_type", "")),
                                    payload.value("capability_name", ""), payload.value("plugin_key", "")};
        PluginManager::instance().set_capability_enabled(id, payload.value("enabled", false));
        send_plugins();
    } else if (command == "install_local_plugin") {
        // TRN: file-dialog filter. Keep the "|*.py;*.whl" suffix unchanged.
        wxFileDialog dialog(this, _L("Select plugin package"), wxEmptyString, wxEmptyString,
                            _L("Plugin files (*.py;*.whl)|*.py;*.whl"),
                            wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dialog.ShowModal() != wxID_OK)
            return;

        const boost::filesystem::path package_file = into_path(dialog.GetPath());
        std::string extension = package_file.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (extension != ".py" && extension != ".whl") {
            show_status(_L("Select a .py or .whl plugin package."), "error");
            return;
        }

        PluginDescriptor inspected;
        bool existing_installation = false;
        std::string error;
        if (!PluginManager::instance().inspect_local_plugin_package(package_file, inspected, existing_installation, error)) {
            show_status(format_wxstr(_L("Failed to install the plugin: %1%"), from_u8(error)), "error");
            return;
        }
        if (existing_installation) {
            const wxString plugin_name = from_u8(inspected.name.empty() ? package_file.filename().string() : inspected.name);
            wxMessageDialog confirm(
                this,
                format_wxstr(_L("Plugin \"%1%\" is already installed.\n\nInstalling this package will overwrite the existing plugin."), plugin_name),
                _L("Overwrite Plugin"), wxOK | wxCANCEL | wxCANCEL_DEFAULT | wxICON_WARNING);
            confirm.SetOKCancelLabels(_L("Overwrite"), _L("Cancel"));
            if (confirm.ShowModal() != wxID_OK)
                return;
        }

        PluginDescriptor installed;
        if (!PluginManager::instance().install_plugin(package_file, installed, error)) {
            show_status(format_wxstr(_L("Failed to install the plugin: %1%"), from_u8(error)), "error");
            return;
        }
        PluginManager::instance().rescan_plugins();
        send_plugins();
        show_status(_L("Plugin installed."), "success");
    } else if (command == "run_script_plugin_capability") {
        const std::string key = payload.value("plugin_key", "");
        const std::string name = payload.value("capability_name", "");
        if (key.empty() || name.empty() || m_script_running)
            return;
        m_script_running = true;
        std::string error;
        const ExecutionResult result = PluginManager::instance().run_script_capability(key, name, error);
        m_script_running = false;
        if (!error.empty())
            show_status(format_wxstr(_L("Script failed: %1%"), from_u8(error)), "error");
        else if (result.status == PluginResult::Success)
            show_status(result.message.empty() ? wxString(_L("Script finished.")) : format_wxstr(_L("Script finished: %1%"), from_u8(result.message)), "success");
        else
            show_status(format_wxstr(_L("Script failed: %1%"), from_u8(result.message)), "error");
        send_plugins();
    } else if (command == "plugin_menu_action") {
        const std::string key = payload.value("plugin_key", "");
        const std::string action = payload.value("action", "");
        PluginManager& manager = PluginManager::instance();
        PluginDescriptor descriptor;
        if (!manager.try_get_plugin_descriptor(key, descriptor))
            return;
        if (action == "open_folder") {
            if (!descriptor.plugin_root.empty())
                desktop_open_any_folder(descriptor.plugin_root);
        } else if (action == "delete_plugin") {
            MessageDialog confirm(this, format_wxstr(_L("Delete \"%1%\"?"), from_u8(descriptor.name.empty() ? key : descriptor.name)),
                                  _L("Delete Plugin"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
            if (confirm.ShowModal() != wxID_YES)
                return;
            std::string error;
            if (manager.is_plugin_loaded(key))
                manager.unload_plugin(key);
            if (!manager.delete_plugin(key, error)) {
                show_status(format_wxstr(_L("Failed to delete the plugin: %1%"), from_u8(error)), "error");
                return;
            }
            manager.rescan_plugins();
            send_plugins();
            show_status(_L("Plugin deleted."), "success");
        } else if (action == "reload_plugin" || action == "clear_cache_reload_plugin") {
            if (manager.is_plugin_loaded(key))
                manager.unload_plugin(key);
            manager.load_plugin(key, false);
            watch_load(key);
        } else {
            show_status(_L("Cloud plugins are not available."), "info");
        }
    } else if (command == "get_capability_config" || command == "save_capability_config" || command == "restore_capability_config") {
        const PluginCapabilityId id{plugin_capability_type_from_string(payload.value("capability_type", "")),
                                    payload.value("capability_name", ""), payload.value("plugin_key", "")};
        if (command == "get_capability_config")
            send_json(PluginConfig::get_config_response(id));
        else if (command == "restore_capability_config")
            send_json(PluginConfig::restore_config_response(id));
        else {
            const nlohmann::json config = payload.contains("config") ? payload.at("config") : nlohmann::json::object();
            send_json(PluginConfig::save_config_response(id, config));
        }
    } else if (command == "open_plugin_hub" || command == "update_plugin" || command == "open_plugin_on_cloud" || command == "open_terminal") {
        show_status(_L("Cloud plugins are not available."), "info");
    }
}

}} // namespace Slic3r::GUI
