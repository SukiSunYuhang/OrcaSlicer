#include <catch2/catch_test_macros.hpp>

#include "libslic3r/Layer.hpp"
#include "libslic3r/GCode/PostProcessor.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PluginHooks.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"
#include "libslic3r/Exception.hpp"
#include "../fff_print/test_data.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

class ProbeRuntime
{
public:
    ProbeRuntime()
    {
        m_previous_data = data_dir();
        m_root          = fs::temp_directory_path() / fs::unique_path("orca-hook-test-%%%%-%%%%-%%%%");
        fs::create_directories(m_root);
        set_data_dir(m_root.string());
        set_resources_dir(TEST_RESOURCES_DIR);
        auto& manager = PluginManager::instance();
        try {
            if (!manager.initialize())
                throw std::runtime_error("PluginManager initialization failed");
            std::string error;
            if (!manager.install_plugin(fs::path(HOST_SCRIPT_DIR) / "plugins/slicing_hook_probe.py", descriptor, error))
                throw std::runtime_error(error);
            manager.discover_plugins();
            manager.load_plugin(descriptor.plugin_key, true, {"slicing-hook-probe"});
            if (!manager.wait_for_plugin_load(descriptor.plugin_key, std::chrono::seconds(30), error))
                throw std::runtime_error(error);
            if (!manager.is_plugin_loaded(descriptor.plugin_key))
                throw std::runtime_error(manager.get_plugin_load_error(descriptor.plugin_key));
            trace = fs::path(manager.get_storage_dir(descriptor.plugin_key)) / "events.jsonl";
        } catch (...) {
            manager.shutdown();
            set_data_dir(m_previous_data);
            fs::remove_all(m_root);
            throw;
        }
    }

    ~ProbeRuntime()
    {
        PluginManager::instance().shutdown();
        set_data_dir(m_previous_data);
        fs::remove_all(m_root);
    }

    void reset(const nlohmann::json& settings)
    {
        fs::remove(trace);
        PluginCapabilityId id{PluginCapabilityType::SlicingPipeline, "slicing-hook-probe", descriptor.plugin_key};
        PluginManager::instance().set_capability_enabled(id, true);
        REQUIRE(PluginManager::instance().get_config().store_capability_config(id, settings));
    }

    DynamicPrintConfig config() const
    {
        DynamicPrintConfig config = Test::default_print_config();
        config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({"slicing-hook-probe"}));
        config.set_key_value("plugins", new ConfigOptionStrings({descriptor.plugin_key + ";;slicing-hook-probe"}));
        return config;
    }

    std::vector<nlohmann::json> events() const
    {
        std::ifstream               input(trace.string());
        std::vector<nlohmann::json> result;
        std::string                 line;
        while (std::getline(input, line))
            result.push_back(nlohmann::json::parse(line));
        return result;
    }

    PluginDescriptor descriptor;
    fs::path         trace;

private:
    fs::path    m_root;
    std::string m_previous_data;
};

ProbeRuntime& runtime()
{
    static ProbeRuntime value;
    return value;
}

