#pragma once

#include "Outcome.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

struct ImportedObjectInfo
{
    std::size_t index = 0;
    std::string name;
};

struct ProjectImportResult
{
    std::size_t                     imported_count = 0;
    std::size_t                     object_count   = 0;
    std::vector<ImportedObjectInfo> objects;
    std::vector<std::string>        extracted_files;
};

Outcome<ProjectImportResult> validate_and_import_models(const std::vector<std::string>& paths);

struct ProjectNewResult
{
    bool        discarded_unsaved = false;
    std::string project_name;
};

Outcome<ProjectNewResult> new_project(bool discard_changes, const std::string& project_name = {});

struct ProjectOpenResult
{
    std::string                     path;
    std::size_t                     object_count = 0;
    int                             plate_count  = 0;
    std::vector<ImportedObjectInfo> objects;
};

Outcome<ProjectOpenResult> validate_project_open_path(const std::string& path);
Outcome<ProjectOpenResult> open_project(const std::string& path, bool discard_changes);

Outcome<Done> validate_3mf_export_path(const std::string& path, bool require_parent_dir);
Outcome<Done> export_3mf_copy(const std::string& path, bool require_parent_dir = false);

struct GCodeExportResult
{
    std::string   path;
    int           plate_index = -1;
    std::uint64_t bytes       = 0;
};

// Inspects active/target plate on the UI thread and returns the source G-code path in `out_src_gcode`.
Outcome<GCodeExportResult> prepare_plate_gcode_source(const std::string& dst_path, std::optional<int> plate_index, bool overwrite,
                                                      std::string& out_src_gcode);
// Performs the filesystem copy (safe off the UI thread).
Outcome<GCodeExportResult> copy_plate_gcode(const std::string& src_gcode, const std::string& dst_path, int plate_index, bool overwrite);

struct ExportedFileEntry
{
    int           object_index = -1;
    std::string   name;
    std::string   path;
    std::uint64_t bytes = 0;
};

struct ProjectExportResult
{
    std::string                    format;
    std::string                    path;
    int                            plate_index = -1;
    bool                           all_plates  = false;
    std::uint64_t                  bytes       = 0;
    std::vector<ExportedFileEntry> files;
};

Outcome<Done>                validate_project_export_args(const std::string& format, const std::string& path, bool overwrite);
Outcome<ProjectExportResult> export_stl_file(const std::string& dst_path, std::optional<int> plate_index, bool selection_only,
                                             bool overwrite, const std::vector<std::size_t>& objects = {}, bool per_object = false);
Outcome<ProjectExportResult> export_sliced_3mf_file(const std::string& dst_path, std::optional<int> plate_index, bool all_plates, bool overwrite);
Outcome<ProjectExportResult> export_toolpaths_obj_file(const std::string& dst_path, std::optional<int> plate_index, bool overwrite);

struct ProjectSettingsResult
{
    std::vector<std::pair<std::string, std::string>> values;
    std::vector<std::string>                         missing;
    std::vector<std::string>                         applied;
};

Outcome<ProjectSettingsResult> get_project_settings(const std::vector<std::string>& keys);
Outcome<ProjectSettingsResult> set_project_settings(const std::vector<std::pair<std::string, std::string>>& values);

Outcome<Done> add_primitive_cube(double side_mm, bool trigger_reslice = false);

}}} // namespace Slic3r::GUI::Ops
