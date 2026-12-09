#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/Operations/FilamentOps.hpp"
#include "slic3r/GUI/Operations/ObjectOps.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/Operations/PluginOps.hpp"
#include "slic3r/GUI/Operations/PreferenceOps.hpp"
#include "slic3r/GUI/Operations/PresetOps.hpp"
#include "slic3r/GUI/Operations/PrinterOps.hpp"
#include "slic3r/GUI/Operations/ProjectOps.hpp"

#include <boost/filesystem.hpp>

#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace Ops = Slic3r::GUI::Ops;
namespace fs  = boost::filesystem;

TEST_CASE("Operations Outcome, Refusal formatting, and closest_names ranking", "[ops][Outcome]")
{
    Ops::Outcome<int> ok(42);
    REQUIRE(bool(ok));
    REQUIRE(ok.value() == 42);

    Ops::Refusal ref{Ops::RefusalKind::Precondition, "bad_slot", "Slot %1% exceeds %2% slots", {"5", "4"}, {"Slot 1"}};
    Ops::Outcome<int> err(ref);
    REQUIRE_FALSE(bool(err));
    REQUIRE(std::string(err.refusal().code) == "bad_slot");
    REQUIRE(err.refusal().english() == "Slot 5 exceeds 4 slots");

    const std::vector<std::string> candidates = {
        "0.20mm Standard @Snapmaker U1",
        "0.16mm Optimal @Snapmaker U1",
        "0.24mm Draft @Snapmaker U1",
        "Generic PLA",
        "Generic PETG",
        "0.12mm Fine @Snapmaker U1",
        "0.08mm Extra Fine @Snapmaker U1",
        "0.28mm Extra Draft @Snapmaker U1",
        "Snapmaker Breakaway Support",
        "Snapmaker TPU 95A",
    };
    const auto ranked = Ops::closest_names(candidates, "0.20mm Standrd");
    REQUIRE(ranked.size() == 8);
    REQUIRE(ranked.front() == "0.20mm Standard @Snapmaker U1");
}

TEST_CASE("PresetOps category parsing and naming", "[ops][PresetOps]")
{
    REQUIRE(std::string(Ops::preset_category_name(Slic3r::Preset::TYPE_PRINT)) == "process");
    REQUIRE(std::string(Ops::preset_category_name(Slic3r::Preset::TYPE_FILAMENT)) == "filament");
    REQUIRE(std::string(Ops::preset_category_name(Slic3r::Preset::TYPE_PRINTER)) == "printer");

    auto proc = Ops::parse_preset_category("process");
    REQUIRE(bool(proc));
    REQUIRE(proc.value() == Slic3r::Preset::TYPE_PRINT);

    auto bad = Ops::parse_preset_category("invalid_cat");
    REQUIRE_FALSE(bool(bad));
    REQUIRE(std::strcmp(bad.refusal().code, "invalid_arguments") == 0);
}

