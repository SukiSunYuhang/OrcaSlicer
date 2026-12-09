#include "FilamentOps.hpp"

#include "PresetOps.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"

#include <cctype>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

std::string preset_str_opt(const Preset* preset, const char* key)
{
    if (preset == nullptr)
        return {};
    if (const ConfigOption* opt = preset->config.optptr(key))
        return opt->serialize();
    return {};
}

FilamentListResult build_filament_snapshot(PresetBundle& bundle)
{
    FilamentListResult out;
    out.count = static_cast<int>(bundle.filament_presets.size());

    if (const auto* mult = bundle.project_config.opt<ConfigOptionFloat>("flush_multiplier"))
        out.flush_multiplier = mult->value;
    if (const auto* mat = bundle.project_config.opt<ConfigOptionFloats>("flush_volumes_matrix"))
        out.flush_volumes_matrix = mat->values;

    const auto* colors = bundle.project_config.opt<ConfigOptionStrings>("filament_colour");
    for (std::size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        const std::string& pname  = bundle.filament_presets[i];
        const Preset*      preset = bundle.filaments.find_preset(pname, false);
        FilamentSlotInfo   info;
        info.slot   = static_cast<int>(i) + 1;
        info.preset = pname;
        if (colors != nullptr && i < colors->values.size())
            info.colour = colors->values[i];
        else
            info.colour = preset_str_opt(preset, "default_filament_colour");
        info.type   = preset_str_opt(preset, "filament_type");
        info.vendor = preset_str_opt(preset, "filament_vendor");
        out.filaments.push_back(std::move(info));
    }
    return out;
}

} // namespace

Outcome<bool> validate_hex_colour(const std::string& colour, std::string& normalized_out)
{
    if (colour.size() != 7 || colour[0] != '#') {
        return Refusal{RefusalKind::Precondition, "invalid_colour", "colour must be a 7-character hex string like #RRGGBB", {}, {}};
    }
    std::string out = "#";
    for (std::size_t i = 1; i < 7; ++i) {
        const unsigned char ch = static_cast<unsigned char>(colour[i]);
        if (!std::isxdigit(ch)) {
            return Refusal{RefusalKind::Precondition, "invalid_colour", "colour contains non-hex characters: %1%", {colour}, {}};
        }
        out.push_back(static_cast<char>(std::toupper(ch)));
    }
    normalized_out = std::move(out);
    return true;
}

Outcome<FilamentListResult> list_filaments()
{
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return Refusal{RefusalKind::Precondition, "no_preset_bundle", "Preset bundle is not available", {}, {}};
    return build_filament_snapshot(*bundle);
}

