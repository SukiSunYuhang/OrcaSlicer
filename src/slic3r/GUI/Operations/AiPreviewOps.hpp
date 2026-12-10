#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {
class DynamicPrintConfig;
class ModelObject;
}

namespace Slic3r::AIPrintAssistant {
class LivePreview;
enum class Scope;
struct Context;
struct ImageInput;
}

namespace Slic3r { namespace GUI {
class Plater;
}} // namespace Slic3r::GUI

namespace Slic3r { namespace GUI { namespace Ops {

struct PreviewStatusSnapshot
{
    std::string state = "none"; // "none" | "pending" | "applied" | "changed_manually"
    std::size_t steps = 0;
    bool        can_apply   = false;
    bool        can_dismiss = false;
    bool        can_revert  = false;
    std::string changed_by;
};

// Shared LivePreview transaction manager owned by Plater and consumed by both
// AIPrintAssistantPanel and MCP preview_* / mutating tools. Must be called on the UI thread.
class AiPreviewSession
{
public:
    using Listener = std::function<void(bool externally_ended, bool was_pending, const std::string& changed_by)>;

    AiPreviewSession();
    ~AiPreviewSession();

    AiPreviewSession(const AiPreviewSession&)            = delete;
    AiPreviewSession& operator=(const AiPreviewSession&) = delete;

    void set_listener(Listener listener);

    bool        has_preview() const { return m_preview != nullptr; }
    bool        pending() const;
    std::size_t steps() const;

    PreviewStatusSnapshot status(Plater& plater);

    void begin_or_continue(Plater& plater);
    void record_step(Plater& plater);
    bool accept(Plater& plater);
    bool restore(Plater& plater, bool* was_pending_out = nullptr);
    void reset();

    bool invalidate_if_externally_edited(Plater& plater, const std::string& reason);

    bool project_edited() const { return m_project_edited; }
    void clear_edited_flag() { m_project_edited = false; m_changed_by.clear(); }
    bool consume_edited_flag();

private:
    void notify_changed(bool externally_ended, bool was_pending, const std::string& changed_by = {});

    std::unique_ptr<AIPrintAssistant::LivePreview> m_preview;
    bool                                           m_project_edited = false;
    std::string                                    m_changed_by;
    Listener                                       m_listener;
};

AIPrintAssistant::Context ai_capture_print_context(Plater&                                         plater,
                                                   AIPrintAssistant::Scope                         scope,
                                                   const std::string&                              object_id,
                                                   bool                                            inspect,
                                                   const std::vector<AIPrintAssistant::ImageInput>& images     = {},
                                                   ModelObject**                                   object_out = nullptr);
void ai_commit_object_settings(Plater& plater, ModelObject& object, DynamicPrintConfig config, const std::string& description);
void ai_commit_preset_settings(Plater& plater, AIPrintAssistant::Scope scope, DynamicPrintConfig config);

}}} // namespace Slic3r::GUI::Ops
