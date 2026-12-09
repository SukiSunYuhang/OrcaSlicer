#include "ProjectOps.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>

#include <exception>

namespace Slic3r { namespace GUI { namespace Ops {

namespace fs = boost::filesystem;

namespace {

fs::path path_from_u8(const std::string& p)
{
#ifdef _WIN32
    return fs::path(boost::nowide::widen(p));
#else
    return fs::path(p);
#endif
}

} // namespace

Outcome<ProjectImportResult> validate_and_import_models(const std::vector<std::string>& paths)
{
    if (paths.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "At least one file path is required", {}, {}};

    for (const std::string& p : paths) {
        if (p.empty())
            return Refusal{RefusalKind::Precondition, "invalid_arguments", "File path cannot be empty", {}, {}};
        boost::system::error_code ec;
        if (!fs::exists(path_from_u8(p), ec))
            return Refusal{RefusalKind::Precondition, "file_not_found", "File not found: %1%", {p}, {}};
    }

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    const auto loaded = plater->load_files(paths, LoadStrategy::LoadModel, false);
    if (loaded.empty())
        return Refusal{RefusalKind::Failed, "import_failed", "No model was imported; check the file and application state", {}, {}};

    ProjectImportResult result;
    result.imported_count = loaded.size();
    const Model& model    = plater->model();
    result.object_count   = model.objects.size();
    result.objects.reserve(model.objects.size());
    for (std::size_t i = 0; i < model.objects.size(); ++i) {
        const ModelObject* obj = model.objects[i];
        result.objects.push_back(ImportedObjectInfo{i, obj ? obj->name : std::string{}});
    }
    return result;
}

Outcome<ProjectNewResult> new_project(bool discard_changes, const std::string& project_name)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    const bool dirty = plater->is_project_dirty();
    if (dirty && !discard_changes) {
        return Refusal{RefusalKind::Precondition, "unsaved_changes",
                       "Project has unsaved changes; pass discard_changes=true to discard and start a new project", {}, {}};
    }

    const wxString wx_name = project_name.empty() ? wxString() : GUI::from_u8(project_name);
    if (plater->new_project(/*skip_confirm=*/true, /*silent=*/true, wx_name) == wxID_CANCEL)
        return Refusal{RefusalKind::Failed, "new_project_failed", "Creating new project was cancelled or failed", {}, {}};

    ProjectNewResult out;
    out.discarded_unsaved = dirty;
    out.project_name      = GUI::into_u8(plater->get_project_filename());
    return out;
}

Outcome<ProjectOpenResult> validate_project_open_path(const std::string& path)
{
    if (path.empty() || !boost::iends_with(path, ".3mf"))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must be a non-empty .3mf project file path", {}, {}};

    boost::system::error_code ec;
    if (!fs::exists(path_from_u8(path), ec))
        return Refusal{RefusalKind::Precondition, "file_not_found", "Project file not found: %1%", {path}, {}};

    return ProjectOpenResult{path, 0, 0, {}};
}

Outcome<ProjectOpenResult> open_project(const std::string& path, bool discard_changes)
{
    auto path_ok = validate_project_open_path(path);
    if (!path_ok)
        return path_ok.refusal();

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    if (plater->is_project_dirty() && !discard_changes) {
        return Refusal{RefusalKind::Precondition, "unsaved_changes",
                       "Current project has unsaved changes; pass discard_changes=true to replace it", {}, {}};
    }

    // Clear dirty state silently first so load_project does not trigger an interactive confirm dialog.
    if (plater->is_project_dirty())
        plater->new_project(/*skip_confirm=*/true, /*silent=*/true);

    plater->load_project(GUI::from_u8(path), wxString::FromUTF8("<silence>"));

    ProjectOpenResult out;
    out.path              = path;
    const Model& model    = plater->model();
    out.object_count      = model.objects.size();
    out.plate_count       = plater->get_partplate_list().get_plate_count();
    out.objects.reserve(model.objects.size());
    for (std::size_t i = 0; i < model.objects.size(); ++i) {
        const ModelObject* obj = model.objects[i];
        out.objects.push_back(ImportedObjectInfo{i, obj ? obj->name : std::string{}});
    }
    return out;
}

Outcome<Done> validate_3mf_export_path(const std::string& path, bool require_parent_dir)
{
    if (path.empty() || !boost::iends_with(path, ".3mf"))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must end in .3mf", {}, {}};
    if (require_parent_dir) {
        const fs::path            out_path = path_from_u8(path);
        boost::system::error_code ec;
        if (!out_path.parent_path().empty() && !fs::exists(out_path.parent_path(), ec)) {
            return Refusal{RefusalKind::Precondition, "invalid_path", "Parent directory does not exist: %1%",
                           {out_path.parent_path().string()}, {}};
        }
    }
    return Done{};
}

Outcome<Done> export_3mf_copy(const std::string& path, bool require_parent_dir)
{
    auto path_ok = validate_3mf_export_path(path, require_parent_dir);
    if (!path_ok)
        return path_ok.refusal();

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    if (!GUI::OpenGLManager::get_gl_info().is_detected())
        return Refusal{RefusalKind::Precondition, "gl_not_ready", "3D view is not initialized yet", {}, {}};

    if (!plater->export_3mf_copy(GUI::into_path(GUI::from_u8(path))))
        return Refusal{RefusalKind::Failed, "export_failed", "Failed to save 3MF project to %1%", {path}, {}};

    return Done{};
}

Outcome<GCodeExportResult> prepare_plate_gcode_source(const std::string& dst_path, std::optional<int> plate_index, bool overwrite,
                                                      std::string& out_src_gcode)
{
    out_src_gcode.clear();
    if (dst_path.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "Output path cannot be empty", {}, {}};

    const fs::path            dst = path_from_u8(dst_path);
    boost::system::error_code ec;
    if (!dst.parent_path().empty() && !fs::exists(dst.parent_path(), ec)) {
        return Refusal{RefusalKind::Precondition, "invalid_path", "Parent directory does not exist: %1%",
                       {dst.parent_path().string()}, {}};
    }
    if (fs::exists(dst, ec) && !overwrite) {
        return Refusal{RefusalKind::Precondition, "already_exists", "Destination file already exists (pass overwrite=true to replace): %1%",
                       {dst_path}, {}};
    }

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    const int           used  = plate_index.has_value() ? *plate_index : ppl.get_curr_plate_index();
    if (used < 0 || used >= count)
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};

