#include "PluginOperations.hpp"

#include "PluginAuditManager.hpp"
#include "PluginJsonPy.hpp"
#include "PythonInterpreter.hpp"
#include "libslic3r_automation/CommandTypes.hpp"

#include <boost/log/trivial.hpp>
#include <pybind11/embed.h>
#include <pybind11/pybind11.h>

#include <cctype>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace Slic3r {
namespace {

struct StoredOperation
{
    std::string    plugin_key;
    std::string    full_key;
    std::string    name;
    std::string    title;
    std::string    description;
    nlohmann::json input_schema;
    bool           read_only   = false;
    bool           destructive = false;
    bool           idempotent  = false;
    py::object     handler;
};

void release_handlers(std::vector<py::object>& handlers)
{
    if (handlers.empty())
        return;
    PythonGILState gil;
    if (gil) {
        handlers.clear();
    } else {
        for (py::object& obj : handlers)
            (void) obj.release();
        handlers.clear();
    }
}

struct OperationsRegistry
{
    std::mutex                                                      mutex;
    std::unordered_map<std::string, std::vector<PluginOperationSpec>> staged;
    std::unordered_map<std::string, std::vector<StoredOperation>>     pending;
    std::unordered_map<std::string, std::vector<StoredOperation>>     active;
    std::unordered_map<std::string, std::shared_ptr<const Automation::NativeCommand>> commands;
};

OperationsRegistry& registry()
{
    static OperationsRegistry inst;
    return inst;
}

std::shared_ptr<const Automation::NativeCommand> make_native_command(const StoredOperation& op)
{
    auto cmd          = std::make_shared<Automation::NativeCommand>();
    cmd->key          = op.full_key;
    cmd->title        = op.title.empty() ? op.name : op.title;
    cmd->group        = "Plugins";
    cmd->description  = op.description.empty() ? ("Plugin operation " + op.full_key) : op.description;
    cmd->input_schema = (op.input_schema.is_object() && !op.input_schema.empty())
                            ? op.input_schema
                            : nlohmann::json{{"type", "object"}, {"additionalProperties", true}};
    cmd->listed       = false;
    cmd->read_only    = op.read_only;
    cmd->destructive  = op.destructive;
    cmd->idempotent   = op.idempotent;
    cmd->guard        = op.read_only ? Automation::CommandGuard::Inspect : Automation::CommandGuard::Mutate;

    const std::string plugin_key = op.plugin_key;
    const std::string op_name    = op.name;
    const std::string full_key   = op.full_key;

    cmd->run = [plugin_key, op_name, full_key](const nlohmann::json& args, Automation::ToolContext&) -> Automation::ToolResult {
        if (Py_IsInitialized() == 0)
            return Automation::ToolResult::error("Python interpreter is not initialized", {{"code", "runtime_unavailable"}});

        PythonGILState gil;
        if (!gil)
            return Automation::ToolResult::error("Python interpreter is shutting down", {{"code", "runtime_unavailable"}});

        py::object handler;
        {
            OperationsRegistry& reg = registry();
            std::lock_guard<std::mutex> lock(reg.mutex);
            const auto it = reg.active.find(plugin_key);
            if (it == reg.active.end())
                return Automation::ToolResult::error("Plugin is no longer active: " + plugin_key, {{"code", "plugin_unloaded"}});
            for (const StoredOperation& entry : it->second) {
                if (entry.full_key == full_key) {
                    handler = entry.handler;
                    break;
                }
            }
        }

        if (!handler || handler.is_none())
            return Automation::ToolResult::error("Plugin operation handler unavailable: " + full_key, {{"code", "plugin_unloaded"}});

        try {
            ScopedPluginAuditContext audit_scope(plugin_key, op_name);
            py::object               py_args = json_to_py(args);
            py::object               py_ret  = handler(py_args);
            nlohmann::json           out     = py_to_json(py_ret);
            if (out.is_object())
                return Automation::ToolResult::ok(std::move(out));
            if (out.is_null())
                return Automation::ToolResult::ok();
            return Automation::ToolResult::ok({{"result", std::move(out)}});
        } catch (py::error_already_set& err) {
            std::string msg = err.what();
            PyErr_Clear();
            return Automation::ToolResult::error(msg, {{"code", "plugin_error"}, {"plugin", plugin_key}});
        } catch (const std::exception& ex) {
            return Automation::ToolResult::error(ex.what(), {{"code", "plugin_error"}, {"plugin", plugin_key}});
        }
    };

    return cmd;
}

class PluginCommandSource final : public Automation::CommandSource
{
public:
    std::vector<std::shared_ptr<const Automation::NativeCommand>> list() const override
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        std::vector<std::shared_ptr<const Automation::NativeCommand>> out;
        out.reserve(reg.commands.size());
        for (const auto& kv : reg.commands)
            out.push_back(kv.second);
        return out;
    }

    std::shared_ptr<const Automation::NativeCommand> find(const std::string& key) const override
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto it = reg.commands.find(key);
        return it == reg.commands.end() ? nullptr : it->second;
    }
};

} // namespace

PluginOperations::PluginOperations()
{
    (void) registry();
}

