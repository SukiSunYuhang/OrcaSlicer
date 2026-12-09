#pragma once

#include "Outcome.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

struct PrinterModelEntry
{
    std::string name;
    std::string model_id;
    std::string vendor;
    std::string technology;
    std::string nozzle_diameter;
    bool        is_system  = false;
    bool        is_visible = false;
};

struct PrinterModelsPage
{
    std::size_t                    total = 0;
    std::vector<PrinterModelEntry> items;
};

struct PrinterDeviceInfo
{
    std::string dev_id;
    std::string name;
    std::string ip;
    std::string printer_type;
    std::string connection_type;
    bool        online    = false;
    bool        connected = false;
    bool        selected  = false;
};

struct PrinterStatusInfo
{
    std::string dev_id;
    std::string name;
    std::string printer_type;
    std::string connection_type;
    bool        online              = false;
    bool        connected           = false;
    bool        printing            = false;
    int         print_stage         = 0;
    int         progress_percent    = 0;
    int         remaining_seconds   = 0;
    int         current_layer       = 0;
    int         total_layers        = 0;
    double      bed_temp            = 0.0;
    double      bed_temp_target     = 0.0;
    double      chamber_temp        = 0.0;
    double      chamber_temp_target = 0.0;
    double      nozzle_diameter     = 0.0;
    int         print_error         = 0;
    std::string subtask_name;
    int         sdcard_state        = 0;
};

struct PrinterHostInfo
{
    std::string selected_printer_preset;
    std::string physical_printer;
    std::string host_type;
    std::string print_host;
    std::string dev_id;
    std::string dev_ip;
    bool        device_online    = false;
    bool        device_connected = false;
};

bool matches_printer_filter(const std::string& name, const std::string& vendor, const std::string& filter_vendor,
                            const std::string& filter_query);

Outcome<PrinterModelsPage>              list_printer_models(const std::string& vendor, const std::string& query,
                                                            std::size_t offset, std::size_t limit);
Outcome<std::vector<PrinterDeviceInfo>> list_printer_devices();
Outcome<PrinterDeviceInfo>              select_printer_device(const std::string& dev_id);
Outcome<PrinterStatusInfo>              get_printer_status(const std::optional<std::string>& dev_id);
Outcome<PrinterHostInfo>                inspect_printer_host(const std::optional<std::string>& dev_id);

}}} // namespace Slic3r::GUI::Ops
