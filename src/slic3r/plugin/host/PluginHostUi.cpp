#include "PluginHostUi.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/PluginJsonPy.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <wx/dialog.h>
#include <wx/panel.h>
#include <wx/thread.h>
#include <wx/filename.h>
#include <wx/filesys.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/webview.h>

#ifdef __WXGTK__
#include <gtk/gtk.h>
#endif

namespace py = pybind11;
using json   = nlohmann::json;

namespace Slic3r {
namespace {

constexpr char WINDOW_BRIDGE_JS[] = R"JS(
<script>
(function () {
  if (window.orca) return;
  var handlers = [];
  function deliver(payload, attempts) {
    try {
      if (window.wx && typeof window.wx.postMessage === "function") {
        window.wx.postMessage(payload);
        return;
      }
    } catch (e) {}
    if (attempts < 100)
      window.setTimeout(function () { deliver(payload, attempts + 1); }, 25);
  }
  function send(kind, data) {
    deliver(JSON.stringify({
      channel: "orca", kind: kind, data: (data === undefined ? null : data)
    }), 0);
  }
  window.orca = {
    postMessage: function (data) { send("message", data); },
    submit: function (data) { send("submit", data); },
    close: function () { send("close"); },
    onMessage: function (callback) {
      if (typeof callback === "function") handlers.push(callback);
    }
  };
  window.__orcaDispatch = function (payload) {
    var data = payload ? payload.data : null;
    for (var i = 0; i < handlers.length; i++) {
      try { handlers[i](data); } catch (e) {}
    }
  };
})();
</script>
)JS";

constexpr long WINDOW_MODELESS = 0;
constexpr long WINDOW_MODAL    = 1L << 0;

struct UiWindowHandle
{
    int id = 0;
};

class HostHtmlWindow : public wxDialog
{
public:
    HostHtmlWindow(wxWindow* parent, const wxString& title, const wxSize& size, bool modal)
        : wxDialog(parent, wxID_ANY, title, wxDefaultPosition, size,
                   wxSYSTEM_MENU | wxCAPTION | wxCLOSE_BOX | wxMAXIMIZE_BOX | wxRESIZE_BORDER)
        , m_modal(modal)
    {
        m_web = WebView::CreateWebView(this, "about:blank");
        if (m_web == nullptr)
            throw std::runtime_error("WebView could not be created");

        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(m_web, 1, wxEXPAND);
        SetSizer(sizer);

        Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &HostHtmlWindow::on_script_message, this, m_web->GetId());
        Bind(wxEVT_CLOSE_WINDOW, &HostHtmlWindow::on_close_window, this);

        GUI::wxGetApp().UpdateDlgDarkUI(this);
    }

    ~HostHtmlWindow() override { release_callbacks(); }

    void load_html(const wxString& html, const wxString&)
    {
        // wxWebViewEdge::DoSetPage drops the HTML while the WebView2 controller is still
        // being created, and the pending document is about:blank. Write the page after
        // that first load settles.
        wxString page = html;
        if (page.Find("__orcaDispatch") == wxNOT_FOUND) {
            const int head = page.Find("</head>");
            if (head != wxNOT_FOUND)
                page.insert(head, WINDOW_BRIDGE_JS);
            else
                page.Prepend(WINDOW_BRIDGE_JS);
        }
        m_pending_html = std::move(page);
        m_web->Bind(wxEVT_WEBVIEW_LOADED, &HostHtmlWindow::on_bootstrap_finished, this);
        m_web->Bind(wxEVT_WEBVIEW_ERROR, &HostHtmlWindow::on_bootstrap_finished, this);
        m_web->Show();
        Layout();
    }

    void set_handlers(py::object on_message, py::object on_close, py::object on_submit, std::string plugin_key,
                      std::string capability)
    {
        m_on_message = std::move(on_message);
        m_on_close   = std::move(on_close);
        m_on_submit  = std::move(on_submit);
        m_plugin_key = std::move(plugin_key);
        m_capability = std::move(capability);
    }

    // A modeless window can be maximized on X11. Modal ones stay dialogs so the window
    // manager keeps routing focus from the parent to them.
    void use_normal_window_type()
    {
#ifdef __WXGTK__
        gtk_window_set_type_hint(GTK_WINDOW(m_widget), GDK_WINDOW_TYPE_HINT_NORMAL);
        gtk_window_set_skip_taskbar_hint(GTK_WINDOW(m_widget), TRUE);
#endif
    }

    void post_json(const std::string& payload)
    {
        if (m_web == nullptr || !m_open)
            return;
        const wxString script = "if (window.__orcaDispatch) window.__orcaDispatch({data:" + wxString::FromUTF8(payload.c_str()) + "});";
        WebView::RunScript(m_web, script);
    }

    void request_close()
    {
        if (!m_open)
            return;
        Close();
    }

private:
    void release_callbacks()
    {
        if (!PythonInterpreter::instance().is_initialized()) {
            m_on_message.release();
            m_on_close.release();
            m_on_submit.release();
            return;
        }
        py::gil_scoped_acquire gil;
        m_on_message = py::object();
        m_on_close   = py::object();
        m_on_submit  = py::object();
    }

