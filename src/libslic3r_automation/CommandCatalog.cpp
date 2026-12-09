#include "CommandCatalog.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <utility>

namespace Slic3r { namespace Automation {

namespace {

std::string to_lower_ascii(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

std::size_t edit_distance(const std::string& a, const std::string& b)
{
    const std::size_t n = a.size();
    const std::size_t m = b.size();
    std::vector<std::size_t> prev(m + 1), curr(m + 1);
    for (std::size_t j = 0; j <= m; ++j)
        prev[j] = j;
    for (std::size_t i = 1; i <= n; ++i) {
        curr[0] = i;
        for (std::size_t j = 1; j <= m; ++j) {
            const std::size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
        }
        prev.swap(curr);
    }
    return prev[m];
}

const char* guard_name(CommandGuard guard)
{
    switch (guard) {
    case CommandGuard::Inspect: return "inspect";
    case CommandGuard::Recover: return "recover";
    case CommandGuard::Mutate: return "mutate";
    }
    return "mutate";
}

} // namespace

void CommandCatalog::add(NativeCommand command)
{
    if (m_sealed)
        throw std::logic_error("CommandCatalog is sealed");
    if (command.key.empty())
        throw std::invalid_argument("NativeCommand key cannot be empty");
    if (m_index.count(command.key) != 0)
        throw std::invalid_argument("Duplicate NativeCommand key: " + command.key);
    m_index.emplace(command.key, m_commands.size());
    m_commands.push_back(std::move(command));
}

void CommandCatalog::add_source(std::unique_ptr<CommandSource> source)
{
    if (m_sealed)
        throw std::logic_error("CommandCatalog is sealed");
    if (source != nullptr)
        m_sources.push_back(std::move(source));
}

void CommandCatalog::seal()
{
    m_sealed = true;
}

const NativeCommand* CommandCatalog::find(const std::string& key) const
{
    const auto it = m_index.find(key);
    if (it == m_index.end())
        return nullptr;
    return &m_commands[it->second];
}

std::shared_ptr<const NativeCommand> CommandCatalog::lookup(const std::string& key) const
{
    if (const NativeCommand* cmd = find(key)) {
        // Aliasing shared_ptr: caller must not outlive the catalog (true for process-wide catalog).
        return std::shared_ptr<const NativeCommand>(std::shared_ptr<void>{}, cmd);
    }
    for (const auto& source : m_sources) {
        if (auto cmd = source->find(key))
            return cmd;
    }
    return nullptr;
}

std::vector<std::shared_ptr<const NativeCommand>> CommandCatalog::source_commands() const
{
    std::vector<std::shared_ptr<const NativeCommand>> out;
    for (const auto& source : m_sources) {
        auto items = source->list();
        out.insert(out.end(), std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
    }
    return out;
}

std::vector<std::string> CommandCatalog::similar(const std::string& key, std::size_t limit) const
{
    if (limit == 0 || key.empty())
        return {};

    const std::string lower_key = to_lower_ascii(key);
    const std::size_t max_dist  = std::max<std::size_t>(3, key.size() / 2);

    struct Candidate
    {
        bool        contains = false;
        std::size_t dist     = 0;
        std::string key;
    };
    std::vector<Candidate> candidates;

    auto consider = [&](const std::string& candidate_key) {
        const std::string lower_cand = to_lower_ascii(candidate_key);
        const bool        contains   = lower_cand.find(lower_key) != std::string::npos;
        const std::size_t dist       = edit_distance(lower_key, lower_cand);
        if (contains || dist <= max_dist)
            candidates.push_back({contains, dist, candidate_key});
    };

    for (const NativeCommand& cmd : m_commands)
        consider(cmd.key);
    for (const auto& cmd : source_commands()) {
        if (cmd)
            consider(cmd->key);
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate& lhs, const Candidate& rhs) {
        if (lhs.contains != rhs.contains)
            return lhs.contains > rhs.contains;
        if (lhs.dist != rhs.dist)
            return lhs.dist < rhs.dist;
        return lhs.key < rhs.key;
    });

    std::vector<std::string> out;
    for (const Candidate& c : candidates) {
        if (std::find(out.begin(), out.end(), c.key) == out.end()) {
            out.push_back(c.key);
            if (out.size() >= limit)
                break;
        }
    }
    return out;
}

std::string CommandCatalog::unknown_command(const std::string& key, bool suggest) const
{
    std::string msg = "Unknown tool: " + key;
    if (suggest) {
        const std::vector<std::string> close = similar(key);
        if (!close.empty()) {
            msg += ". Did you mean: ";
            for (std::size_t i = 0; i < close.size(); ++i) {
                if (i > 0)
                    msg += ", ";
                msg += close[i];
            }
            msg += "?";
        }
    }
    return msg;
}

nlohmann::json command_reference(const NativeCommand& command)
{
    nlohmann::json j{
        {"key", command.key},
        {"title", command.title},
        {"group", command.group},
        {"description", command.description},
        {"input_schema", command.input_schema},
        {"listed", command.listed},
        {"read_only", command.read_only},
        {"destructive", command.destructive},
        {"idempotent", command.idempotent},
        {"open_world", command.open_world},
        {"guard", guard_name(command.guard)},
    };
    if (!command.examples.is_null())
        j["examples"] = command.examples;
    return j;
}

}} // namespace Slic3r::Automation
