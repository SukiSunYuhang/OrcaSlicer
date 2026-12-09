#include "PlateOps.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

std::string lower_ascii_copy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

Outcome<BedType> parse_bed_type_value(const std::string& raw)
{
    if (raw.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "bed_type cannot be empty", {}, {}};

    ConfigOptionEnum<BedType> opt;
    if (opt.deserialize(raw))
        return opt.value;

    const std::string low = lower_ascii_copy(raw);
    if (low == "default" || low == "default_plate" || low == "default plate")
        return btDefault;
    if (low == "cool" || low == "cool_plate" || low == "cool plate" || low == "pc")
        return btPC;
    if (low == "engineering" || low == "eng_plate" || low == "engineering plate" || low == "ep")
        return btEP;
    if (low == "high_temp" || low == "hot_plate" || low == "high temp plate" || low == "pei")
        return btPEI;
    if (low == "textured_pei" || low == "textured_plate" || low == "textured pei plate" || low == "pte")
        return btPTE;
    if (low == "textured_cool" || low == "textured_cool_plate" || low == "textured cool plate" || low == "pct")
        return btPCT;
    if (low == "supertack" || low == "supertack_plate" || low == "supertack plate")
        return btSuperTack;
    if (low == "gesp" || low == "graphic_effect" || low == "graphic effect plate")
        return btGESP;

    return Refusal{RefusalKind::Precondition, "invalid_bed_type", "Unknown bed_type: %1%", {raw}, {}};
}

std::string bed_type_name(BedType bt)
{
    ConfigOptionEnum<BedType> opt(bt);
    return opt.serialize();
}

} // namespace

Outcome<PlateListResult> list_plates()
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    PlateListResult     out;
    out.current_plate = ppl.get_curr_plate_index();
    out.plate_count   = count;
    out.plates.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        if (GUI::PartPlate* plate = ppl.get_plate(i)) {
            out.plates.push_back(PlateInfo{
                i,
                plate->get_plate_name(),
                plate->get_objects_on_this_plate().size(),
                plate->empty(),
                plate->can_slice(),
                plate->is_slice_result_valid(),
                plate->is_valid_gcode_file(),
            });
        }
    }
    return out;
}

Outcome<int> start_plate_arrange(std::optional<int> plate_index)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    int                 used  = 0;
    if (plate_index.has_value()) {
        used = *plate_index;
        if (used < 0 || used >= count)
            return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};
        plater->select_plate(used, false);
    } else {
        used = ppl.get_curr_plate_index();
    }

    if (!plater->can_arrange())
        return Refusal{RefusalKind::Precondition, "cannot_arrange", "Current plate cannot be arranged", {}, {}};

    plater->arrange();
    return used;
}

bool is_ui_worker_idle()
{
    if (GUI::Plater* plater = GUI::wxGetApp().plater())
        return plater->get_ui_job_worker().is_idle();
    return true;
}

Outcome<int> start_plate_slice(std::optional<int> plate_index, bool require_can_slice)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    int                 used  = 0;
    if (plate_index.has_value()) {
        used = *plate_index;
        if (used < 0 || used >= count)
            return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};
        plater->select_plate(used, false);
    } else {
        used = ppl.get_curr_plate_index();
    }

    if (require_can_slice) {
        GUI::PartPlate* plate = ppl.get_plate(used);
        if (plate == nullptr || !plate->can_slice())
            return Refusal{RefusalKind::Precondition, "cannot_slice", "Plate is empty or cannot be sliced", {}, {}};
    }

    if (!plater->reslice())
        return Refusal{RefusalKind::Failed, "slice_start_failed", "Failed to start slicing", {}, {}};

    return used;
}

bool is_slicing_finished()
{
    if (GUI::Plater* plater = GUI::wxGetApp().plater())
        return !plater->is_background_process_slicing() && !plater->is_background_process_update_scheduled();
    return true;
}

