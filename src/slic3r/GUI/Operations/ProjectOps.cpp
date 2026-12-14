#include "ProjectOps.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <wx/stdpaths.h>

#include <chrono>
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

std::string path_to_u8(const fs::path& p)
{
#ifdef _WIN32
    return boost::nowide::narrow(p.wstring());
#else
    return p.string();
#endif
}

bool is_supported_zip_model_entry(const std::string& name)
{
    return boost::iends_with(name, ".3mf") || boost::iends_with(name, ".stl") || boost::iends_with(name, ".obj") ||
           boost::iends_with(name, ".step") || boost::iends_with(name, ".stp") || boost::iends_with(name, ".amf");
}

std::string sanitize_stl_stem(std::string s)
{
    for (char& ch : s) {
        if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|')
            ch = '_';
    }
    return s.empty() ? std::string("object") : s;
}

Outcome<std::vector<std::string>> extract_zip_models(const fs::path& zip_path)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!Slic3r::open_zip_reader(&archive, path_to_u8(zip_path)))
        return Refusal{RefusalKind::Failed, "zip_open_failed", "Failed to open ZIP archive: %1%", {path_to_u8(zip_path)}, {}};

    const fs::path temp_root = path_from_u8(GUI::into_u8(wxStandardPaths::Get().GetTempDir())) /
                               ("orca_mcp_zip_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    boost::system::error_code ec;
    fs::create_directories(temp_root, ec);

    std::vector<std::string> extracted;
    const mz_uint            num_entries = mz_zip_reader_get_num_files(&archive);
    mz_zip_archive_file_stat stat;
    for (mz_uint i = 0; i < num_entries; ++i) {
        if (!mz_zip_reader_file_stat(&archive, i, &stat) || stat.m_is_directory)
            continue;
        std::string entry_name(stat.m_filename);
        std::string extra(1024, '\0');
        const size_t extra_sz = mz_zip_reader_get_filename_from_extra(&archive, i, extra.data(), extra.size());
        if (extra_sz > 0)
            entry_name.assign(extra.data(), extra_sz);
        if (!is_supported_zip_model_entry(entry_name))
            continue;

        const fs::path rel(path_from_u8(entry_name).filename());
        if (rel.empty())
            continue;
        fs::path out_file = temp_root / rel;
        int      dup      = 0;
        while (fs::exists(out_file, ec)) {
            ++dup;
            out_file = temp_root / (rel.stem().string() + "_" + std::to_string(dup) + rel.extension().string());
        }

        std::string buffer(static_cast<std::size_t>(stat.m_uncomp_size), '\0');
        if (!mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, buffer.data(), buffer.size(), 0)) {
            Slic3r::close_zip_reader(&archive);
            return Refusal{RefusalKind::Failed, "zip_extract_failed", "Failed to extract entry from ZIP: %1%", {entry_name}, {}};
        }
        fs::ofstream ofs(out_file, std::ios::binary | std::ios::trunc);
        ofs.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        ofs.close();
        if (!ofs) {
            Slic3r::close_zip_reader(&archive);
            return Refusal{RefusalKind::Failed, "zip_write_failed", "Failed to write extracted file: %1%", {path_to_u8(out_file)}, {}};
        }
        extracted.push_back(path_to_u8(out_file));
    }
    Slic3r::close_zip_reader(&archive);
    if (extracted.empty())
        return Refusal{RefusalKind::Precondition, "empty_zip", "No supported 3D model files (.3mf/.stl/.obj/.step/.amf) found in ZIP archive", {}, {}};
    return extracted;
}

} // namespace

