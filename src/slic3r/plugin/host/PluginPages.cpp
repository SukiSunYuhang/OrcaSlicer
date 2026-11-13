#include "PluginPages.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/pluginTypes/pages/PagesPluginCapability.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <wx/sizer.h>
#include <wx/webview.h>

namespace Slic3r {
namespace {

constexpr char PLUGIN_PAGE_BRIDGE_JS[] = R"JS(
(function () {
  if (window.top !== window.self) return;
  if (window.orca) return;
  var handlers = [];
  function deliver(payload, attempts) {
    try {
      if (window.wx && typeof window.wx.postMessage === 'function') {
        window.wx.postMessage(payload);
        return;
      }
    } catch (e) {}
    if (attempts < 100)
      window.setTimeout(function () { deliver(payload, attempts + 1); }, 25);
  }
  function send(data) {
    deliver(JSON.stringify({
      channel: 'orca', kind: 'message', data: (data === undefined ? null : data)
    }), 0);
  }
  window.orca = {
    postMessage: function (data) { send(data); },
    onMessage: function (callback) {
      if (typeof callback === 'function') handlers.push(callback);
    }
  };
  window.__orcaDispatch = function (payload) {
    var data = payload ? payload.data : null;
    for (var i = 0; i < handlers.length; i++) {
      try { handlers[i](data); } catch (e) {}
    }
  };
})();
)JS";

} // namespace

class PluginPage : public wxPanel
{
public:
    PluginPage(wxWindow* parent, std::shared_ptr<PagesPluginCapability> capability, const std::string& html)
        : wxPanel(parent, wxID_ANY)
        , m_cap(std::move(capability))
        , m_html(html)
        , m_lifetime(std::make_shared<std::atomic<PluginPage*>>(this))
    {
        // Stay hidden until the notebook selects this tab. Creating the WebView while this
        // panel is shown parents a native window over Home / Prepare and the tab indices
        // look like they open the wrong page.
        Hide();
        SetBackgroundColour(*wxWHITE);
        Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
            event.Skip();
            if (event.IsShown())
                ensure_browser();
        });

        const std::shared_ptr<std::atomic<PluginPage*>> lifetime = m_lifetime;
        m_cap->set_message_sender([lifetime](const std::string& message) {
            if (wxTheApp == nullptr)
                return;
            GUI::wxGetApp().CallAfter([lifetime, message] {
                if (PluginPage* page = lifetime->load(std::memory_order_acquire))
                    page->push_message(message);
            });
        });
    }

    ~PluginPage() override { detach_capability(); }

    void detach_capability()
    {
        if (m_lifetime)
            m_lifetime->store(nullptr, std::memory_order_release);
        if (m_cap)
            m_cap->clear_message_sender();
        m_cap.reset();
    }