Outcome<PlateSliceSummary> read_plate_slice_summary(int plate_index)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlate* plate = plater->get_partplate_list().get_plate(plate_index);
    if (plate == nullptr)
        return Refusal{RefusalKind::Precondition, "out_of_range", "Plate no longer exists", {}, {}};

    PlateSliceSummary out;
    out.plate_index = plate_index;
    out.sliced      = plate->is_slice_result_valid();
    out.has_gcode   = plate->is_valid_gcode_file();
    if (out.has_gcode)
        out.gcode_file = plate->get_gcode_filename();

    if (GCodeProcessorResult* res = plate->get_slice_result()) {
        std::lock_guard<std::mutex> lock(res->result_mutex);
        const auto& normal          = res->print_statistics.modes[static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Normal)];
        out.has_stats               = true;
        out.estimated_time_s        = normal.time;
        out.layer_count             = normal.layers_times.size();
        out.total_filament_changes  = res->print_statistics.total_filamentchanges;
        out.toolpath_outside        = res->toolpath_outside;
        out.warning_count           = res->warnings.size();
        out.warnings.reserve(res->warnings.size());
        for (const auto& w : res->warnings) {
            PlateSliceWarning item;
            item.level      = w.level;
            item.severity   = w.level >= 2 ? "error" : (w.level == 1 ? "warning" : "tip");
            item.error_code = w.error_code;
            item.message    = w.msg;
            item.params     = w.params;
            out.warnings.push_back(std::move(item));
        }

        std::set<std::size_t> ext_ids;
        for (const auto& [id, _] : res->print_statistics.model_volumes_per_extruder) ext_ids.insert(id);
        for (const auto& [id, _] : res->print_statistics.total_volumes_per_extruder) ext_ids.insert(id);
        for (const auto& [id, _] : res->print_statistics.flush_per_filament) ext_ids.insert(id);
        for (std::size_t id : ext_ids) {
            PlateExtruderStats es;
            es.extruder = static_cast<int>(id) + 1;
            if (auto it = res->print_statistics.model_volumes_per_extruder.find(id); it != res->print_statistics.model_volumes_per_extruder.end())
                es.model_volume_cm3 = it->second / 1000.0;
            if (auto it = res->print_statistics.wipe_tower_volumes_per_extruder.find(id); it != res->print_statistics.wipe_tower_volumes_per_extruder.end())
                es.wipe_volume_cm3 = it->second / 1000.0;
            if (auto it = res->print_statistics.support_volumes_per_extruder.find(id); it != res->print_statistics.support_volumes_per_extruder.end())
                es.support_volume_cm3 = it->second / 1000.0;
            if (auto it = res->print_statistics.total_volumes_per_extruder.find(id); it != res->print_statistics.total_volumes_per_extruder.end())
                es.total_volume_cm3 = it->second / 1000.0;
            if (auto it = res->print_statistics.flush_per_filament.find(id); it != res->print_statistics.flush_per_filament.end())
                es.flush_volume_cm3 = it->second / 1000.0;
            out.extruders.push_back(std::move(es));
        }
    }

    return out;
}

Outcome<PlateMutationResult> add_plate()
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl = plater->get_partplate_list();
    if (!plater->can_add_plate())
        return Refusal{RefusalKind::Precondition, "cannot_add_plate", "Maximum number of build plates reached", {}, {}};

    const int created = ppl.create_plate(true);
    if (created < 0)
        return Refusal{RefusalKind::Failed, "add_plate_failed", "Failed to create build plate", {}, {}};

    plater->select_plate(created, false);
    plater->update();
    GUI::PartPlate* plate = ppl.get_plate(created);
    return PlateMutationResult{created, ppl.get_plate_count(), ppl.get_curr_plate_index(), plate ? plate->get_plate_name() : std::string{}};
}