Outcome<ProjectImportResult> validate_and_import_models(const std::vector<std::string>& paths)
{
    if (paths.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "At least one file path is required", {}, {}};

    std::vector<std::string> resolved_paths;
    std::vector<std::string> extracted_files;
    resolved_paths.reserve(paths.size());
    for (const std::string& p : paths) {
        if (p.empty())
            return Refusal{RefusalKind::Precondition, "invalid_arguments", "File path cannot be empty", {}, {}};
        boost::system::error_code ec;
        const fs::path            fp = path_from_u8(p);
        if (!fs::exists(fp, ec))
            return Refusal{RefusalKind::Precondition, "file_not_found", "File not found: %1%", {p}, {}};
        if (boost::iends_with(p, ".zip")) {
            auto ex = extract_zip_models(fp);
            if (!ex)
                return ex.refusal();
            for (const std::string& item : ex.value()) {
                resolved_paths.push_back(item);
                extracted_files.push_back(item);
            }
        } else {
            resolved_paths.push_back(p);
        }
    }

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    const auto loaded = plater->load_files(resolved_paths, LoadStrategy::LoadModel, false);
    if (loaded.empty())
        return Refusal{RefusalKind::Failed, "import_failed", "No model was imported; check the file and application state", {}, {}};

    ProjectImportResult result;
    result.imported_count  = loaded.size();
    const Model& model     = plater->model();
    result.object_count    = model.objects.size();
    result.extracted_files = std::move(extracted_files);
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
    const bool is_sliced_3mf = (format == "sliced_3mf" || format == "gcode_3mf");
    if (format != "3mf" && !is_sliced_3mf && format != "stl" && format != "toolpaths_obj" && format != "gcode") {
        return Refusal{RefusalKind::Precondition, "invalid_arguments",
                       "format must be one of: 3mf, sliced_3mf, gcode_3mf, stl, toolpaths_obj, gcode", {}, {}};
    }
    if (path.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path cannot be empty", {}, {}};
    if ((format == "3mf" || is_sliced_3mf) && !boost::iends_with(path, ".3mf"))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must end in .3mf for 3MF export", {}, {}};
    if (format == "stl" && !boost::iends_with(path, ".stl") && !fs::is_directory(path_from_u8(path)))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must end in .stl or be an existing folder for per-object STL export", {}, {}};
    if (format == "toolpaths_obj" && !boost::iends_with(path, ".obj"))
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path must end in .obj for format='toolpaths_obj'", {}, {}};

    const fs::path            dst = path_from_u8(path);
    boost::system::error_code ec;
    if (!fs::is_directory(dst, ec)) {
        if (!dst.parent_path().empty() && !fs::exists(dst.parent_path(), ec)) {
            return Refusal{RefusalKind::Precondition, "invalid_path", "Parent directory does not exist: %1%",
                           {dst.parent_path().string()}, {}};
        }
        if (format != "3mf" && fs::exists(dst, ec) && !overwrite) {
            return Refusal{RefusalKind::Precondition, "already_exists",
                           "Destination file already exists (pass overwrite=true to replace): %1%", {path}, {}};
        }
    }
    return Done{};
}

Outcome<ProjectExportResult> export_stl_file(const std::string& dst_path, std::optional<int> plate_index, bool selection_only,
                                             bool overwrite, const std::vector<std::size_t>& objects, bool per_object)
{
    if (auto pre = validate_project_export_args("stl", dst_path, overwrite); !pre)
        return pre.refusal();

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    const Model& model = plater->model();
    if (model.objects.empty())
        return Refusal{RefusalKind::Precondition, "empty_project", "There are no objects to export as STL", {}, {}};

    if (per_object) {
        std::vector<std::size_t> target_objs;
        if (!objects.empty()) {
            target_objs = objects;
        } else if (plate_index.has_value()) {
            GUI::PartPlateList& ppl = plater->get_partplate_list();
            if (*plate_index < 0 || *plate_index >= ppl.get_plate_count())
                return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range", {}, {}};
            GUI::PartPlate* plate = ppl.get_plate(*plate_index);
            if (plate == nullptr || plate->empty())
                return Refusal{RefusalKind::Precondition, "empty_plate", "Target plate has no objects to export", {}, {}};
            const auto& plate_objs = plate->get_objects_on_this_plate();
            for (std::size_t i = 0; i < model.objects.size(); ++i) {
                if (std::find(plate_objs.begin(), plate_objs.end(), model.objects[i]) != plate_objs.end())
                    target_objs.push_back(i);
            }
        } else {
            for (std::size_t i = 0; i < model.objects.size(); ++i)
                target_objs.push_back(i);
        }

        boost::system::error_code ec;
        const fs::path            raw_dst = path_from_u8(dst_path);
        const bool                is_dir  = fs::is_directory(raw_dst, ec);
        const fs::path            out_dir = is_dir ? raw_dst : raw_dst.parent_path();
        const std::string         prefix  = is_dir ? std::string() : (raw_dst.stem().string() + "_");

        ProjectExportResult result;
        result.format      = "stl";
        result.path        = dst_path;
        result.plate_index = plate_index.value_or(-1);
        for (std::size_t oi : target_objs) {
            if (oi >= model.objects.size() || model.objects[oi] == nullptr)
                return Refusal{RefusalKind::Precondition, "out_of_range", "Object index out of range: %1%", {std::to_string(oi)}, {}};
            const ModelObject* mo = model.objects[oi];
            TriangleMesh       mesh = mo->raw_mesh();
            if (!mo->instances.empty() && mo->instances.front() != nullptr)
                mesh.transform(mo->instances.front()->get_matrix(), true);
            if (mesh.empty())
                continue;
            const std::string fname = prefix + std::to_string(oi) + "_" + sanitize_stl_stem(mo->name) + ".stl";
            const fs::path    fpath = out_dir.empty() ? fs::path(fname) : (out_dir / fname);
            if (fs::exists(fpath, ec) && !overwrite) {
                return Refusal{RefusalKind::Precondition, "already_exists",
                               "Destination file already exists (pass overwrite=true to replace): %1%", {path_to_u8(fpath)}, {}};
            }
            const std::string f_u8 = path_to_u8(fpath);
            if (!Slic3r::store_stl(f_u8.c_str(), &mesh, true))
                return Refusal{RefusalKind::Failed, "export_failed", "Failed to write STL file to %1%", {f_u8}, {}};
            const std::uintmax_t bytes = fs::file_size(fpath, ec);
            result.bytes += static_cast<std::uint64_t>(bytes);
            result.files.push_back(ExportedFileEntry{static_cast<int>(oi), mo->name, f_u8, static_cast<std::uint64_t>(bytes)});
        }
        if (result.files.empty())
            return Refusal{RefusalKind::Failed, "empty_mesh", "No non-empty object meshes to export", {}, {}};
        return result;
    }

    TriangleMesh merged;
    if (!objects.empty()) {
        for (std::size_t idx : objects) {
            if (idx >= model.objects.size() || model.objects[idx] == nullptr)
                return Refusal{RefusalKind::Precondition, "out_of_range", "Object index out of range: %1%", {std::to_string(idx)}, {}};
            const ModelObject* mo = model.objects[idx];
            if (mo->instances.empty()) {
                merged.merge(mo->raw_mesh());
            } else {
                for (const ModelInstance* inst : mo->instances) {
                    if (inst == nullptr)
                        continue;
                    TriangleMesh part = mo->raw_mesh();
                    part.transform(inst->get_matrix(), true);
                    merged.merge(part);
                }
            }
        }
    } else if (selection_only) {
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
    ProjectExportResult       res;
    res.format      = "stl";
    res.path        = dst_path;
    res.plate_index = plate_index.value_or(-1);
    res.bytes       = static_cast<std::uint64_t>(bytes);
    return res;
}

Outcome<ProjectExportResult> export_sliced_3mf_file(const std::string& dst_path, std::optional<int> plate_index, bool all_plates, bool overwrite)
{
    if (auto pre = validate_project_export_args("sliced_3mf", dst_path, overwrite); !pre)
        return pre.refusal();

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};
    if (plater->model().objects.empty())
        return Refusal{RefusalKind::Precondition, "empty_project", "There are no objects to export", {}, {}};
    if (!GUI::OpenGLManager::get_gl_info().is_detected())
        return Refusal{RefusalKind::Precondition, "gl_not_ready", "3D view is not initialized yet", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    int                 used  = plate_index.has_value() ? *plate_index : ppl.get_curr_plate_index();
    if (all_plates) {
        bool any_sliced = false;
        for (int i = 0; i < count; ++i) {
            if (GUI::PartPlate* p = ppl.get_plate(i); p != nullptr && p->is_slice_result_valid()) {
                any_sliced = true;
                break;
            }
        }
        if (!any_sliced)
            return Refusal{RefusalKind::Precondition, "not_sliced", "No plates have valid sliced results; run plate_slice first", {}, {}};
        used = PLATE_ALL_IDX;
    } else {
        if (used < 0 || used >= count)
            return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range", {}, {}};
        GUI::PartPlate* plate = ppl.get_plate(used);
        if (plate == nullptr || !plate->is_slice_result_valid())
            return Refusal{RefusalKind::Precondition, "not_sliced", "Target plate is not sliced; run plate_slice first", {}, {}};
    }

    const int rc = plater->export_3mf(path_from_u8(dst_path),
                                      SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode | SaveStrategy::SkipModel,
                                      used);
    if (rc < 0)
        return Refusal{RefusalKind::Failed, "export_failed", "Failed to export sliced 3MF to %1%", {dst_path}, {}};

    boost::system::error_code ec;
    const std::uintmax_t      bytes = fs::file_size(path_from_u8(dst_path), ec);
    ProjectExportResult       res;
    res.format      = "sliced_3mf";
    res.path        = dst_path;
    res.plate_index = all_plates ? -1 : used;
    res.all_plates  = all_plates;
    res.bytes       = static_cast<std::uint64_t>(bytes);
    return res;
}

Outcome<ProjectExportResult> export_toolpaths_obj_file(const std::string& dst_path, std::optional<int> plate_index, bool overwrite)
{
    if (auto pre = validate_project_export_args("toolpaths_obj", dst_path, overwrite); !pre)
        return pre.refusal();

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           used  = plate_index.has_value() ? *plate_index : ppl.get_curr_plate_index();
    if (used < 0 || used >= ppl.get_plate_count())
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range", {}, {}};
    GUI::PartPlate* plate = ppl.get_plate(used);
    if (plate == nullptr || !plate->is_slice_result_valid())
        return Refusal{RefusalKind::Precondition, "not_sliced", "Target plate has no valid slice result; run plate_slice first", {}, {}};

    if (plate_index.has_value() && used != ppl.get_curr_plate_index())
        plater->select_sliced_plate(used);

    GUI::GLCanvas3D* preview = plater->get_preview_canvas3D();
    if (preview == nullptr || !preview->get_gcode_viewer().has_data() || !preview->get_gcode_viewer().can_export_toolpaths()) {
        return Refusal{RefusalKind::Precondition, "no_toolpaths",
                       "Preview canvas has no toolpath data loaded; switch to Preview after slicing first", {}, {}};
    }

    preview->export_toolpaths_to_obj(dst_path.c_str());
    boost::system::error_code ec;
    if (!fs::exists(path_from_u8(dst_path), ec))
        return Refusal{RefusalKind::Failed, "export_failed", "Failed to export toolpaths OBJ to %1%", {dst_path}, {}};

    const std::uintmax_t bytes = fs::file_size(path_from_u8(dst_path), ec);
    ProjectExportResult  res;
    res.format      = "toolpaths_obj";
    res.path        = dst_path;
    res.plate_index = used;
    res.bytes       = static_cast<std::uint64_t>(bytes);
    return res;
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
