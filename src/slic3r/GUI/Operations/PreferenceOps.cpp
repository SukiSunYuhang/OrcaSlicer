#include "PreferenceOps.hpp"

#include "libslic3r/AppConfig.hpp"
#include "slic3r/GUI/GUI_App.hpp"

#include <algorithm>
#include <cctype>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

std::string lower_ascii_pref(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

} // namespace

bool is_sensitive_preference_key(const std::string& key)
{
    const std::string low = lower_ascii_pref(key);
    return low.find("token") != std::string::npos || low.find("password") != std::string::npos ||
           low.find("secret") != std::string::npos || low.find("api_key") != std::string::npos ||
           low.find("apikey") != std::string::npos;
}

Outcome<PreferenceReadResult> get_preferences(const std::string& section, const std::vector<std::string>& keys)
{
    AppConfig* cfg = GUI::wxGetApp().app_config;
    if (cfg == nullptr)
        return Refusal{RefusalKind::Precondition, "no_app_config", "Application config is not available", {}, {}};

    const std::string sec = section.empty() ? std::string("app") : section;
    PreferenceReadResult out;
    out.section = sec;

    if (!cfg->has_section(sec)) {
        if (keys.empty())
            return Refusal{RefusalKind::Precondition, "unknown_section", "AppConfig section does not exist: %1%", {sec}, {}};
        out.missing = keys;
        return out;
    }

    const auto& sec_map = cfg->get_section(sec);
    if (keys.empty()) {
        for (const auto& [k, v] : sec_map) {
            out.values.emplace_back(k, is_sensitive_preference_key(k) ? std::string("***") : v);
        }
    } else {
        for (const std::string& k : keys) {
            auto it = sec_map.find(k);
            if (it != sec_map.end())
                out.values.emplace_back(k, is_sensitive_preference_key(k) ? std::string("***") : it->second);
            else
                out.missing.push_back(k);
        }
    }
    return out;
}

Outcome<PreferenceWriteResult> set_preferences(const std::string& section, const std::vector<std::pair<std::string, std::string>>& values)
{
    if (values.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "At least one preference key/value is required", {}, {}};

    AppConfig* cfg = GUI::wxGetApp().app_config;
    if (cfg == nullptr)
        return Refusal{RefusalKind::Precondition, "no_app_config", "Application config is not available", {}, {}};

    const std::string sec = section.empty() ? std::string("app") : section;
    PreferenceWriteResult out;
    out.section = sec;

    for (const auto& [k, v] : values) {
        if (k.empty())
            return Refusal{RefusalKind::Precondition, "invalid_arguments", "Preference key cannot be empty", {}, {}};
        if (is_sensitive_preference_key(k)) {
            return Refusal{RefusalKind::Precondition, "protected_key",
                           "Sensitive preference key \"%1%\" cannot be modified via preferences_set", {k}, {}};
        }
        cfg->set(sec, k, v);
        out.applied.push_back(k);
        out.values.emplace_back(k, v);
    }
    cfg->save();
    return out;
}

}}} // namespace Slic3r::GUI::Ops
