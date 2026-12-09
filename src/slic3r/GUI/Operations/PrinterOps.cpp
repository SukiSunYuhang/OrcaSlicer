#include "PrinterOps.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"

#include <algorithm>
#include <cctype>
#include <map>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

std::string lower_ascii_prn(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string opt_str(const Preset& preset, const char* key)
{
    if (const ConfigOption* opt = preset.config.optptr(key))
        return opt->serialize();
    return {};
}

PrinterDeviceInfo device_to_info(MachineObject* obj, const std::string& selected_id)
{
    PrinterDeviceInfo d;
    d.dev_id          = obj->dev_id;
    d.name            = obj->dev_name;
    d.ip              = obj->dev_ip;
    d.printer_type    = obj->printer_type;
    d.connection_type = obj->dev_connection_type;
    d.online          = obj->is_online();
    d.connected       = obj->is_connected();
    d.selected        = (!selected_id.empty() && obj->dev_id == selected_id);
    return d;
}

MachineObject* find_machine(DeviceManager& dm, const std::optional<std::string>& dev_id)
{
    if (!dev_id.has_value() || dev_id->empty())
        return dm.get_selected_machine();
    if (MachineObject* m = dm.get_my_machine(*dev_id))
        return m;
    return dm.get_local_machine(*dev_id);
}

} // namespace

bool matches_printer_filter(const std::string& name, const std::string& vendor, const std::string& filter_vendor,
                            const std::string& filter_query)
{
    if (!filter_vendor.empty() && lower_ascii_prn(vendor).find(lower_ascii_prn(filter_vendor)) == std::string::npos)
        return false;
    if (!filter_query.empty()) {
        const std::string q = lower_ascii_prn(filter_query);
        if (lower_ascii_prn(name).find(q) == std::string::npos && lower_ascii_prn(vendor).find(q) == std::string::npos)
            return false;
    }
    return true;
}

Outcome<PrinterModelsPage> list_printer_models(const std::string& vendor, const std::string& query, std::size_t offset, std::size_t limit)
{
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return Refusal{RefusalKind::Precondition, "no_preset_bundle", "Preset bundle is not available", {}, {}};

    std::vector<PrinterModelEntry> all;
    for (const Preset& preset : bundle->printers.get_presets()) {
        const std::string v = opt_str(preset, "printer_vendor");
        if (!matches_printer_filter(preset.name, v, vendor, query))
            continue;
        PrinterModelEntry item;
        item.name            = preset.name;
        item.model_id        = opt_str(preset, "printer_model");
        item.vendor          = v;
        item.technology      = preset.printer_technology() == ptSLA ? "SLA" : "FFF";
        item.nozzle_diameter = opt_str(preset, "nozzle_diameter");
        item.is_system       = preset.is_system;
        item.is_visible      = preset.is_visible;
        all.push_back(std::move(item));
    }

    PrinterModelsPage out;
    out.total               = all.size();
    const std::size_t begin = std::min(offset, all.size());
    const std::size_t end   = std::min(begin + limit, all.size());
    for (std::size_t i = begin; i < end; ++i)
        out.items.push_back(std::move(all[i]));
    return out;
}

Outcome<std::vector<PrinterDeviceInfo>> list_printer_devices()
{
    DeviceManager* dm = GUI::wxGetApp().getDeviceManager();
    if (dm == nullptr)
        return Refusal{RefusalKind::Precondition, "no_device_manager", "DeviceManager is not initialized", {}, {}};

    MachineObject*    sel         = dm->get_selected_machine();
    const std::string selected_id = sel ? sel->dev_id : std::string{};

    std::map<std::string, PrinterDeviceInfo> merged;
    for (const auto& [id, obj] : dm->get_my_machine_list()) {
        if (obj != nullptr)
            merged[id] = device_to_info(obj, selected_id);
    }
    for (const auto& [id, obj] : dm->get_local_machine_list()) {
        if (obj != nullptr && merged.find(id) == merged.end())
            merged[id] = device_to_info(obj, selected_id);
    }

    std::vector<PrinterDeviceInfo> out;
    out.reserve(merged.size());
    for (auto& [_, d] : merged)
        out.push_back(std::move(d));
    return out;
}