    // Caller holds the GIL. The audit scope is destroyed before that GIL is released.
    void call_handler(const py::object& callback, bool pass_argument, const py::object& argument)
    {
        if (!callback || callback.is_none())
            return;
        ScopedPluginAuditContext scope(m_plugin_key, m_capability);
        try {
            if (pass_argument)
                callback(argument);
            else
                callback();
        } catch (py::error_already_set& err) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui callback raised: " << err.what();
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui callback raised: " << ex.what();
        }
    }

    void on_bootstrap_finished(wxWebViewEvent& evt)
    {
        evt.Skip();
        if (m_pending_html.empty() || m_web == nullptr || m_web->GetNativeBackend() == nullptr)
            return;
        const wxString page = m_pending_html;
        m_pending_html.clear();
        CallAfter([this, page] {
            if (m_web != nullptr && m_web->GetNativeBackend() != nullptr)
                m_web->SetPage(page, wxString());
        });
    }

    void on_script_message(wxWebViewEvent& evt)
    {
        json message;
        try {
            message = json::parse(std::string(evt.GetString().utf8_str()));
        } catch (const std::exception&) {
            return;
        }
        if (!message.is_object() || message.value("channel", "") != "orca")
            return;
        const std::string kind = message.value("kind", "");
        if (kind == "message") {
            if (!PythonInterpreter::instance().is_initialized())
                return;
            py::gil_scoped_acquire gil;
            py::object data = message.contains("data") ? json_to_py(message["data"]) : py::none();
            call_handler(m_on_message, true, data);
            return;
        }
        if (kind == "submit") {
            py::object data = py::none();
            if (PythonInterpreter::instance().is_initialized()) {
                py::gil_scoped_acquire gil;
                data = message.contains("data") ? json_to_py(message["data"]) : py::none();
            }
            finish(true, data);
            return;
        }
        if (kind == "close")
            finish(false, py::none());
    }

    // Submit fires on_submit once and does not also fire on_close. The GIL is released
    // before EndModal or Close, so the nested loop can run Python again.
    void finish(bool submitted, const py::object& data)
    {
        if (!m_open)
            return;
        m_open = false;
        if (PythonInterpreter::instance().is_initialized()) {
            py::gil_scoped_acquire gil;
            if (submitted)
                call_handler(m_on_submit, true, data);
            else
                fire_close();
            m_close_fired = true;
            m_on_message  = py::object();
            m_on_close    = py::object();
            m_on_submit   = py::object();
        } else {
            m_on_message.release();
            m_on_close.release();
            m_on_submit.release();
            m_close_fired = true;
        }
        if (m_modal)
            EndModal(submitted ? wxID_OK : wxID_CANCEL);
        else
            Close();
    }

    void fire_close()
    {
        if (m_close_fired)
            return;
        m_close_fired = true;
        call_handler(m_on_close, false, py::none());
    }

    void on_close_window(wxCloseEvent&)
    {
        if (!m_open) {
            if (!m_modal)
                Destroy();
            return;
        }
        m_open = false;
        if (PythonInterpreter::instance().is_initialized()) {
            py::gil_scoped_acquire gil;
            fire_close();
            m_on_message = py::object();
            m_on_close   = py::object();
            m_on_submit  = py::object();
        } else {
            m_close_fired = true;
            m_on_message.release();
            m_on_close.release();
            m_on_submit.release();
        }
        if (m_modal) {
            EndModal(wxID_CANCEL);
            return;
        }
        Destroy();
    }

    wxWebView*  m_web = nullptr;
    wxString    m_pending_html;
    py::object  m_on_message;
    py::object  m_on_close;
    py::object  m_on_submit;
    std::string m_plugin_key;
    std::string m_capability;
    bool        m_open        = true;
    bool        m_modal       = false;
    bool        m_close_fired = false;
};

const char* const DOCK_POSITIONS[] = {"left", "right", "bottom", "float"};

std::string dock_pane_name(const std::string& plugin_key, const std::string& title)
{
    std::string name = "plugin:" + plugin_key + ":" + title;
    std::replace_if(name.begin(), name.end(), [](char c) { return c == '|' || c == ';' || c == '=' || c == '\\'; }, '_');
    return name;
}

