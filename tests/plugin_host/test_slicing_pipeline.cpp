#include <catch2/catch_test_macros.hpp>

#include "libslic3r/Layer.hpp"
#include "libslic3r/GCode/PostProcessor.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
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
namespace py = pybind11;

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

TEST_CASE("observer pauses native slicing and edits only the requested layer", "[SlicingPipeline]")
{
    auto& probe = runtime();
    auto& manager = PluginManager::instance();
    PluginDescriptor descriptor;
    std::string error;
    const auto plugin = fs::path(TEST_RESOURCES_DIR) / "plugins/pipeline_watch/pipeline_watch.py";
    REQUIRE(manager.install_plugin(plugin, descriptor, error));
    manager.discover_plugins();
    const std::string capability = u8"流水线观察";
    manager.load_plugin(descriptor.plugin_key, true, {capability});
    REQUIRE(manager.wait_for_plugin_load(descriptor.plugin_key, std::chrono::seconds(30), error));
    auto observer = manager.get_plugin_capability({PluginCapabilityType::SlicingPipeline, capability, descriptor.plugin_key});
    REQUIRE(observer);
    CHECK(observer->config_ui_available());

    Print print;
    Model model;
    DynamicPrintConfig config = Test::default_print_config();
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({capability}));
    config.set_key_value("plugins", new ConfigOptionStrings({descriptor.plugin_key + ";;" + capability}));
    CapabilityConfigDocument overrides;
    overrides.upsert({{PluginCapabilityType::SlicingPipeline, capability, descriptor.plugin_key},
                      descriptor.version, {{"allow_infill_edit", true}}});
    config.set_key_value("print_plugin_config_overrides", new ConfigOptionString(serialize_plugin_overrides(overrides)));
    Test::init_print({make_cube(20, 20, 4)}, print, model, config);
    {
        PythonGILState gil;
        REQUIRE(gil);
        py::dict globals = py::cast(observer).attr("execute").attr("__globals__");
        globals["_model_id"] = std::to_string(print.model().id().id);
        globals["_plate_index"] = print.get_plate_index();
        py::exec(R"(
_armed = {"owner": "native-test", "seen": time.monotonic(),
          "breakpoints": {"posPrepareInfill", "posInfill", "psGCodePostProcess"}, "layer": 0,
          "identity": (_model_id, _plate_index)}
_test_replies = []
class _TestPage(WatchPage):
    def post_message(self, data):
        _test_replies.append(data)
_test_page = _TestPage()
)", globals);
    }

    std::exception_ptr failure;
    std::thread worker([&] {
        try {
            print.process();
            GCodeProcessorResult result;
            const fs::path output = probe.trace.parent_path() / "observer.gcode";
            std::string preview = print.export_gcode(output.string(), &result);
            std::string name = output.filename().string();
            if (run_post_process_scripts(preview, true, "Preview", name, print.full_print_config(), false, true, &print))
                fs::remove(preview);
        } catch (...) {
            failure = std::current_exception();
        }
    });
    const ScopeGuard join([&] { if (worker.joinable()) worker.join(); });
    auto query = [&](const char* body, const char* flag) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                PythonGILState gil;
                py::dict globals = py::cast(observer).attr("execute").attr("__globals__");
                py::exec(body, globals);
                if (py::cast<bool>(globals[flag]))
                    return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };

    REQUIRE(query(R"(
_edited = False
pause = _state["pause"]
if pause and pause["step"] == "posPrepareInfill":
    assert pause["edit_target"] == "fill_surfaces", pause
    token = dict(run_id=_state["run_id"], checkpoint=pause["checkpoint"], page_id="native-test")
    key = (pause["checkpoint"], pause["object_id"], 0)
    _test_page.on_message(dict(cmd="stage_chunk", object_id=key[1], layer=0, offset=0, **token))
    reply = _test_replies[-1]
    assert reply["ok"] and reply["eof"], reply
    _actual_stage_snapshot = base64.b64decode(reply["data"]).decode("utf-8")
    snapshot = json.loads(_actual_stage_snapshot)
    assert snapshot["features"]["fill_surfaces"] and snapshot["features"]["outer_wall"], snapshot.keys()
    assert len(snapshot["object"]["matrix"]) == 4 and all(len(row) == 4 for row in snapshot["object"]["matrix"])
    assert snapshot["merged_islands"]["count"] > 0
    assert snapshot["comparison"]["status"] == "ready", snapshot["comparison"]
    assert int(snapshot["regions"][0]["wall_loops"]) > 0, snapshot["regions"]
    def _width(snapshot):
        xs = [x for row in snapshot["features"]["fill_surfaces"] if row["region"] == 0 for x, _ in row["points"]]
        return max(xs) - min(xs)
    _original_width = _width(snapshot)
    _original_revision = reply["revision"]
    _test_page.on_message(dict(cmd="edit_layer", object_id=key[1], layer=0, region=0,
                               target="fill_surfaces", operation="inset", distance=0.2, revision=_original_revision, **token))
    assert _test_replies[-1]["ok"], _test_replies[-1]
    _edited = True
)", "_edited"));

    REQUIRE(query(R"(
_cleared = False
pause = _state["pause"]
if pause and _state["action"] is None and _state["debug_notice"] == "修改已应用到本次切片":
    revision, layer_data = _captures[key]
    assert revision > _original_revision
    snapshot = json.loads(layer_data)
    assert 0.39 < _original_width - _width(snapshot) < 0.41
    assert snapshot["features"]["outer_wall"]
    _test_page.on_message(dict(cmd="edit_layer", object_id=key[1], layer=0, region=0,
                               target="fill_surfaces", operation="clear", revision=revision, **token))
    assert _test_replies[-1]["ok"], _test_replies[-1]
    _cleared = True
)", "_cleared"));

    REQUIRE(query(R"(
_resumed = False
pause = _state["pause"]
if pause and _state["action"] is None and _state["debug_notice"] == "修改已应用到本次切片":
    _test_page.on_message(dict(cmd="resume", run_id=_state["run_id"], checkpoint=pause["checkpoint"], page_id="native-test"))
    _resumed = _test_replies[-1]["ok"]
)", "_resumed"));

    REQUIRE(query(R"(
_finished = False
pause = _state["pause"]
if pause and pause["step"] == "posInfill":
    snapshot = json.loads(_captures[(pause["checkpoint"], pause["object_id"], 0)][1])
    assert snapshot["features"]["outer_wall"] and not snapshot["features"].get("fills")
    _test_page.on_message(dict(cmd="resume", run_id=_state["run_id"], checkpoint=pause["checkpoint"], page_id="native-test"))
    _finished = _test_replies[-1]["ok"]
)", "_finished"));
    REQUIRE(query(R"(
_gcode_ready = False
pause = _state["pause"]
if pause and pause["step"] == "psGCodePostProcess":
    _test_page.on_message(dict(cmd="gcode_chunk", run_id=_state["run_id"], revision=_state["gcode_revision"], offset=0))
    assert _test_replies[-1]["ok"] and base64.b64decode(_test_replies[-1]["data"])
    _test_page.on_message(dict(cmd="finish", run_id=_state["run_id"], checkpoint=pause["checkpoint"], page_id="native-test"))
    _gcode_ready = _test_replies[-1]["ok"]
)", "_gcode_ready"));
    worker.join();
    if (failure)
        std::rethrow_exception(failure);
    CHECK(fill_entities(print) > 0);

    PythonGILState gil;
    REQUIRE(gil);
    py::dict globals = py::cast(observer).attr("execute").attr("__globals__");
    const fs::path artifacts(SLICING_DEMO_ARTIFACT_DIR);
    fs::create_directories(artifacts);
    std::ofstream((artifacts / "observer-posPrepareInfill-layer-0.json").string())
        << globals["_actual_stage_snapshot"].cast<std::string>() << '\n';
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

TEST_CASE("pipeline hooks use the process overrides in their slicing config", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", false}, {"fail_at", "psGCodePostProcess"}});
    auto config = probe.config();
    CapabilityConfigDocument overrides;
    overrides.upsert({{PluginCapabilityType::SlicingPipeline, "slicing-hook-probe", probe.descriptor.plugin_key},
                      "0.0.9", {{"clear_fill", true}}});
    config.set_key_value("print_plugin_config_overrides", new ConfigOptionString(serialize_plugin_overrides(overrides)));

    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) == 0);

    const auto original = probe.trace.parent_path() / "preset-override.gcode";
    std::ofstream(original.string()) << "G1 X10 Y10\n";
    auto source = original.string();
    auto name   = original.filename().string();
    CHECK(run_post_process_scripts(source, true, "File", name, print.full_print_config()));
    const auto events = probe.events();
    REQUIRE_FALSE(events.empty());
    CHECK(events.front().at("config_version") == "0.0.9");
    CHECK(events.back().at("stage") == "psGCodePostProcess");
    CHECK(events.back().at("config_version") == "0.0.9");
}

TEST_CASE("changing the process selection invalidates plugin geometry before export", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    Print print;
    Model model;
    auto  config = probe.config();
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    REQUIRE(fill_entities(print) == 0);
    REQUIRE(print.objects().front()->is_step_done(posSlice));

    probe.reset(nlohmann::json::object());
    SECTION("clear the picker") { config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings()); }
    SECTION("change the owner")
    {
        config.set_key_value("plugins", new ConfigOptionStrings({"different-owner;;slicing-hook-probe"}));
    }
    print.apply(model, config);
    CHECK_FALSE(print.objects().front()->is_step_done(posSlice));
    print.process(nullptr, true);
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().empty());
}

TEST_CASE("manifest changes preserve geometry when no pipeline is selected", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config = probe.config();
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());

    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    REQUIRE(print.objects().front()->is_step_done(posSlice));

    config.set_key_value("plugins", new ConfigOptionStrings({"other-package;;other-capability"}));
    print.apply(model, config);
    CHECK(print.objects().front()->is_step_done(posSlice));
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
    const PluginCapabilityId id{PluginCapabilityType::SlicingPipeline, "slicing-hook-probe", probe.descriptor.plugin_key};
    SECTION("enabled capability is not selected")
    {
        config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
        const auto status = plugin_hooks::pipeline_capability_status(config, id);
        CHECK_FALSE(status.selected);
        CHECK(status.enabled);
    }
    SECTION("selected capability is disabled")
    {
        PluginManager::instance().set_capability_enabled(id, false);
        const auto status = plugin_hooks::pipeline_capability_status(config, id);
        CHECK(status.selected);
        CHECK_FALSE(status.enabled);
    }
    CHECK_FALSE(plugin_hooks::pipeline_capability_status(config, id).ready());
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) > 0);

    const auto original = probe.trace.parent_path() / "inactive-pipeline.gcode";
    std::ofstream(original.string()) << "G1 X10 Y10\n";
    auto source = original.string();
    auto name   = original.filename().string();
    CHECK_FALSE(run_post_process_scripts(source, true, "File", name, print.full_print_config()));
    CHECK(source == original.string());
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
    CHECK_THROWS_AS(run_post_process_scripts(source, true, "File", output_name, probe.config()), ExportError);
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

