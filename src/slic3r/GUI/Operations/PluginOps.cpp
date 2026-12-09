#include "PluginOps.hpp"

#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PythonPluginInterface.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

boost::filesystem::path plugin_path_from_u8(const std::string& p)
{
#ifdef _WIN32
    return boost::filesystem::path(boost::nowide::widen(p));
#else
    return boost::filesystem::path(p);
#endif
}

PluginSummary summarize_plugin(PluginManager& mgr, const PluginDescriptor& desc)
{
    PluginSummary s;
    s.plugin_key        = desc.plugin_key;
    s.name              = desc.name;
    s.version           = desc.version;
    s.installed_version = desc.installed_version;
    s.description       = desc.description;
    s.author            = desc.author;
    s.enabled           = desc.enabled;
    s.loaded            = mgr.is_plugin_loaded(desc.plugin_key);
    s.is_cloud          = desc.is_cloud_plugin();
    s.error             = desc.normalized_error();

    if (s.loaded) {
        for (const auto& cap : mgr.get_plugin_capabilities(desc.plugin_key, PluginCapabilityType::Unknown, /*only_enabled=*/false)) {
            if (!cap)
                continue;
            s.capabilities.push_back(PluginCapabilitySummary{
                cap->get_name(),
                plugin_capability_type_to_string(cap->get_type()),
                cap->is_enabled(),
            });
        }
    }
    return s;
}

} // namespace

std::vector<PluginSummary> list_plugins(bool include_invalid)
{
    PluginManager&             mgr         = PluginManager::instance();
    const auto                 descriptors = mgr.get_plugin_descriptors(include_invalid);
    std::vector<PluginSummary> out;
    out.reserve(descriptors.size());
    for (const auto& desc : descriptors)
        out.push_back(summarize_plugin(mgr, desc));
    return out;
}

Outcome<PluginSummary> set_plugin_enabled(const std::string& plugin_key, bool enabled, std::chrono::milliseconds wait_timeout)
{
    PluginManager&   mgr = PluginManager::instance();
    PluginDescriptor desc;
    if (!mgr.try_get_plugin_descriptor(plugin_key, desc))
        return Refusal{RefusalKind::Precondition, "unknown_plugin", "Unknown plugin_key: %1%", {plugin_key}, {}};

    if (!enabled) {
        if (!mgr.unload_plugin(plugin_key))
            return Refusal{RefusalKind::Failed, "unload_failed", "Failed to unload plugin: %1%", {plugin_key}, {}};
        if (mgr.try_get_plugin_descriptor(plugin_key, desc))
            return summarize_plugin(mgr, desc);
        PluginSummary out;
        out.plugin_key = plugin_key;
        return out;
    }

    mgr.load_plugin(plugin_key, /*skip_deps=*/false);
    std::string err;
    if (!mgr.wait_for_plugin_load(plugin_key, wait_timeout, err)) {
        if (err.empty())
            err = mgr.get_plugin_load_error(plugin_key);
        if (err.empty())
            err = "Timed out or failed loading plugin " + plugin_key;
        return Refusal{RefusalKind::Failed, "load_failed", err, {}, {}};
    }

    if (mgr.try_get_plugin_descriptor(plugin_key, desc))
        return summarize_plugin(mgr, desc);
    PluginSummary out;
    out.plugin_key = plugin_key;
    out.enabled    = true;
    out.loaded     = mgr.is_plugin_loaded(plugin_key);
    return out;
}

Outcome<PluginSummary> reload_plugin(const std::string& plugin_key, std::chrono::milliseconds wait_timeout)
{
    PluginManager&   mgr = PluginManager::instance();
    PluginDescriptor desc;
    if (!mgr.try_get_plugin_descriptor(plugin_key, desc))
        return Refusal{RefusalKind::Precondition, "unknown_plugin", "Unknown plugin_key: %1%", {plugin_key}, {}};

    mgr.unload_plugin(plugin_key);
    mgr.load_plugin(plugin_key, /*skip_deps=*/false);

    std::string err;
    if (!mgr.wait_for_plugin_load(plugin_key, wait_timeout, err)) {
        if (err.empty())
            err = mgr.get_plugin_load_error(plugin_key);
        if (err.empty())
            err = "Timed out or failed reloading plugin " + plugin_key;
        return Refusal{RefusalKind::Failed, "reload_failed", err, {}, {}};
    }

    if (mgr.try_get_plugin_descriptor(plugin_key, desc))
        return summarize_plugin(mgr, desc);
    PluginSummary out;
    out.plugin_key = plugin_key;
    out.enabled    = true;
    out.loaded     = mgr.is_plugin_loaded(plugin_key);
    return out;
}

Outcome<Done> uninstall_plugin(const std::string& plugin_key)
{
    PluginManager& mgr = PluginManager::instance();
    std::string    err;
    if (!mgr.delete_plugin(plugin_key, err)) {
        return Refusal{RefusalKind::Failed, "uninstall_failed", err.empty() ? ("Failed to delete plugin: " + plugin_key) : err, {}, {}};
    }
    return Done{};
}

std::size_t refresh_plugins()
{
    PluginManager& mgr = PluginManager::instance();
    mgr.rescan_plugins();
    return mgr.get_plugin_descriptors(false).size();
}

Outcome<Done> validate_local_plugin_path(const std::string& path)
{
    if (path.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path cannot be empty", {}, {}};

    boost::system::error_code ec;
    const auto                fs_path = plugin_path_from_u8(path);
    if (!boost::filesystem::exists(fs_path, ec))
        return Refusal{RefusalKind::Precondition, "file_not_found", "Plugin path not found: %1%", {path}, {}};

    return Done{};
}

Outcome<PluginSummary> install_local_plugin(const std::string& path, bool overwrite)
{
    if (auto ok = validate_local_plugin_path(path); !ok)
        return ok.refusal();

    PluginManager&   mgr = PluginManager::instance();
    const auto       fs_path = plugin_path_from_u8(path);
    PluginDescriptor inspected;
    bool             existing_installation = false;
    std::string      err;
    if (!mgr.inspect_local_plugin_package(fs_path, inspected, existing_installation, err)) {
        return Refusal{RefusalKind::Precondition, "invalid_plugin_package",
                       err.empty() ? ("Invalid plugin package: " + path) : err, {}, {}};
    }

    if (existing_installation && !overwrite) {
        return Refusal{RefusalKind::Precondition, "already_exists",
                       "Plugin \"%1%\" is already installed; pass overwrite=true to replace it",
                       {inspected.plugin_key},
                       {}};
    }

    PluginDescriptor installed;
    if (!mgr.install_plugin(fs_path, installed, err)) {
        return Refusal{RefusalKind::Failed, "install_failed", err.empty() ? ("Failed to install plugin from: " + path) : err, {}, {}};
    }

    if (mgr.try_get_plugin_descriptor(installed.plugin_key, installed))
        return summarize_plugin(mgr, installed);
    return summarize_plugin(mgr, installed);
}

}}} // namespace Slic3r::GUI::Ops