class HostDockPanel : public wxPanel
{
public:
    HostDockPanel(wxWindow* parent, const wxString& title)
        : wxPanel(parent, wxID_ANY)
    {
        m_web = WebView::CreateWebView(this, "about:blank");
        if (m_web == nullptr)
            throw std::runtime_error("WebView could not be created");

        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(m_web, 1, wxEXPAND);
        SetSizer(sizer);
        SetName(title);

        Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &HostDockPanel::on_script_message, this, m_web->GetId());
        m_web->Bind(wxEVT_WEBVIEW_NEWWINDOW, [](wxWebViewEvent& event) { event.Veto(); });
    }

    ~HostDockPanel() override { release_callbacks(); }

    void load_html(const wxString& html)
    {
        wxString page = html;
        if (page.Find("__orcaDispatch") == wxNOT_FOUND) {
            const int head = page.Find("</head>");
            if (head != wxNOT_FOUND)
                page.insert(head, WINDOW_BRIDGE_JS);
            else
                page.Prepend(WINDOW_BRIDGE_JS);
        }
        m_pending_html = std::move(page);
        m_web->Bind(wxEVT_WEBVIEW_LOADED, &HostDockPanel::on_bootstrap_finished, this);
        m_web->Bind(wxEVT_WEBVIEW_ERROR, &HostDockPanel::on_bootstrap_finished, this);
        m_web->Show();
        Layout();
    }

    void set_handlers(py::object on_message, py::object on_close, std::string plugin_key, std::string capability)
    {
        m_on_message = std::move(on_message);
        m_on_close   = std::move(on_close);
        m_plugin_key = std::move(plugin_key);
        m_capability = std::move(capability);
    }

    void post_json(const std::string& payload)
    {
        if (m_web == nullptr)
            return;
        const wxString script = "if (window.__orcaDispatch) window.__orcaDispatch({data:" + wxString::FromUTF8(payload.c_str()) + "});";
        WebView::RunScript(m_web, script);
    }

    void notify_closed()
    {
        if (m_closing)
            return;
        m_closing = true;
        if (!PythonInterpreter::instance().is_initialized())
            return;
        py::gil_scoped_acquire gil;
        call_handler(m_on_close, false, py::none());
    }

    void request_close()
    {
        if (m_closing)
            return;
        notify_closed();
        if (GUI::Plater* plater = GUI::wxGetApp().plater())
            plater->remove_dock_pane(this);
        else
            Destroy();
    }

    void set_shown(bool show)
    {
        if (GUI::Plater* plater = GUI::wxGetApp().plater())
            plater->show_dock_pane(this, show);
    }

private:
    void release_callbacks()
    {
        if (!PythonInterpreter::instance().is_initialized()) {
            m_on_message.release();
            m_on_close.release();
            return;
        }
        py::gil_scoped_acquire gil;
        m_on_message = py::object();
        m_on_close   = py::object();
    }

    void call_handler(const py::object& callback, bool pass_argument, const py::object& argument)
    {
        if (!callback || callback.is_none())
            return;
        ScopedPluginAuditContext scope(m_plugin_key, m_capability);
        try {
            if (pass_argument)
                callback(argument);
            else
                callback();
        } catch (py::error_already_set& err) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui callback raised: " << err.what();
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui callback raised: " << ex.what();
        }
    }

    void on_bootstrap_finished(wxWebViewEvent& evt)
    {
        evt.Skip();
        if (m_pending_html.empty() || m_web == nullptr || m_web->GetNativeBackend() == nullptr)
            return;
        const wxString page = m_pending_html;
        m_pending_html.clear();
        CallAfter([this, page] {
            if (m_web != nullptr && m_web->GetNativeBackend() != nullptr)
                m_web->SetPage(page, wxString());
        });
    }

    void on_script_message(wxWebViewEvent& evt)
    {
        json message;
        try {
            message = json::parse(std::string(evt.GetString().utf8_str()));
        } catch (const std::exception&) {
            return;
        }
        if (!message.is_object() || message.value("channel", "") != "orca")
            return;
        const std::string kind = message.value("kind", "");
        if (kind == "close") {
            request_close();
            return;
        }
        if (kind != "message" || !PythonInterpreter::instance().is_initialized())
            return;

        py::gil_scoped_acquire gil;
        py::object data = message.contains("data") ? json_to_py(message["data"]) : py::none();
        call_handler(m_on_message, true, data);
    }

    wxWebView*  m_web = nullptr;
    wxString    m_pending_html;
    py::object  m_on_message;
    py::object  m_on_close;
    std::string m_plugin_key;
    std::string m_capability;
    bool        m_closing = false;
};

std::mutex                        g_windows_mutex;
std::map<int, HostHtmlWindow*>    g_windows;
std::map<int, HostDockPanel*>     g_dock_panels;
std::atomic<int>                  g_next_id{1};

HostHtmlWindow* find_window(int id)
{
    std::lock_guard<std::mutex> lock(g_windows_mutex);
    const auto it = g_windows.find(id);
    return it == g_windows.end() ? nullptr : it->second;
}

void forget_window(int id)
{
    std::lock_guard<std::mutex> lock(g_windows_mutex);
    g_windows.erase(id);
}

void run_on_ui(const std::function<void()>& fn)
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("The application is not running");
    if (wxIsMainThread()) {
        fn();
        return;
    }

    std::promise<std::string> done;
    wxTheApp->CallAfter([&fn, &done] {
        try {
            fn();
            done.set_value({});
        } catch (const std::exception& ex) {
            done.set_value(ex.what());
        } catch (...) {
            done.set_value("create_window failed");
        }
    });
    const std::string error = done.get_future().get();
    if (!error.empty())
        throw std::runtime_error(error);
}

