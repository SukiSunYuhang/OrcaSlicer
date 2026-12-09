#pragma once

#include "CommandCatalog.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <string>

namespace Slic3r { namespace Automation {

int run_stdio_bridge(int argc, char** argv, const std::function<const CommandCatalog&()>& catalog, const std::string& version,
                     const std::string& default_datadir = {});

std::map<std::string, std::string> bridge_headers(const nlohmann::json& message, const std::string& negotiated_version);

}} // namespace Slic3r::Automation
