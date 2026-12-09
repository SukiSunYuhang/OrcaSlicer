#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace Automation {

enum class CommandGuard
{
    Inspect,
    Recover,
    Mutate
};

struct ImageContent
{
    std::string mime_type;
    std::string base64_data;
};

struct ToolResult
{
    bool                      is_error = false;
    std::string               message;
    nlohmann::json            data = nlohmann::json::object();
    std::vector<ImageContent> images;

    static ToolResult ok(nlohmann::json data = nlohmann::json::object(), std::string message = {})
    {
        ToolResult r;
        r.is_error = false;
        r.message  = std::move(message);
        r.data     = data.is_null() ? nlohmann::json::object() : std::move(data);
        return r;
    }

    static ToolResult ok_with_image(nlohmann::json data, std::string mime_type, std::string base64_data, std::string message = {})
    {
        ToolResult r = ok(std::move(data), std::move(message));
        if (!base64_data.empty())
            r.images.push_back(ImageContent{mime_type.empty() ? std::string("image/png") : std::move(mime_type), std::move(base64_data)});
        return r;
    }

    static ToolResult error(std::string message, nlohmann::json data = nlohmann::json::object())
    {
        ToolResult r;
        r.is_error = true;
        r.message  = std::move(message);
        r.data     = data.is_null() ? nlohmann::json::object() : std::move(data);
        return r;
    }
};

struct ToolFailure : std::runtime_error
{
    nlohmann::json details;

    explicit ToolFailure(std::string message, nlohmann::json details = nlohmann::json::object())
        : std::runtime_error(std::move(message))
        , details(details.is_null() ? nlohmann::json::object() : std::move(details))
    {}
};

struct CallOrigin
{
    std::string    source;
    std::string    client;
    nlohmann::json request;
};

class UiInvoker;
class JobRegistry;

struct ToolContext
{
    UiInvoker&            ui;
    JobRegistry*          jobs = nullptr;
    std::string           job_id;
    std::function<bool()> cancelled;

    void run_ui(CommandGuard guard, std::function<void()> fn) const;
    bool is_cancelled() const;
};

using CommandFn = std::function<ToolResult(const nlohmann::json& args, ToolContext& ctx)>;

class ToolCaller
{
public:
    virtual ~ToolCaller() = default;
    virtual ToolResult call(const std::string& tool, const nlohmann::json& args, const CallOrigin& origin) = 0;
};

}} // namespace Slic3r::Automation
