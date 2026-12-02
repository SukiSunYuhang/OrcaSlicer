#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#include <winnls.h>
#endif
#include <wx/event.h>
#include <boost/filesystem.hpp>

#include <exception>
#include <fstream>
#include <string>
#include <utility>

#include "libslic3r/Config.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/GCode/PostProcessor.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/BackgroundSlicingProcess.hpp"

using namespace Slic3r;
using Catch::Matchers::ContainsSubstring;
namespace fs = boost::filesystem;

namespace {

struct TempDirGuard
{
    fs::path path = fs::temp_directory_path() / fs::unique_path("orca-postproc-test-%%%%-%%%%-%%%%");
    TempDirGuard() { fs::create_directories(path); }
    ~TempDirGuard()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string message_of(const std::exception_ptr& ex)
{
    try {
        std::rethrow_exception(ex);
    } catch (const std::exception& e) {
        return e.what();
    }
}

SlicingProcessCompletedEvent completed(SlicingProcessCompletedEvent::StatusType status, std::exception_ptr ex)
{
    return SlicingProcessCompletedEvent(wxEVT_NULL, 0, status, std::move(ex));
}

} // namespace

TEST_CASE("A post-processing script that cannot run fails the export, not the slice", "[PostProcessor]")
{
    TempDirGuard   dir;
    const fs::path gcode   = dir.path / "postproc.gcode";
    const fs::path missing = dir.path / "missing-script.sh";
    {
        std::ofstream output(gcode.string());
        output << "G1 X10 Y10\n";
    }

    DynamicPrintConfig config;
    config.set_key_value("post_process", new ConfigOptionStrings({"\"" + missing.string() + "\""}));
    std::string path        = gcode.string();
    std::string output_name = gcode.string();

    std::exception_ptr ex;
    try {
        run_post_process_scripts(path, false, "File", output_name, config);
    } catch (...) {
        ex = std::current_exception();
    }

    REQUIRE(ex);
    CHECK_THROWS_AS(std::rethrow_exception(ex), ExportError);
    CHECK_THAT(message_of(ex), ContainsSubstring(missing.filename().string()));

    const SlicingProcessCompletedEvent evt = completed(SlicingProcessCompletedEvent::Error, ex);
    CHECK(evt.export_failed());
    CHECK_FALSE(evt.invalidate_plater());
}

TEST_CASE("A completion event tells a failed export from a failed slice", "[PostProcessor]")
{
    const SlicingProcessCompletedEvent export_error =
        completed(SlicingProcessCompletedEvent::Error, std::make_exception_ptr(ExportError("copy failed")));
    CHECK(export_error.export_failed());
    CHECK(export_error.critical_error());
    CHECK_FALSE(export_error.invalidate_plater());

    const SlicingProcessCompletedEvent slice_error =
        completed(SlicingProcessCompletedEvent::Error, std::make_exception_ptr(RuntimeError("slicing failed")));
    CHECK_FALSE(slice_error.export_failed());
    CHECK(slice_error.invalidate_plater());

    for (const auto status : {SlicingProcessCompletedEvent::Cancelled, SlicingProcessCompletedEvent::Finished}) {
        const SlicingProcessCompletedEvent evt = completed(status, nullptr);
        CHECK_FALSE(evt.export_failed());
        CHECK_FALSE(evt.invalidate_plater());
    }
}