TEST_CASE("an empty pipeline list does not run enabled capabilities", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config = probe.config();
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().empty());
}

TEST_CASE("an explicitly selected pipeline capability can recover a missing manifest reference", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset({{"clear_fill", true}});
    auto config = probe.config();
    config.set_key_value("plugins", new ConfigOptionStrings());

    const PluginCapabilityId id{PluginCapabilityType::SlicingPipeline, "slicing-hook-probe", probe.descriptor.plugin_key};
    CHECK(plugin_hooks::pipeline_capability_status(config, id).ready());
    CHECK(slicing_pipeline_hook_active(config));
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) == 0);
    CHECK(probe.events().size() == 12);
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

TEST_CASE("posSlice inset reaches walls and support while preserving the first layer brim", "[SlicingPipeline][SliceInset]")
{
    auto& probe = runtime();
    auto  config = probe.config();
    bool support_enabled = true;
    SECTION("Support paths follow the inset") {}
    SECTION("Object brim stays unchanged with the same first layer") { support_enabled = false; }
    config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
    config.set_key_value("brim_width", new ConfigOptionFloat(3.));
    config.set_key_value("elefant_foot_compensation", new ConfigOptionFloat(0.1));
    config.set_key_value("elefant_foot_compensation_layers", new ConfigOptionInt(2));
    config.set_key_value("enable_support", new ConfigOptionBool(support_enabled));
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormalAuto));
    config.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsSnug));
    config.set_key_value("support_expansion", new ConfigOptionFloat(0.));
    config.set_key_value("support_critical_regions_only", new ConfigOptionBool(false));
    config.set_key_value("bridge_no_support", new ConfigOptionBool(false));
    config.set_key_value("support_top_z_distance", new ConfigOptionFloat(0.));

    // One part with a cantilever so the change to its overhang reaches the support paths.
    TriangleMesh mesh = make_cube(4., 10., 6.);
    TriangleMesh deck = make_cube(14., 10., 2.);
    deck.translate(0.f, 0.f, 6.f);
    mesh.merge(deck);

    probe.reset(nlohmann::json::object());
    Print baseline;
    Model baseline_model;
    Test::init_print({mesh}, baseline, baseline_model, config);
    baseline.process();

    probe.reset({{"inset_deck", true}});
    Print modified;
    Model modified_model;
    Test::init_print({mesh}, modified, modified_model, config);
    modified.process();

    const auto records = probe.events();
    const auto slice = std::find_if(records.begin(), records.end(), [](const auto& record) { return record.at("stage") == "posSlice"; });
    const auto walls = std::find_if(records.begin(), records.end(), [](const auto& record) {
        return record.at("stage") == "posPerimeters";
    });
    REQUIRE(slice != records.end());
    REQUIRE(walls != records.end());
    CHECK(slice->at("first_layer_blocked") == true);
    CHECK(slice->at("first_layer_rejected") == true);
    CHECK(slice->at("compensated_layer_blocked") == true);
    CHECK(slice->at("vanished_surface_rejected") == true);
    CHECK(walls->at("late_inset_blocked") == true);

    const PrintObject& original_object = *baseline.objects().front();
    const PrintObject& edited_object = *modified.objects().front();
    REQUIRE(edited_object.layer_count() == original_object.layer_count());
    CHECK(edited_object.layers().front()->lslices == original_object.layers().front()->lslices);
    CHECK(edited_object.layers()[1]->lslices == original_object.layers()[1]->lslices);

    const size_t layer_index = slice->at("edited_layer").get<size_t>();
    const Layer& original_layer = *original_object.get_layer(layer_index);
    const Layer& edited_layer = *edited_object.get_layer(layer_index);
    const ExPolygons& original_raw = original_layer.get_region(0)->raw_slices;
    const ExPolygons& edited_raw = edited_layer.get_region(0)->raw_slices;
    REQUIRE(edited_raw.size() == 1);
    REQUIRE(original_raw.size() == 1);
    CHECK(get_extents(original_raw).size().y() - get_extents(edited_raw).size().y() == scale_(4.0));
    CHECK(edited_layer.lslices == edited_raw);
    REQUIRE(edited_layer.lslices_bboxes.size() == 1);
    CHECK(get_extents(edited_raw).min == edited_layer.lslices_bboxes.front().min);
    CHECK(get_extents(edited_raw).max == edited_layer.lslices_bboxes.front().max);

    Polylines original_walls, edited_walls;
    original_layer.get_region(0)->perimeters.collect_polylines(original_walls);
    edited_layer.get_region(0)->perimeters.collect_polylines(edited_walls);
    REQUIRE_FALSE(edited_walls.empty());
    CHECK(get_extents(original_walls).size().y() - get_extents(edited_walls).size().y() > scale_(3.8));

    if (support_enabled) {
        Polylines original_support, edited_support;
        for (const SupportLayer* layer : original_object.support_layers())
            layer->support_fills.collect_polylines(original_support);
        for (const SupportLayer* layer : edited_object.support_layers())
            layer->support_fills.collect_polylines(edited_support);
        REQUIRE_FALSE(original_support.empty());
        REQUIRE_FALSE(edited_support.empty());
        CHECK(get_extents(original_support).size().y() - get_extents(edited_support).size().y() > scale_(3.8));
        CHECK(total_length(edited_support) < total_length(original_support));
    }

    REQUIRE(baseline.get_brimMap().size() == 1);
    REQUIRE(modified.get_brimMap().size() == 1);
    Polylines original_brim, edited_brim;
    baseline.get_brimMap().begin()->second.collect_polylines(original_brim);
    modified.get_brimMap().begin()->second.collect_polylines(edited_brim);
    REQUIRE_FALSE(original_brim.empty());
    REQUIRE_FALSE(edited_brim.empty());
    if (!support_enabled)
        CHECK(edited_brim == original_brim);
}