Outcome<PlateMutationResult> delete_plate(int plate_index)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    if (plate_index < 0 || plate_index >= count)
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};
    if (count <= 1)
        return Refusal{RefusalKind::Precondition, "cannot_delete_plate", "Cannot delete the last remaining build plate", {}, {}};

    if (plater->delete_plate(plate_index) < 0)
        return Refusal{RefusalKind::Failed, "delete_plate_failed", "Failed to delete build plate %1%", {std::to_string(plate_index)}, {}};

    plater->update();
    const int cur = ppl.get_curr_plate_index();
    GUI::PartPlate* plate = ppl.get_plate(cur);
    return PlateMutationResult{plate_index, ppl.get_plate_count(), cur, plate ? plate->get_plate_name() : std::string{}};
}

Outcome<PlateMutationResult> select_plate(int plate_index)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    if (plate_index < 0 || plate_index >= count)
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};

    plater->select_plate(plate_index, false);
    GUI::PartPlate* plate = ppl.get_plate(plate_index);
    return PlateMutationResult{plate_index, count, ppl.get_curr_plate_index(), plate ? plate->get_plate_name() : std::string{}};
}

Outcome<PlateMutationResult> clear_plate(std::optional<int> plate_index)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    const int           used  = plate_index.has_value() ? *plate_index : ppl.get_curr_plate_index();
    if (used < 0 || used >= count)
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};

    GUI::Plater::TakeSnapshot snapshot(plater, "Clear plate");
    ppl.clear(/*delete_plates=*/false, /*release_print_list=*/false, /*except_locked=*/false, used);
    plater->update();
    GUI::PartPlate* plate = ppl.get_plate(used);
    return PlateMutationResult{used, ppl.get_plate_count(), ppl.get_curr_plate_index(), plate ? plate->get_plate_name() : std::string{}};
}

Outcome<PlateSettingsInfo> get_plate_settings(std::optional<int> plate_index)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    const int           used  = plate_index.has_value() ? *plate_index : ppl.get_curr_plate_index();
    if (used < 0 || used >= count)
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};

    GUI::PartPlate* plate = ppl.get_plate(used);
    if (plate == nullptr)
        return Refusal{RefusalKind::Precondition, "out_of_range", "Plate does not exist", {}, {}};

    return PlateSettingsInfo{
        used,
        plate->get_plate_name(),
        bed_type_name(plate->get_bed_type()),
        plate->is_locked(),
        plate->get_spiral_vase_mode(),
    };
}

Outcome<PlateSettingsInfo> set_plate_settings(std::optional<int> plate_index, const std::optional<std::string>& name,
                                              const std::optional<std::string>& bed_type, std::optional<bool> locked,
                                              std::optional<bool> spiral_mode)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};

    GUI::PartPlateList& ppl   = plater->get_partplate_list();
    const int           count = ppl.get_plate_count();
    const int           used  = plate_index.has_value() ? *plate_index : ppl.get_curr_plate_index();
    if (used < 0 || used >= count)
        return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(count)}, {}};

    GUI::PartPlate* plate = ppl.get_plate(used);
    if (plate == nullptr)
        return Refusal{RefusalKind::Precondition, "out_of_range", "Plate does not exist", {}, {}};

    std::optional<BedType> parsed_bt;
    if (bed_type.has_value()) {
        auto bt_res = parse_bed_type_value(*bed_type);
        if (!bt_res)
            return bt_res.refusal();
        parsed_bt = bt_res.value();
    }

    if (name.has_value())
        plate->set_plate_name(*name);
    if (parsed_bt.has_value())
        plate->set_bed_type(*parsed_bt);
    if (locked.has_value())
        ppl.lock_plate(used, *locked);
    if (spiral_mode.has_value())
        plate->set_spiral_vase_mode(*spiral_mode, false);

    plater->update();
    plater->update_project_dirty_from_presets();

    return PlateSettingsInfo{
        used,
        plate->get_plate_name(),
        bed_type_name(plate->get_bed_type()),
        plate->is_locked(),
        plate->get_spiral_vase_mode(),
    };
}

}}} // namespace Slic3r::GUI::Ops
