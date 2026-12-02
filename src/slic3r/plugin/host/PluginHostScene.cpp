#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/plugin/PluginBindingUtils.hpp"
#include "slic3r/plugin/PluginHooks.hpp"
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/Utils/GatewayService.hpp"
#include "slic3r/Utils/Http.hpp"

#include <nlohmann/json.hpp>
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <boost/algorithm/string/predicate.hpp>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <wx/msgdlg.h>
#include <wx/filedlg.h>
#include <wx/progdlg.h>
#include <wx/thread.h>
#include <wx/timer.h>

namespace py = pybind11;

namespace Slic3r {
namespace {

struct ModelImportState {
    size_t id{0};
    std::string status{"idle"};
    std::string error;
};

ModelImportState model_import_state; // UI thread only.

void require_main_thread(const char* function_name)
{
    if (!wxIsMainThread())
        throw std::runtime_error(std::string(function_name) + "() must be called from the UI thread");
}

void export_3mf_copy(GUI::Plater& plater, const std::string& path)
{
    require_main_thread("export_3mf_copy");
    if (!boost::iends_with(path, ".3mf"))
        throw py::value_error("export_3mf_copy() needs a path ending in .3mf");
    // Thumbnails are rendered by the 3D view, which may not exist yet while plugins load.
    if (!GUI::OpenGLManager::get_gl_info().is_detected())
        throw std::runtime_error("export_3mf_copy() needs the 3D view, which is not ready yet");
    // The file is written from C++, so raise the audit event Python's open(path, "w") raises.
    if (PySys_Audit("open", "ssi", path.c_str(), "w", 0) < 0)
        throw py::error_already_set();
    if (!plater.export_3mf_copy(GUI::into_path(GUI::from_u8(path))))
        throw std::runtime_error("Failed to write " + path);
}

bool public_model_file_url(const std::string& url)
{
    if (url.size() < 12 || url.size() > 2000 || url.compare(0, 8, "https://") != 0)
        return false;
    if (url.find(' ') != std::string::npos || url.find('@') != std::string::npos)
        return false;
    const size_t host_end = url.find('/', 8);
    if (host_end == std::string::npos)
        return false;
    std::string host = url.substr(8, host_end - 8);
    const size_t colon = host.find(':');
    if (colon != std::string::npos)
        host.erase(colon);
    return host == "cdn-model-private.snapmaker.cn" || host == "cdn-model-private.snapmaker.com"
        || host == "cdn-model.snapmaker.cn" || host == "cdn-model.snapmaker.com"
        || host == "public.resource.snapmaker.cn" || host == "public.resource.snapmaker.com";
}

std::string safe_model_file_name(std::string name)
{
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c < 32 || c == '"' || c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '<' || c == '>' || c == '|')
            continue;
        out.push_back(static_cast<char>(c));
        if (out.size() >= 180)
            break;
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.'))
        out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();
    return out.empty() ? std::string("model.3mf") : out;
}

// The plugin cannot call the local gateway: that host is not in its network grant.
// This returns only the model-station URL. The response's api key is discarded.
std::string space_model_api_root()
{
    py::gil_scoped_release release;
    try {
        const auto gateway = wxGetApp().gateway_service();
        if (!gateway)
            return {};
        std::string base = gateway->base_url();
        if (base.empty())
            return {};
        if (base.back() != '/')
            base.push_back('/');
        if (base.rfind("http://127.0.0.1:", 0) != 0 && base.rfind("http://localhost:", 0) != 0)
            return {};

        std::string body;
        unsigned status = 0;
        Http::get(base + "api/config")
            .timeout_connect(5)
            .timeout_max(10)
            .on_complete([&](std::string response, unsigned http_status) {
                body = std::move(response);
                status = http_status;
            })
            .perform_sync();
        if (status < 200 || status >= 300 || body.empty())
            return {};
        const nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
        body.clear();
        if (parsed.is_discarded() || !parsed.is_object())
            return {};
        const auto data = parsed.value("data", nlohmann::json::object());
        if (!data.is_object())
            return {};
        const auto current = data.value("current", nlohmann::json::object());
        if (!current.is_object() || !current.contains("modelStationApi") || !current["modelStationApi"].is_string())
            return {};
        std::string root = current["modelStationApi"].get<std::string>();
        while (!root.empty() && root.back() == '/')
            root.pop_back();
        if (root == "https://api-models.snapmaker.cn/api" || root == "https://api-models.snapmaker.com/api")
            return root;
    } catch (...) {
    }
    return {};
}

bool app_closing() { return wxTheApp == nullptr || GUI::wxGetApp().is_closing(); }

void run_on_ui(const std::function<void()>& function)
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("The application is not running");
    if (wxIsMainThread()) {
        function();
        return;
    }
    if (app_closing())
        throw std::runtime_error("Snapmaker Orca is closing");

    struct Call
    {
        enum : int { Pending, Claimed, Abandoned };
        std::promise<std::string> prom;
        std::atomic<int>          state;
        Call() : state(Pending) {}
    };
    auto                     call = std::make_shared<Call>();
    std::future<std::string> fut  = call->prom.get_future();

