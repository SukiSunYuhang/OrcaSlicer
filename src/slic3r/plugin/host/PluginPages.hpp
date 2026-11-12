#pragma once

#include "slic3r/plugin/PythonPluginInterface.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <string>

class Notebook;

namespace Slic3r {

class PluginPage;

// One main-window tab per enabled Pages capability. The tab hosts the capability's HTML
// and carries window.orca messages between the page and Python.
class PluginPages
{
public:
    PluginPages();
    ~PluginPages();

    PluginPages(const PluginPages&)            = delete;
    PluginPages& operator=(const PluginPages&) = delete;

    void initialize(Notebook* parent);

    // Built-in tabs use fixed indices (Home, Prepare, Preview, Device, ...).
    // Keep every plugin tab after that block.
    void rebase_tabs();

private:
    void on_plugin_loaded(const std::string& plugin_key);
    void on_plugin_unloaded(const std::string& plugin_key);
    void on_capability_loaded(const PluginCapabilityId& id);
    void on_capability_unloaded(const PluginCapabilityId& id);
    bool add_page(const PluginCapabilityId& id);
    void remove_page(const PluginCapabilityId& id);

    Notebook* m_parent{ nullptr };
    std::map<PluginCapabilityId, PluginPage*> m_pages;
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
};

} // namespace Slic3r