class UnrelatedSlowLoad
{
public:
    UnrelatedSlowLoad()
    {
        auto&       manager = PluginManager::instance();
        std::string error;
        if (!manager.install_plugin(fs::path(HOST_SCRIPT_DIR) / "plugins/unrelated_slow_load.py", descriptor, error))
            throw std::runtime_error(error);
        manager.discover_plugins();
        storage = fs::path(manager.get_storage_dir(descriptor.plugin_key));
        fs::remove(storage / "entered");
        fs::remove(storage / "release");
        std::ofstream control((fs::path(descriptor.plugin_root) / "slow_load_storage.txt").string());
        control << storage.string();
        control.close();
        manager.load_plugin(descriptor.plugin_key, true, {"unrelated-slow-script"});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!fs::exists(storage / "entered") && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    ~UnrelatedSlowLoad()
    {
        release_and_wait();
        PluginManager::instance().unload_plugin(descriptor.plugin_key);
    }

    bool release_and_wait()
    {
        std::ofstream release((storage / "release").string());
        release.close();
        std::string error;
        return PluginManager::instance().wait_for_plugin_load(descriptor.plugin_key, std::chrono::seconds(30), error);
    }

    bool entered() const { return fs::exists(storage / "entered"); }
    bool loading() const { return PluginManager::instance().is_plugin_load_in_progress(descriptor.plugin_key); }

    PluginDescriptor descriptor;
    fs::path         storage;
};

size_t fill_entities(const Print& print)
{
    size_t count = 0;
    for (const PrintObject* object : print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                count += region->fills.entities.size();
    return count;
}

} // namespace

TEST_CASE("selected Python hook changes regions before infill paths are built", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.process();

    const auto events = probe.events();
    REQUIRE_FALSE(events.empty());
    bool saw_prepare = false;
    for (const auto& event : events) {
        if (event.at("stage") == "posPrepareInfill") {
            saw_prepare = true;
            CHECK(event.at("surfaces_before").get<size_t>() > 0);
            CHECK(event.at("surfaces_after") == 0);
        }
    }
    REQUIRE(saw_prepare);
    CHECK(fill_entities(print) == 0);
}

TEST_CASE("real slicing and export dispatch all thirteen Python hooks", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.process();
    GCodeProcessorResult result;
    std::string          source        = print.export_gcode((probe.trace.parent_path() / "chain.gcode").string(), &result);
    const std::string    original_path = source;
    std::string          output_name   = "chain.gcode";
    const bool           processed     = run_post_process_scripts(source, true, "File", output_name, print.full_print_config());

    std::vector<std::string> stages;
    for (const auto& event : probe.events())
        stages.push_back(event.at("stage").get<std::string>());
    const std::vector<std::string> expected{"posSlice",          "posPerimeters",      "posEstimateCurledExtrusions",
                                            "posPrepareInfill",  "posInfill",          "posIroning",
                                            "posContouring",     "posSupportMaterial", "posDetectOverhangsForLift",
                                            "psWipeTower",       "psSkirtBrim",        "posSimplifyPath",
                                            "psGCodePostProcess"};
    CHECK(stages == expected);
    REQUIRE(processed);
    CHECK(source == original_path + ".pp");
    std::ifstream     input(source);
    const std::string gcode{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(gcode.find("; SNAPMAKER_HOOK_PROBE") != std::string::npos);
    const auto post = probe.events().back();
    CHECK(post.at("print") == false);
    CHECK(post.at("object") == false);
    CHECK(post.at("host") == "File");
    CHECK_FALSE(post.at("layer_height").is_null());
    for (const auto& event : probe.events()) {
        const auto stage = event.at("stage").get<std::string>();
        CHECK(event.at("object").get<bool>() == (stage.rfind("pos", 0) == 0));
        CHECK(event.at("print").get<bool>() == (stage != "psGCodePostProcess"));
    }
    const fs::path artifacts(SLICING_DEMO_ARTIFACT_DIR);
    fs::create_directories(artifacts);
    std::ofstream trace_output((artifacts / "events.jsonl").string());
    for (const auto& event : probe.events())
        trace_output << event.dump() << '\n';
    std::ofstream gcode_output((artifacts / "processed.gcode").string());
    gcode_output << gcode;
}

TEST_CASE("plugin settings changes rebuild clean infill even when cache is requested", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.process();
    REQUIRE(fill_entities(print) == 0);

    probe.reset({{"clear_fill", false}});
    print.process(nullptr, true);
    CHECK(fill_entities(print) > 0);
    const auto events = probe.events();
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) { return event.at("stage") == "posPrepareInfill"; }) == 1);
}

TEST_CASE("disabling a slicing plugin restores native infill", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    Print print;
    Model model;
    auto  config = probe.config();
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    REQUIRE(fill_entities(print) == 0);

    probe.reset(nlohmann::json::object());
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
    PluginManager::instance().set_capability_enabled({PluginCapabilityType::SlicingPipeline, "slicing-hook-probe",
                                                      probe.descriptor.plugin_key},
                                                     false);
    print.apply(model, config);
    print.process(nullptr, true);
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().empty());
}

