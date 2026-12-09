#pragma once

#include "CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Slic3r { namespace Automation {

struct NativeCommand
{
    std::string    key;
    std::string    title;
    std::string    group;
    std::string    description;
    nlohmann::json input_schema = {{"type", "object"}, {"properties", nlohmann::json::object()}};
    nlohmann::json examples;
    bool           listed      = false;
    bool           read_only   = false;
    bool           destructive = false;
    bool           idempotent  = false;
    bool           open_world  = false;
    CommandGuard   guard       = CommandGuard::Mutate;
    CommandFn      run;
};

class CommandSource
{
public:
    virtual ~CommandSource() = default;
    virtual std::vector<std::shared_ptr<const NativeCommand>> list() const                    = 0;
    virtual std::shared_ptr<const NativeCommand>              find(const std::string& key) const = 0;
};

class CommandCatalog
{
public:
    void add(NativeCommand command);
    void add_source(std::unique_ptr<CommandSource> source);
    void seal();
    bool sealed() const { return m_sealed; }

    const NativeCommand*                              find(const std::string& key) const;
    std::shared_ptr<const NativeCommand>              lookup(const std::string& key) const;
    const std::vector<NativeCommand>&                 commands() const { return m_commands; }
    std::vector<std::shared_ptr<const NativeCommand>> source_commands() const;

    std::vector<std::string> similar(const std::string& key, std::size_t limit = 3) const;
    std::string              unknown_command(const std::string& key, bool suggest = true) const;

private:
    std::vector<NativeCommand>                   m_commands;
    std::unordered_map<std::string, std::size_t> m_index;
    std::vector<std::unique_ptr<CommandSource>>  m_sources;
    bool                                         m_sealed = false;
};

nlohmann::json command_reference(const NativeCommand& command);

}} // namespace Slic3r::Automation