    wxTheApp->CallAfter([call, &function] {
        int expected = Call::Pending;
        if (!call->state.compare_exchange_strong(expected, Call::Claimed))
            return;
        try {
            function();
            call->prom.set_value({});
        } catch (const std::exception& ex) {
            call->prom.set_value(ex.what());
        } catch (...) {
            call->prom.set_value("UI call failed");
        }
    });
    while (fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        int expected = Call::Pending;
        if (app_closing() && call->state.compare_exchange_strong(expected, Call::Abandoned))
            throw std::runtime_error("Snapmaker Orca is closing");
    }
    const std::string error = fut.get();
    if (!error.empty())
        throw std::runtime_error(error);
}

GUI::Plater* current_plater()
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        throw std::runtime_error("Plater is not available");
    return plater;
}

PresetBundle* current_preset_bundle()
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        throw std::runtime_error("Preset bundle is not available");
    return bundle;
}

py::tuple vec3_to_tuple(const Vec3d& value)
{
    return py::make_tuple(value.x(), value.y(), value.z());
}

template <class Config>
py::object config_value_or_none(const Config& config, const std::string& key)
{
    if (!config.has(key))
        return py::none();
    return py::cast(config.opt_serialize(key));
}

template <class T>
py::object hold_existing(T* value)
{
    if (value == nullptr)
        return py::none();
    return py::cast(std::unique_ptr<T, py::nodelete>(value));
}

long message_style(const std::string& buttons, const std::string& icon)
{
    long style = wxOK;
    if (buttons == "ok_cancel")
        style = wxOK | wxCANCEL;
    else if (buttons == "yes_no")
        style = wxYES_NO;
    else if (buttons == "yes_no_cancel")
        style = wxYES_NO | wxCANCEL;
    else if (buttons != "ok")
        throw py::value_error("buttons must be ok, ok_cancel, yes_no or yes_no_cancel");

    if (icon == "warning")
        style |= wxICON_WARNING;
    else if (icon == "error")
        style |= wxICON_ERROR;
    else if (icon == "question")
        style |= wxICON_QUESTION;
    else if (icon == "info" || icon.empty())
        style |= wxICON_INFORMATION;
    else
        throw py::value_error("icon must be info, warning, error or question");
    return style;
}

std::string message_result(int answer)
{
    switch (answer) {
    case wxID_OK: return "ok";
    case wxID_CANCEL: return "cancel";
    case wxID_YES: return "yes";
    case wxID_NO: return "no";
    default: return std::to_string(answer);
    }
}

std::string ui_message(const std::string& text, const std::string& title, const std::string& buttons, const std::string& icon)
{
    const long style = message_style(buttons, icon);
    int answer = wxID_OK;
    py::gil_scoped_release release;
    run_on_ui([&] {
        answer = wxMessageBox(wxString::FromUTF8(text), wxString::FromUTF8(title), style, GUI::wxGetApp().mainframe);
    });
    return message_result(answer);
}

void ui_push_notification(GUI::NotificationManager::NotificationLevel level, const std::string& text,
                          const std::string& hyper_text, py::object on_click)
{
    std::function<bool(wxEvtHandler*)> callback;
    if (!on_click.is_none()) {
        py::object function = on_click;
        callback = [function](wxEvtHandler*) {
            py::gil_scoped_acquire gil;
            try {
                py::object result = function();
                return result.is_none() ? true : result.cast<bool>();
            } catch (py::error_already_set& err) {
                err.discard_as_unraisable("orca.host.ui.push_notification");
                return false;
            }
        };
    }
    py::gil_scoped_release release;
    run_on_ui([level, text, hyper_text, callback] {
        GUI::Plater* plater = GUI::wxGetApp().plater();
        if (plater == nullptr || plater->get_notification_manager() == nullptr)
            throw std::runtime_error("Notification manager is not available");
        plater->get_notification_manager()->push_notification(
            GUI::NotificationType::CustomNotification, level, text, hyper_text, callback);
    });
}

class HostProgressDialog : public wxProgressDialog
{
public:
    HostProgressDialog(wxWindow* parent, const wxString& title, const wxString& message, int maximum, int style)
        : wxProgressDialog(title, message, maximum, parent, style)
    {
        m_timer.SetOwner(this);
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            if (!Pulse(m_pulse_message))
                m_timer.Stop();
        });
    }

    void start_pulse(int interval_ms, const wxString& message)
    {
        m_pulse_message = message;
        m_timer.Start(interval_ms < 50 ? 50 : interval_ms);
    }

    void stop_pulse() { m_timer.Stop(); }

private:
    wxTimer  m_timer;
    wxString m_pulse_message;
};

struct ProgressHandle
{
    int id = 0;
    bool open = false;
    HostProgressDialog* dialog = nullptr;
    std::mutex mutex;

    ~ProgressHandle() { close(); }

    void close()
    {
        HostProgressDialog* closing = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            closing = dialog;
            dialog = nullptr;
            open = false;
        }
        if (closing == nullptr || wxTheApp == nullptr)
            return;
        auto destroy = [closing]() {
            closing->stop_pulse();
            closing->Destroy();
        };
        if (wxIsMainThread())
            destroy();
        else
            wxTheApp->CallAfter(std::move(destroy));
    }
};

std::atomic<int> g_progress_ids{0};