TEST_CASE("failed geometry plugins stop downstream work and retry cleanly", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}, {"fail_at", "posPrepareInfill"}});
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    REQUIRE_THROWS_AS(print.process(), SlicingError);
    const auto failed_events = probe.events();
    REQUIRE_FALSE(failed_events.empty());
    CHECK(failed_events.back().at("stage") == "posPrepareInfill");

    probe.reset(nlohmann::json::object());
    print.process();
    CHECK(fill_entities(print) > 0);
    const auto retry_events = probe.events();
    REQUIRE_FALSE(retry_events.empty());
    CHECK(retry_events.front().at("stage") == "posSlice");
}

TEST_CASE("unselected and disabled capabilities leave native slicing intact", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    auto config = probe.config();
    SECTION("no enabled fallback")
    {
        config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
        PluginManager::instance().set_capability_enabled({PluginCapabilityType::SlicingPipeline, "slicing-hook-probe",
                                                          probe.descriptor.plugin_key},
                                                         false);
    }
    SECTION("capability disabled")
    {
        PluginManager::instance().set_capability_enabled({PluginCapabilityType::SlicingPipeline, "slicing-hook-probe",
                                                          probe.descriptor.plugin_key},
                                                         false);
    }
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().empty());
}

TEST_CASE("cancelled slicing does not enter Python", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.cancel();
    CHECK_THROWS_AS(print.process(), CanceledException);
    CHECK(probe.events().empty());
}

TEST_CASE("failed post-processing removes its copy and preserves the source", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"fail_at", "psGCodePostProcess"}});
    const auto original = probe.trace.parent_path() / "post-failure.gcode";
    {
        std::ofstream output(original.string());
        output << "G1 X10 Y10\n";
    }
    std::string source      = original.string();
    std::string output_name = "post-failure.gcode";
    CHECK_THROWS_AS(run_post_process_scripts(source, true, "File", output_name, probe.config()), SlicingError);
    CHECK(source == original.string());
    CHECK_FALSE(fs::exists(original.string() + ".pp"));
    std::ifstream     input(original.string());
    const std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(contents == "G1 X10 Y10\n");
}

TEST_CASE("classic scripts run before the G-code plugin on a separate working copy", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    const auto original = probe.trace.parent_path() / "post-order.gcode";
    const auto script   = probe.trace.parent_path() / "classic.py";
    {
        std::ofstream output(original.string());
        output << "G1 X10 Y10\n";
    }
    {
        std::ofstream output(script.string());
        output << "import sys\nwith open(sys.argv[1], 'a') as f: f.write('; CLASSIC\\n')\n";
    }
    auto              config  = probe.config();
    const std::string command = "\"" + PythonInterpreter::bundled_python_executable() + "\" \"" + script.string() + "\"";
    config.set_key_value("post_process", new ConfigOptionStrings({command}));
    std::string source      = original.string();
    std::string output_name = "post-order.gcode";
    REQUIRE(run_post_process_scripts(source, true, "File", output_name, config));
    CHECK(source == original.string() + ".pp");
    std::ifstream     input(source);
    const std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const auto        classic_at = contents.find("; CLASSIC");
    const auto        plugin_at  = contents.find("; SNAPMAKER_HOOK_PROBE");
    REQUIRE(classic_at != std::string::npos);
    REQUIRE(plugin_at != std::string::npos);
    CHECK(classic_at < plugin_at);
    std::ifstream     original_input(original.string());
    const std::string untouched{std::istreambuf_iterator<char>(original_input), std::istreambuf_iterator<char>()};
    CHECK(untouched == "G1 X10 Y10\n");
}

TEST_CASE("the simplify checkpoint observes all three native simplification steps complete", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    struct RestoreHook
    {
        ~RestoreHook() { plugin_hooks::install(); }
    } restore;
    bool observed = false;
    set_slicing_pipeline_hook_fn([&](SlicingPipelineHookContext& ctx) {
        if (ctx.step == SlicingPipelineStep::posSimplifyPath) {
            observed = true;
            CHECK(ctx.object->is_step_done(posSimplifyPath));
            CHECK(ctx.object->is_step_done(posSimplifyInfill));
            CHECK(ctx.object->is_step_done(posSimplifySupportPath));
        }
    });
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.process();
    CHECK(observed);
}

