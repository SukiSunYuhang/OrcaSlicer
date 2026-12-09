#pragma once

#include "CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace Automation {

struct GuardState
{
    bool                     modal_open = false;
    nlohmann::json           dialogs    = nlohmann::json::array();
    std::vector<std::string> modal_titles;
    bool                     worker_busy = false;
};

class UiDispatcher
{
public:
    virtual ~UiDispatcher() = default;
    virtual void       post(std::function<void()> fn) = 0;
    virtual bool       is_ui_thread() const           = 0;
    virtual bool       is_closing() const             = 0;
    virtual GuardState guard_state() const            = 0;
};

class UiInvoker
{
public:
    explicit UiInvoker(UiDispatcher& dispatcher, std::chrono::milliseconds timeout = std::chrono::seconds(10));

    void run_ui(CommandGuard guard, std::function<void()> fn);
    void shutdown();
    bool stopping() const { return m_stopping.load(); }

private:
    UiDispatcher&             m_dispatcher;
    std::chrono::milliseconds m_timeout;
    std::atomic<bool>         m_stopping{false};
};

}} // namespace Slic3r::Automation