wxString plugin_base_url()
{
    const std::string plugin_key = PluginAuditManager::instance().current_plugin();
    if (plugin_key.empty())
        return "about:blank";
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) || descriptor.plugin_root.empty())
        return "about:blank";
    return wxFileSystem::FileNameToURL(wxFileName::DirName(wxString::FromUTF8(descriptor.plugin_root.c_str())));
}

struct WindowRequest
{
    std::string html;
    std::string title;
    std::string plugin_key;
    std::string capability;
    wxString    base_url;
    int         width  = 0;
    int         height = 0;
    int         id     = 0;
    bool        modal  = false;
    py::object  on_message;
    py::object  on_close;
    py::object  on_submit;
};

void release_window_request(const std::shared_ptr<WindowRequest>& request)
{
    if (!PythonInterpreter::instance().is_initialized()) {
        request->on_message.release();
        request->on_close.release();
        request->on_submit.release();
        return;
    }
    py::gil_scoped_acquire gil;
    request->on_message = py::object();
    request->on_close   = py::object();
    request->on_submit  = py::object();
}

bool window_slot_exists(int id)
{
    std::lock_guard<std::mutex> lock(g_windows_mutex);
    return g_windows.find(id) != g_windows.end();
}

// Runs on the UI thread. A modal window's ShowModal stays on this stack until the
// page submits, the page calls close, or the user dismisses it. The caller must
// not be waiting on this function for a modal window, or the plugin thread that
// opened it cannot run again until the dialog is gone.
void present_window(const std::shared_ptr<WindowRequest>& request)
{
    if (GUI::wxGetApp().is_closing() || (request->modal && !window_slot_exists(request->id))) {
        if (request->modal)
            forget_window(request->id);
        release_window_request(request);
        return;
    }

    HostHtmlWindow* window = nullptr;
    {
        py::gil_scoped_acquire gil;
        wxWindow* parent = GUI::wxGetApp().mainframe;
        window = new HostHtmlWindow(parent, wxString::FromUTF8(request->title.c_str()),
                                    parent != nullptr ? parent->FromDIP(wxSize(request->width, request->height))
                                                      : wxSize(request->width, request->height),
                                    request->modal);
        window->set_handlers(std::move(request->on_message), std::move(request->on_close), std::move(request->on_submit),
                             request->plugin_key, request->capability);
        window->load_html(wxString::FromUTF8(request->html.c_str()), request->base_url);
        window->CentreOnParent();
        const int id = request->id;
        window->Bind(wxEVT_DESTROY, [id](wxWindowDestroyEvent&) { forget_window(id); });
        std::lock_guard<std::mutex> lock(g_windows_mutex);
        g_windows[id] = window;
    }

    if (request->modal) {
        window->ShowModal();
        if (find_window(request->id) != nullptr)
            window->Destroy();
        return;
    }
    window->use_normal_window_type();
    window->Show();
}

UiWindowHandle open_window(std::string html, std::string title, int width, int height, py::object on_message,
                           py::object on_close, py::object on_submit, bool modal)
{
    // Copy the Python objects here, while the calling thread still holds the GIL.
    // The UI thread takes the GIL again before it touches them.
    auto request          = std::make_shared<WindowRequest>();
    request->html         = std::move(html);
    request->title        = std::move(title);
    request->plugin_key   = PluginAuditManager::instance().current_plugin();
    request->capability   = PluginAuditManager::instance().current_capability();
    request->base_url     = plugin_base_url();
    request->width        = width;
    request->height       = height;
    request->id           = g_next_id.fetch_add(1);
    request->modal        = modal;
    request->on_message   = std::move(on_message);
    request->on_close     = std::move(on_close);
    request->on_submit    = std::move(on_submit);

    if (modal) {
        if (wxTheApp == nullptr)
            throw std::runtime_error("The application is not running");
        {
            std::lock_guard<std::mutex> lock(g_windows_mutex);
            g_windows.emplace(request->id, nullptr);
        }
        // Return the handle before ShowModal. The dialog runs on the next UI turn,
        // including when this call came from a page's script message.
        wxTheApp->CallAfter([request] {
            try {
                present_window(request);
            } catch (const std::exception& ex) {
                BOOST_LOG_TRIVIAL(error) << "orca.host.ui.create_window failed: " << ex.what();
                if (find_window(request->id) != nullptr)
                    find_window(request->id)->Destroy();
                else
                    forget_window(request->id);
                release_window_request(request);
            }
        });
        return UiWindowHandle{request->id};
    }

    {
        py::gil_scoped_release release;
        run_on_ui([request] {
            try {
                present_window(request);
            } catch (const std::exception& ex) {
                forget_window(request->id);
                release_window_request(request);
                throw std::runtime_error(ex.what());
            }
        });
    }
    return UiWindowHandle{request->id};
}