PluginOperations& PluginOperations::instance()
{
    static PluginOperations inst;
    return inst;
}

bool PluginOperations::is_valid_operation_name(const std::string& name)
{
    if (name.empty() || name.size() > 64)
        return false;
    for (unsigned char ch : name) {
        if (std::isalnum(ch) || ch == '_' || ch == '-')
            continue;
        return false;
    }
    return true;
}

void PluginOperations::stage(const std::string& capture_key, PluginOperationSpec spec)
{
    if (capture_key.empty())
        throw std::invalid_argument("capture_key cannot be empty");
    if (!is_valid_operation_name(spec.name))
        throw std::invalid_argument("Invalid operation name '" + spec.name + "'; expected [A-Za-z0-9_-]{1,64}");

    OperationsRegistry& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto& list = reg.staged[capture_key];
    for (const auto& existing : list) {
        if (existing.name == spec.name)
            throw std::invalid_argument("Duplicate plugin operation name: " + spec.name);
    }
    list.push_back(std::move(spec));
}

void PluginOperations::discard_staged(const std::string& capture_key)
{
    std::vector<py::object> handlers;
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        auto it = reg.staged.find(capture_key);
        if (it == reg.staged.end())
            return;
        for (auto& spec : it->second)
            handlers.push_back(std::move(spec.handler));
        reg.staged.erase(it);
    }
    release_handlers(handlers);
}

void PluginOperations::commit_staged(const std::string& capture_key, const std::string& plugin_key)
{
    std::vector<py::object> replaced_handlers;
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);

        auto it = reg.staged.find(capture_key);
        if (it == reg.staged.end())
            return;

        if (auto old = reg.pending.find(plugin_key); old != reg.pending.end()) {
            for (auto& op : old->second)
                replaced_handlers.push_back(std::move(op.handler));
            reg.pending.erase(old);
        }

        std::vector<StoredOperation> ops;
        ops.reserve(it->second.size());
        for (auto& spec : it->second) {
            StoredOperation op;
            op.plugin_key   = plugin_key;
            op.full_key     = "plugin." + plugin_key + "." + spec.name;
            op.name         = std::move(spec.name);
            op.title        = std::move(spec.title);
            op.description  = std::move(spec.description);
            op.input_schema = std::move(spec.input_schema);
            op.read_only    = spec.read_only;
            op.destructive  = spec.destructive;
            op.idempotent   = spec.idempotent;
            op.handler      = std::move(spec.handler);
            ops.push_back(std::move(op));
        }
        reg.pending.emplace(plugin_key, std::move(ops));
        reg.staged.erase(it);
    }
    release_handlers(replaced_handlers);
}

void PluginOperations::activate_plugin(const std::string& plugin_key)
{
    std::vector<py::object> old_handlers;
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);

        if (auto active_it = reg.active.find(plugin_key); active_it != reg.active.end()) {
            for (auto& op : active_it->second) {
                reg.commands.erase(op.full_key);
                old_handlers.push_back(std::move(op.handler));
            }
            reg.active.erase(active_it);
        }

        auto pend_it = reg.pending.find(plugin_key);
        if (pend_it != reg.pending.end()) {
            for (const auto& op : pend_it->second)
                reg.commands[op.full_key] = make_native_command(op);
            reg.active.emplace(plugin_key, std::move(pend_it->second));
            reg.pending.erase(pend_it);
            BOOST_LOG_TRIVIAL(info) << "[MCP] Activated plugin operations for " << plugin_key;
        }
    }
    release_handlers(old_handlers);
}

void PluginOperations::remove_plugin(const std::string& plugin_key)
{
    std::vector<py::object> handlers;
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);

        if (auto pend_it = reg.pending.find(plugin_key); pend_it != reg.pending.end()) {
            for (auto& op : pend_it->second)
                handlers.push_back(std::move(op.handler));
            reg.pending.erase(pend_it);
        }
        if (auto active_it = reg.active.find(plugin_key); active_it != reg.active.end()) {
            for (auto& op : active_it->second) {
                reg.commands.erase(op.full_key);
                handlers.push_back(std::move(op.handler));
            }
            reg.active.erase(active_it);
        }
    }
    release_handlers(handlers);
}

void PluginOperations::clear_all()
{
    std::vector<py::object> handlers;
    {
        OperationsRegistry& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);

        for (auto& kv : reg.staged) {
            for (auto& spec : kv.second)
                handlers.push_back(std::move(spec.handler));
        }
        reg.staged.clear();

        for (auto& kv : reg.pending) {
            for (auto& op : kv.second)
                handlers.push_back(std::move(op.handler));
        }
        reg.pending.clear();

        for (auto& kv : reg.active) {
            for (auto& op : kv.second)
                handlers.push_back(std::move(op.handler));
        }
        reg.active.clear();
        reg.commands.clear();
    }
    release_handlers(handlers);
}

bool PluginOperations::is_plugin_active(const std::string& plugin_key) const
{
    OperationsRegistry& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    return reg.active.find(plugin_key) != reg.active.end();
}

std::unique_ptr<Automation::CommandSource> PluginOperations::make_command_source()
{
    return std::make_unique<PluginCommandSource>();
}

} // namespace Slic3r