Outcome<FilamentListResult> add_filament(const std::optional<std::string>& preset_name, const std::optional<std::string>& colour)
{
    GUI::GUI_App& app    = GUI::wxGetApp();
    PresetBundle* bundle = app.preset_bundle;
    GUI::Plater*  plater = app.plater();
    if (bundle == nullptr || plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater or preset bundle is not available", {}, {}};

    const std::size_t cur_count = bundle->filament_presets.size();
    if (cur_count >= MAXIMUM_EXTRUDER_NUMBER) {
        return Refusal{RefusalKind::Precondition, "max_filaments", "Maximum number of filament slots reached", {}, {}};
    }

    std::string col_hex;
    if (colour.has_value()) {
        auto valid = validate_hex_colour(*colour, col_hex);
        if (!valid)
            return valid.refusal();
    } else {
        wxColour next_c = GUI::Plater::get_next_color_for_filament();
        col_hex         = next_c.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
    }

    const unsigned int new_count = static_cast<unsigned int>(cur_count + 1);
    bundle->set_num_filaments(new_count, col_hex);
    plater->on_filaments_change(new_count);
    if (GUI::Tab* print_tab = app.get_tab(Preset::TYPE_PRINT))
        print_tab->update();
    if (app.app_config != nullptr)
        bundle->export_selections(*app.app_config);
    plater->sidebar().auto_calc_flushing_volumes(static_cast<int>(new_count - 1));

    if (preset_name.has_value() && !preset_name->empty()) {
        auto bound = bind_filament_slot(static_cast<int>(new_count), *preset_name);
        if (!bound)
            return bound.refusal();
    }

    plater->update_project_dirty_from_presets();
    return build_filament_snapshot(*bundle);
}

Outcome<FilamentListResult> delete_filament(int filament_slot)
{
    GUI::GUI_App& app    = GUI::wxGetApp();
    PresetBundle* bundle = app.preset_bundle;
    GUI::Plater*  plater = app.plater();
    if (bundle == nullptr || plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater or preset bundle is not available", {}, {}};

    const int cur_count = static_cast<int>(bundle->filament_presets.size());
    if (filament_slot < 1 || filament_slot > cur_count) {
        return Refusal{RefusalKind::Precondition, "slot_out_of_range",
                       "filament_slot %1% out of range (1..%2%)", {std::to_string(filament_slot), std::to_string(cur_count)}, {}};
    }
    if (cur_count <= 1) {
        return Refusal{RefusalKind::Precondition, "cannot_delete_filament", "Cannot delete the last remaining filament slot", {}, {}};
    }

    plater->sidebar().delete_filament(static_cast<size_t>(filament_slot - 1), -1, /*skip_dependency_check=*/true);
    plater->update_project_dirty_from_presets();
    return build_filament_snapshot(*bundle);
}

Outcome<FilamentSlotInfo> set_filament_colour(int filament_slot, const std::string& colour)
{
    std::string normalized;
    if (auto ok = validate_hex_colour(colour, normalized); !ok)
        return ok.refusal();

    GUI::GUI_App& app    = GUI::wxGetApp();
    PresetBundle* bundle = app.preset_bundle;
    GUI::Plater*  plater = app.plater();
    if (bundle == nullptr || plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater or preset bundle is not available", {}, {}};

    const std::size_t idx = static_cast<std::size_t>(filament_slot - 1);
    if (filament_slot < 1 || idx >= bundle->filament_presets.size()) {
        return Refusal{RefusalKind::Precondition, "slot_out_of_range",
                       "filament_slot %1% out of range (1..%2%)",
                       {std::to_string(filament_slot), std::to_string(bundle->filament_presets.size())},
                       {}};
    }

    auto* opt = bundle->project_config.option<ConfigOptionStrings>("filament_colour", true);
    if (opt->values.size() < bundle->filament_presets.size())
        opt->values.resize(bundle->filament_presets.size(), "#FFFFFFFF");
    opt->values[idx] = normalized;

    plater->on_config_change(bundle->full_config());
    plater->sidebar().update_dynamic_filament_list();
    plater->sidebar().auto_calc_flushing_volumes(filament_slot - 1);
    plater->update_project_dirty_from_presets();

    const FilamentListResult snap = build_filament_snapshot(*bundle);
    return snap.filaments[idx];
}

Outcome<FilamentListResult> set_flushing_volumes(std::optional<double> flush_multiplier,
                                                 const std::optional<std::vector<double>>& flush_volumes_matrix)
{
    if (!flush_multiplier.has_value() && !flush_volumes_matrix.has_value()) {
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "Provide flush_multiplier and/or flush_volumes_matrix", {}, {}};
    }

    GUI::GUI_App& app    = GUI::wxGetApp();
    PresetBundle* bundle = app.preset_bundle;
    GUI::Plater*  plater = app.plater();
    if (bundle == nullptr || plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater or preset bundle is not available", {}, {}};

    if (flush_multiplier.has_value()) {
        if (*flush_multiplier < 0.0 || *flush_multiplier > 3.0) {
            return Refusal{RefusalKind::Precondition, "out_of_range", "flush_multiplier must be between 0.0 and 3.0", {}, {}};
        }
        if (auto* opt = bundle->project_config.option<ConfigOptionFloat>("flush_multiplier", true))
            opt->value = *flush_multiplier;
    }

    if (flush_volumes_matrix.has_value()) {
        const std::size_t n        = bundle->filament_presets.size();
        const std::size_t expected = n * n;
        if (flush_volumes_matrix->size() != expected) {
            return Refusal{RefusalKind::Precondition, "invalid_matrix_size",
                           "flush_volumes_matrix length (%1%) must equal slots^2 (%2%)",
                           {std::to_string(flush_volumes_matrix->size()), std::to_string(expected)},
                           {}};
        }
        for (double v : *flush_volumes_matrix) {
            if (v < 0.0)
                return Refusal{RefusalKind::Precondition, "invalid_arguments", "Flushing volumes cannot be negative", {}, {}};
        }
        if (auto* mat = bundle->project_config.option<ConfigOptionFloats>("flush_volumes_matrix", true))
            mat->values = *flush_volumes_matrix;
    }

    plater->on_config_change(bundle->full_config());
    plater->update_project_dirty_from_presets();
    return build_filament_snapshot(*bundle);
}

}}} // namespace Slic3r::GUI::Ops
