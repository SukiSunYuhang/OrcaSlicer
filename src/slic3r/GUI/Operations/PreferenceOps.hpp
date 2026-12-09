#pragma once

#include "Outcome.hpp"

#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

struct PreferenceReadResult
{
    std::string                              section;
    std::vector<std::pair<std::string, std::string>> values;
    std::vector<std::string>                 missing;
};

struct PreferenceWriteResult
{
    std::string                              section;
    std::vector<std::string>                 applied;
    std::vector<std::pair<std::string, std::string>> values;
};

bool is_sensitive_preference_key(const std::string& key);

Outcome<PreferenceReadResult>  get_preferences(const std::string& section, const std::vector<std::string>& keys);
Outcome<PreferenceWriteResult> set_preferences(const std::string& section, const std::vector<std::pair<std::string, std::string>>& values);

}}} // namespace Slic3r::GUI::Ops