    GUI::PartPlate* plate = ppl.get_plate(used);
    if (plate == nullptr || !plate->is_slice_result_valid() || !plate->is_valid_gcode_file()) {
        return Refusal{RefusalKind::Precondition, "not_sliced", "Plate has no valid sliced G-code; run plate_slice first", {}, {}};
    }

    out_src_gcode = plate->get_gcode_filename();
    return GCodeExportResult{dst_path, used, 0};
}

Outcome<GCodeExportResult> copy_plate_gcode(const std::string& src_gcode, const std::string& dst_path, int plate_index, bool overwrite)
{
    if (src_gcode.empty())
        return Refusal{RefusalKind::Precondition, "not_sliced", "Source G-code path is empty", {}, {}};

    const fs::path            dst = path_from_u8(dst_path);
    boost::system::error_code ec;
    if (!dst.parent_path().empty() && !fs::exists(dst.parent_path(), ec)) {
        return Refusal{RefusalKind::Precondition, "invalid_path", "Parent directory does not exist: %1%",
                       {dst.parent_path().string()}, {}};
    }
    if (fs::exists(dst, ec) && !overwrite) {
        return Refusal{RefusalKind::Precondition, "already_exists", "Destination file already exists (pass overwrite=true to replace): %1%",
                       {dst_path}, {}};
    }

    fs::copy_file(path_from_u8(src_gcode), dst, overwrite ? fs::copy_options::overwrite_existing : fs::copy_options::none, ec);
    if (ec)
        return Refusal{RefusalKind::Failed, "copy_failed", "Failed to copy G-code: %1%", {ec.message()}, {}};

    const std::uintmax_t size_bytes = fs::file_size(dst, ec);
    return GCodeExportResult{dst_path, plate_index, static_cast<std::uint64_t>(size_bytes)};
}

Outcome<Done> validate_project_export_args(const std::string& format, const std::string& path, bool overwrite)
{
    if (format != "3mf" && format != "stl" && format != "gcode")
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "format must be one of: 3mf, stl, gcode", {}, {}};
    if (path.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path cannot be empty", {}, {}};
    if (format == "3mf" && !boost::iends_with(path, ".3mf"))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must end in .3mf for format='3mf'", {}, {}};
    if (format == "stl" && !boost::iends_with(path, ".stl"))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must end in .stl for format='stl'", {}, {}};

    const fs::path            dst = path_from_u8(path);
    boost::system::error_code ec;
    if (!dst.parent_path().empty() && !fs::exists(dst.parent_path(), ec)) {
        return Refusal{RefusalKind::Precondition, "invalid_path", "Parent directory does not exist: %1%",
                       {dst.parent_path().string()}, {}};
    }
    if (format != "3mf" && fs::exists(dst, ec) && !overwrite) {
        return Refusal{RefusalKind::Precondition, "already_exists", "Destination file already exists (pass overwrite=true to replace): %1%",
                       {path}, {}};
    }
    return Done{};
}

Outcome<ProjectExportResult> export_stl_file(const std::string& dst_path, std::optional<int> plate_index, bool selection_only,
                                             bool overwrite)
{
    if (auto pre = validate_project_export_args("stl", dst_path, overwrite); !pre)
        return pre.refusal();

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    const Model& model = plater->model();
    if (model.objects.empty())
        return Refusal{RefusalKind::Precondition, "empty_project", "There are no objects to export as STL", {}, {}};

    TriangleMesh merged;
    if (selection_only) {
        const GUI::Selection& sel     = plater->get_selection();
        const auto&           content = sel.get_content();
        if (content.empty())
            return Refusal{RefusalKind::Precondition, "no_selection", "No objects are currently selected", {}, {}};
        for (const auto& [idx, inst_idxs] : content) {
            if (idx < 0 || static_cast<std::size_t>(idx) >= model.objects.size())
                continue;
            const ModelObject* mo = model.objects[static_cast<std::size_t>(idx)];
            if (mo == nullptr)
                continue;
            if (inst_idxs.empty()) {
                TriangleMesh part = mo->raw_mesh();
                if (!mo->instances.empty())
                    part.transform(mo->instances.front()->get_matrix(), true);
                merged.merge(part);
            } else {
                for (int inst_idx : inst_idxs) {
                    if (inst_idx < 0 || static_cast<std::size_t>(inst_idx) >= mo->instances.size())
                        continue;
                    TriangleMesh part = mo->raw_mesh();
                    part.transform(mo->instances[static_cast<std::size_t>(inst_idx)]->get_matrix(), true);
                    merged.merge(part);
                }
            }
        }
    } else if (plate_index.has_value()) {
        GUI::PartPlateList& ppl = plater->get_partplate_list();
        const int           cnt = ppl.get_plate_count();
        if (*plate_index < 0 || *plate_index >= cnt)
            return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(cnt)}, {}};
        GUI::PartPlate* plate = ppl.get_plate(*plate_index);
        if (plate == nullptr || plate->empty())
            return Refusal{RefusalKind::Precondition, "empty_plate", "Target plate has no objects to export", {}, {}};
        for (const ModelObject* mo : plate->get_objects_on_this_plate()) {
            if (mo == nullptr)
                continue;
            for (const ModelInstance* inst : mo->instances) {
                if (inst == nullptr)
                    continue;
                TriangleMesh part = mo->raw_mesh();
                part.transform(inst->get_matrix(), true);
                merged.merge(part);
            }
        }
    } else {
        merged = model.mesh();
    }

    if (merged.empty())
        return Refusal{RefusalKind::Failed, "empty_mesh", "Resulting STL mesh is empty", {}, {}};

    if (!Slic3r::store_stl(dst_path.c_str(), &merged, true))
        return Refusal{RefusalKind::Failed, "export_failed", "Failed to write STL file to %1%", {dst_path}, {}};

    boost::system::error_code ec;
    const std::uintmax_t      bytes = fs::file_size(path_from_u8(dst_path), ec);
    return ProjectExportResult{"stl", dst_path, plate_index.value_or(-1), static_cast<std::uint64_t>(bytes)};
}

