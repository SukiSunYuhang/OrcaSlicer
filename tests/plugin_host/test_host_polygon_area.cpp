#include "host_script_runner.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

namespace {

std::filesystem::path host_script_root()
{
    return std::filesystem::path(HOST_SCRIPT_DIR);
}

std::string trim(std::string text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    std::size_t start = 0;
    while (start < text.size() && text[start] == ' ')
        ++start;
    return text.substr(start);
}

} // namespace

TEST_CASE("each listed Polygon call prints its expected value", "[HostApi]")
{
    const std::filesystem::path manifest = host_script_root() / "api_manifest.txt";
    std::ifstream input(manifest);
    REQUIRE(input.is_open());

    std::string line;
    int listed = 0;
    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream fields(line);
        std::string api;
        std::string relative_script;
        fields >> api >> relative_script;
        std::string expected;
        std::getline(fields, expected);
        expected = trim(expected);
        REQUIRE_FALSE(api.empty());
        REQUIRE_FALSE(relative_script.empty());
        REQUIRE_FALSE(expected.empty());

        const HostScriptResult result = run_host_script(host_script_root() / relative_script);
        INFO(api);
        INFO(result.output);
        INFO(result.error);
        REQUIRE(result.error.empty());
        REQUIRE(trim(result.output) == expected);
        ++listed;
    }
    REQUIRE(listed > 0);
}