void post_to_window(int id, py::object data)
{
    json payload;
    {
        py::gil_scoped_acquire gil;
        payload = py_to_json(data);
    }
    const std::string text = payload.dump();
    py::gil_scoped_release release;
    run_on_ui([id, text] {
        if (HostHtmlWindow* window = find_window(id)) {
            window->post_json(text);
            return;
        }
        // Reserved by a modal create_window whose dialog has not been created yet.
        if (!window_slot_exists(id))
            throw std::runtime_error("UiWindow is not open");
        if (wxTheApp != nullptr)
            wxTheApp->CallAfter([id, text] {
                if (HostHtmlWindow* created = find_window(id))
                    created->post_json(text);
            });
    });
}

void close_window(int id)
{
    py::gil_scoped_release release;
    run_on_ui([id] {
        if (HostHtmlWindow* window = find_window(id)) {
            window->request_close();
            return;
        }
        if (!window_slot_exists(id) || wxTheApp == nullptr)
            return;
        wxTheApp->CallAfter([id] {
            if (HostHtmlWindow* created = find_window(id))
                created->request_close();
        });
    });
}

bool window_is_open(int id)
{
    bool open = false;
    py::gil_scoped_release release;
    run_on_ui([id, &open] { open = window_slot_exists(id); });
    return open;
}

HostDockPanel* find_dock_panel(int id)
{
    std::lock_guard<std::mutex> lock(g_windows_mutex);
    const auto it = g_dock_panels.find(id);
    return it == g_dock_panels.end() ? nullptr : it->second;
}

void forget_dock_panel(int id)
{
    std::lock_guard<std::mutex> lock(g_windows_mutex);
    g_dock_panels.erase(id);
}

struct UiDockPanelHandle
{
    int id = 0;
};

UiDockPanelHandle open_dock_panel(std::string html, std::string title, int width, int height, py::object on_message,
                                  py::object on_close, std::string dock)
{
    if (std::find(std::begin(DOCK_POSITIONS), std::end(DOCK_POSITIONS), dock) == std::end(DOCK_POSITIONS))
        throw std::invalid_argument("orca.host.ui.create_dock_panel dock must be \"left\", \"right\", \"bottom\" or \"float\"");

    auto request          = std::make_shared<WindowRequest>();
    request->html         = std::move(html);
    request->title        = std::move(title);
    request->plugin_key   = PluginAuditManager::instance().current_plugin();
    request->capability   = PluginAuditManager::instance().current_capability();
    request->base_url     = plugin_base_url();
    request->width        = width > 0 ? width : 320;
    request->height       = height > 0 ? height : 480;
    request->id           = g_next_id.fetch_add(1);
    request->on_message   = std::move(on_message);
    request->on_close     = std::move(on_close);
    const std::string pane_name = dock_pane_name(request->plugin_key, request->title);
    const std::string dock_side = std::move(dock);

    {
        py::gil_scoped_release release;
        run_on_ui([request, pane_name, dock_side] {
            py::gil_scoped_acquire gil;
            GUI::Plater* plater = GUI::wxGetApp().plater();
            if (plater == nullptr)
                throw std::runtime_error("The plate is not available");

            auto* panel = new HostDockPanel(plater, wxString::FromUTF8(request->title.c_str()));
            panel->set_handlers(std::move(request->on_message), std::move(request->on_close), request->plugin_key, request->capability);
            panel->load_html(wxString::FromUTF8(request->html.c_str()));
            const int id = request->id;
            panel->Bind(wxEVT_DESTROY, [id](wxWindowDestroyEvent&) { forget_dock_panel(id); });
            plater->add_dock_pane(panel, pane_name, wxString::FromUTF8(request->title.c_str()), dock_side,
                                  wxSize(request->width, request->height), [panel]() { panel->notify_closed(); });
            std::lock_guard<std::mutex> lock(g_windows_mutex);
            g_dock_panels.emplace(id, panel);
        });
    }
    return UiDockPanelHandle{request->id};
}

void post_to_dock_panel(int id, py::object data)
{
    json payload;
    {
        py::gil_scoped_acquire gil;
        payload = py_to_json(data);
    }
    const std::string text = payload.dump();
    py::gil_scoped_release release;
    run_on_ui([id, text] {
        HostDockPanel* panel = find_dock_panel(id);
        if (panel == nullptr)
            throw std::runtime_error("UiDockPanel is not open");
        panel->post_json(text);
    });
}

void close_dock_panel(int id)
{
    py::gil_scoped_release release;
    run_on_ui([id] {
        if (HostDockPanel* panel = find_dock_panel(id))
            panel->request_close();
    });
}

void show_dock_panel(int id, bool show)
{
    py::gil_scoped_release release;
    run_on_ui([id, show] {
        if (HostDockPanel* panel = find_dock_panel(id))
            panel->set_shown(show);
    });
}

bool dock_panel_is_open(int id)
{
    bool open = false;
    py::gil_scoped_release release;
    run_on_ui([id, &open] { open = find_dock_panel(id) != nullptr; });
    return open;
}

// 0 means nothing is locked. The id is ModelObject::id(), stable for that graphic.
size_t g_locked_object_id = 0;

double round_mm(double value)
{
    return std::round(value * 100.0) / 100.0;
}