std::shared_ptr<ProgressHandle> make_progress(const std::string& title, const std::string& message, int maximum, int style)
{
    auto handle = std::make_shared<ProgressHandle>();
    handle->id = ++g_progress_ids;
    py::gil_scoped_release release;
    run_on_ui([&] {
        wxWindow* parent = GUI::wxGetApp().mainframe;
        handle->dialog = new HostProgressDialog(parent, wxString::FromUTF8(title), wxString::FromUTF8(message),
                                                 maximum < 1 ? 1 : maximum, style);
        handle->open = true;
    });
    return handle;
}

HostProgressDialog* live_dialog(ProgressHandle& handle)
{
    std::lock_guard<std::mutex> lock(handle.mutex);
    if (!handle.open || handle.dialog == nullptr)
        throw std::runtime_error("Progress dialog is closed");
    return handle.dialog;
}

py::dict app_info()
{
    require_main_thread("app_info");
    if (wxTheApp == nullptr)
        throw std::runtime_error("The application is not running");
    GUI::GUI_App& app = GUI::wxGetApp();
    py::dict out;
    out["version"]  = std::string(SLIC3R_VERSION);
    out["mode"]     = app.is_editor() ? "editor" : "gcode viewer";
    out["language"] = GUI::into_u8(app.current_language_code_safe());
    return out;
}

py::object gl_info()
{
    const GUI::OpenGLManager::GLInfo& info = GUI::OpenGLManager::get_gl_info();
    if (!info.is_detected())
        return py::none();
    py::dict out;
    out["vendor"]       = info.get_vendor();
    out["renderer"]     = info.get_renderer();
    out["version"]      = info.get_version();
    out["glsl_version"] = info.get_glsl_version();
    return std::move(out);
}

py::object selected_printer()
{
    require_main_thread("selected_printer");
    if (wxTheApp == nullptr)
        return py::none();
    DeviceManager* devices = GUI::wxGetApp().getDeviceManager();
    MachineObject* machine = devices != nullptr ? devices->get_selected_machine() : nullptr;
    if (machine == nullptr)
        return py::none();
    py::dict out;
    out["model_id"]   = machine->printer_type;
    out["connection"] = machine->connection_type();
    out["online"]     = machine->is_online();
    out["connected"]  = machine->is_connected();
    out["firmware"]   = machine->get_ota_version();
    return std::move(out);
}

