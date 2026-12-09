#include "PluginHostUi.hpp"

#include "libslic3r/CutUtils.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/LifecycleEvents.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Operations/UiThread.hpp"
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
#include <pybind11/pybind11.h>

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

    const std::string& plugin_key() const { return m_plugin_key; }
    const std::string& capability() const { return m_capability; }
    bool               is_modal() const { return m_modal; }

    void destroy_silently()
    {
        m_open        = false;
        m_close_fired = true;
        release_callbacks();
        if (m_modal) {
            EndModal(wxID_CANCEL);
            return;
        }
        Destroy();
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

    const std::string& plugin_key() const { return m_plugin_key; }
    const std::string& capability() const { return m_capability; }

    void destroy_silently()
    {
        m_closing = true;
        release_callbacks();
        if (GUI::Plater* plater = GUI::wxGetApp().plater())
            plater->remove_dock_pane(this);
        else
            Destroy();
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

std::mutex                                              g_windows_mutex;
std::map<int, HostHtmlWindow*>                          g_windows;
std::map<int, std::pair<std::string, std::string>>      g_window_owners;
std::map<int, HostDockPanel*>                           g_dock_panels;
std::atomic<int>                                        g_next_id{1};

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
    g_window_owners.erase(id);
}

// wxTheApp is rechecked because it goes null while a worker may still be waiting on the UI thread.
bool app_closing() { return GUI::Ops::is_app_closing(); }

void run_on_ui(const std::function<void()>& fn)
{
    GUI::Ops::run_on_ui_thread(fn, "Snapmaker Orca is closing");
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
        g_windows[id]       = window;
        g_window_owners[id] = {request->plugin_key, request->capability};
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
            g_window_owners.emplace(request->id, std::make_pair(request->plugin_key, request->capability));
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

#ifdef ORCA_WIDGET_INSPECTOR
void copy_browser_asset(const boost::filesystem::path& from, const boost::filesystem::path& to)
{
    boost::system::error_code ec;
    boost::filesystem::copy_file(from, to, boost::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        throw std::runtime_error("Failed to copy " + from.string() + ": " + ec.message());
}
#endif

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
    ui.def(
        "set_object_orientation",
        [](size_t object_id, double rx, double ry, double rz, int instance_index, bool drop_to_bed, bool take_snapshot) {
            if (!std::isfinite(rx) || !std::isfinite(ry) || !std::isfinite(rz))
                throw py::value_error("rotation angles must be finite numbers in radians");
            if (instance_index < 0)
                throw py::value_error("instance_index must be >= 0");

            std::string error;
            Vec3d out_rotation = Vec3d::Zero();
            Vec3d out_offset   = Vec3d::Zero();
            Vec3d out_size_mm  = Vec3d::Zero();
            {
                py::gil_scoped_release release;
                run_on_ui([&] {
                    try {
                        GUI::Plater* plater = GUI::wxGetApp().plater();
                        if (plater == nullptr)
                            throw std::runtime_error("Plater is not available");
                        ModelObject* found = nullptr;
                        size_t found_obj_idx = 0;
                        const auto& objects = plater->model().objects;
                        for (size_t i = 0; i < objects.size(); ++i) {
                            ModelObject* object = objects[i];
                            if (object != nullptr && object->id().valid() && object->id().id == object_id) {
                                found = object;
                                found_obj_idx = i;
                                break;
                            }
                        }
                        if (found == nullptr)
                            throw std::runtime_error("That graphic is not on the current plate");
                        const size_t inst_idx = static_cast<size_t>(instance_index);
                        if (inst_idx >= found->instances.size() || found->instances[inst_idx] == nullptr)
                            throw std::out_of_range("instance_index is out of range");

                        GUI::PartPlateList& plate_list = plater->get_partplate_list();
                        const int plate_idx = plate_list.find_instance(found_obj_idx, inst_idx);
                        if (plate_idx >= 0 && plate_idx < plate_list.get_plate_count() && plate_list.is_locked(plate_idx))
                            throw std::runtime_error("This plate is locked");

                        std::unique_ptr<GUI::Plater::TakeSnapshot> snapshot;
                        if (take_snapshot)
                            snapshot = std::make_unique<GUI::Plater::TakeSnapshot>(plater, "Orient object");

                        ModelInstance* instance = found->instances[inst_idx];
                        instance->set_rotation(Vec3d(rx, ry, rz));
                        found->invalidate_bounding_box();
                        if (drop_to_bed)
                            found->ensure_on_bed();

                        out_rotation = instance->get_rotation();
                        out_offset   = instance->get_offset();
                        out_size_mm  = found->instance_bounding_box(*instance).size();

                        LifecycleEventContext ctx;
                        ctx.code = LifecycleEvtCode::Ok;
                        ctx.msg  = "auto_oriented";
                        fire_lifecycle_event(LifecycleEvent::ObjectTransformed, ctx);
                        plater->update();
                    } catch (const std::exception& ex) {
                        error = ex.what();
                    }
                });
            }
            if (!error.empty())
                throw std::runtime_error(error);

            py::dict result;
            result["rotation"] = py::make_tuple(out_rotation.x(), out_rotation.y(), out_rotation.z());
            result["offset"]   = py::make_tuple(out_offset.x(), out_offset.y(), out_offset.z());
            result["size_mm"]  = py::make_tuple(out_size_mm.x(), out_size_mm.y(), out_size_mm.z());
            return result;
        },
        py::arg("object_id"), py::arg("rx"), py::arg("ry"), py::arg("rz"),
        py::arg("instance_index") = 0, py::arg("drop_to_bed") = true, py::arg("take_snapshot") = true,
        "Set one object instance's absolute Euler XYZ rotation (in radians), optionally drop it to the bed "
        "and record an Undo snapshot, then refresh the 3D view. Returns rotation, offset and size_mm.");
    ui.def(
        "set_object_scale",
        [](size_t object_id, double sx, double sy, double sz, int instance_index, bool drop_to_bed, bool take_snapshot) {
            if (!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(sz) || sx <= 0.0 || sy <= 0.0 || sz <= 0.0)
                throw py::value_error("scale factors must be finite positive numbers");
            if (instance_index < 0)
                throw py::value_error("instance_index must be >= 0");

            std::string error;
            Vec3d out_scale   = Vec3d::Ones();
            Vec3d out_offset  = Vec3d::Zero();
            Vec3d out_size_mm = Vec3d::Zero();
            {
                py::gil_scoped_release release;
                run_on_ui([&] {
                    try {
                        GUI::Plater* plater = GUI::wxGetApp().plater();
                        if (plater == nullptr)
                            throw std::runtime_error("Plater is not available");
                        ModelObject* found         = nullptr;
                        size_t       found_obj_idx = 0;
                        const auto&  objects       = plater->model().objects;
                        for (size_t i = 0; i < objects.size(); ++i) {
                            ModelObject* object = objects[i];
                            if (object != nullptr && object->id().valid() && object->id().id == object_id) {
                                found         = object;
                                found_obj_idx = i;
                                break;
                            }
                        }
                        if (found == nullptr)
                            throw std::runtime_error("That graphic is not on the current plate");
                        const size_t inst_idx = static_cast<size_t>(instance_index);
                        if (inst_idx >= found->instances.size() || found->instances[inst_idx] == nullptr)
                            throw std::out_of_range("instance_index is out of range");

                        GUI::PartPlateList& plate_list = plater->get_partplate_list();
                        const int           plate_idx  = plate_list.find_instance(found_obj_idx, inst_idx);
                        if (plate_idx >= 0 && plate_idx < plate_list.get_plate_count() && plate_list.is_locked(plate_idx))
                            throw std::runtime_error("This plate is locked");

                        std::unique_ptr<GUI::Plater::TakeSnapshot> snapshot;
                        if (take_snapshot)
                            snapshot = std::make_unique<GUI::Plater::TakeSnapshot>(plater, "Scale object");

                        ModelInstance* instance = found->instances[inst_idx];
                        instance->set_scaling_factor(Vec3d(sx, sy, sz));
                        found->invalidate_bounding_box();
                        if (drop_to_bed)
                            found->ensure_on_bed();

                        out_scale   = instance->get_scaling_factor();
                        out_offset  = instance->get_offset();
                        out_size_mm = found->instance_bounding_box(*instance).size();

                        LifecycleEventContext ctx;
                        ctx.code = LifecycleEvtCode::Ok;
                        ctx.msg  = "scaled";
                        fire_lifecycle_event(LifecycleEvent::ObjectTransformed, ctx);
                        plater->update();
                    } catch (const std::exception& ex) {
                        error = ex.what();
                    }
                });
            }
            if (!error.empty())
                throw std::runtime_error(error);

            py::dict result;
            result["scale"]   = py::make_tuple(out_scale.x(), out_scale.y(), out_scale.z());
            result["offset"]  = py::make_tuple(out_offset.x(), out_offset.y(), out_offset.z());
            result["size_mm"] = py::make_tuple(out_size_mm.x(), out_size_mm.y(), out_size_mm.z());
            return result;
        },
        py::arg("object_id"), py::arg("sx"), py::arg("sy"), py::arg("sz"),
        py::arg("instance_index") = 0, py::arg("drop_to_bed") = true, py::arg("take_snapshot") = true,
        "Set one object instance's absolute XYZ scaling factors (1.0 = 100%), optionally drop it to the bed "
        "and record an Undo snapshot, then refresh the 3D view. Returns scale, offset and size_mm.");
    ui.def(
        "cut_object_by_plane",
        [](size_t object_id, double nx, double ny, double nz, double offset, int instance_index,
           bool place_on_cut, bool keep_upper, bool keep_lower, bool take_snapshot,
           py::object connectors_obj, bool fit_to_plate) {
            if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz) || !std::isfinite(offset))
                throw py::value_error("cut plane normal and offset must be finite numbers");
            const Vec3d normal(nx, ny, nz);
            const double norm = normal.norm();
            if (!(norm > 1e-9))
                throw py::value_error("cut plane normal must be non-zero");
            if (instance_index < 0)
                throw py::value_error("instance_index must be >= 0");
            if (!keep_upper && !keep_lower)
                throw py::value_error("at least one of keep_upper or keep_lower must be True");

            struct ConnectorSpec {
                Vec3d            pos{ Vec3d::Zero() };
                CutConnectorType type{ CutConnectorType::Dowel };
                double           radius{ 3.0 };
                double           depth{ 4.5 };
                double           radius_tolerance{ 0.15 };
                double           height_tolerance{ 0.25 };
            };
            std::vector<ConnectorSpec> connector_specs;
            if (!connectors_obj.is_none()) {
                if (py::isinstance<py::str>(connectors_obj) || py::isinstance<py::bytes>(connectors_obj) ||
                    !py::isinstance<py::sequence>(connectors_obj))
                    throw py::value_error("connectors must be None or a sequence of dicts");
                for (py::handle item : py::reinterpret_borrow<py::sequence>(connectors_obj)) {
                    if (!py::isinstance<py::dict>(item))
                        throw py::value_error("each connector entry must be a dict");
                    py::dict d = py::reinterpret_borrow<py::dict>(item);
                    if (!d.contains("pos"))
                        throw py::value_error("connector dict must contain 'pos' (x, y, z)");
                    py::sequence pos_seq = py::cast<py::sequence>(d["pos"]);
                    if (py::len(pos_seq) != 3)
                        throw py::value_error("connector 'pos' must be a 3-element sequence");
                    ConnectorSpec spec;
                    spec.pos = Vec3d(py::cast<double>(pos_seq[0]), py::cast<double>(pos_seq[1]), py::cast<double>(pos_seq[2]));
                    if (!spec.pos.allFinite())
                        throw py::value_error("connector 'pos' coordinates must be finite numbers");
                    std::string type_str = d.contains("type") ? py::cast<std::string>(d["type"]) : std::string("dowel");
                    if (type_str == "dowel")
                        spec.type = CutConnectorType::Dowel;
                    else if (type_str == "plug")
                        spec.type = CutConnectorType::Plug;
                    else
                        throw py::value_error("connector type must be 'dowel' or 'plug'");
                    if (d.contains("radius"))
                        spec.radius = py::cast<double>(d["radius"]);
                    if (d.contains("depth"))
                        spec.depth = py::cast<double>(d["depth"]);
                    if (d.contains("radius_tolerance"))
                        spec.radius_tolerance = py::cast<double>(d["radius_tolerance"]);
                    if (d.contains("height_tolerance"))
                        spec.height_tolerance = py::cast<double>(d["height_tolerance"]);
                    if (!std::isfinite(spec.radius) || spec.radius <= 0.5 || spec.radius > 25.0)
                        throw py::value_error("connector radius must be in (0.5, 25.0] mm");
                    if (!std::isfinite(spec.depth) || spec.depth < 1.5 || spec.depth > 30.0)
                        throw py::value_error("connector depth must be in [1.5, 30.0] mm");
                    if (!std::isfinite(spec.radius_tolerance) || spec.radius_tolerance < 0.0 || spec.radius_tolerance > 2.0)
                        throw py::value_error("connector radius_tolerance must be in [0.0, 2.0] mm");
                    if (!std::isfinite(spec.height_tolerance) || spec.height_tolerance < 0.0 || spec.height_tolerance > 2.0)
                        throw py::value_error("connector height_tolerance must be in [0.0, 2.0] mm");
                    connector_specs.push_back(spec);
                }
            }

            std::string error;
            std::vector<size_t> out_ids;
            std::vector<size_t> out_main_ids;
            std::vector<size_t> out_dowel_ids;
            std::vector<std::string> out_names;
            bool out_all_inside_plate = true;
            size_t out_connector_count = 0;
            {
                py::gil_scoped_release release;
                run_on_ui([&] {
                    try {
                        GUI::Plater* plater = GUI::wxGetApp().plater();
                        if (plater == nullptr)
                            throw std::runtime_error("Plater is not available");
                        ModelObject* found = nullptr;
                        size_t found_obj_idx = 0;
                        const auto& objects = plater->model().objects;
                        for (size_t i = 0; i < objects.size(); ++i) {
                            ModelObject* object = objects[i];
                            if (object != nullptr && object->id().valid() && object->id().id == object_id) {
                                found = object;
                                found_obj_idx = i;
                                break;
                            }
                        }
                        if (found == nullptr)
                            throw std::runtime_error("That graphic is not on the current plate");
                        const size_t inst_idx = static_cast<size_t>(instance_index);
                        if (inst_idx >= found->instances.size() || found->instances[inst_idx] == nullptr)
                            throw std::out_of_range("instance_index is out of range");

                        GUI::PartPlateList& plate_list = plater->get_partplate_list();
                        const int plate_idx = plate_list.find_instance(found_obj_idx, inst_idx);
                        if (plate_idx >= 0 && plate_idx < plate_list.get_plate_count() && plate_list.is_locked(plate_idx))
                            throw std::runtime_error("This plate is locked");

                        const Vec3d n_unit = normal / norm;
                        const Eigen::Matrix3d R_cut = Eigen::Quaterniond::FromTwoVectors(Vec3d::UnitZ(), n_unit).toRotationMatrix();
                        const Transform3d cut_matrix = Geometry::translation_transform(offset * n_unit) * Transform3d(R_cut);

                        // Clone onto a temporary Model so the original object is untouched if anything fails.
                        Model tmp_model;
                        ModelObject* cut_src = tmp_model.add_object(*found);

                        int dowels_count = 0;
                        size_t conn_idx = 0;
                        if (keep_upper && keep_lower && !connector_specs.empty()) {
                            for (const ConnectorSpec& spec : connector_specs) {
                                // Project strictly onto cut plane dot(n_unit, p) == offset
                                const Vec3d pos_on_plane = spec.pos + (offset - n_unit.dot(spec.pos)) * n_unit;
                                TriangleMesh cyl_mesh(its_make_cylinder(1.0, 1.0, 2.0 * PI / 48.0));
                                ModelVolume* vol = cut_src->add_volume(std::move(cyl_mesh), ModelVolumeType::NEGATIVE_VOLUME);
                                if (spec.type == CutConnectorType::Dowel) {
                                    vol->set_transformation(
                                        Geometry::translation_transform(pos_on_plane) *
                                        Transform3d(R_cut) *
                                        Geometry::scale_transform(Vec3d(spec.radius, spec.radius, 2.0 * spec.depth)));
                                    ++dowels_count;
                                } else {
                                    const Vec3d pos_plug = pos_on_plane + n_unit * (0.5 * spec.depth);
                                    vol->set_transformation(
                                        Geometry::translation_transform(pos_plug) *
                                        Transform3d(R_cut) *
                                        Geometry::scale_transform(Vec3d(spec.radius, spec.radius, spec.depth)));
                                }
                                vol->cut_info = { spec.type, static_cast<float>(spec.radius_tolerance), static_cast<float>(spec.height_tolerance) };
                                vol->name = "Pin-" + std::to_string(++conn_idx);
                            }
                            out_connector_count = conn_idx;
                        }

                        const bool has_connectors = (conn_idx > 0);
                        const ModelObjectCutAttributes attrs =
                            only_if(keep_upper, ModelObjectCutAttribute::KeepUpper) |
                            only_if(keep_lower, ModelObjectCutAttribute::KeepLower) |
                            only_if(place_on_cut && keep_upper, ModelObjectCutAttribute::PlaceOnCutUpper) |
                            only_if(place_on_cut && keep_lower, ModelObjectCutAttribute::PlaceOnCutLower) |
                            only_if(dowels_count > 0, ModelObjectCutAttribute::CreateDowels) |
                            only_if(!has_connectors && cut_src->cut_id.id().invalid(), ModelObjectCutAttribute::InvalidateCutInfo);

                        Cut cut(cut_src, static_cast<int>(inst_idx), cut_matrix, attrs);
                        const ModelObjectPtrs& new_objects = cut.perform_with_plane();
                        if (new_objects.empty())
                            throw std::runtime_error("Cut plane did not produce any geometry");

                        std::unique_ptr<GUI::Plater::TakeSnapshot> snapshot;
                        if (take_snapshot)
                            snapshot = std::make_unique<GUI::Plater::TakeSnapshot>(plater, "Cut object by plane");

                        const size_t dowel_objs = static_cast<size_t>(dowels_count);
                        const size_t main_count = (new_objects.size() > dowel_objs) ? (new_objects.size() - dowel_objs) : new_objects.size();
                        if (main_count == 2 && new_objects[0] != nullptr && new_objects[1] != nullptr &&
                            new_objects[0]->name == new_objects[1]->name) {
                            new_objects[0]->name += "_A";
                            new_objects[1]->name += "_B";
                        }

                        for (ModelObject* obj : new_objects) {
                            if (obj != nullptr) {
                                obj->invalidate_bounding_box();
                                obj->ensure_on_bed();
                            }
                        }

                        // Compute exact target plate bounding box so parts never drift outside the printable bed.
                        GUI::PartPlate* target_plate = (plate_idx >= 0 && plate_idx < plate_list.get_plate_count())
                            ? plate_list.get_plate(plate_idx)
                            : plate_list.get_curr_plate();
                        BoundingBoxf3 plate_bb;
                        std::vector<BoundingBoxf3> exclude_boxes;
                        if (target_plate != nullptr) {
                            plate_bb = target_plate->get_bounding_box(false);
                            exclude_boxes = target_plate->get_exclude_areas();
                        }
                        if (!plate_bb.defined || plate_bb.size().x() < 20.0 || plate_bb.size().y() < 20.0) {
                            plate_bb = BoundingBoxf3(Vec3d(0.0, 0.0, 0.0), Vec3d(250.0, 250.0, 250.0));
                        }

                        constexpr double kEdgeMargin = 12.0;
                        constexpr double kGapMm      = 14.0;
                        const double bed_min_x = plate_bb.min.x() + kEdgeMargin;
                        const double bed_max_x = plate_bb.max.x() - kEdgeMargin;
                        const double bed_min_y = plate_bb.min.y() + kEdgeMargin;
                        const double bed_max_y = plate_bb.max.y() - kEdgeMargin;
                        const double usable_x  = std::max(10.0, bed_max_x - bed_min_x);
                        const double usable_y  = std::max(10.0, bed_max_y - bed_min_y);
                        const double bed_cx    = 0.5 * (bed_min_x + bed_max_x);
                        const double bed_cy    = 0.5 * (bed_min_y + bed_max_y);

                        auto move_center_xy = [inst_idx](ModelObject* obj, double tx, double ty) {
                            if (obj == nullptr || inst_idx >= obj->instances.size())
                                return;
                            obj->invalidate_bounding_box();
                            const BoundingBoxf3 bb = obj->instance_bounding_box(inst_idx);
                            if (!bb.defined)
                                return;
                            Vec3d off = obj->instances[inst_idx]->get_offset();
                            off.x() += (tx - bb.center().x());
                            off.y() += (ty - bb.center().y());
                            obj->instances[inst_idx]->set_offset(off);
                            obj->invalidate_bounding_box();
                            obj->ensure_on_bed();
                        };

                        if (fit_to_plate && main_count == 2 &&
                            new_objects[0] != nullptr && new_objects[1] != nullptr &&
                            inst_idx < new_objects[0]->instances.size() &&
                            inst_idx < new_objects[1]->instances.size()) {
                            ModelObject* obj_a = new_objects[0];
                            ModelObject* obj_b = new_objects[1];
                            const BoundingBoxf3 bb_a0 = obj_a->instance_bounding_box(inst_idx);
                            const BoundingBoxf3 bb_b0 = obj_b->instance_bounding_box(inst_idx);
                            if (bb_a0.defined && bb_b0.defined) {
                                // Choose the best (axis, 90-deg Z-rotation) layout that maximizes clearance inside the plate.
                                double best_score = -1e18;
                                int best_axis = 0;
                                bool best_rot_a = false;
                                bool best_rot_b = false;
                                for (int rot_a = 0; rot_a <= 1; ++rot_a) {
                                    const double ax = rot_a ? bb_a0.size().y() : bb_a0.size().x();
                                    const double ay = rot_a ? bb_a0.size().x() : bb_a0.size().y();
                                    for (int rot_b = 0; rot_b <= 1; ++rot_b) {
                                        const double bx = rot_b ? bb_b0.size().y() : bb_b0.size().x();
                                        const double by = rot_b ? bb_b0.size().x() : bb_b0.size().y();
                                        for (int axis = 0; axis <= 1; ++axis) {
                                            const double tot_x = (axis == 0) ? (ax + bx + kGapMm) : std::max(ax, bx);
                                            const double tot_y = (axis == 1) ? (ay + by + kGapMm) : std::max(ay, by);
                                            const double clr = std::min(usable_x - tot_x, usable_y - tot_y);
                                            const double score = clr - 2.0 * (rot_a + rot_b);
                                            if (score > best_score) {
                                                best_score = score;
                                                best_axis  = axis;
                                                best_rot_a = (rot_a != 0);
                                                best_rot_b = (rot_b != 0);
                                            }
                                        }
                                    }
                                }
                                if (best_rot_a) {
                                    Vec3d r = obj_a->instances[inst_idx]->get_rotation();
                                    r.z() += 0.5 * PI;
                                    obj_a->instances[inst_idx]->set_rotation(r);
                                    obj_a->invalidate_bounding_box();
                                    obj_a->ensure_on_bed();
                                }
                                if (best_rot_b) {
                                    Vec3d r = obj_b->instances[inst_idx]->get_rotation();
                                    r.z() += 0.5 * PI;
                                    obj_b->instances[inst_idx]->set_rotation(r);
                                    obj_b->invalidate_bounding_box();
                                    obj_b->ensure_on_bed();
                                }
                                const BoundingBoxf3 bb_a = obj_a->instance_bounding_box(inst_idx);
                                const BoundingBoxf3 bb_b = obj_b->instance_bounding_box(inst_idx);
                                if (best_axis == 0) {
                                    const double tot_x = bb_a.size().x() + bb_b.size().x() + kGapMm;
                                    move_center_xy(obj_a, bed_cx - 0.5 * tot_x + 0.5 * bb_a.size().x(), bed_cy);
                                    move_center_xy(obj_b, bed_cx + 0.5 * tot_x - 0.5 * bb_b.size().x(), bed_cy);
                                } else {
                                    const double tot_y = bb_a.size().y() + bb_b.size().y() + kGapMm;
                                    move_center_xy(obj_a, bed_cx, bed_cy - 0.5 * tot_y + 0.5 * bb_a.size().y());
                                    move_center_xy(obj_b, bed_cx, bed_cy + 0.5 * tot_y - 0.5 * bb_b.size().y());
                                }
                            }
                        } else if (fit_to_plate && main_count == 1 && new_objects[0] != nullptr) {
                            move_center_xy(new_objects[0], bed_cx, bed_cy);
                        }

                        // Place any standalone dowel objects in free non-overlapping spots strictly inside the plate.
                        if (fit_to_plate && new_objects.size() > main_count) {
                            struct Rect2D { double x0, y0, x1, y1; };
                            std::vector<Rect2D> occupied;
                            for (size_t i = 0; i < main_count; ++i) {
                                if (new_objects[i] != nullptr && inst_idx < new_objects[i]->instances.size()) {
                                    const BoundingBoxf3 bb = new_objects[i]->instance_bounding_box(inst_idx);
                                    if (bb.defined)
                                        occupied.push_back({ bb.min.x(), bb.min.y(), bb.max.x(), bb.max.y() });
                                }
                            }
                            for (const BoundingBoxf3& ex : exclude_boxes) {
                                if (ex.defined)
                                    occupied.push_back({ ex.min.x(), ex.min.y(), ex.max.x(), ex.max.y() });
                            }
                            auto overlaps = [&](double cx, double cy, double hw, double hh, double pad) {
                                for (const Rect2D& r : occupied) {
                                    if ((cx + hw + pad) > r.x0 && (cx - hw - pad) < r.x1 &&
                                        (cy + hh + pad) > r.y0 && (cy - hh - pad) < r.y1)
                                        return true;
                                }
                                return false;
                            };
                            for (size_t i = main_count; i < new_objects.size(); ++i) {
                                ModelObject* dowel = new_objects[i];
                                if (dowel == nullptr || inst_idx >= dowel->instances.size())
                                    continue;
                                const BoundingBoxf3 dbb = dowel->instance_bounding_box(inst_idx);
                                const double hw = dbb.defined ? 0.5 * dbb.size().x() : 4.0;
                                const double hh = dbb.defined ? 0.5 * dbb.size().y() : 4.0;
                                const double x_lo = bed_min_x + hw;
                                const double x_hi = bed_max_x - hw;
                                const double y_lo = bed_min_y + hh;
                                const double y_hi = bed_max_y - hh;
                                double chosen_x = std::clamp(bed_cx, x_lo, x_hi);
                                double chosen_y = std::clamp(y_lo + 4.0, y_lo, y_hi);
                                double best_dist2 = 1e18;
                                bool found_free = false;
                                constexpr int kGrid = 11;
                                for (int gy = 0; gy < kGrid; ++gy) {
                                    const double cy = y_lo + (y_hi - y_lo) * (double(gy) / double(kGrid - 1));
                                    for (int gx = 0; gx < kGrid; ++gx) {
                                        const double cx = x_lo + (x_hi - x_lo) * (double(gx) / double(kGrid - 1));
                                        if (!overlaps(cx, cy, hw, hh, 14.0)) {
                                            const double d2 = (cx - bed_cx) * (cx - bed_cx) + (cy - bed_cy) * (cy - bed_cy);
                                            if (d2 < best_dist2) {
                                                best_dist2 = d2;
                                                chosen_x = cx;
                                                chosen_y = cy;
                                                found_free = true;
                                            }
                                        }
                                    }
                                }
                                move_center_xy(dowel, chosen_x, chosen_y);
                                if (found_free)
                                    occupied.push_back({ chosen_x - hw, chosen_y - hh, chosen_x + hw, chosen_y + hh });
                            }
                        }

                        // Final hard clamp inside plate_bb to guarantee zero out-of-plate warnings when individually possible.
                        if (fit_to_plate) {
                            constexpr double kClampMargin = 6.0;
                            const double cmin_x = plate_bb.min.x() + kClampMargin;
                            const double cmax_x = plate_bb.max.x() - kClampMargin;
                            const double cmin_y = plate_bb.min.y() + kClampMargin;
                            const double cmax_y = plate_bb.max.y() - kClampMargin;
                            for (ModelObject* obj : new_objects) {
                                if (obj == nullptr || inst_idx >= obj->instances.size())
                                    continue;
                                const BoundingBoxf3 bb = obj->instance_bounding_box(inst_idx);
                                if (!bb.defined)
                                    continue;
                                Vec3d off = obj->instances[inst_idx]->get_offset();
                                bool moved = false;
                                if (bb.size().x() <= (cmax_x - cmin_x)) {
                                    if (bb.min.x() < cmin_x) { off.x() += (cmin_x - bb.min.x()); moved = true; }
                                    else if (bb.max.x() > cmax_x) { off.x() += (cmax_x - bb.max.x()); moved = true; }
                                }
                                if (bb.size().y() <= (cmax_y - cmin_y)) {
                                    if (bb.min.y() < cmin_y) { off.y() += (cmin_y - bb.min.y()); moved = true; }
                                    else if (bb.max.y() > cmax_y) { off.y() += (cmax_y - bb.max.y()); moved = true; }
                                }
                                if (moved) {
                                    obj->instances[inst_idx]->set_offset(off);
                                    obj->invalidate_bounding_box();
                                }
                                const BoundingBoxf3 final_bb = obj->instance_bounding_box(inst_idx);
                                if (final_bb.min.x() < plate_bb.min.x() - 0.1 || final_bb.max.x() > plate_bb.max.x() + 0.1 ||
                                    final_bb.min.y() < plate_bb.min.y() - 0.1 || final_bb.max.y() > plate_bb.max.y() + 0.1)
                                    out_all_inside_plate = false;
                            }
                        }

                        const size_t created_count = new_objects.size();
                        plater->apply_cut_object_to_model(found_obj_idx, new_objects);

                        const auto& updated_objects = plater->model().objects;
                        const size_t start_idx = updated_objects.size() >= created_count ? (updated_objects.size() - created_count) : 0;
                        for (size_t i = start_idx; i < updated_objects.size(); ++i) {
                            const ModelObject* mo = updated_objects[i];
                            if (mo != nullptr && mo->id().valid()) {
                                const size_t rel_i = i - start_idx;
                                out_ids.push_back(mo->id().id);
                                out_names.push_back(mo->name);
                                if (rel_i < main_count)
                                    out_main_ids.push_back(mo->id().id);
                                else
                                    out_dowel_ids.push_back(mo->id().id);
                            }
                        }
                        if (g_locked_object_id == object_id)
                            g_locked_object_id = out_ids.empty() ? 0 : out_ids.front();

                        LifecycleEventContext ctx;
                        ctx.code = LifecycleEvtCode::Ok;
                        ctx.msg  = "cut_object_by_plane";
                        fire_lifecycle_event(LifecycleEvent::ObjectTransformed, ctx);
                    } catch (const std::exception& ex) {
                        error = ex.what();
                    }
                });
            }
            if (!error.empty())
                throw std::runtime_error(error);

            py::list ids_list;
            for (size_t id : out_ids)
                ids_list.append(id);
            py::list main_ids_list;
            for (size_t id : out_main_ids)
                main_ids_list.append(id);
            py::list dowel_ids_list;
            for (size_t id : out_dowel_ids)
                dowel_ids_list.append(id);
            py::list names_list;
            for (const std::string& name : out_names)
                names_list.append(name);

            py::dict result;
            result["created_count"]    = out_ids.size();
            result["object_ids"]       = std::move(ids_list);
            result["main_object_ids"]  = std::move(main_ids_list);
            result["dowel_object_ids"] = std::move(dowel_ids_list);
            result["object_names"]     = std::move(names_list);
            result["connector_count"]  = out_connector_count;
            result["all_inside_plate"] = out_all_inside_plate;
            return result;
        },
        py::arg("object_id"), py::arg("nx"), py::arg("ny"), py::arg("nz"), py::arg("offset"),
        py::arg("instance_index") = 0, py::arg("place_on_cut") = true,
        py::arg("keep_upper") = true, py::arg("keep_lower") = true, py::arg("take_snapshot") = true,
        py::arg("connectors") = py::none(), py::arg("fit_to_plate") = true,
        "Cut one object by plane dot(n_unit, p_inst) == offset in instance-no-offset space, optionally placing "
        "both halves flat on their cut faces, adding Dowel/Plug alignment connectors, and packing all pieces "
        "strictly inside the plate bounds. Records an Undo snapshot and returns created_count, object_ids, "
        "main_object_ids, dowel_object_ids, object_names, connector_count and all_inside_plate.");
    ui.def(
        "arrange_plate",
        []() {
            std::string error;
            {
                py::gil_scoped_release release;
                run_on_ui([&] {
                    try {
                        GUI::Plater* plater = GUI::wxGetApp().plater();
                        if (plater == nullptr)
                            throw std::runtime_error("Plater is not available");
                        plater->arrange();
                    } catch (const std::exception& ex) {
                        error = ex.what();
                    }
                });
            }
            if (!error.empty())
                throw std::runtime_error(error);
        },
        "Trigger Snapmaker Orca's native automatic plate arrangement (exact 2D polygon nesting and multi-plate packing).");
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

#ifdef ORCA_WIDGET_INSPECTOR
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
#endif

void close_host_ui_for_plugin(const std::string& plugin_key)
{
    if (plugin_key.empty() || wxTheApp == nullptr)
        return;

    auto teardown = [plugin_key]() {
        std::vector<HostHtmlWindow*> windows_to_close;
        std::vector<HostDockPanel*>  panels_to_close;
        {
            std::lock_guard<std::mutex> lock(g_windows_mutex);
            for (auto it = g_windows.begin(); it != g_windows.end();) {
                const int id = it->first;
                HostHtmlWindow* win = it->second;
                const auto owner_it = g_window_owners.find(id);
                const bool matches = (win != nullptr && win->plugin_key() == plugin_key) ||
                                     (owner_it != g_window_owners.end() && owner_it->second.first == plugin_key);
                if (matches) {
                    if (win != nullptr)
                        windows_to_close.push_back(win);
                    g_window_owners.erase(id);
                    it = g_windows.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = g_dock_panels.begin(); it != g_dock_panels.end();) {
                HostDockPanel* panel = it->second;
                if (panel != nullptr && panel->plugin_key() == plugin_key) {
                    panels_to_close.push_back(panel);
                    it = g_dock_panels.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (HostHtmlWindow* win : windows_to_close)
            win->destroy_silently();
        for (HostDockPanel* panel : panels_to_close)
            panel->destroy_silently();
    };

    if (wxIsMainThread())
        teardown();
    else
        wxTheApp->CallAfter(std::move(teardown));
}

void set_host_ui_visible_for_capability(const std::string& plugin_key, const std::string& capability, bool visible)
{
    if (plugin_key.empty() || capability.empty() || wxTheApp == nullptr)
        return;

    auto toggle = [plugin_key, capability, visible]() {
        std::vector<HostHtmlWindow*> windows_to_toggle;
        std::vector<HostDockPanel*>  panels_to_toggle;
        {
            std::lock_guard<std::mutex> lock(g_windows_mutex);
            for (const auto& [id, win] : g_windows) {
                if (win != nullptr && !win->is_modal() &&
                    win->plugin_key() == plugin_key && win->capability() == capability)
                    windows_to_toggle.push_back(win);
            }
            for (const auto& [id, panel] : g_dock_panels) {
                if (panel != nullptr && panel->plugin_key() == plugin_key && panel->capability() == capability)
                    panels_to_toggle.push_back(panel);
            }
        }
        for (HostHtmlWindow* win : windows_to_toggle)
            win->Show(visible);
        for (HostDockPanel* panel : panels_to_toggle)
            panel->set_shown(visible);
    };

    if (wxIsMainThread())
        toggle();
    else
        wxTheApp->CallAfter(std::move(toggle));
}

} // namespace Slic3r