// Measurements of the placed mesh, in millimeters. Enough to tell shapes apart the way a mesh file would:
// the box size, the volume, and a spread of vertices. No shape name is assigned here.
py::dict shape_summary(const ModelObject& object)
{
    TriangleMesh mesh = object.raw_mesh();
    if (!object.instances.empty() && object.instances.front() != nullptr)
        mesh.transform(object.instances.front()->get_transformation().get_matrix_no_offset());

    const BoundingBoxf3 box = mesh.bounding_box();
    const Vec3d size = box.size();
    py::dict shape;
    shape["size_mm"] = py::make_tuple(round_mm(size.x()), round_mm(size.y()), round_mm(size.z()));
    shape["volume_mm3"] = round_mm(std::abs(static_cast<double>(mesh.volume())));
    shape["facets"] = mesh.facets_count();
    shape["vertices"] = mesh.its.vertices.size();

    py::list samples;
    const size_t count = mesh.its.vertices.size();
    const size_t step = std::max<size_t>(1, count / 48);
    for (size_t index = 0; index < count && samples.size() < 48; index += step) {
        const Vec3d point = mesh.its.vertices[index].cast<double>() - box.min;
        samples.append(py::make_tuple(round_mm(point.x()), round_mm(point.y()), round_mm(point.z())));
    }
    shape["samples_mm"] = std::move(samples);
    return shape;
}

struct PlateObjectInfo
{
    size_t id = 0;
    std::string name;
    int layers = 0;
    bool ready = false;
    PrintObject* print_object = nullptr;
};

struct PlateSnapshot
{
    bool busy = false;
    Print* print = nullptr;
    std::vector<PlateObjectInfo> objects;
    size_t locked_id = 0;
};

PlateSnapshot read_plate()
{
    if (!wxIsMainThread())
        throw std::runtime_error("The plate can only be read on the UI thread");
    PlateSnapshot out;
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return out;
    out.busy = plater->is_background_process_slicing();
    GUI::PartPlateList& plates = plater->get_partplate_list();
    if (!plates.get_plate_list().empty())
        out.print = &plates.get_current_fff_print();

    // Print keeps its own copy of each ModelObject. Match that copy by ObjectID.
    std::map<size_t, PrintObject*> printed;
    if (!out.busy && out.print != nullptr) {
        for (PrintObject* print_object : out.print->objects_mutable()) {
            const ModelObject* source = print_object != nullptr ? print_object->model_object() : nullptr;
            if (source != nullptr && source->id().valid())
                printed.emplace(source->id().id, print_object);
        }
    }
    bool locked_found = g_locked_object_id == 0;
    for (ModelObject* object : plater->model().objects) {
        if (object == nullptr || !object->id().valid())
            continue;
        PlateObjectInfo info;
        info.id = object->id().id;
        info.name = object->name;
        if (info.id == g_locked_object_id)
            locked_found = true;
        const auto printed_object = printed.find(info.id);
        if (printed_object != printed.end()) {
            info.ready = true;
            info.layers = static_cast<int>(printed_object->second->layer_count());
            info.print_object = printed_object->second;
        }
        out.objects.push_back(std::move(info));
    }
    if (!locked_found)
        g_locked_object_id = 0;
    out.locked_id = g_locked_object_id;
    return out;
}

const PlateObjectInfo* find_locked(const PlateSnapshot& plate)
{
    for (const PlateObjectInfo& object : plate.objects)
        if (object.id == plate.locked_id && plate.locked_id != 0)
            return &object;
    return nullptr;
}

py::dict object_state(const PlateSnapshot& plate)
{
    const PlateObjectInfo* locked = find_locked(plate);
    py::dict state;
    state["id"] = locked != nullptr ? locked->id : size_t{0};
    state["name"] = locked != nullptr ? locked->name : std::string();
    state["layers"] = locked != nullptr ? locked->layers : 0;
    state["ready"] = locked != nullptr && locked->ready;
    state["busy"] = plate.busy;
    return state;
}

template <class T>
py::object hold_existing(T* value)
{
    if (value == nullptr)
        return py::none();
    return py::cast(std::unique_ptr<T, py::nodelete>(value));
}

void copy_browser_asset(const boost::filesystem::path& from, const boost::filesystem::path& to)
{
    boost::system::error_code ec;
    boost::filesystem::copy_file(from, to, boost::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        throw std::runtime_error("Failed to copy " + from.string() + ": " + ec.message());
}

} // namespace

