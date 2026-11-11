#include "PluginHostUi.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GUI_App.hpp"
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

#include <atomic>
#include <chrono>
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
#include <wx/thread.h>
#include <wx/filename.h>
#include <wx/filesys.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/webview.h>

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
  window.orca = {
    postMessage: function (data) {
      deliver(JSON.stringify({
        channel: "orca", kind: "message", data: (data === undefined ? null : data)
      }), 0);
    },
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

struct UiWindowHandle
{
    int id = 0;
};

class HostHtmlWindow : public wxDialog
{
public:
    HostHtmlWindow(wxWindow* parent, const wxString& title, const wxSize& size)
        : wxDialog(parent, wxID_ANY, title, wxDefaultPosition, size,
                   wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER | wxMAXIMIZE_BOX)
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
            return;
        }
        py::gil_scoped_acquire gil;
        m_on_message = py::object();
        m_on_close   = py::object();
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
        if (!message.is_object() || message.value("channel", "") != "orca" || message.value("kind", "") != "message")
            return;
        if (!PythonInterpreter::instance().is_initialized())
            return;

        py::gil_scoped_acquire gil;
        py::object data = message.contains("data") ? json_to_py(message["data"]) : py::none();
        call_handler(m_on_message, true, data);
    }

    void on_close_window(wxCloseEvent& evt)
    {
        m_open = false;
        if (PythonInterpreter::instance().is_initialized()) {
            py::gil_scoped_acquire gil;
            call_handler(m_on_close, false, py::none());
            m_on_message = py::object();
            m_on_close   = py::object();
        } else {
            m_on_message.release();
            m_on_close.release();
        }
        evt.Skip();
    }

    wxWebView*  m_web = nullptr;
    wxString    m_pending_html;
    py::object  m_on_message;
    py::object  m_on_close;
    std::string m_plugin_key;
    std::string m_capability;
    bool        m_open = true;
};

std::mutex                        g_windows_mutex;
std::map<int, HostHtmlWindow*>    g_windows;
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
    py::object  on_message;
    py::object  on_close;
};

UiWindowHandle open_window(std::string html, std::string title, int width, int height, py::object on_message, py::object on_close)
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
    request->on_message   = std::move(on_message);
    request->on_close     = std::move(on_close);

    {
        py::gil_scoped_release release;
        run_on_ui([request] {
            py::gil_scoped_acquire gil;
            wxWindow* parent = GUI::wxGetApp().mainframe;
            auto*     window = new HostHtmlWindow(parent, wxString::FromUTF8(request->title.c_str()),
                                                  parent != nullptr ? parent->FromDIP(wxSize(request->width, request->height))
                                                                    : wxSize(request->width, request->height));
            window->set_handlers(std::move(request->on_message), std::move(request->on_close), request->plugin_key, request->capability);
            window->load_html(wxString::FromUTF8(request->html.c_str()), request->base_url);
            window->CentreOnParent();
            window->Show();
            const int id = request->id;
            window->Bind(wxEVT_DESTROY, [id](wxWindowDestroyEvent&) { forget_window(id); });
            std::lock_guard<std::mutex> lock(g_windows_mutex);
            g_windows.emplace(id, window);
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
        HostHtmlWindow* window = find_window(id);
        if (window == nullptr)
            throw std::runtime_error("UiWindow is not open");
        window->post_json(text);
    });
}

void close_window(int id)
{
    py::gil_scoped_release release;
    run_on_ui([id] {
        if (HostHtmlWindow* window = find_window(id))
            window->request_close();
    });
}

bool window_is_open(int id)
{
    bool open = false;
    py::gil_scoped_release release;
    run_on_ui([id, &open] { open = find_window(id) != nullptr; });
    return open;
}

// 0 means nothing is locked. The id is ModelObject::id(), stable for that graphic.
size_t g_locked_object_id = 0;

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

    ui.def(
        "create_window",
        [](std::string html, std::string title, int width, int height, py::object on_message, py::object on_close) {
            return open_window(std::move(html), std::move(title), width, height, std::move(on_message), std::move(on_close));
        },
        py::arg("html"), py::arg("title") = "OrcaSlicer", py::arg("width") = 820, py::arg("height") = 600,
        py::arg("on_message") = py::none(), py::arg("on_close") = py::none(),
        "Open an HTML window and return a UiWindow. The page calls on_message with its payload. "
        "The window stays open after this call returns.");

    ui.def("plate_objects", []() {
        const PlateSnapshot plate = read_plate();
        py::list objects;
        for (const PlateObjectInfo& object : plate.objects) {
            py::dict item;
            item["id"] = object.id;
            item["name"] = object.name;
            item["layers"] = object.layers;
            item["ready"] = object.ready;
            objects.append(std::move(item));
        }
        return objects;
    }, "Graphics on the current plate. id is the graphic's ObjectID. Call on the UI thread.");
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
