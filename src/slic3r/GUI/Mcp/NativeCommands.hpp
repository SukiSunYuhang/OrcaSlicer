#pragma once

#include "libslic3r_automation/CommandCatalog.hpp"

namespace Slic3r { namespace GUI { namespace Mcp {

class NativeCommands
{
public:
    static const Automation::CommandCatalog& instance();
};

}}} // namespace Slic3r::GUI::Mcp