void register_host_ui(py::module_& host)
{
    auto ui = host.def_submodule("ui", "HTML windows. Do not call from a slicing pipeline hook.");

    py::class_<UiWindowHandle>(ui, "UiWindow")
        .def_property_readonly("id", [](const UiWindowHandle& handle) { return handle.id; })
        .def("post", [](const UiWindowHandle& handle, py::object data) { post_to_window(handle.id, std::move(data)); },
             py::arg("data"), "Deliver data to window.orca.onMessage.")
        .def("close", [](const UiWindowHandle& handle) { close_window(handle.id); })
        .def("is_open", [](const UiWindowHandle& handle) { return window_is_open(handle.id); });

    ui.attr("WINDOW_MODELESS") = py::int_(WINDOW_MODELESS);
    ui.attr("WINDOW_MODAL")    = py::int_(WINDOW_MODAL);

    ui.def(
        "create_window",
        [](std::string html, std::string title, int width, int height, py::object on_message, py::object on_close, long style,
           py::object on_submit) {
            if ((style & ~WINDOW_MODAL) != 0)
                throw std::invalid_argument("unsupported orca.host.ui.create_window style flags");
            return open_window(std::move(html), std::move(title), width, height, std::move(on_message), std::move(on_close),
                               std::move(on_submit), (style & WINDOW_MODAL) != 0);
        },
        py::arg("html"), py::arg("title") = "OrcaSlicer", py::arg("width") = 820, py::arg("height") = 600,
        py::arg("on_message") = py::none(), py::arg("on_close") = py::none(), py::arg("style") = WINDOW_MODELESS,
        py::arg("on_submit") = py::none(),
        "Open an HTML window and return a UiWindow. style is WINDOW_MODELESS or WINDOW_MODAL. "
        "The page calls on_message with its payload. window.orca.submit(data) calls on_submit once and closes the window. "
        "A modal window blocks the rest of the application until it closes. This call returns the handle at once.");

    py::class_<UiDockPanelHandle>(ui, "UiDockPanel")
        .def_property_readonly("id", [](const UiDockPanelHandle& handle) { return handle.id; })
        .def("post", [](const UiDockPanelHandle& handle, py::object data) { post_to_dock_panel(handle.id, std::move(data)); },
             py::arg("data"), "Deliver data to window.orca.onMessage.")
        .def("show", [](const UiDockPanelHandle& handle) { show_dock_panel(handle.id, true); })
        .def("hide", [](const UiDockPanelHandle& handle) { show_dock_panel(handle.id, false); })
        .def("close", [](const UiDockPanelHandle& handle) { close_dock_panel(handle.id); })
        .def("is_open", [](const UiDockPanelHandle& handle) { return dock_panel_is_open(handle.id); });

    ui.def(
        "create_dock_panel",
        [](std::string html, std::string title, int width, int height, py::object on_message, py::object on_close, std::string dock) {
            return open_dock_panel(std::move(html), std::move(title), width, height, std::move(on_message), std::move(on_close),
                                   std::move(dock));
        },
        py::arg("html"), py::arg("title") = "OrcaSlicer", py::arg("width") = 320, py::arg("height") = 480,
        py::arg("on_message") = py::none(), py::arg("on_close") = py::none(), py::arg("dock") = "right",
        "Open an HTML panel docked beside the 3D view and return a UiDockPanel. "
        "dock is \"left\", \"right\", \"bottom\" or \"float\".");

    ui.def("plate_objects", []() {
        py::list objects;
        std::string error;
        {
            py::gil_scoped_release release;
            run_on_ui([&] {
                try {
                    py::gil_scoped_acquire gil;
                    const PlateSnapshot plate = read_plate();
                    std::map<size_t, ModelObject*> by_id;
                    if (GUI::Plater* plater = GUI::wxGetApp().plater()) {
                        for (ModelObject* model_object : plater->model().objects)
                            if (model_object != nullptr && model_object->id().valid())
                                by_id.emplace(model_object->id().id, model_object);
                    }
                    for (const PlateObjectInfo& object : plate.objects) {
                        py::dict item;
                        item["id"] = object.id;
                        item["name"] = object.name;
                        item["layers"] = object.layers;
                        item["ready"] = object.ready;
                        const auto model_object = by_id.find(object.id);
                        if (model_object != by_id.end())
                            item["shape"] = shape_summary(*model_object->second);
                        objects.append(std::move(item));
                    }
                } catch (const std::exception& ex) {
                    error = ex.what();
                }
            });
        }
        if (!error.empty())
            throw std::runtime_error(error);
        return objects;
    }, "Objects on the current plate. Each item has id, name, layers, ready, and shape. "
       "shape.size_mm is the bounding box in millimeters, shape.volume_mm3 is the mesh volume, "
       "shape.facets and shape.vertices count the mesh, and shape.samples_mm lists up to 48 vertices "
       "measured from the box minimum. id is the graphic's ObjectID. The values describe the mesh and do not name its shape.");
    ui.def("set_extruder", [](size_t object_id, int extruder) {
        std::string error;
        {
            py::gil_scoped_release release;
            run_on_ui([&] {
                try {
                    GUI::Plater* plater = GUI::wxGetApp().plater();
                    GUI::ObjectList* list = GUI::wxGetApp().obj_list();
                    if (plater == nullptr || list == nullptr || list->GetModel() == nullptr)
                        throw std::runtime_error("The object list is not available");
                    if (extruder < 1)
                        throw std::runtime_error("Filament slot starts at 1");
                    const std::vector<std::string> colors = plater->get_extruder_colors_from_plater_config();
                    if (static_cast<size_t>(extruder) > colors.size())
                        throw std::runtime_error("Filament slot is out of range");
                    ModelObject* found = nullptr;
                    for (ModelObject* object : plater->model().objects) {
                        if (object != nullptr && object->id().valid() && object->id().id == object_id) {
                            found = object;
                            break;
                        }
                    }
                    if (found == nullptr)
                        throw std::runtime_error("That graphic is not on the current plate");
                    const wxDataViewItem item = list->GetModel()->GetObjectItem(found);
                    if (!item.IsOk())
                        throw std::runtime_error("That graphic is not in the object list");
                    list->select_item(item);
                    list->set_extruder_for_selected_items(extruder);
                } catch (const std::exception& ex) {
                    error = ex.what();
                }
            });
        }
        if (!error.empty())
            throw std::runtime_error(error);
    }, py::arg("object_id"), py::arg("extruder"),
       "Set one object's filament slot. object_id is the id from plate_objects. extruder starts at 1. "
       "Selects that object and applies the object list's filament change. "
       "Raises when the object is missing or the slot is out of range, and then changes nothing.");
    ui.def("lock_object", [](size_t object_id) {
        const PlateSnapshot plate = read_plate();
        if (object_id == 0) {
            g_locked_object_id = 0;
            return;
        }
        for (const PlateObjectInfo& object : plate.objects) {
            if (object.id == object_id) {
                g_locked_object_id = object_id;
                return;
            }
        }
        throw std::runtime_error("That graphic is not on the current plate");
    }, py::arg("object_id"), "Lock later model calls to this graphic id. Pass 0 to clear the lock. Call on the UI thread.");
    ui.def("locked_object", []() { return object_state(read_plate()); },
           "The locked graphic: id, name, sliced layer count, ready, and whether a slice is running. Call on the UI thread.");
    ui.def("selected_model", []() { return object_state(read_plate()); },
           "Same as locked_object. Call on the UI thread.");
    ui.def("selected_print_object", []() -> py::object {
        const PlateSnapshot plate = read_plate();
        const PlateObjectInfo* locked = find_locked(plate);
        return hold_existing(locked != nullptr ? locked->print_object : nullptr);
    }, "PrintObject for the locked graphic, or None. Call on the UI thread.");
    ui.def("current_print", []() -> py::object {
        return hold_existing(read_plate().print);
    }, "The plate's current Print, or None when no plater is open. Call on the UI thread.");
}