Outcome<ProjectSettingsResult> get_project_settings(const std::vector<std::string>& keys)
{
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return Refusal{RefusalKind::Precondition, "no_preset_bundle", "Preset bundle is not available", {}, {}};

    ProjectSettingsResult out;
    if (keys.empty()) {
        for (const std::string& k : bundle->project_config.keys()) {
            if (const ConfigOption* opt = bundle->project_config.optptr(k))
                out.values.emplace_back(k, opt->serialize());
        }
    } else {
        for (const std::string& k : keys) {
            if (const ConfigOption* opt = bundle->project_config.optptr(k))
                out.values.emplace_back(k, opt->serialize());
            else
                out.missing.push_back(k);
        }
    }
    return out;
}

Outcome<ProjectSettingsResult> set_project_settings(const std::vector<std::pair<std::string, std::string>>& values)
{
    if (values.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "At least one setting key/value pair is required", {}, {}};

    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return Refusal{RefusalKind::Precondition, "no_preset_bundle", "Preset bundle is not available", {}, {}};

    ProjectSettingsResult out;
    try {
        for (const auto& [k, v] : values) {
            if (!bundle->project_config.has(k)) {
                return Refusal{RefusalKind::Precondition, "unknown_key", "Unknown project config key: %1%", {k}, {}};
            }
            bundle->project_config.set_deserialize_strict(k, v);
            out.applied.push_back(k);
            if (const ConfigOption* opt = bundle->project_config.optptr(k))
                out.values.emplace_back(k, opt->serialize());
        }
    } catch (const std::exception& ex) {
        return Refusal{RefusalKind::Precondition, "invalid_setting", ex.what(), {}, {}};
    }

    if (GUI::Plater* plater = GUI::wxGetApp().plater()) {
        plater->on_config_change(bundle->full_config());
        plater->update_project_dirty_from_presets();
    }
    return out;
}

Outcome<Done> add_primitive_cube(double side_mm, bool trigger_reslice)
{
    if (!(side_mm > 0.0))
        side_mm = 20.0;

    GUI::Plater*     plater = GUI::wxGetApp().plater();
    GUI::ObjectList* list   = GUI::wxGetApp().obj_list();
    if (plater == nullptr || list == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "The plate is not ready", {}, {}};

    {
        GUI::Plater::TakeSnapshot snapshot(plater, "Add cube");
        list->load_mesh_object(make_cube(side_mm, side_mm, side_mm), wxString::FromUTF8("Cube"));
    }
    if (GUI::wxGetApp().mainframe != nullptr)
        GUI::wxGetApp().mainframe->update_title();
    if (trigger_reslice)
        plater->reslice();

    return Done{};
}

}}} // namespace Slic3r::GUI::Ops