private:
    void on_new_window(wxWebViewEvent& event)
    {
        const wxString url = event.GetURL();
        if (!url.empty() && m_browser != nullptr)
            m_browser->LoadURL(url);
        event.Veto();
    }

    void on_script_message(wxWebViewEvent& event)
    {
        if (!m_cap)
            return;
        const nlohmann::json payload = nlohmann::json::parse(GUI::into_u8(event.GetString()), nullptr, false);
        if (payload.is_discarded() || !payload.is_object())
            return;
        if (payload.value("channel", "") != "orca" || payload.value("kind", "") != "message")
            return;
        if (!payload.contains("data"))
            return;

        try {
            m_cap->on_message(payload["data"].dump());
        } catch (const std::exception& error) {
            BOOST_LOG_TRIVIAL(error) << "Plugin page message handler failed for '" << m_cap->name() << "': " << error.what();
        } catch (...) {
            BOOST_LOG_TRIVIAL(error) << "Plugin page message handler failed for '" << m_cap->name() << "'";
        }
    }

    void ensure_browser()
    {
        if (m_browser != nullptr || m_html.empty())
            return;
        m_browser = WebView::CreateWebView(this, wxEmptyString);
        if (m_browser == nullptr)
            return;
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(m_browser, 1, wxEXPAND);
        SetSizer(sizer);
        Layout();
        m_browser->AddUserScript(wxString::FromUTF8(PLUGIN_PAGE_BRIDGE_JS));
        m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PluginPage::on_script_message, this);
        m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, &PluginPage::on_new_window, this);
        // Edge creates the controller asynchronously. SetPage before that is ignored,
        // so the tab stays blank. about:blank is queued and fires LOADED once the
        // controller exists; the real document is loaded from that callback.
        m_browser->Bind(wxEVT_WEBVIEW_LOADED, [this](wxWebViewEvent&) { show_html(); });
        m_browser->LoadURL("about:blank");
    }

    void show_html()
    {
        if (m_page_set || m_browser == nullptr || m_browser->GetNativeBackend() == nullptr)
            return;
        m_page_set = true;

        std::string document = m_html;
        const std::string bridge = std::string("<script>") + PLUGIN_PAGE_BRIDGE_JS + "</script>";
        const auto head = document.find("<head>");
        if (head != std::string::npos)
            document.insert(head + 6, bridge);
        else
            document.insert(0, bridge);
        m_browser->SetPage(wxString::FromUTF8(document), wxString("about:blank"));
    }

    void push_message(const std::string& message)
    {
        if (m_browser == nullptr)
            return;
        const std::string data = nlohmann::json::accept(message) ? message
                                                                  : nlohmann::json(message).dump();
        WebView::RunScript(m_browser, wxString::FromUTF8("window.__orcaDispatch({data: " + data + "});"));
    }

    std::shared_ptr<PagesPluginCapability> m_cap;
    std::string m_html;
    std::shared_ptr<std::atomic<PluginPage*>> m_lifetime;
    wxWebView* m_browser{ nullptr };
    bool m_page_set{ false };
};

namespace {

bool window_is_open()
{
    return wxTheApp != nullptr && !GUI::wxGetApp().is_closing() && GUI::wxGetApp().mainframe != nullptr;
}

} // namespace

PluginPages::PluginPages() = default;

PluginPages::~PluginPages()
{
    m_alive->store(false, std::memory_order_release);
    for (auto& entry : m_pages) {
        if (entry.second != nullptr)
            entry.second->detach_capability();
    }
    m_pages.clear();
}

void PluginPages::initialize(Notebook* parent)
{
    m_parent = parent;
    if (m_parent == nullptr)
        return;

    const std::shared_ptr<std::atomic<bool>> alive = m_alive;
    PluginManager& manager = PluginManager::instance();
    manager.subscribe_on_load_callback([this, alive](const std::string& plugin_key) {
        if (alive->load(std::memory_order_acquire))
            on_plugin_loaded(plugin_key);
    });
    manager.subscribe_on_unload_callback([this, alive](const std::string& plugin_key) {
        if (alive->load(std::memory_order_acquire))
            on_plugin_unloaded(plugin_key);
    });
    manager.subscribe_on_capability_load_callback([this, alive](const PluginCapabilityId& id) {
        if (alive->load(std::memory_order_acquire) && id.type == PluginCapabilityType::Pages)
            on_capability_loaded(id);
    });
    manager.subscribe_on_capability_unload_callback([this, alive](const PluginCapabilityId& id) {
        if (alive->load(std::memory_order_acquire) && id.type == PluginCapabilityType::Pages)
            on_capability_unloaded(id);
    });

    for (const auto& capability : manager.get_plugin_capabilities("", PluginCapabilityType::Pages)) {
        if (capability && capability->is_enabled())
            add_page(capability->identity());
    }
}

void PluginPages::on_plugin_loaded(const std::string& plugin_key)
{
    if (!window_is_open())
        return;
    for (const auto& capability : PluginManager::instance().get_plugin_capabilities(plugin_key, PluginCapabilityType::Pages)) {
        if (capability && capability->is_enabled())
            add_page(capability->identity());
    }
}

