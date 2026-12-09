#pragma once

#include "CommandCatalog.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace Slic3r { namespace Automation {

// Converts null args to {} and coerces common LLM stringified scalars where the schema specifies
// number, integer, or boolean.
void normalize_arguments(const NativeCommand& command, nlohmann::json& args);

// Returns empty string when valid, or a descriptive validation error message.
std::string validate_arguments(const NativeCommand& command, const nlohmann::json& args);

}} // namespace Slic3r::Automation
