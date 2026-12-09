#pragma once

#include "Outcome.hpp"

#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

struct FilamentSlotInfo
{
    int         slot   = 1; // 1-based
    std::string preset;
    std::string colour;
    std::string type;
    std::string vendor;
};

struct FilamentListResult
{
    int                           count            = 0;
    double                        flush_multiplier = 1.0;
    std::vector<double>           flush_volumes_matrix;
    std::vector<FilamentSlotInfo> filaments;
};

Outcome<bool>               validate_hex_colour(const std::string& colour, std::string& normalized_out);
Outcome<FilamentListResult> list_filaments();
Outcome<FilamentListResult> add_filament(const std::optional<std::string>& preset_name, const std::optional<std::string>& colour);
Outcome<FilamentListResult> delete_filament(int filament_slot);
Outcome<FilamentSlotInfo>   set_filament_colour(int filament_slot, const std::string& colour);
Outcome<FilamentListResult> set_flushing_volumes(std::optional<double> flush_multiplier,
                                                 const std::optional<std::vector<double>>& flush_volumes_matrix);

}}} // namespace Slic3r::GUI::Ops