TEST_CASE("ProjectOps precondition refusals for missing files, bad extension, and overwrite", "[ops][ProjectOps]")
{
    const fs::path tmp =
        fs::temp_directory_path() / ("snapmaker_orca_ops_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmp);
    struct Cleanup
    {
        fs::path dir;
        ~Cleanup()
        {
            boost::system::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp};

    auto bad_ext = Ops::validate_3mf_export_path((tmp / "out.stl").string(), true);
    REQUIRE_FALSE(bool(bad_ext));
    REQUIRE(std::strcmp(bad_ext.refusal().code, "invalid_arguments") == 0);

    auto missing_parent = Ops::validate_3mf_export_path((tmp / "nonexistent_dir" / "out.3mf").string(), true);
    REQUIRE_FALSE(bool(missing_parent));
    REQUIRE(std::strcmp(missing_parent.refusal().code, "invalid_path") == 0);

    auto ok_3mf = Ops::validate_3mf_export_path((tmp / "ok.3mf").string(), true);
    REQUIRE(bool(ok_3mf));

    auto missing_import = Ops::validate_and_import_models({(tmp / "missing.stl").string()});
    REQUIRE_FALSE(bool(missing_import));
    REQUIRE(std::strcmp(missing_import.refusal().code, "file_not_found") == 0);

    const fs::path src_g = tmp / "src.gcode";
    const fs::path dst_g = tmp / "dst.gcode";
    {
        std::ofstream ofs(src_g.string());
        ofs << "G28\n";
    }
    {
        std::ofstream ofs(dst_g.string());
        ofs << "OLD\n";
    }
    auto no_ow = Ops::copy_plate_gcode(src_g.string(), dst_g.string(), 0, false);
    REQUIRE_FALSE(bool(no_ow));
    REQUIRE(std::strcmp(no_ow.refusal().code, "already_exists") == 0);

    auto with_ow = Ops::copy_plate_gcode(src_g.string(), dst_g.string(), 0, true);
    REQUIRE(bool(with_ow));
    REQUIRE(with_ow.value().bytes > 0);

    auto open_bad_ext = Ops::validate_project_open_path((tmp / "model.stl").string());
    REQUIRE_FALSE(bool(open_bad_ext));
    REQUIRE(std::strcmp(open_bad_ext.refusal().code, "invalid_arguments") == 0);

    auto open_missing = Ops::validate_project_open_path((tmp / "missing.3mf").string());
    REQUIRE_FALSE(bool(open_missing));
    REQUIRE(std::strcmp(open_missing.refusal().code, "file_not_found") == 0);

    auto bad_exp_fmt = Ops::validate_project_export_args("obj", (tmp / "out.obj").string(), true);
    REQUIRE_FALSE(bool(bad_exp_fmt));
    REQUIRE(std::strcmp(bad_exp_fmt.refusal().code, "invalid_arguments") == 0);

    auto bad_exp_ext = Ops::validate_project_export_args("stl", (tmp / "out.3mf").string(), true);
    REQUIRE_FALSE(bool(bad_exp_ext));
    REQUIRE(std::strcmp(bad_exp_ext.refusal().code, "invalid_arguments") == 0);

    auto ok_stl = Ops::validate_project_export_args("stl", (tmp / "out.stl").string(), false);
    REQUIRE(bool(ok_stl));
}

TEST_CASE("ObjectOps, FilamentOps, PresetOps search, PluginOps, PreferenceOps, and PrinterOps pure validators", "[ops][Extended]")
{
    REQUIRE(Ops::parse_axis("X").value() == Slic3r::X);
    REQUIRE(Ops::parse_axis("z").value() == Slic3r::Z);
    REQUIRE_FALSE(bool(Ops::parse_axis("w")));

    REQUIRE(Ops::parse_primitive_shape("Cube").value() == Ops::PrimitiveShape::Cube);
    REQUIRE(Ops::parse_primitive_shape("sphere").value() == Ops::PrimitiveShape::Sphere);
    REQUIRE_FALSE(bool(Ops::parse_primitive_shape("torus")));

    Ops::HeightRangeOverride bad_hr{5.0, 2.0, {{"layer_height", "0.2"}}};
    REQUIRE_FALSE(bool(Ops::validate_height_ranges({bad_hr})));
    Ops::HeightRangeOverride ok_hr{0.0, 5.0, {{"layer_height", "0.2"}}};
    REQUIRE(bool(Ops::validate_height_ranges({ok_hr})));

    std::string normalized;
    REQUIRE(bool(Ops::validate_hex_colour("#a1b2c3", normalized)));
    REQUIRE(normalized == "#A1B2C3");
    REQUIRE_FALSE(bool(Ops::validate_hex_colour("FF0000", normalized)));
    REQUIRE_FALSE(bool(Ops::validate_hex_colour("#12345Z", normalized)));

    const auto search = Ops::search_print_config_options("layer_height", true, 0, 20);
    REQUIRE(search.total > 0);
    REQUIRE(!search.items.empty());
    bool found_layer_height = false;
    for (const auto& item : search.items) {
        if (item.key == "layer_height")
            found_layer_height = true;
    }
    REQUIRE(found_layer_height);

    REQUIRE(Ops::is_sensitive_preference_key("mcp_token"));
    REQUIRE(Ops::is_sensitive_preference_key("api_key"));
    REQUIRE_FALSE(Ops::is_sensitive_preference_key("language"));

    REQUIRE_FALSE(bool(Ops::validate_local_plugin_path("")));
    REQUIRE_FALSE(bool(Ops::validate_local_plugin_path("C:\\nonexistent_plugin_12345.py")));

    REQUIRE(Ops::matches_printer_filter("Snapmaker U1", "Snapmaker", "snapmaker", "u1"));
    REQUIRE_FALSE(Ops::matches_printer_filter("Voron 2.4", "Voron", "snapmaker", ""));
}