TEST_CASE("posSlice inset is unavailable for multiple model volumes", "[SlicingPipeline][SliceInset]")
{
    auto& probe = runtime();
    probe.reset({{"check_multipart", true}});
    const auto config = probe.config();
    Print print;
    Model model;
    Test::init_print({make_cube(8., 8., 4.)}, print, model, config);
    TriangleMesh second_part = make_cube(6., 6., 4.);
    second_part.translate(10.f, 0.f, 0.f);
    model.objects.front()->add_volume(std::move(second_part));
    print.apply(model, config);
    print.process();

    const auto records = probe.events();
    const auto slice = std::find_if(records.begin(), records.end(), [](const auto& record) { return record.at("stage") == "posSlice"; });
    REQUIRE(slice != records.end());
    CHECK(slice->at("multipart_blocked") == true);
    CHECK(slice->at("multipart_rejected") == true);
}

TEST_CASE("unrelated package loading does not block pipeline selection or slicing", "[SlicingPipeline][PipelineLoadIsolation]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    auto config          = probe.config();
    bool expect_pipeline = true;
    SECTION("named capability uses only its owning package") {}
    SECTION("empty list selects nothing")
    {
        config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
        expect_pipeline = false;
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
    const PluginCapabilityId id{PluginCapabilityType::SlicingPipeline, "slicing-hook-probe", probe.descriptor.plugin_key};
    CHECK_FALSE(plugin_hooks::pipeline_capability_status(config, id).selected);
    CHECK_FALSE(slicing_pipeline_hook_active(config, false));
    CHECK_FALSE(slicing_pipeline_hook_active(config, true));
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, config);
    print.process();
    CHECK(fill_entities(print) > 0);
    CHECK(probe.events().empty());
}

