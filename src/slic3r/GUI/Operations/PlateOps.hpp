#pragma once

#include "Outcome.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

struct PlateInfo
{
    int         index        = 0;
    std::string name;
    std::size_t object_count = 0;
    bool        empty        = true;
    bool        can_slice    = false;
    bool        sliced       = false;
    bool        has_gcode    = false;
};

struct PlateListResult
{
    int                    current_plate = 0;
    int                    plate_count   = 0;
    std::vector<PlateInfo> plates;
};

Outcome<PlateListResult> list_plates();
Outcome<int>             start_plate_arrange(std::optional<int> plate_index);
bool                     is_ui_worker_idle();
Outcome<int>             start_plate_slice(std::optional<int> plate_index, bool require_can_slice = true);
bool                     is_slicing_finished();

struct PlateSliceWarning
{
    int                      level = 0; // 0: tip, 1: warning, 2: error
    std::string              severity;  // "tip" | "warning" | "error"
    std::string              error_code;
    std::string              message;
    std::vector<std::string> params;
};

struct PlateExtruderStats
{
    int    extruder        = 1;
    double model_volume_cm3 = 0.0;
    double wipe_volume_cm3  = 0.0;
    double support_volume_cm3 = 0.0;
    double total_volume_cm3 = 0.0;
    double flush_volume_cm3 = 0.0;
};

struct PlateSliceSummary
{
    int                             plate_index            = 0;
    bool                            sliced                 = false;
    bool                            has_gcode              = false;
    std::string                     gcode_file;
    bool                            has_stats              = false;
    double                          estimated_time_s       = 0.0;
    std::size_t                     layer_count            = 0;
    int                             total_filament_changes = 0;
    bool                            toolpath_outside       = false;
    std::size_t                     warning_count          = 0;
    std::vector<PlateSliceWarning>  warnings;
    std::vector<PlateExtruderStats> extruders;
};

Outcome<PlateSliceSummary> read_plate_slice_summary(int plate_index);

struct PlateMutationResult
{
    int         plate_index   = 0;
    int         plate_count   = 0;
    int         current_plate = 0;
    std::string name;
};

struct PlateSettingsInfo
{
    int         plate_index = 0;
    std::string name;
    std::string bed_type;
    bool        locked      = false;
    bool        spiral_mode = false;
};

Outcome<PlateMutationResult> add_plate();
Outcome<PlateMutationResult> delete_plate(int plate_index);
Outcome<PlateMutationResult> select_plate(int plate_index);
Outcome<PlateMutationResult> clear_plate(std::optional<int> plate_index);
Outcome<PlateSettingsInfo>   get_plate_settings(std::optional<int> plate_index);
Outcome<PlateSettingsInfo>   set_plate_settings(std::optional<int> plate_index, const std::optional<std::string>& name,
                                                const std::optional<std::string>& bed_type, std::optional<bool> locked,
                                                std::optional<bool> spiral_mode);

}}} // namespace Slic3r::GUI::Ops
