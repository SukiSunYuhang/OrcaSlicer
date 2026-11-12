#pragma once

#include "GUI_Utils.hpp"
#include "PluginSort.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <memory>
#include <string>

#include <wx/timer.h>

class wxWebView;
class wxWebViewEvent;

namespace Slic3r { namespace GUI {

// Hosts the upstream plugins page. Local load, unload, install and script run go through
// PluginManager. Cloud install and update are not offered.
class PluginsDialog : public DPIDialog
{
public:
    explicit PluginsDialog(wxWindow* parent);
    ~PluginsDialog() override;

private:
    void on_dpi_changed(const wxRect& suggested_rect) override;
    void on_script_message(wxWebViewEvent& event);
    void on_poll(wxTimerEvent& event);
    void on_close(wxCloseEvent& event);

    void handle_command(const nlohmann::json& payload);
    void send_json(const nlohmann::json& payload);
    void send_plugins();
    void show_status(const wxString& message, const char* level);
    void watch_load(const std::string& plugin_key);

    wxWebView* m_browser{ nullptr };
    wxTimer    m_poll;
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
    std::string m_watch_key;
    std::string m_install_action = "install-local";
    PluginSortKey m_sort_key = PluginSortKey::None;
    PluginSortOrder m_sort_order = PluginSortOrder::Asc;
    bool m_script_running{ false };
};

}} // namespace Slic3r::GUI