TEST_CASE("native slicing, G-code generation and Preview expose one job identity", "[SlicingPipeline][PipelineLifecycle]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());
    const auto trace = probe.trace.parent_path() / "lifecycle.jsonl";
    fs::remove(trace);

    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.set_plate_index(2);
    print.process();
    print.set_plate_index(3);

    GCodeProcessorResult result;
    const auto path = print.export_gcode((probe.trace.parent_path() / "lifecycle.gcode").string(), &result);
    std::string preview_path = path;
    std::string output_name = path;
    REQUIRE(run_post_process_scripts(preview_path, true, "Preview", output_name, print.full_print_config(),
                                     false, true, &print));
    fs::remove(preview_path);

    const std::vector<std::string> events{"SliceStarted", "SliceGeometryFinished", "GCodeExportStarted", "GCodeExportFinished"};
    std::ifstream input(trace.string());
    std::string   job_id;
    std::string   line;
    for (const auto& expected_event : events) {
        REQUIRE(std::getline(input, line));
        const auto event = nlohmann::json::parse(line);
        if (expected_event == "SliceStarted")
            job_id = event.at("job_id").get<std::string>();
        REQUIRE_FALSE(job_id.empty());
        CHECK(event.at("event") == expected_event);
        CHECK(event.at("job_id") == job_id);
        CHECK(event.at("plate_index") == 2);
        CHECK(event.at("source") == "Slicing");
    }
    const auto checkpoints = probe.events();
    REQUIRE(checkpoints.size() == 13);
    REQUIRE(checkpoints.back().at("host") == "Preview");
    for (const auto& checkpoint : checkpoints) {
        CHECK(checkpoint.at("job_id") == job_id);
        CHECK(checkpoint.at("plate_index") == 2);
    }
    input.close();

    fs::remove(trace);
    print.export_gcode_from_previous_file(path, &result);
    input.open(trace.string());
    for (const auto* expected_event : {"GCodeExportStarted", "GCodeExportFinished"}) {
        REQUIRE(std::getline(input, line));
        const auto event = nlohmann::json::parse(line);
        CHECK(event.at("event") == expected_event);
        CHECK(event.at("job_id") == "");
        CHECK(event.at("plate_index") == 3);
        CHECK(event.at("source") == "CachedGCode");
    }

    std::string export_path = path;
    REQUIRE(run_post_process_scripts(export_path, true, "File", output_name, print.full_print_config(),
                                     false, true, &print));
    fs::remove(export_path);
    const auto post_process = probe.events().back();
    CHECK(post_process.at("host") == "File");
    CHECK(post_process.at("job_id") == "");
    CHECK(post_process.at("plate_index") == -1);
}

TEST_CASE("An export the background thread invalidates is written again without re-slicing", "[SlicingPipeline]")
{
    auto& probe = runtime();
    probe.reset(nlohmann::json::object());

    // Declared before the print, whose destructor calls the cancel callback too.
    bool  cancel_called = false;
    Print print;
    Model model;
    Test::init_print({make_cube(8, 8, 4)}, print, model, probe.config());
    print.set_cancel_callback([&cancel_called]() { cancel_called = true; });

    const fs::path output = probe.trace.parent_path() / "invalidate-export.gcode";
    GCodeProcessorResult result;
    print.process();
    print.export_gcode(output.string(), &result);
    REQUIRE(print.finished());
    std::ofstream(output.string(), std::ios::app) << "; half edited\n";

    print.invalidate_gcode_export_from_worker();
    CHECK_FALSE(print.finished());
    CHECK_FALSE(cancel_called);
    CHECK(print.objects().front()->is_step_done(posSlice));

    print.process();
    print.export_gcode(output.string(), &result);
    CHECK(print.finished());
    std::ifstream     in(output.string(), std::ios::binary);
    const std::string gcode((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(gcode.find("; half edited") == std::string::npos);
}
