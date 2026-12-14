#pragma once

#include "Outcome.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

const char*             preset_category_name(Preset::Type type);
Outcome<Preset::Type>   parse_preset_category(const std::string& category);
PresetCollection&       preset_collection_for(PresetBundle& bundle, Preset::Type type);
const PresetCollection& preset_collection_for(const PresetBundle& bundle, Preset::Type type);

struct PresetEntry
{
    std::string name;
    bool        is_system     = false;
    bool        is_user       = false;
    bool        is_compatible = false;
    bool        is_visible    = false;
};

struct PresetListResult
{
    Preset::Type             type = Preset::TYPE_INVALID;
    std::string              selected;
    std::string              edited;
    bool                     dirty = false;
    std::vector<PresetEntry> presets;
};

Outcome<PresetListResult> list_presets(Preset::Type type, bool include_hidden);

struct PresetSettingsRead
{
    Preset::Type                             type = Preset::TYPE_INVALID;
    std::string                              preset_name;
    bool                                     dirty = false;
    std::vector<std::pair<std::string, std::string>> values;
    std::vector<std::string>                 missing;
};

Outcome<PresetSettingsRead> read_preset_settings(Preset::Type type, const std::vector<std::string>& keys);

struct PresetSelectionResult
{
    Preset::Type type = Preset::TYPE_INVALID;
    std::string  target_name;
    bool         selection_changed = false;
};

Outcome<PresetSelectionResult> select_preset(Preset::Type type, const std::string& preset_name);
Outcome<std::string>           resolved_filament_slot_preset(int slot_number);

struct FilamentBindResult
{
    std::string target_name;
    int         slot_number             = 0;
    bool        selection_changed       = false;
    bool        slot_assignment_changed = false;
    std::string slot_assignment_snapshot;
};

Outcome<FilamentBindResult> bind_filament_slot(int slot_number, const std::string& preset_name);

struct PresetApplyResult
{
    Preset::Type             type = Preset::TYPE_INVALID;
    std::string              target_name;
    std::vector<std::string> applied_keys;
    bool                     dirty = false;
    std::vector<int>         shared_slots;
};

Outcome<PresetApplyResult> apply_preset_settings(Preset::Type type, const std::vector<std::pair<std::string, std::string>>& staged,
                                                 const std::string& expected_edited_name = {},
                                                 std::optional<int> filament_slot        = std::nullopt,
                                                 const std::string& expected_slot_preset = {});

struct PresetSaveResult
{
    Preset::Type type = Preset::TYPE_INVALID;
    std::string  name;
    bool         saved_to_project = false;
};

Outcome<PresetSaveResult> save_preset(Preset::Type type, const std::string& new_name, bool detach = false, bool save_to_project = false);
Outcome<Done>             delete_preset(Preset::Type type, const std::string& name);

struct SettingMetaItem
{
    std::string              key;
    std::string              category;
    std::string              label;
    std::string              tooltip;
    std::string              value;
    bool                     modified = false;
    std::vector<std::string> enum_values;
};

struct SettingsSearchResult
{
    std::size_t                  total = 0;
    std::vector<SettingMetaItem> items;
};

// Pure config_def search (usable headless in tests) and live-preset search.
SettingsSearchResult          search_print_config_options(const std::string& query, bool include_meta, std::size_t offset, std::size_t limit);
Outcome<SettingsSearchResult> search_preset_settings(const std::string& category, const std::string& query, bool modified_only,
                                                     bool include_meta, std::size_t offset, std::size_t limit);

Outcome<PresetApplyResult> reset_preset_settings(Preset::Type type, const std::vector<std::string>& keys, bool reset_all);

Outcome<PresetSettingsRead> read_object_settings(std::size_t object_index, const std::vector<std::string>& keys);
Outcome<PresetApplyResult>  apply_object_settings(std::size_t object_index, const std::vector<std::pair<std::string, std::string>>& staged);

struct PresetImportResult
{
    std::vector<std::string> imported_files;
    std::size_t              substitutions = 0;
};

struct PresetExportResult
{
    std::vector<std::string> exported_files;
};

struct SettingsGroupSummary
{
    std::string              title;
    std::size_t              option_count = 0;
    std::vector<std::string> keys;
};

struct SettingsPageSummary
{
    std::string                       title;
    std::vector<SettingsGroupSummary> groups;
};

struct SettingsPagesResult
{
    Preset::Type                     type = Preset::TYPE_INVALID;
    std::vector<SettingsPageSummary> pages;
};

struct SettingsModeResult
{
    std::string previous_mode;
    std::string mode;
};

struct VendorModelInfo
{
    std::string              id;
    std::string              name;
    std::string              technology;
    std::vector<std::string> variants;
    std::vector<std::string> installed_variants;
};

struct VendorInfo
{
    std::string                  id;
    std::string                  name;
    std::vector<VendorModelInfo> models;
};

Outcome<PresetImportResult>     import_presets_from_files(const std::vector<std::string>& paths, bool overwrite);
Outcome<PresetExportResult>     export_presets_to_folder(const std::string& folder_path, bool overwrite, bool include_modified, bool export_system);
Outcome<SettingsPagesResult>    list_settings_pages(Preset::Type type);
Outcome<SettingsModeResult>     set_settings_mode(const std::string& mode);
Outcome<std::vector<VendorInfo>> list_vendor_profiles(const std::string& query, bool installed_only);
Outcome<VendorModelInfo>        install_vendor_bundle(const std::string& vendor_id_or_name, const std::string& model_id_or_name,
                                                      const std::vector<std::string>& variants);

}}} // namespace Slic3r::GUI::Ops
