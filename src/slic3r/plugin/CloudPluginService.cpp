#include "CloudPluginService.hpp"

#include "PluginDescriptor.hpp"
#include "slic3r/GUI/I18N.hpp"

namespace Slic3r {

void CloudPluginService::set_cloud_agent(std::shared_ptr<OrcaCloudServiceAgent>) {}

std::shared_ptr<OrcaCloudServiceAgent> CloudPluginService::get_cloud_agent() const { return nullptr; }

bool CloudPluginService::can_fetch_cloud_plugins() const { return false; }

bool CloudPluginService::fetch_manifests_into_descriptors(std::vector<PluginDescriptor>& descriptors,
                                                          std::vector<std::string>& not_found,
                                                          std::vector<std::string>& unauthorized) const
{
    descriptors.clear();
    not_found.clear();
    unauthorized.clear();
    return false;
}

bool CloudPluginService::request_cloud_subscribe(const std::string&, std::string& error) const
{
    error = _u8L("Cloud plugin install is not available.");
    return false;
}

bool CloudPluginService::request_cloud_unsubscribe(const PluginDescriptor&, std::string& error) const
{
    error = _u8L("Cloud plugin install is not available.");
    return false;
}

bool CloudPluginService::download_cloud_plugin(PluginDescriptor&,
                                               const std::string&,
                                               CloudPluginDownload&,
                                               std::string& error) const
{
    error = _u8L("Cloud plugin install is not available.");
    return false;
}

bool CloudPluginService::fetch_plugin_changelog(const PluginDescriptor&, std::vector<PluginChangelog>& changelog, std::string& error) const
{
    changelog.clear();
    error = _u8L("Cloud plugin install is not available.");
    return false;
}

bool CloudPluginService::fetch_plugin_changelog(const std::vector<PluginDescriptor>&,
                                                std::unordered_map<std::string, std::vector<PluginChangelog>>& changelog,
                                                std::string& error) const
{
    changelog.clear();
    error = _u8L("Cloud plugin install is not available.");
    return false;
}

} // namespace Slic3r