void register_model(py::module_& host)
{
    py::enum_<ModelVolumeType>(host, "ModelVolumeType")
        .value("Invalid", ModelVolumeType::INVALID)
        .value("ModelPart", ModelVolumeType::MODEL_PART)
        .value("NegativeVolume", ModelVolumeType::NEGATIVE_VOLUME)
        .value("ParameterModifier", ModelVolumeType::PARAMETER_MODIFIER)
        .value("SupportBlocker", ModelVolumeType::SUPPORT_BLOCKER)
        .value("SupportEnforcer", ModelVolumeType::SUPPORT_ENFORCER);

    py::class_<ModelVolume, std::unique_ptr<ModelVolume, py::nodelete>>(host, "ModelVolume")
        .def("id", [](const ModelVolume& volume) { return volume.id().id; })
        .def_readonly("name", &ModelVolume::name)
        .def("type", &ModelVolume::type)
        .def("is_model_part", &ModelVolume::is_model_part)
        .def("is_modifier", &ModelVolume::is_modifier)
        .def("is_negative_volume", &ModelVolume::is_negative_volume)
        .def("is_support_enforcer", &ModelVolume::is_support_enforcer)
        .def("is_support_blocker", &ModelVolume::is_support_blocker)
        .def("is_support_modifier", &ModelVolume::is_support_modifier)
        .def("extruder_id", &ModelVolume::extruder_id)
        .def("offset", [](const ModelVolume& volume) { return vec3_to_tuple(volume.get_offset()); })
        .def("rotation", [](const ModelVolume& volume) { return vec3_to_tuple(volume.get_rotation()); })
        .def("scaling_factor", [](const ModelVolume& volume) { return vec3_to_tuple(volume.get_scaling_factor()); })
        .def("mirror", [](const ModelVolume& volume) { return vec3_to_tuple(volume.get_mirror()); })
        .def("matrix", [](const ModelVolume& volume) { return mat4_to_numpy(volume.get_matrix()); },
             "Volume-to-object 4x4 float64 matrix. Requires numpy.")
        .def("facets_count", [](const ModelVolume& volume) { return volume.mesh().facets_count(); })
        .def("volume", [](const ModelVolume& volume) { return volume.mesh().stats().volume; })
        .def("bounding_box", [](const ModelVolume& volume) {
            const TriangleMeshStats& stats = volume.mesh().stats();
            if (stats.number_of_facets == 0)
                return BoundingBoxf3();
            return BoundingBoxf3(stats.min.cast<double>(), stats.max.cast<double>());
        })
        .def("is_manifold", [](const ModelVolume& volume) { return volume.mesh().stats().manifold(); })
        .def("mesh", [](const ModelVolume& volume) {
            return std::const_pointer_cast<TriangleMesh>(volume.get_mesh_shared_ptr());
        }, "The volume's mesh in local coordinates. Read-only; the same shared mesh the volume holds until it is replaced.")
        .def("mesh_errors_count", [](const ModelVolume& volume) { return volume.get_repaired_errors_count(); })
        .def("is_fdm_support_painted", &ModelVolume::is_fdm_support_painted)
        .def("is_seam_painted", &ModelVolume::is_seam_painted)
        .def("is_mm_painted", &ModelVolume::is_mm_painted)
        .def("is_fuzzy_skin_painted", &ModelVolume::is_fuzzy_skin_painted)
        .def("config_keys", [](const ModelVolume& volume) { return volume.config.keys(); })
        .def("config_value", [](const ModelVolume& volume, const std::string& key) {
            return config_value_or_none(volume.config, key);
        }, py::arg("key"));

    py::class_<ModelInstance, std::unique_ptr<ModelInstance, py::nodelete>>(host, "ModelInstance")
        .def("id", [](const ModelInstance& instance) { return instance.id().id; })
        .def_readonly("printable", &ModelInstance::printable)
        .def("is_printable", &ModelInstance::is_printable)
        .def("offset", [](const ModelInstance& instance) { return vec3_to_tuple(instance.get_offset()); })
        .def("rotation", [](const ModelInstance& instance) { return vec3_to_tuple(instance.get_rotation()); })
        .def("scaling_factor", [](const ModelInstance& instance) { return vec3_to_tuple(instance.get_scaling_factor()); })
        .def("mirror", [](const ModelInstance& instance) { return vec3_to_tuple(instance.get_mirror()); })
        .def("matrix", [](const ModelInstance& instance) { return mat4_to_numpy(instance.get_matrix()); },
             "Object-to-world 4x4 float64 matrix. Requires numpy.")
        .def("is_left_handed", &ModelInstance::is_left_handed)
        .def("is_assemble_initialized", [](ModelInstance& instance) { return instance.is_assemble_initialized(); })
        .def("assemble_offset", [](const ModelInstance& instance) { return vec3_to_tuple(instance.get_assemble_offset()); })
        .def("assemble_rotation", [](const ModelInstance& instance) {
            return vec3_to_tuple(instance.get_assemble_transformation().get_rotation());
        })
        .def("assemble_matrix", [](const ModelInstance& instance) {
            return mat4_to_numpy(instance.get_assemble_transformation().get_matrix());
        }, "Assemble-view 4x4 float64 matrix. Requires numpy.")
        .def("offset_to_assembly", [](const ModelInstance& instance) { return vec3_to_tuple(instance.get_offset_to_assembly()); })
        .def("bounding_box", [](const ModelInstance& instance) {
            const ModelObject* object = instance.get_object();
            if (object == nullptr)
                return BoundingBoxf3();
            return object->instance_bounding_box(instance);
        });

    py::class_<ModelObject, std::unique_ptr<ModelObject, py::nodelete>>(host, "ModelObject")
        .def("id", [](const ModelObject& object) { return object.id().id; })
        .def_readonly("name", &ModelObject::name)
        .def_readonly("module_name", &ModelObject::module_name)
        .def_readonly("input_file", &ModelObject::input_file)
        .def_readonly("printable", &ModelObject::printable)
        .def("instance_count", [](const ModelObject& object) { return object.instances.size(); })
        .def("volume_count", [](const ModelObject& object) { return object.volumes.size(); })
        .def("instances", [](py::object self) {
            ModelObject& object = self.cast<ModelObject&>();
            py::list out;
            for (ModelInstance* instance : object.instances)
                if (instance != nullptr)
                    out.append(py::cast(instance, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("instance", [](py::object self, size_t index) {
            ModelObject& object = self.cast<ModelObject&>();
            if (index >= object.instances.size() || object.instances[index] == nullptr)
                throw py::index_error("instance index is out of range");
            return py::cast(object.instances[index], py::return_value_policy::reference_internal, self);
        }, py::arg("index"))
        .def("volumes", [](py::object self) {
            ModelObject& object = self.cast<ModelObject&>();
            py::list out;
            for (ModelVolume* volume : object.volumes)
                if (volume != nullptr)
                    out.append(py::cast(volume, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("volume", [](py::object self, size_t index) {
            ModelObject& object = self.cast<ModelObject&>();
            if (index >= object.volumes.size() || object.volumes[index] == nullptr)
                throw py::index_error("volume index is out of range");
            return py::cast(object.volumes[index], py::return_value_policy::reference_internal, self);
        }, py::arg("index"))
        .def("bounding_box", [](const ModelObject& object) { return object.bounding_box_exact(); })
        .def("raw_mesh_bounding_box", [](const ModelObject& object) { return object.raw_mesh_bounding_box(); })
        .def("min_z", &ModelObject::min_z)
        .def("max_z", &ModelObject::max_z)
        .def("facets_count", [](const ModelObject& object) { return object.facets_count(); })
        .def("parts_count", [](const ModelObject& object) { return object.parts_count(); })
        .def("materials_count", [](const ModelObject& object) { return object.materials_count(); })
        .def("mesh_errors_count", [](const ModelObject& object) { return object.get_repaired_errors_count(); })
        .def("is_multiparts", &ModelObject::is_multiparts)
        .def("is_cut", &ModelObject::is_cut)
        .def("has_custom_layering", &ModelObject::has_custom_layering)
        .def("is_fdm_support_painted", &ModelObject::is_fdm_support_painted)
        .def("is_seam_painted", &ModelObject::is_seam_painted)
        .def("is_mm_painted", &ModelObject::is_mm_painted)
        .def("is_fuzzy_skin_painted", &ModelObject::is_fuzzy_skin_painted)
        .def("config_keys", [](const ModelObject& object) { return object.config.keys(); })
        .def("config_value", [](const ModelObject& object, const std::string& key) {
            return config_value_or_none(object.config, key);
        }, py::arg("key"));

    py::class_<Model, std::unique_ptr<Model, py::nodelete>>(host, "Model")
        .def("id", [](const Model& model) { return model.id().id; })
        .def("object_count", [](const Model& model) { return model.objects.size(); })
        .def("object", [](py::object self, size_t index) {
            Model& model = self.cast<Model&>();
            if (index >= model.objects.size() || model.objects[index] == nullptr)
                throw py::index_error("object index is out of range");
            return py::cast(model.objects[index], py::return_value_policy::reference_internal, self);
        }, py::arg("index"))
        .def("objects", [](py::object self) {
            Model& model = self.cast<Model&>();
            py::list out;
            for (ModelObject* object : model.objects)
                if (object != nullptr)
                    out.append(py::cast(object, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("bounding_box", [](const Model& model) { return model.bounding_box_exact(); })
        .def("bounding_box_approx", [](const Model& model) { return model.bounding_box_approx(); })
        .def("max_z", &Model::max_z)
        .def("material_count", [](const Model& model) { return model.materials.size(); })
        .def("is_fdm_support_painted", &Model::is_fdm_support_painted)
        .def("is_seam_painted", &Model::is_seam_painted)
        .def("is_mm_painted", &Model::is_mm_painted)
        .def("is_fuzzy_skin_painted", &Model::is_fuzzy_skin_painted)
        .def("current_plate_index", [](const Model& model) { return model.curr_plate_index; })
        .def("designer", [](const Model& model) {
            return model.design_info == nullptr ? std::string() : model.design_info->Designer;
        })
        .def("design_id", [](const Model& model) { return model.stl_design_id; });
}

void register_presets(py::module_& host)
{
    py::enum_<Preset::Type>(host, "PresetType")
        .value("Invalid", Preset::TYPE_INVALID)
        .value("Print", Preset::TYPE_PRINT)
        .value("SlaPrint", Preset::TYPE_SLA_PRINT)
        .value("Filament", Preset::TYPE_FILAMENT)
        .value("SlaMaterial", Preset::TYPE_SLA_MATERIAL)
        .value("Printer", Preset::TYPE_PRINTER)
        .value("PhysicalPrinter", Preset::TYPE_PHYSICAL_PRINTER)
        .value("Plate", Preset::TYPE_PLATE)
        .value("Model", Preset::TYPE_MODEL);

    py::class_<Preset, std::unique_ptr<Preset, py::nodelete>>(host, "Preset")
        .def_readonly("type", &Preset::type)
        .def_readonly("name", &Preset::name)
        .def_readonly("alias", &Preset::alias)
        .def_readonly("file", &Preset::file)
        .def_readonly("is_default", &Preset::is_default)
        .def_readonly("is_external", &Preset::is_external)
        .def_readonly("is_system", &Preset::is_system)
        .def_readonly("is_visible", &Preset::is_visible)
        .def_readonly("is_dirty", &Preset::is_dirty)
        .def_readonly("is_compatible", &Preset::is_compatible)
        .def_readonly("is_project_embedded", &Preset::is_project_embedded)
        .def("is_user", &Preset::is_user)
        .def("label", &Preset::label, py::arg("no_alias") = false)
        .def("config_keys", [](const Preset& preset) { return preset.config.keys(); })
        .def("config_value", [](const Preset& preset, const std::string& key) {
            return config_value_or_none(preset.config, key);
        }, py::arg("key"));

    py::class_<PresetCollection, std::unique_ptr<PresetCollection, py::nodelete>>(host, "PresetCollection")
        .def("size", &PresetCollection::size)
        .def("get_selected_preset", [](py::object self) {
            return py::cast(&self.cast<PresetCollection&>().get_selected_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("selected_preset", [](py::object self) {
            return py::cast(&self.cast<PresetCollection&>().get_selected_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("get_selected_preset_name", &PresetCollection::get_selected_preset_name)
        .def("selected_preset_name", &PresetCollection::get_selected_preset_name)
        .def("get_edited_preset", [](py::object self) {
            return py::cast(&self.cast<PresetCollection&>().get_edited_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("edited_preset", [](py::object self) {
            return py::cast(&self.cast<PresetCollection&>().get_edited_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("preset", [](py::object self, size_t index) {
            PresetCollection& collection = self.cast<PresetCollection&>();
            if (index >= collection.size())
                throw py::index_error("preset index is out of range");
            return py::cast(const_cast<Preset*>(&collection()[index]), py::return_value_policy::reference_internal, self);
        }, py::arg("index"))
        .def("find_preset", [](py::object self, const std::string& name) -> py::object {
            Preset* preset = self.cast<PresetCollection&>().find_preset(name);
            if (preset == nullptr)
                return py::none();
            return py::cast(preset, py::return_value_policy::reference_internal, self);
        }, py::arg("name"))
        .def("preset_names", [](const PresetCollection& collection) {
            py::list out;
            for (const Preset& preset : collection())
                out.append(preset.name);
            return out;
        });

    py::class_<PresetBundle, std::unique_ptr<PresetBundle, py::nodelete>>(host, "PresetBundle")
        .def_property_readonly("prints", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().prints, py::return_value_policy::reference_internal, self);
        })
        .def_property_readonly("sla_prints", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().sla_prints, py::return_value_policy::reference_internal, self);
        })
        .def_property_readonly("filaments", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().filaments, py::return_value_policy::reference_internal, self);
        })
        .def_property_readonly("sla_materials", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().sla_materials, py::return_value_policy::reference_internal, self);
        })
        .def_property_readonly("printers", [](py::object self) {
            return py::cast(static_cast<PresetCollection*>(&self.cast<PresetBundle&>().printers),
                            py::return_value_policy::reference_internal, self);
        })
        .def("current_process_preset", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().prints.get_selected_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("current_print_preset", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().prints.get_selected_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("current_printer_preset", [](py::object self) {
            return py::cast(&self.cast<PresetBundle&>().printers.get_selected_preset(), py::return_value_policy::reference_internal, self);
        })
        .def("current_filament_preset_names", [](const PresetBundle& bundle) { return bundle.filament_presets; })
        .def("current_filament_presets", [](py::object self) {
            PresetBundle& bundle = self.cast<PresetBundle&>();
            py::list out;
            for (const std::string& name : bundle.filament_presets) {
                if (Preset* preset = bundle.filaments.find_preset(name))
                    out.append(py::cast(preset, py::return_value_policy::reference_internal, self));
            }
            return out;
        })
        .def("full_config_keys", [](const PresetBundle& bundle) { return bundle.full_config().keys(); })
        .def("full_config_value", [](const PresetBundle& bundle, const std::string& key) {
            return config_value_or_none(bundle.full_config(), key);
        }, py::arg("key"));
}

void register_ui_controls(py::module_& host)
{
    auto ui = host.def_submodule("ui", "Interface calls. They run on the UI thread.");
    py::enum_<GUI::NotificationManager::NotificationLevel>(ui, "NotificationLevel")
        .value("ProgressBarNotificationLevel", GUI::NotificationManager::NotificationLevel::ProgressBarNotificationLevel)
        .value("HintNotificationLevel", GUI::NotificationManager::NotificationLevel::HintNotificationLevel)
        .value("RegularNotificationLevel", GUI::NotificationManager::NotificationLevel::RegularNotificationLevel)
        .value("PrintInfoNotificationLevel", GUI::NotificationManager::NotificationLevel::PrintInfoNotificationLevel)
        .value("PrintInfoShortNotificationLevel", GUI::NotificationManager::NotificationLevel::PrintInfoShortNotificationLevel)
        .value("ImportantNotificationLevel", GUI::NotificationManager::NotificationLevel::ImportantNotificationLevel)
        .value("WarningNotificationLevel", GUI::NotificationManager::NotificationLevel::WarningNotificationLevel)
        .value("SeriousWarningNotificationLevel", GUI::NotificationManager::NotificationLevel::SeriousWarningNotificationLevel)
        .value("ErrorNotificationLevel", GUI::NotificationManager::NotificationLevel::ErrorNotificationLevel)
        .export_values();

    ui.def("message", &ui_message, py::arg("text"), py::arg("title") = "OrcaSlicer", py::arg("buttons") = "ok",
           py::arg("icon") = "info",
           "Show a modal message box. buttons is ok, ok_cancel, yes_no or yes_no_cancel. "
           "icon is info, warning, error or question. Returns ok, cancel, yes or no.");
    ui.def("push_notification", &ui_push_notification, py::arg("notification_level"), py::arg("text"), py::arg("hyper_text") = "",
           py::arg("on_click") = py::none(),
           "Push a plater notification. on_click, when set, is called on the UI thread with no arguments.");

    const int progress_style = wxPD_AUTO_HIDE | wxPD_CAN_ABORT | wxPD_ELAPSED_TIME;
    ui.attr("PD_APP_MODAL")      = py::int_(wxPD_APP_MODAL);
    ui.attr("PD_AUTO_HIDE")      = py::int_(wxPD_AUTO_HIDE);
    ui.attr("PD_CAN_ABORT")      = py::int_(wxPD_CAN_ABORT);
    ui.attr("PD_CAN_SKIP")       = py::int_(wxPD_CAN_SKIP);
    ui.attr("PD_ELAPSED_TIME")   = py::int_(wxPD_ELAPSED_TIME);
    ui.attr("PD_ESTIMATED_TIME") = py::int_(wxPD_ESTIMATED_TIME);
    ui.attr("PD_REMAINING_TIME") = py::int_(wxPD_REMAINING_TIME);

    py::class_<ProgressHandle, std::shared_ptr<ProgressHandle>>(ui, "ProgressDialog")
        .def(py::init(&make_progress), py::arg("title"), py::arg("message"), py::arg("maximum") = 100, py::arg("style") = progress_style,
             "Open a progress dialog. The default style keeps the other windows usable. "
             "PD_APP_MODAL disables every other window, including the page that opened this dialog.")
        .def_readonly("id", &ProgressHandle::id)
        .def("is_open", [](ProgressHandle& handle) {
            std::lock_guard<std::mutex> lock(handle.mutex);
            return handle.open && handle.dialog != nullptr;
        })
        .def("update", [](ProgressHandle& handle, int value, const std::string& message) {
            bool kept = false;
            py::gil_scoped_release release;
            run_on_ui([&] {
                kept = live_dialog(handle)->Update(value, wxString::FromUTF8(message));
            });
            return kept;
        }, py::arg("value"), py::arg("message") = "", "Returns false when the dialog was cancelled or closed.")
        .def("pulse", [](ProgressHandle& handle, const std::string& message) {
            bool kept = false;
            py::gil_scoped_release release;
            run_on_ui([&] {
                kept = live_dialog(handle)->Pulse(wxString::FromUTF8(message));
            });
            return kept;
        }, py::arg("message") = "")
        .def("start_pulse", [](ProgressHandle& handle, int interval_ms, const std::string& message) {
            py::gil_scoped_release release;
            run_on_ui([&] {
                live_dialog(handle)->start_pulse(interval_ms, wxString::FromUTF8(message));
            });
        }, py::arg("interval_ms") = 100, py::arg("message") = "")
        .def("stop_pulse", [](ProgressHandle& handle) {
            py::gil_scoped_release release;
            run_on_ui([&] { live_dialog(handle)->stop_pulse(); });
        })
        .def("close", [](ProgressHandle& handle) { handle.close(); })
        .def("__enter__", [](ProgressHandle& handle) -> ProgressHandle& { return handle; }, py::return_value_policy::reference)
        .def("__exit__", [](ProgressHandle& handle, py::object, py::object, py::object) {
            handle.close();
            return false;
        });

    ui.def("create_progress_dialog", &make_progress, py::arg("title"), py::arg("message"), py::arg("maximum") = 100,
           py::arg("style") = progress_style, "Open a progress dialog and return it.");
}

} // namespace

void register_host_scene(py::module_& host)
{
    register_model(host);
    register_presets(host);

    py::class_<GUI::Plater, std::unique_ptr<GUI::Plater, py::nodelete>>(host, "Plater")
        .def("model", [](py::object self) {
            return py::cast(&self.cast<GUI::Plater&>().model(), py::return_value_policy::reference_internal, self);
        })
        .def("is_project_dirty", &GUI::Plater::is_project_dirty)
        .def("is_presets_dirty", &GUI::Plater::is_presets_dirty)
        .def("inside_snapshot_capture", &GUI::Plater::inside_snapshot_capture)
        .def("project_path", [](GUI::Plater& plater) {
            require_main_thread("project_path");
            return GUI::into_u8(plater.get_project_filename(".3mf"));
        }, "Path the project was last opened from or saved to. Empty when it has never been saved.")
        .def("export_3mf_copy", &export_3mf_copy, py::arg("path"),
             "Write the current project, unsaved changes included, to path as a 3MF copy. The project's "
             "file name and saved state are not changed, and the signed-in account is not written as the designer.");

    host.def("add_cube", [](double side_mm) {
        require_main_thread("add_cube");
        if (!(side_mm > 0.0))
            side_mm = 20.0;
        GUI::Plater* plater = current_plater();
        GUI::ObjectList* list = wxGetApp().obj_list();
        if (plater == nullptr || list == nullptr)
            throw std::runtime_error("The plate is not ready");
        // Run after this call returns. The page message handler holds the GIL, and the
        // slicing hook needs that lock; doing the work here deadlocks the UI thread.
        plater->CallAfter([plater, list, side_mm]() {
            GUI::Plater::TakeSnapshot snapshot(plater, "Add cube");
            list->load_mesh_object(make_cube(side_mm, side_mm, side_mm), wxString::FromUTF8("Cube"));
            if (wxGetApp().mainframe != nullptr)
                wxGetApp().mainframe->update_title();
        });
    }, py::arg("side_mm") = 20.0, "Add a cube, in millimeters, on the current plate. UI thread only. The cube is added after this call returns.");
    host.def("space_model_api", []() { return space_model_api_root(); },
        "Regional Snapmaker Space model API, https://api-models.snapmaker.cn/api or the .com host. "
        "Empty when the local gateway has neither. Does not read an account token.");
    host.def("open_model_url", [](const std::string& file_url, const std::string& file_name) {
        if (!public_model_file_url(file_url))
            throw std::runtime_error("This print profile has no public model file.");
        const std::string open_url = "snapmaker-orca://open?file=" + Http::url_encode(file_url)
            + "&name=" + Http::url_encode(safe_model_file_name(file_name));
        wxGetApp().CallAfter([open_url]() { wxGetApp().start_download(open_url); });
    }, py::arg("file_url"), py::arg("file_name") = "model.3mf",
       "Download one public https model file onto the current plate. The URL must be a Snapmaker "
       "CDN or public-resource file. Returns before the download finishes.");
    host.def("import_model", []() {
        require_main_thread("import_model");
        if (model_import_state.status == "queued" || model_import_state.status == "open")
            throw std::runtime_error("A model import is already in progress");
        GUI::Plater* plater = current_plater();
        ++model_import_state.id;
        model_import_state.status = "queued";
        model_import_state.error.clear();
        plater->CallAfter([plater]() {
            model_import_state.status = "open";
            wxFileDialog dialog(plater, "Import model", wxEmptyString, wxEmptyString,
                "Model files (*.stl;*.obj;*.3mf;*.step;*.stp;*.amf;*.svg)|*.stl;*.obj;*.3mf;*.step;*.stp;*.amf;*.svg",
                wxFD_OPEN | wxFD_FILE_MUST_EXIST);
            if (dialog.ShowModal() != wxID_OK) {
                model_import_state.status = "cancelled";
                return;
            }
            try {
                auto objects = plater->load_files(std::vector<std::string>{GUI::into_u8(dialog.GetPath())}, LoadStrategy::LoadModel);
                model_import_state.status = objects.empty() ? "error" : "complete";
                if (objects.empty())
                    model_import_state.error = "No model was imported; check the file and the host message";
            } catch (const std::exception& error) {
                model_import_state.status = "error";
                model_import_state.error = error.what();
            }
        });
        return model_import_state.id;
    }, "Open the native model import dialog after this page handler returns. Cancelling does not start a slice.");
    host.def("import_status", []() {
        require_main_thread("import_status");
        py::dict result;
        result["id"] = model_import_state.id;
        result["status"] = model_import_state.status;
        result["error"] = model_import_state.error;
        return result;
    }, "The last deferred model-import operation: id, status and error. UI thread only.");
    host.def("reslice", []() {
        require_main_thread("reslice");
        GUI::Plater* plater = current_plater();
        if (plater == nullptr)
            throw std::runtime_error("The plate is not ready");
        plater->CallAfter([plater]() { plater->reslice(); });
    }, "Start slicing the current plate after this call returns. UI thread only.");
    host.def("add_cube_and_slice", [](double side_mm) {
        require_main_thread("add_cube_and_slice");
        if (!(side_mm > 0.0))
            side_mm = 20.0;
        GUI::Plater* plater = current_plater();
        GUI::ObjectList* list = wxGetApp().obj_list();
        if (plater == nullptr || list == nullptr)
            throw std::runtime_error("The plate is not ready");
        plater->CallAfter([plater, list, side_mm]() {
            {
                GUI::Plater::TakeSnapshot snapshot(plater, "Add cube");
                list->load_mesh_object(make_cube(side_mm, side_mm, side_mm), wxString::FromUTF8("Cube"));
            }
            if (wxGetApp().mainframe != nullptr)
                wxGetApp().mainframe->update_title();
            plater->reslice();
        });
    }, py::arg("side_mm") = 20.0, "Add a cube and slice after this call returns. UI thread only.");

    host.def("plater", []() { return hold_existing(current_plater()); },
             "The plater. Available once the window is up, and only on the UI thread.");
    host.def("model", []() { return hold_existing(&current_plater()->model()); },
             "The plater's live model. A slicing hook should use its Print.model() instead.");
    host.def("preset_bundle", []() { return hold_existing(current_preset_bundle()); });
    host.def("slicing_pipeline_status", [](const PluginCapabilityInterface& caller, const std::string& name) {
        require_main_thread("slicing_pipeline_status");
        const auto identity = caller.identity();
        if (identity.empty())
            throw py::value_error("slicing_pipeline_status() requires a loaded capability");
        const auto& bundle = *current_preset_bundle();
        const auto& config = bundle.prints.get_edited_preset().config;
        auto status = plugin_hooks::pipeline_capability_status(config, {PluginCapabilityType::SlicingPipeline, name, identity.plugin_key});
        if (bundle.printers.get_edited_preset().printer_technology() != ptFFF)
            status.selected = false;
        py::dict result;
        result["selected"] = status.selected;
        result["enabled"]  = status.enabled;
        result["ready"]    = status.ready();
        return result;
    }, py::arg("capability"), py::arg("name"),
       "Check selection in the current process and enablement of a slicing capability owned by the caller package. UI thread only.");
    host.def("app_info", &app_info, "version, mode and language of the running app. UI thread only.");
    host.def("gl_info", &gl_info, "OpenGL vendor, renderer, version and glsl_version. None before OpenGL has been detected.");
    host.def("selected_printer", &selected_printer,
             "model_id, connection, online, connected and firmware of the printer selected in the device list. "
             "None when none is selected.");

    register_ui_controls(host);
}

template <class T>
py::object hold_published(T* value)
{
    if (value == nullptr)
        return py::none();
    return py::cast(std::unique_ptr<T, py::nodelete>(value));
}

void publish_model_fixture(py::dict& globals, Model* model, ModelObject* object, ModelVolume* volume, ModelInstance* instance)
{
    globals["fixture_model"] = hold_published(model);
    globals["fixture_object"] = hold_published(object);
    globals["fixture_volume"] = hold_published(volume);
    globals["fixture_instance"] = hold_published(instance);
}

} // namespace Slic3r
