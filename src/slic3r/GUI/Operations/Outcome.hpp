#pragma once

#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <wx/string.h>

namespace Slic3r { namespace GUI { namespace Ops {

// Precondition: caller can fix input or state and retry.
// Busy: another exclusive operation owns the resource.
// Failed: attempted and failed at runtime.
enum class RefusalKind { Precondition, Busy, Failed };

struct Refusal
{
    RefusalKind              kind = RefusalKind::Precondition;
    const char*              code = "";
    std::string              msgid;
    std::vector<std::string> args;
    std::vector<std::string> names;

    wxString    translated() const;
    std::string english() const;
};

template<class T> class Outcome
{
public:
    Outcome(T value) : m_state(std::in_place_index<0>, std::move(value)) {}
    Outcome(Refusal why) : m_state(std::in_place_index<1>, std::move(why)) {}

    explicit operator bool() const { return m_state.index() == 0; }
    const T&       value() const { return std::get<0>(m_state); }
    T&             value() { return std::get<0>(m_state); }
    const Refusal& refusal() const { return std::get<1>(m_state); }

private:
    std::variant<T, Refusal> m_state;
};

struct Done
{};

enum class Prompts { Ask, Skip };

std::vector<std::string> closest_names(std::vector<std::string> candidates, const std::string& name);

}}} // namespace Slic3r::GUI::Ops