void PluginPages::on_plugin_unloaded(const std::string& plugin_key)
{
    std::vector<PluginCapabilityId> ids;
    for (const auto& entry : m_pages) {
        if (entry.first.plugin_key == plugin_key)
            ids.push_back(entry.first);
    }
    for (const PluginCapabilityId& id : ids)
        remove_page(id);
}

void PluginPages::on_capability_loaded(const PluginCapabilityId& id)
{
    if (window_is_open())
        add_page(id);
}

void PluginPages::on_capability_unloaded(const PluginCapabilityId& id)
{
    remove_page(id);
}

bool PluginPages::add_page(const PluginCapabilityId& id)
{
    if (m_parent == nullptr || m_pages.find(id) != m_pages.end())
        return false;

    auto capability = std::dynamic_pointer_cast<PagesPluginCapability>(
        PluginManager::instance().get_plugin_capability(id, /*only_enabled=*/true));
    if (!capability)
        return false;

    std::string html;
    try {
        html = capability->get_ui();
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "Failed to load plugin page '" << id.name << "': " << error.what();
        return false;
    } catch (...) {
        BOOST_LOG_TRIVIAL(error) << "Failed to load plugin page '" << id.name << "'";
        return false;
    }
    if (html.empty())
        return false;

    auto* page = new PluginPage(m_parent, std::move(capability), html);
    m_parent->AddPage(page, wxString::FromUTF8(id.name), "", "", false);
    page->Hide();
    m_pages.emplace(id, page);
    rebase_tabs();
    return true;
}

void PluginPages::rebase_tabs()
{
    if (m_parent == nullptr || m_pages.empty())
        return;

    struct Slot {
        PluginCapabilityId id;
        PluginPage* page;
        int index;
    };
    std::vector<Slot> slots;
    const int count = static_cast<int>(m_parent->GetPageCount());
    for (const auto& entry : m_pages) {
        if (entry.second == nullptr)
            continue;
        const int index = m_parent->FindPage(entry.second);
        if (index == wxNOT_FOUND)
            continue;
        slots.push_back(Slot{entry.first, entry.second, index});
    }
    if (slots.empty())
        return;

    std::sort(slots.begin(), slots.end(), [](const Slot& a, const Slot& b) { return a.index < b.index; });
    bool trailing = true;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].index != count - static_cast<int>(slots.size()) + static_cast<int>(i)) {
            trailing = false;
            break;
        }
    }
    if (trailing)
        return;

    wxWindow* current = m_parent->GetCurrentPage();
    for (auto it = slots.rbegin(); it != slots.rend(); ++it)
        m_parent->RemovePage(static_cast<size_t>(it->index));
    for (const Slot& slot : slots) {
        m_parent->AddPage(slot.page, wxString::FromUTF8(slot.id.name), "", "", false);
        slot.page->Hide();
    }

    if (current == nullptr)
        return;
    const int current_index = m_parent->GetSelection();
    if (current_index != wxNOT_FOUND && m_parent->GetPage(static_cast<size_t>(current_index)) == current)
        return;
    const int restore = m_parent->FindPage(current);
    if (restore != wxNOT_FOUND)
        m_parent->SetSelection(static_cast<size_t>(restore));
}

void PluginPages::remove_page(const PluginCapabilityId& id)
{
    const auto it = m_pages.find(id);
    if (it == m_pages.end())
        return;

    PluginPage* page = it->second;
    m_pages.erase(it);
    if (page == nullptr)
        return;

    page->detach_capability();
    if (m_parent != nullptr) {
        const int index = m_parent->FindPage(page);
        if (index != wxNOT_FOUND)
            m_parent->RemovePage(static_cast<size_t>(index));
    }
    page->Destroy();
}

} // namespace Slic3r