Outcome<PrinterDeviceInfo> select_printer_device(const std::string& dev_id)
{
    if (dev_id.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "dev_id cannot be empty", {}, {}};

    DeviceManager* dm = GUI::wxGetApp().getDeviceManager();
    if (dm == nullptr)
        return Refusal{RefusalKind::Precondition, "no_device_manager", "DeviceManager is not initialized", {}, {}};

    MachineObject* obj = find_machine(*dm, dev_id);
    if (obj == nullptr)
        return Refusal{RefusalKind::Precondition, "device_not_found", "Unknown printer device id: %1%", {dev_id}, {}};

    if (!dm->set_selected_machine(dev_id, false))
        return Refusal{RefusalKind::Failed, "select_failed", "Failed to select printer device: %1%", {dev_id}, {}};

    return device_to_info(obj, dev_id);
}

Outcome<PrinterStatusInfo> get_printer_status(const std::optional<std::string>& dev_id)
{
    DeviceManager* dm = GUI::wxGetApp().getDeviceManager();
    if (dm == nullptr)
        return Refusal{RefusalKind::Precondition, "no_device_manager", "DeviceManager is not initialized", {}, {}};

    MachineObject* obj = find_machine(*dm, dev_id);
    if (obj == nullptr) {
        if (dev_id.has_value() && !dev_id->empty())
            return Refusal{RefusalKind::Precondition, "device_not_found", "Unknown printer device id: %1%", {*dev_id}, {}};
        return Refusal{RefusalKind::Precondition, "no_selected_device", "No printer device is currently selected", {}, {}};
    }

    PrinterStatusInfo out;
    out.dev_id              = obj->dev_id;
    out.name                = obj->dev_name;
    out.printer_type        = obj->printer_type;
    out.connection_type     = obj->dev_connection_type;
    out.online              = obj->is_online();
    out.connected           = obj->is_connected();
    out.printing            = obj->is_system_printing();
    out.print_stage         = obj->mc_print_stage;
    out.progress_percent    = obj->mc_print_percent;
    out.remaining_seconds   = obj->mc_left_time;
    out.current_layer       = obj->curr_layer;
    out.total_layers        = obj->total_layers;
    out.bed_temp            = obj->bed_temp;
    out.bed_temp_target     = obj->bed_temp_target;
    out.chamber_temp        = obj->chamber_temp;
    out.chamber_temp_target = obj->chamber_temp_target;
    out.nozzle_diameter     = obj->nozzle;
    out.print_error         = obj->print_error != 0 ? obj->print_error : obj->mc_print_error_code;
    out.subtask_name        = obj->subtask_name;
    out.sdcard_state        = static_cast<int>(obj->get_sdcard_state());
    return out;
}

Outcome<PrinterHostInfo> inspect_printer_host(const std::optional<std::string>& dev_id)
{
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    PrinterHostInfo out;
    if (bundle != nullptr) {
        const Preset& sel_prn          = bundle->printers.get_selected_preset();
        out.selected_printer_preset    = sel_prn.name;
        out.physical_printer           = bundle->physical_printers.get_selected_printer_name();
        const DynamicPrintConfig& cfg  = bundle->full_config();
        if (const auto* ht = cfg.optptr("host_type"))
            out.host_type = ht->serialize();
        if (const auto* ph = cfg.optptr("print_host"))
            out.print_host = ph->serialize();
    }

    if (DeviceManager* dm = GUI::wxGetApp().getDeviceManager()) {
        if (MachineObject* obj = find_machine(*dm, dev_id)) {
            out.dev_id           = obj->dev_id;
            out.dev_ip           = obj->dev_ip;
            out.device_online    = obj->is_online();
            out.device_connected = obj->is_connected();
        }
    }
    return out;
}

}}} // namespace Slic3r::GUI::Ops