void open_host_api_browser()
{
    try {
        namespace fs = boost::filesystem;
        const fs::path source_dir = fs::path(resources_dir()) / "plugins" / "host_api_browser";
        const fs::path source_py  = source_dir / "host_api_browser.py";
        if (!fs::exists(source_py))
            throw std::runtime_error("Host API plugin was not found in resources");

        PluginManager&     manager = PluginManager::instance();
        const std::string  key     = make_local_plugin_key(source_py.stem().string());
        const fs::path     install_dir = fs::path(data_dir()) / "orca_plugins" / filesystem_safe_escape(source_py.filename().string());

        fs::create_directories(install_dir);
        if (!manager.is_plugin_loaded(key)) {
            PluginDescriptor descriptor;
            if (!manager.try_get_plugin_descriptor(key, descriptor)) {
                std::string error;
                if (!manager.install_plugin(source_py, error))
                    throw std::runtime_error(error.empty() ? "Failed to install the Host API plugin" : error);
                manager.discover_plugins(false, true);
            }
        } else {
            manager.unload_plugin(key);
        }
        copy_browser_asset(source_dir / "index.html", install_dir / "index.html");
        copy_browser_asset(source_dir / "vue.global.prod.js", install_dir / "vue.global.prod.js");
        copy_browser_asset(source_py, install_dir / source_py.filename());
        if (!manager.is_plugin_loaded(key)) {
            std::string error;
            manager.load_plugin(key, false);
            if (!manager.wait_for_plugin_load(key, std::chrono::seconds(60), error))
                throw std::runtime_error(error.empty() ? "Host API plugin did not finish loading" : error);
        }

        const auto launch = manager.launch_script_capability(key, "browse", [](const ScriptCompletion& completion) {
            if (!completion.cancelled && !completion.error.empty())
                wxMessageBox(wxString::FromUTF8(completion.error.c_str()), _L("Host API"), wxOK | wxICON_ERROR, GUI::wxGetApp().mainframe);
        });
        if (!launch.launched_async) {
            const wxString message = launch.outcome.error.empty() ? wxString(_L("The Host API script could not be started."))
                                                                  : wxString::FromUTF8(launch.outcome.error.c_str());
            wxMessageBox(message, _L("Host API"), wxOK | wxICON_WARNING, GUI::wxGetApp().mainframe);
        }
    } catch (const std::exception& ex) {
        wxMessageBox(wxString::FromUTF8(ex.what()), _L("Host API"), wxOK | wxICON_ERROR, GUI::wxGetApp().mainframe);
    }
}

} // namespace Slic3r