TEST_CASE("enabled pipeline capabilities run without preset selection", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config = probe.config();
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    REQUIRE(probe.events().size() == 12);
}

TEST_CASE("preview capture skips classic scripts and leaves native G-code unchanged", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config = probe.config();
    config.set_key_value("post_process", new ConfigOptionStrings({"this-command-must-not-run"}));
    auto original = probe.trace.parent_path() / "preview.gcode";
    {
        std::ofstream out(original.string());
        out << "G1 X10 Y10\n";
    }
    auto source = original.string();
    auto name   = source;
    REQUIRE(run_post_process_scripts(source, true, "Preview", name, config, false));
    REQUIRE(probe.events().size() == 1);
    CHECK(probe.events().front().at("stage") == "psGCodePostProcess");
    CHECK(source == original.string() + ".pp");
    std::ifstream     input(original.string());
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(text == "G1 X10 Y10\n");
}

TEST_CASE("slicing waits for enabled pipeline plugins still loading", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto& manager = PluginManager::instance();
    manager.unload_plugin(probe.descriptor.plugin_key);
    const fs::path    entry = fs::path(probe.descriptor.plugin_root) / "slicing_hook_probe.py";
    std::ifstream     input(entry.string());
    const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    {
        std::ofstream out(entry.string());
        out << "import time\ntime.sleep(0.5)\n" << source;
    }
    manager.load_plugin(probe.descriptor.plugin_key, false, {"slicing-hook-probe"});
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.process();
    CHECK(probe.events().size() == 12);
}

TEST_CASE("the GUI restart gate remains open after disabling the last pipeline plugin", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.process();
    REQUIRE(fill_entities(print) == 0);
    PluginManager::instance().set_capability_enabled({PluginCapabilityType::SlicingPipeline, "slicing-hook-probe",
                                                      probe.descriptor.plugin_key},
                                                     false);
    CHECK(print.pipeline_reslice_required());
    print.invalidate_pipeline_cache();
    print.process();
    CHECK(fill_entities(print) > 0);
    CHECK_FALSE(print.pipeline_reslice_required());
}

TEST_CASE("unrelated package loading does not block pipeline selection or slicing", "[SlicingPipeline][PipelineLoadIsolation]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config          = probe.config();
    bool expect_pipeline = true;
    SECTION("named capability uses only its owning package") {}
    SECTION("fallback uses already loaded pipeline capabilities")
    {
        config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
    }
    SECTION("native slicing ignores unrelated package loads")
    {
        config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
        PluginManager::instance().set_capability_enabled({PluginCapabilityType::SlicingPipeline, "slicing-hook-probe",
                                                          probe.descriptor.plugin_key},
                                                         false);
        expect_pipeline = false;
    }
    UnrelatedSlowLoad unrelated;
    REQUIRE(unrelated.entered());
    REQUIRE(unrelated.loading());
    CHECK(slicing_pipeline_hook_active(config, false) == expect_pipeline);
    CHECK(unrelated.loading());
    CHECK(slicing_pipeline_hook_active(config, true) == expect_pipeline);
    CHECK(unrelated.loading());
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(unrelated.loading());
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().size() == (expect_pipeline ? 12 : 0));
    CHECK(unrelated.release_and_wait());
    CHECK(PluginManager::instance().get_plugin_capabilities(unrelated.descriptor.plugin_key, PluginCapabilityType::Script, true).size() ==
          1);
}

TEST_CASE("a same-name capability from a different owner is not selected", "[SlicingPipeline][PipelineLoadIsolation]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config = probe.config();
    config.set_key_value("plugins", new ConfigOptionStrings({"different-owner;;slicing-hook-probe"}));
    CHECK_FALSE(slicing_pipeline_hook_active(config, false));
    CHECK_FALSE(slicing_pipeline_hook_active(config, true));
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().empty());
}
