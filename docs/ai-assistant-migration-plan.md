# Snapmaker_Orca AI 助手移植实施计划（分层解耦与渐进插件化）

> **适用范围**：将 [`ratdouxdoux/OrcaSlicer` (`feature/ai-print-assistant`, `f635eab`)](https://github.com/ratdouxdoux/OrcaSlicer/tree/feature/ai-print-assistant) 中的内置 **AI 打印助手（AI Print Assistant）** 移植至 `Snapmaker_Orca`（当前仓库 `c:\gitlab\plugin`）。本文档主干严格采用**“分层解耦 + 渐进插件化（方案 C）”**单一路线落地实施；其他未采纳或归档对比的 UI 形态已统一抽离至文末 [第 7 节](#7-附录其他备选-ui-方案说明与对比归档)。

> [!NOTE]
> **核心架构定调与当前实施状态（方案 C 全闭环 + Option B 内置助手 100% 切换至 MCP 目录与 `McpCore::call`）**
> 1. **不新增 `MainFrame::m_workspace_sizer`**：已直接复用 [Plater.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.hpp#L469-L474) 与 [Plater.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.cpp) 中已有的 `wxAuiManager` 停靠框架（`Plater::add_dock_pane(..., destroy_on_close=false, caption_visible=false)`），仅保留单层原生头部并在关闭隐藏时保活对话上下文。
> 2. **Option B 已落地 + 消费端策略隔离（Zero-Core-Leak）**：`libslic3r_automation`（`CommandCatalog` / `NativeCommand` / `McpCore`）对全部消费端保持 100% 中立（全量 **136 工具**：含上游同步 Wave 1–3 新增 27 个非 CAD 工具）；内置 AI 助手在消费端通过 `AiAssistantToolPolicy`（`AIPrintAssistantDialog.cpp`）实施严格白名单 + 屏蔽表 + 硬执行边界——对 LLM 开放与上游 AI 助手全量对齐的 **28 个核心原生 MCP 工具**（含 `gizmo_open` / `plater_native_action` / `preview_status`；本机存在 `openscad.exe` 时额外动态放开 `model_generate_openscad` / `model_get_source`，且生成模型自动进入 `AiPreviewSession` 供用户 Apply/Dismiss），并硬屏蔽 `tool_list` / `tool_describe` / `tool_call` / `undo` / `redo` / `preview_apply` / `preview_dismiss` / `preview_revert`（保留“仅用户可提交/放弃预览”的人机决策边界）以及默认隔离 **98 个**外部/通用工具与外部插件命令（`include_plugin_tools = false`），统一经 `runtime->core().call(..., {"ai_assistant", "builtin"})` 执行并写入 **Agent Activity**（`ActivityLog` + `McpJournal`）。
> 3. **单测与目录校验基线**：
>    - `mcp_catalog_tests.exe`（**1617 断言 / 6 用例**）直接校验 **136 个原生工具 / 14 大分组** 与 `MkvWriter` 零差异并同步生成 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)（外部 MCP / 插件 `Mutate` 经 `McpCore::set_mutate_observer` 实时触发 `AiPreviewSession` 进入 `"Changed manually"`）；
>    - CTest `plugin_audit` / `plugin_mcp` / `automation:` / `automation_gui:` / `ai_assistant:` 回归共 **144/144 真实测试用例通过**（含 `ai_assistant:` **121/121**、`plugin_audit` **6/6**、`plugin_mcp` **2/2**、`automation:` **9/9**、`automation_gui:` **6/6**；注：`#48` 系 Catch2 发现阶段误将 `StaticPrintConfigs` 静态初始化日志行识别为用例名所致）。

---

## 1. 背景与基线核查

### 1.1 上游 AI 助手核心能力（`feature/ai-print-assistant`, `f635eab`）

上游分支是一套面向 FFF 切片工作流的闭环助手系统：

- **14 个助手专用工具**：
  - 模型感知与建模：`get_model_context`、`list_model_tools`、`propose_model_operation`（M01–M21 变换/布尔/裁剪/文字雕刻/混合挤出/特征修改器等）、`get_model_features`（切片前后台几何特征检测）、`generate_model`（OpenSCAD 沙箱生成）、`get_model_source`；
  - 参数读取与编辑：`request_edit_scope`、`get_print_context`、`search_settings`、`propose_settings`（含 18 项 `keep_default` 及打印机设置保护）；
  - 切片与知识库：`get_slice_context`（Z 高度带刀路分析）、`read_gcode`（有界 G-code 摘要读取）、`slice_plate`、`search_knowledge`（检索 `snapmaker_knowledge.json`）。
- **累积实时预览事务（Live Preview）**：
  - 配置与模型修改先在副本上校验并在工作区即时生效展示，支持多轮连续修改后通过 **Apply changes** 统一确认、**Dismiss** 一键恢复检查点，或 **Revert** 回退到上一个预览检查点；若期间用户在界面或外部手动改动了项目，状态平滑切换为 `"Changed manually"` 并停止接管。

### 1.2 本地仓库依赖核查结论

对 `c:\gitlab\plugin` 完成头文件、构建配置与运行时基线检查后，确认具备直接移植条件：

| 检查维度 | 实测现状 (`c:\gitlab\plugin`) | 结论 |
| --- | --- | --- |
| **第三方 C++ 依赖** | 已有 Boost 1.84、`nlohmann::json`、`tbb`、`cereal`、OpenSSL、libcurl、Catch2 v3 | **无需新增任何第三方 C++ 库** |
| **内部算法与弹窗头文件** | 已验证全部依赖存在：`MixedFilament.hpp`、`FilamentGroupDialog.hpp`、`FlowTypeHelper.hpp`、`MixedColorMatchHelpers.hpp`、`MixedFilamentDialog.hpp`、`CutUtils.hpp`、`Emboss.hpp`、`MeshBoolean.hpp`、`QuadricEdgeCollapse.hpp`、`AABBMesh.hpp`、`BridgeDetector.hpp`、`Measure.hpp`、`SeamPlacer.hpp` | **100% 同源可用** |
| **系统凭据存储** | `deps/build/OrcaSlicer_dep/` 下各平台 `wx/setup.h` 均已开启 `#define wxUSE_SECRETSTORE 1` | **可直接复用 `wxSecretStore`** |
| **MCP 与插件共享底座** | 已落地 **136 个原生 MCP 工具（14 组：112 个上游非 CAD 工具 + 24 个 AI/模型补差能力）**、[mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)、`GUI/Operations/` 共享操作层（含 `AiPreviewSession`）、`ScreenCapture_win`、`MkvWriter`、`ModalTracker` 与 `PluginOperations` / `PluginHostTools`（双向注入 AI 对话） | **已全量打通并双向融合**（参见 [mcp-migration-plan.md](file:///c:/gitlab/plugin/docs/mcp-migration-plan.md)） |
| **侧边栏停靠与插件 UI 基建** | 已存在 `Plater::add_dock_pane`（`wxAuiManager`）及插件封装 `orca.host.ui.create_dock_panel`（[PluginHostUi.cpp](file:///c:/gitlab/plugin/src/slic3r/plugin/host/PluginHostUi.cpp)，参考样例 [codex_dock.py](file:///c:/gitlab/plugin/resources/plugins/codex_dock/codex_dock.py)）；**已完成与 `SLIC3R_WIDGET_INSPECTOR` 的解耦** | **全平台默认可用，无需自建 `m_workspace_sizer`** |

---

## 2. 侧边栏复用方案：复用 `Plater::add_dock_pane`，不新增 `MainFrame::m_workspace_sizer`

上游为挂载 `m_ai_assistant` 在 `MainFrame.cpp` 额外引入了包裹 `m_main_sizer` 的水平布局器 `m_workspace_sizer` 并手写拖拽分割条。本仓**放弃该做法，直接复用已有通用停靠容器**。

### 2.1 既有停靠基建能力盘点

[Plater.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.hpp#L469-L474) 与 [Plater.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.cpp#L11590-L11650) 已在 `m_aui_mgr`（`wxAuiManager`）之上完整提供：

- `Plater::add_dock_pane(window, name, caption, dock, size, on_close)`：支持 `"left"` / `"right"` / `"bottom"` / `"float"` 四种停靠位，自动调用 `track_docked_size(window)` 实现边框拖拽调节宽度，并通过 `AppConfig::get("window_layout")` 自动持久化/恢复面板尺寸与停靠位置；
- `Plater::show_dock_pane(window, show)` & `dock_pane_visible(...)`：自动随 `Prepare` / `Preview` 工作区页签切换显隐（浮动窗口保持独立），与既有参数侧边栏及插件停靠面板天然共存、互不遮挡；
- `Plater::remove_dock_pane(window)`：安全解绑 `wxAuiManager` 并清理生命周期。

### 2.2 极简改造点（仅约 10 行增量）

当前 [Plater.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.cpp#L11600) 第 11600 行在注册窗格时固定写入了 `info.DestroyOnClose(true)`（适配一次性关闭即销毁的常规插件窗口）。AI 助手关闭按钮的预期语义是**“隐藏面板并中断当前请求，但保留内存对话历史以便再次点开继续”**。因此仅需做一处向后兼容的小改动：

- 为 `Plater::add_dock_pane`（及 `Plater::priv::add_dock_pane`）末尾增加默认参数 `bool destroy_on_close = true`：
  - 既有插件调用方行为 **100% 不变**；
  - AI 助手调用时传入 `destroy_on_close = false`（并在关闭/停靠隐藏回调中调用 `suspend_ai_print_assistant()`），关闭按钮仅隐藏窗格并保留面板实例与对话上下文。

---

## 3. 目标架构：分层解耦与渐进插件化

### 3.1 核心分层设计

```mermaid
flowchart TD
    Core["核心层 (C++ wx-free & Operations)<br/>AIPrintAssistant / AIModelTools / AIModelFeatures<br/>AISliceTools / AIKnowledgeBase / AIOpenSCAD / Http::post_external"]
    Bridge["统一能力暴露层<br/>CommandCatalog (MCP) + LivePreview Checkpoint + Credential Vault"]
    DockMgr["统一侧边栏容器<br/>Plater::add_dock_pane (destroy_on_close=false 支持)"]
    UI_Native["阶段 2 主线: 原生 UI 面板<br/>AIPrintAssistantPanel (快速复用上线, 0 额外进程内存)"]
    UI_Plugin["阶段 3+ 插件化扩展: WebView 侧边栏<br/>HostDockPanel (codex_dock 模式 / 富文本流式扩展)"]

    Core --> Bridge
    Bridge --> UI_Native
    Bridge --> UI_Plugin
    UI_Native --> DockMgr
    UI_Plugin --> DockMgr
```

- **核心原则**：**14 项 AI 助手工具逻辑、Live Preview 检查点事务、凭据保险库与 `Http::post_external` 全部沉淀在 C++ 层**，并通过 `CommandCatalog` / `orca.host.tools` 统一对外暴露，实现**“底座零重复、前端可渐进插件化演进”**。

### 3.2 插件底座解耦与 WebView 侧边栏演进契约（`codex_dock` 模式）

1. **`PluginHostUi` 编译门控已先行解除**：
   - 历史上提交 `c2d0b68f0f` 将调试入口 `Host API Browser` 写在同一文件内，导致整个 `PluginHostUi` 被顺手挂入默认 `OFF` 且限 `WIN32` 的 `SLIC3R_WIDGET_INSPECTOR` 开关；现已在 [src/slic3r/CMakeLists.txt](file:///c:/gitlab/plugin/src/slic3r/CMakeLists.txt)、[PluginHostUi.hpp](file:///c:/gitlab/plugin/src/slic3r/plugin/host/PluginHostUi.hpp) 与 [PluginHostUi.cpp](file:///c:/gitlab/plugin/src/slic3r/plugin/host/PluginHostUi.cpp) 中完成拆包，**正式插件侧边栏 UI API（`orca.host.ui.create_dock_panel`）现已全平台默认编入**，仅 `WidgetInspector` 与 `open_host_api_browser()` 保留在 `ORCA_WIDGET_INSPECTOR` 下。
2. **阶段 3+ 开放 WebView 侧边栏插件形态时的 P01–P08 覆盖度与 5 项轻量宿主契约**：
   - 借助 `orca.host.ui.create_dock_panel(..., dock="right")`（参考样例 [codex_dock.py](file:///c:/gitlab/plugin/resources/plugins/codex_dock/codex_dock.py)），WebView 侧边栏可直接覆盖流式富文本/代码高亮、折叠 Activity 抽屉、图片附件（含调用 `window_screenshot` 一键截 3D 视口）、Provider 选择与开发者诊断导入导出（约 85% 交互）；
   - 要达成 **100% 覆盖上游 P01–P08 所有交互细节**，仅需在阶段 3 补齐以下 **5 项轻量 C++ 宿主触点** 并验收 macOS（`WKWebView`）/ Linux（`WebKitGTK`）兼容：

| 宿主扩展触点 | 对应上游交互（P01–P08） | 说明 |
| --- | --- | --- |
| **① 3D 画布右边缘呼出页签** | P01 入口页签 | 保留 `GLCanvas3D::_render_ai_assistant_tab()`，点击后唤醒/显示当前启用的 AI 侧边栏面板或插件窗格 |
| **② 停靠面板隐藏保活** | P01 关闭保留会话 | `add_dock_pane` / `create_dock_panel` 支持 `destroy_on_close=false`，关闭时隐藏而非销毁 `HostDockPanel` 实例 |
| **③ 手动编辑失效事件推送** | P07 `"Changed manually"` | 用户在 3D 视图或外部 MCP 手动修改时，宿主主动向面板推送失效事件以撤销 Apply/Dismiss 状态 |
| **④ 凭据与外网请求宿主托管** | P04–P05 安全边界 | API Key 统一由 C++ `wxSecretStore` 存取、外部大模型 HTTP 经 `Http::post_external()` 发送（不将明文 Key 注入 JS，也不令官方内置助手高频触发 `PluginAuditManager` 拦截弹窗） |
| **⑤ 明暗主题广播** | P01 视觉一致性 | 主窗体切换 Dark/Light 主题时向打开中的 `HostDockPanel` 广播 `theme_changed` 消息 |

### 3.3 消费端 MCP 工具隔离方案（Zero-Core-Leak：白名单 + 硬屏蔽）

随着 `CommandCatalog` 扩展到 **136 个原生工具**（Wave 1–3 已补齐上游其余 27 个非 CAD 工具）及动态插件工具，若把全量目录直接暴露给内置 AI 助手，既会膨胀 Tool Schema token 与推理耗时，也会引入高危操作和绕过风险；反之，若在底层核心框架为“某一个消费方”加特例分支，又会迫使核心层随后续插件增减频繁改动。因此采用 **“核心层保持中立、消费端自治隔离”** 原则：

1. **核心层零业务耦合（Zero-Core-Leak）**：
   - `libslic3r_automation`（`CommandCatalog` / `NativeCommand` / `McpCore`）对全部消费端保持 100% 中立，始终全量提供 **136 个原生工具**与 `orca.register_operation()` 动态插件工具，绝不引入 `for_ai_assistant` 或按消费方名称硬编码过滤；上游同步不会破坏或改变内置 AI 助手原有工具视野。
2. **消费端业务层双层自治隔离**：
   - **内置 C++ AI 助手**：在 [AIPrintAssistantDialog.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/AIPrintAssistantDialog.cpp#L135-L195) 定义 `AiAssistantToolPolicy`（`allow_tools` / `deny_tools` / `include_plugin_tools = false`），在**暴露层**与**执行层**同时生效：
     - **暴露层（`refresh_mcp_tools()`）**：按 `allow_tools` 白名单构造下发给 LLM 的 `m_mcp_tools`，跳过 `deny_tools` 且忽略插件动态工具；当 `AI::find_openscad()` 非空时才动态追加 `model_generate_openscad` / `model_get_source`（同时 [AIPrintAssistantChat.cpp](file:///c:/gitlab/plugin/src/slic3r/Utils/AIPrintAssistantChat.cpp#L411-L436) 按需拼入 OpenSCAD 系统提示词段落）。
     - **执行层（`dispatch_mcp_tool()`）**：仅允许执行已存在于 `m_mcp_tools` 且未命中 `deny_tools` 的工具，移除直接回查 `NativeCommands` 全量目录的兜底分支，杜绝模型幻觉调用或通过别名绕过白名单。
   - **未来纯 Web / Python 插件**：遵循相同消费端自治范式，在插件自身的 Python / JS 业务层维护允许调用的宿主工具子集或封装入口，通过 `orca.host.tools` 调用，不侵入 `libslic3r_automation`。
3. **内置 AI 助手工具策略分层（`136 = 28 核心 + 2 条件 + 8 硬屏蔽 + 98 默认隔离`）**：

| 策略分层 | 数量 | 具体工具与设计依据 |
| --- | --- | --- |
| **核心白名单（`allow_tools`）** | **28** | 全量对齐上游 AI 助手建模、改参、分析、预览查询与原生交接能力：<br>• 上游 MCP 原生基座（9 个，其中 6 个含 AI 增强）：`settings_list`、`plate_slice`、`object_add_primitive`、`object_transform`、`object_clone`、`object_delete`、`object_rename`、`object_split`、`object_set_filament`<br>• AI 助手扩展工具（19 个）：`ai_context_snapshot`、`settings_propose`、`slice_context_get`、`gcode_read`、`knowledge_search`、`preview_status`、`model_features_detect`、`object_set_part_type`、`object_text`、`object_paint_surface`、`object_boolean`、`object_simplify`、`object_cut`、`object_add_feature_modifier`、`object_set_modifier_settings`、`filament_create_mix`、`filament_match_color`、`gizmo_open`、`plater_native_action` |
| **条件动态白名单** | **2** | 仅在 `AI::find_openscad()` 非空时自动开放：`model_generate_openscad`（内置助手默认 `preview=true`，进入 `AiPreviewSession` 供用户点击 Apply/Dismiss）、`model_get_source` |
| **显式硬屏蔽（`deny_tools`）** | **8** | 在暴露层与执行层双重拒绝，防止越权或破坏事务一致性：<br>• 元调度工具（`tool_list`、`tool_describe`、`tool_call`）：防止模型借由元工具绕过白名单调用全量目录<br>• 预览事务控制（`preview_apply`、`preview_dismiss`、`preview_revert`）：保留“仅用户可点击界面 Apply / Dismiss / Revert”的人机边界（UI 按钮保持对用户可用，不交由 AI 自决）<br>• 历史栈控制（`undo`、`redo`）：防止破坏 `AiPreviewSession` 检查点与手动编辑状态机 |
| **默认未入白名单 + 外部插件屏蔽** | **98 + 插件** | `project_*`、`preset_*`、`printer_*`、`widget_*`、`mouse_gesture`、`menu_invoke`、`webview_*`、`window_*`、`dialog_*`、`calibration_generate_test`、`recording_*`、`plugin_*` 等 **98 个工具**（若全部开放会大幅增加 Tool Schema token 消耗并引入 `settings_set` 绕过 `keep_default` 保护的风险）以及 `include_plugin_tools = false` 的插件动态工具仅对外部 MCP 客户端与插件宿主开放；完整矩阵与筛选见 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html) |

---

## 4. 完整文件清单、宿主改动与 MCP 增补列表

### 4.1 移植新增文件清单

| 层级 | 文件路径 | 职责与备注 |
| --- | --- | --- |
| **`libslic3r` 核心层**<br>（13 个文件，wx 无关） | `src/libslic3r/ai_assistant/AIPrintAssistant.{hpp,cpp}`<br>`src/libslic3r/ai_assistant/AIPrintAssistantCatalog.cpp`<br>`src/libslic3r/ai_assistant/AIModelTools.{hpp,cpp}`<br>`src/libslic3r/ai_assistant/AIModelFeatures.{hpp,cpp}`<br>`src/libslic3r/ai_assistant/AIGeneratedModel.{hpp,cpp}`<br>`src/libslic3r/ai_assistant/AISliceTools.{hpp,cpp}`<br>`src/libslic3r/ai_assistant/AIKnowledgeBase.{hpp,cpp}` | 参数/模型/切片上下文提取、18 项 `keep_default` 与打印机设置保护、M01–M21 操作准备与 `LivePreview`、切片前几何特征检测、OpenSCAD 代码静态安全审计、切片 Z 高度带分析、G-code 有界读取、本地知识库检索 |
| **`slic3r/Utils` 通信与协议**<br>（10 个文件） | `src/slic3r/Utils/AIPrintAssistantProvider.{hpp,cpp}`<br>`src/slic3r/Utils/AIPrintAssistantChat.{hpp,cpp}`<br>`src/slic3r/Utils/AIPrintAssistantCredentials.{hpp,cpp}`<br>`src/slic3r/Utils/AIOpenSCAD.{hpp,cpp}`<br>`src/slic3r/Utils/AIChatMarkdown.{hpp,cpp}` | 6 个 Provider（Snapmaker AI Gateway / OpenRouter / Anthropic / DeepSeek / BigModel / BigModel Coding Plan）、14 工具 Schema、SSE 流式解码、Anthropic Prompt Cache、`wxSecretStore` 密钥存储、OpenSCAD 内存受限子进程沙箱、`wxHtmlWindow` Markdown 转换 |
| **`slic3r/GUI` 适配与面板**<br>（4 个文件） | `src/slic3r/GUI/AIModelTools.{hpp,cpp}`<br>`src/slic3r/GUI/AIPrintAssistantDialog.{hpp,cpp}` | 连接 `Plater` / `PartPlate` / `Gizmos` / `MixedFilament` 与 `LivePreview` 提交回滚、异步线程 `AIFeatureDetection`、停靠面板 `AIPrintAssistantPanel`（阶段 2 原生 UI 形态） |
| **资源与构建辅助**<br>（4 个文件） | `resources/ai_knowledge/snapmaker_knowledge.json`（~1.72 MiB）<br>`cmake/modules/BundleOpenSCAD.cmake`<br>`cmake/modules/CopyOpenSCAD.cmake`<br>`cmake/modules/OpenSCAD-NOTICE.txt` | Snapmaker 打印专家与机型知识库；Windows 平台可选 OpenSCAD（`2026.11-RC0`）SHA-256 校验与随包拷贝脚本 |
| **自动化单测与 MCP 扩展**<br>（7 + 2 个文件） | `tests/libslic3r/test_ai_*.cpp`（7 文件）<br>`src/slic3r/GUI/Mcp/Tools/AiTools.cpp`<br>`tests/automation/test_mcp_catalog.cpp` | 独立测试可执行目标 `ai_print_assistant_tests`（`ai_assistant:` 前缀，`fast` 标签）；MCP `"AI"` 分组 6 项原生工具注册与目录校验 |

### 4.2 既有宿主最小改动触点（无 `MainFrame::m_workspace_sizer`）

| 宿主文件 | 改动内容 | 设计意图 |
| --- | --- | --- |
| [Http.hpp](file:///c:/gitlab/plugin/src/slic3r/Utils/Http.hpp) / [Http.cpp](file:///c:/gitlab/plugin/src/slic3r/Utils/Http.cpp) | `Http(url, bool use_extra_headers = true)`；新增 `Http::post_external(std::string url)` | 外部 LLM API 隔离打印机/账号全局头，强制校验证书与主机名并在 Windows 启用 `CURLSSLOPT_NATIVE_CA` |
| [Plater.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.hpp#L471) / [Plater.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.cpp#L11590-L11650) | `add_dock_pane(..., bool destroy_on_close = true)`；新增 `toggle_ai_print_assistant()` / `is_ai_print_assistant_shown()` 等面板托管接口（直接挂入 `m_aui_mgr`） | **直接复用既有 `wxAuiManager` 侧边栏框架**，替代上游 `MainFrame::m_workspace_sizer`；支持关闭保留对话历史 |
| [GLCanvas3D.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/GLCanvas3D.hpp) / [GLCanvas3D.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/GLCanvas3D.cpp) | 新增 `_render_ai_assistant_tab()` 及悬停动效成员 | 在 FFF 模式的 Prepare / Preview 3D 视口右边缘渲染呼出标签（面板已显示时自动隐藏） |
| [MainFrame.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/MainFrame.hpp) / [MainFrame.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/MainFrame.cpp) | 仅做主题切换（`UpdateDarkUIWin`）与窗口关闭/切页时的转发调用（调用 `m_plater` 挂载的助手面板） | **不引入额外布局器**，保持 `MainFrame` 布局代码零侵入 |
| `src/CMakeLists.txt`、`src/libslic3r/CMakeLists.txt`、`src/slic3r/CMakeLists.txt`、`tests/libslic3r/CMakeLists.txt` | 注册新增源码、Windows 链接 `bcrypt.lib` + `crypt32.lib`、新增 `SNAPMAKER_BUNDLE_OPENSCAD` 开关控制 `bundle_openscad`、注册 `ai_print_assistant_tests`（`PluginHostUi.{cpp,hpp}` 已先行从 `SLIC3R_WIDGET_INSPECTOR` 解耦） | 支持离线环境平滑编过，不影响现有构建与插件/MCP 目标 |

### 4.3 需补充的 MCP / 宿主能力完整清单（AI 助手 24 项补差 → 全量扩展至 136 个 MCP 工具）

> 本仓先在原有 85 个通用 MCP 工具基础上，遵循“**语义重叠优先增强原工具、仅对零重叠能力新增注册**”原则，通过**增强既有对象/耗材工具 + 新增 24 个零重叠 AI 工具**满足 AI 助手编排需求；随后又完成上游 Wave 1–3 其余 **27 个非 CAD 通用工具** 同步，正式扩展至 **136 个原生 MCP 工具（14 大分组）**（AI 助手仍通过消费端 `AiAssistantToolPolicy` 维持 `28+2` 隔离视野，详见 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)）：

| 类别 | MCP 工具名 | 对标上游能力 | Guard | 落地方式与能力说明 |
| --- | --- | --- | --- | --- |
| **已有工具增强（`ObjectTools` / `FilamentTools`）** | `object_list` / `object_transform` / `object_delete` / `object_clone` / `object_rename` / `object_mirror` / `object_split` / `object_auto_orient` / `object_fix` | M01 / M02 & 稳定 `object_id` / 预览事务 | `Inspect` / `Mutate` | **已增强（`ObjectTools.cpp`）**：`object_list` 补充稳定 `object_id`/`volume_id`；`object_transform` 新增 `size_mm`；`object_transform`/`object_delete`（含 `volume_id` 删子部件）/`object_clone`/`object_rename`/`object_mirror`/`object_split`/`object_set_filament`/`object_auto_orient`/`object_fix` 均已支持可选 `object_id` 与 `preview` 参数融入共享 `LivePreview` |
| **已有工具增强** | `object_add_primitive` / `object_set_filament` | M03 / M09 / M10 | `Mutate` | **已增强（`ObjectTools.cpp`）**：`object_add_primitive` 扩充 `cone`/`torus`/`wedge`、`parent_object_id`、`part_type`、`preview`；`object_set_filament` 支持 1..64 Snapmaker 混合耗材 ID |
| **已有工具增强** | `filament_list` | `mixed_filaments` 发现 | `Inspect` | **已增强（`FilamentTools.cpp`）**：同步返回 `mixed_filaments` 混合配方清单 |
| **A. 分析诊断与知识检索** | `knowledge_search` / `model_features_detect` / `slice_context_get` / `gcode_read` | `search_knowledge` / `get_model_features` / `get_slice_context` / `read_gcode` | `Inspect` | **已落地（`AiTools.cpp`）**：知识库检索、切片前几何特征检测（可取消）、Z 高度带刀路抽样与 `slice_id` 有界 G-code 读取 |
| **A** | `ai_context_snapshot` | `get_print_context` / `get_model_context` | `Inspect` | **已落地（`AiTools.cpp`）**：一次返回稳定 `model_context`、`print_context`（含 `read_only`）、共享 `preview` 状态与 18 项 `keep_default_settings` |
| **B. 进阶模型编辑、混合色与生成** | `model_generate_openscad` / `model_get_source` | `generate_model` / `get_model_source` | `Mutate` / `Inspect` | **已落地（`AiTools.cpp`）**：OpenSCAD 沙箱安全生成/原地重建及源码查询 |
| **B** | `object_set_part_type` / `object_text` | M03 / M04 / M05 | `Mutate` | **已落地（`AiModelMcpTools.cpp`）**：切换部件角色；`object_text` 统一创建/编辑凹凸文字（支持 `preview`） |
| **B** | `object_paint_surface` / `object_boolean` / `object_simplify` / `object_cut` | M11 / M13 / M14 / M15 | `Mutate` | **已落地（`AiModelMcpTools.cpp`）**：面/框选涂绘、布尔运算、网格简化与世界平面切割（均支持 `preview`） |
| **B** | `object_add_feature_modifier` / `object_set_modifier_settings` | M20 / M21 | `Mutate` | **已落地（`AiModelMcpTools.cpp`）**：按缓存 Feature ID 创建 `mesh`/`box` 修改器及修改局部参数（均支持 `preview`） |
| **B** | `filament_create_mix` / `filament_match_color` | M16 / M17 | `Mutate` | **已落地（`AiModelMcpTools.cpp`）**：Snapmaker 混合挤出配方创建与 `#RRGGBB` 目标色求解（均支持 `preview`） |
| **C. 原生交互交接** | `gizmo_open` / `plater_native_action` | M18 / M19 | `Mutate` | **已落地（`AiModelMcpTools.cpp`）**：打开 19 种原生 3D 编辑器及执行 `merge_objects`/`split_instances`/`fill_bed`/`fit_to_bed`（Pending 预览时拦截） |
| **D. 预览事务与保护式改参** | `settings_propose` / `preview_status` / `preview_apply` / `preview_dismiss` / `preview_revert` | `propose_settings` + `LivePreview` | `Inspect` / `Mutate` | **已落地（`AiTools.cpp` + `AiPreviewOps`）**：安全作用域与 18 项 `keep_default` 非阻塞确认（`keep_default_confirmation_required`），及共享预览检查点提交/放弃/回退 |

---

## 5. 方案 C 分阶段实施路线与验收门禁

### 5.1 阶段 1（M-AI-1）：安全网络地基、wx-free 算法内核与单测基线（已完成）

1. 已改造 [Http.hpp](file:///c:/gitlab/plugin/src/slic3r/Utils/Http.hpp) / [Http.cpp](file:///c:/gitlab/plugin/src/slic3r/Utils/Http.cpp) 落地 `Http::post_external()`，确保不泄露内部请求头与严格校验证书；并补充 `Model::replace_objects()` 与本地 `MixedFilamentManager` 适配。
2. 已移植 `src/libslic3r/ai_assistant/AI*`（13 文件）、`src/slic3r/Utils/AI*`（10 文件）、`resources/ai_knowledge/snapmaker_knowledge.json` 与 `cmake/modules/*OpenSCAD*`。
3. 已在 `CMakeLists.txt` 新增可选开关 `SNAPMAKER_BUNDLE_OPENSCAD`（默认 `OFF`，开启时下载/打包 `OpenSCAD`，未打包时 `generate_model` 优雅提示缺少 `openscad.exe`）。
4. 已注册并验证 `ai_print_assistant_tests`（含修正 `overhang_threshold_participating_cooling` 默认值与知识库未实现 key 校验）。

- **M-AI-1 实测验收**：
  - 全部修改与新增文件 UTF-8 无 BOM；
  - Release 构建并执行 `ctest --test-dir build -C Release -R "^ai_assistant:" --output-on-failure`：**118 通过 / 0 失败 / 1 跳过**（`#514` 因 `SNAPMAKER_BUNDLE_OPENSCAD=OFF` 跳过）。

### 5.2 阶段 2（M-AI-2）：复用 `Plater::add_dock_pane` 落地交互界面（已完成）

1. 已扩展 `Plater::add_dock_pane(..., bool destroy_on_close = true)` 与 `DockPane::destroy_on_close`；在 `Plater` 中按 `dock="right"`、`destroy_on_close=false` 挂载 `AIPrintAssistantPanel`，复用 `wxAuiManager` 拖拽改宽、布局保存与 Prepare/Preview 显隐联动。
2. 已移植 `src/slic3r/GUI/AIModelTools.{hpp,cpp}`、`AIPrintAssistantDialog.{hpp,cpp}`（移除冗余手写分割条），并在 `GLCanvas3D` 接入 `_render_ai_assistant_tab()` 与 `MainFrame` 主题/关闭/切页转发（未新增 `MainFrame::m_workspace_sizer`）。

- **M-AI-2 实测验收**：
  - 已完成 Release 构建（`Snapmaker_Orca.dll`、`snapmaker-orca.exe`）；
  - 现有 MCP 与插件 CTest 回归套件（20/20）全部通过，零回退；实机 UI 交互与离线 Proposal 演练可在客户端界面中进一步手工抽检。

### 5.3 阶段 3（M-AI-3 & Option B）：MCP 融合、内置助手全量切入 `McpCore::call` 与 `Agent Activity` 打通

1. **AI 全能力接入 MCP 底座（109 → 136 工具演进后保持隔离零回退）**：
   - 在 [AiTools.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Mcp/Tools/AiTools.cpp)、[AiModelMcpTools.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Mcp/Tools/AiModelMcpTools.cpp) 与 [ObjectTools.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Mcp/Tools/ObjectTools.cpp) 中完成 [4.3 节](#43-需补充的-mcp--宿主能力完整清单ai-助手-24-项补差--全量扩展至-136-个-mcp-工具) 全部 A/B/C/D 能力补齐与 `object_id`/`preview` 增强；后续上游 Wave 1–3 同步将目录扩展至 **136 个原生工具 / 14 大分组**，AI 助手视野保持不变。
2. **Option B：内置 AI 助手 100% 切换至 MCP 目录与 `McpCore::call`（已完成）**：
   - **MCP 原生对话构造与消费端策略隔离（`AiAssistantToolPolicy`）**：`libslic3r_automation` 核心层保持 100% 中立（不感知调用方）；消费端在 [AIPrintAssistantDialog.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/AIPrintAssistantDialog.cpp) 通过 `AiAssistantToolPolicy` 定义显式白名单（**28 个核心原生 MCP 工具**，含 `gizmo_open`/`plater_native_action`/`preview_status`；检测到本机 OpenSCAD 时动态追加 2 个 OpenSCAD 工具，且 `model_generate_openscad` 支持 `preview=true` 并入 `AiPreviewSession` 供用户 Apply/Dismiss）+ `deny_tools`（硬屏蔽 `tool_list`/`tool_describe`/`tool_call`/`undo`/`redo`/`preview_apply`/`preview_dismiss`/`preview_revert` 及 `include_plugin_tools = false` 外部插件工具），并在 `dispatch_mcp_tool()` 移除目录回退兜底；[AIPrintAssistantChat.cpp](file:///c:/gitlab/plugin/src/slic3r/Utils/AIPrintAssistantChat.cpp) 新增 `AI::make_mcp_chat_request(...)` 与共享 `finalize_chat_request(...)`，且在 [AIModelTools.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/AIModelTools.cpp) `ai_plate_context()` 为对象补充 `index`。
   - **无死锁统一执行器与 `Agent Activity` 记录**：[AIPrintAssistantDialog.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/AIPrintAssistantDialog.cpp) 移除旧版 `SliceWait` / `FeaturesWait` / `GenerationWait` / `ExternalToolWait` 及直接 `ai_*` 调用分支，统一通过非阻塞分离线程 `launch_mcp_tool_worker()` 调用 `runtime->core().call(..., {"ai_assistant", "builtin"})`（自动补齐 `preview=true`、支持 `JobRegistry` 取消、经 `prepare_image_attachment` 校验回传多模态渲染图），并将作用域切换、`keep_default_confirmation_required`、插件权限与危险操作/原生编辑器确认统一走卡片异步恢复。
   - **Live Preview 双向实时同步**：[AiPreviewOps.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Operations/AiPreviewOps.cpp) + [McpCore.cpp](file:///c:/gitlab/plugin/src/libslic3r_automation/McpCore.cpp) `set_mutate_observer` 保持外部 MCP/插件 `Mutate` 实时失效触发 `"Changed manually"`。
   - **一键捕获当前 3D 视口**：`capture_3d_view()` 复用 [ScreenCapture.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Mcp/ScreenCapture.cpp) 集成 `"3D View"` 截图按钮。
3. **测试与文档同步**：已更新 [test_ai_print_assistant.cpp](file:///c:/gitlab/plugin/tests/libslic3r/test_ai_print_assistant.cpp)、[test_mcp_catalog.cpp](file:///c:/gitlab/plugin/tests/automation/test_mcp_catalog.cpp)、[test_mcp_protocol.cpp](file:///c:/gitlab/plugin/tests/automation/test_mcp_protocol.cpp) 与 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)，C++ 单测验证通过（`mcp_catalog_tests.exe` **1617 断言 / 6 用例通过**，CTest `plugin_audit`/`plugin_mcp`/`automation:`/`automation_gui:`/`ai_assistant:` **144/144 真实测试用例通过**）。

### 5.4 阶段 4（M-AI-4，后续规划）：AI 助手全面插件化与非 MCP C++ 代码退场

> **目标终态**：C++ 侧**只提供纯粹的切片器能力**（`libslic3r` 几何/切片/参数校验引擎 + `GUI/Operations` + `CommandCatalog` / MCP 工具 + 通用插件宿主 API）；AI 助手整体迁移为官方 **Python + WebView 侧边栏插件**，所有非 MCP 的 AI 应用层 C++ 代码从主程序退场。

#### 5.4.1 C++ 代码去留与“能否迁入 Python”逐文件审计

并非所有 `libslic3r` 中的 `AI*` 文件都能或应该用 Python 重写——它们在实现上分为**“可完全外移到 Python 的应用/编排/静态规则代码（A 类）”**与**“紧耦合内存网格/切片数据结构的纯粹 C++ 能力引擎（B 类）”**：

| 分类与文件（当前体量） | 能否迁入 Python | 原因与阶段 4 去留结论 |
| --- | --- | --- |
| **A 类：可 100% 迁入 Python / WebView 并删除 C++（约 4,400 行）** | | |
| [AIPrintAssistantDialog.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/GUI/AIPrintAssistantDialog.cpp)（2,052 行） | **可全量迁移** | 原生 wx 聊天面板、消息卡片、设置弹窗、SSE 调度、工具白名单隔离策略 → 迁至插件 WebView UI + Python 插件后端（`orca.host.ui.create_dock_panel` + `orca.host.tools`） |
| [AIPrintAssistantChat.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/Utils/AIPrintAssistantChat.cpp)（921 行） | **可全量迁移** | Prompt 拼装、Tool Schema 序列化、SSE 流解析、`ChatStream` 历史维护 → 全部迁至 Python 插件 |
| [AIChatMarkdown.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/Utils/AIChatMarkdown.cpp)（427 行） | **直接删除** | 仅用于 `wxHtmlWindow` 的简易 HTML 转译；WebView 下直接由前端 JS Markdown 渲染替代 |
| [AIPrintAssistantProvider.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/Utils/AIPrintAssistantProvider.cpp)（333 行） | **可全量迁移** | 6 个 Provider 端点定义、重试退避、`thinking` 参数适配与错误脱敏 → 迁至 Python 插件 |
| [AIKnowledgeBase.{hpp,cpp}](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AIKnowledgeBase.cpp)（383 行） | **可全量迁移** | 本质是对 [snapmaker_knowledge.json](file:///c:/gitlab/plugin/resources/ai_knowledge/snapmaker_knowledge.json) 做 JSON 索引、词干折叠与关键词排序；迁入 Python 插件打包维护（如仍需供外部 MCP 调用，可通过 `orca.register_operation("knowledge_search", ...)` 动态注册） |
| [AIOpenSCAD.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/Utils/AIOpenSCAD.cpp)（306 行）+ `AIGeneratedModel` 词法检查（~120 行） | **可全量迁移** | OpenSCAD 沙箱安全扫描与子进程执行可在 Python `subprocess` 完成（保留内存/超时限制与禁用 `import`/`include` 规则），生成 `model.stl` 与 `view.png` 后再调 C++ 纯能力 `ObjectOps` 导入或原地替换网格 |
| [AIPrintAssistantCredentials.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/Utils/AIPrintAssistantCredentials.cpp)（85 行） | **通用化后删除** | 将 `wxSecretStore` 封装为通用插件宿主能力 `orca.host.secrets`（按 `plugin_key` 作用域隔离），随后删除 AI 专用凭据文件 |
| `GLCanvas3D::_render_ai_assistant_tab()` 及 `Plater` / `MainFrame` 专用胶水 | **通用化后删除** | 收敛为插件宿主通用右侧快捷键 / `create_dock_panel(destroy_on_close=False)`，主窗体零 AI 专用代码 |
| **B 类：不可用 Python 重写，须保留为纯粹 C++ 能力并“去 AI 化”归位（约 4,600 行）** | | |
| [AIModelFeatures.{hpp,cpp}](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AIModelFeatures.cpp)（1,585 行） | **不可迁 Python** | 依赖 `TriangleMesh` / `AABBMesh` / `BridgeDetector` / `ClipperUtils` / `tbb::parallel_for` 对百万面网格做并行几何扫描与贴合曲面特征体生成；Python 无直接零拷贝访问能力 → **去 AI 命名后下沉为 `libslic3r/Geometry/ModelFeatureDetector`**，继续支撑 `model_features_detect`、`object_add_feature_modifier` |
| [AIModelTools.{hpp,cpp}](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AIModelTools.cpp)（1,055 行）+ [GUI/AIModelTools.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/GUI/AIModelTools.cpp)（778 行） | **不可迁 Python** | 直接操作内存 `Model` / `Emboss` / `MeshBoolean` / `CutUtils` / `QuadricEdgeCollapse` / `MixedFilamentManager` 与选中态同步 → **去 AI 命名后并入 `GUI/Operations/ObjectOps` 与 `FilamentOps`**，支撑全部模型/文字/涂绘/混色 MCP 工具 |
| [AIPrintAssistant.{hpp,cpp}](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AIPrintAssistant.cpp)（789 行）+ [AIPrintAssistantCatalog.cpp](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AIPrintAssistantCatalog.cpp)（318 行）+ [AiPreviewOps.{hpp,cpp}](file:///c:/gitlab/plugin/src/slic3r/GUI/Operations/AiPreviewOps.cpp)（415 行） | **不可迁 Python** | 直接读写 `PresetBundle` / `DynamicPrintConfig` / `print_config_def` 做墙生成器/螺旋花瓶依赖验证、`keep_default` 保护及模型+预设原子检查点事务（`LivePreview`）→ **归位为 `GUI/Operations/SettingsProposalOps` + `PreviewSessionOps`**，支撑 `settings_propose` 与 `preview_*` |
| [AISliceTools.{hpp,cpp}](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AISliceTools.cpp)（401 行） | **不可迁 Python** | 直接扫描内存 `GCodeProcessorResult::moves`、`FFFPrint` 与 `PrintObject` 警告，无外部导出开销即可按 Z 高度窗分析刀路 → **归位并入 `GUI/Operations/PlateOps`**，支撑 `slice_context_get` 与 `gcode_read` |
| [AIGeneratedModel.{hpp,cpp}](file:///c:/gitlab/plugin/src/libslic3r/ai_assistant/AIGeneratedModel.cpp) 中的 `prepare_generated_model` / 源码哈希记录 | **保留薄 C++ 能力** | 收敛为 `ObjectOps::import_or_replace_mesh(...)`，仅供导入 STL 与原地替换体积（可复用 Undo/Preview） |

#### 5.4.2 分步实施路线（M-AI-4a ～ M-AI-4d）

1. **M-AI-4a：补齐 4 项通用插件宿主契约**
   - `orca.host.ui.create_dock_panel(..., destroy_on_close=False)`（隐藏保活 + 通用停靠切换按钮/入口）；
   - `orca.host.secrets`（按 `plugin_key` 空间隔离存取 OS `wxSecretStore`，禁止明文落盘）；
   - `orca.host.events`（向插件广播 `theme_changed`、`preview_invalidated`、`project_changed`）；
   - 官方内置插件声明与 `PluginAuditManager` 分级授权（或新增受控 HTTP 代理 `Http::post_external`，避免每轮对话频繁弹窗确认）。
2. **M-AI-4b：落地官方 Python + WebView AI 助手插件**
   - 新建官方插件 `resources/plugins/ai_assistant/`，完整实现 WebView 聊天界面、流式 Markdown/代码高亮、多图附件（调用 `window_screenshot`）、Thinking 开关与 Provider 设置；
   - **消费端策略与人机边界等价平移至 Python 层**：发给 LLM 的 Tool Schema 延续 28+2 白名单与 8 项禁止，而插件自己的底部 **Apply / Dismiss / Revert** UI 按钮则在用户点击时显式调用 `orca.host.tools.call("preview_apply" | "preview_dismiss" | "preview_revert", {})`，既保留用户决策边界又实现与 C++ 零耦合；
   - 知识库检索与 OpenSCAD 沙箱编译在插件 Python 进程内完成，仅通过 `orca.host.tools` 调用 C++ 纯能力工具完成建模、改参、切片与预览控制。
3. **M-AI-4c：清理非 MCP C++ AI 代码与迁移单测**
   - 删除 A 类全部 C++ 文件（`AIPrintAssistantDialog`、`AIPrintAssistantChat`、`AIChatMarkdown`、`AIPrintAssistantProvider`、`AIPrintAssistantCredentials`、`AIOpenSCAD`、`AIKnowledgeBase`）及 `MainFrame` / `Plater` / `GLCanvas3D` 中的 AI 专用胶水（彻底解除 `Plater` 对 `AIPrintAssistant` 的直连耦合）；
   - 将协议解析、Prompt 构造、Markdown 渲染与知识库测试迁至插件 Python `pytest` 套件；在 Windows 与 macOS 验证插件版 AI 助手 100% 覆盖现有工作流。
4. **M-AI-4d：C++ 纯能力引擎“去 AI 化”重构归位**
   - 将 B 类 4 组 C++ 能力从 `AI*` 重命名并合入 `libslic3r/Geometry/`、`GUI/Operations/ObjectOps` / `PlateOps` / `SettingsProposalOps` / `PreviewSessionOps`；
   - 最终实现 **`src/libslic3r/` 与 `src/slic3r/` 零“AI 助手产品逻辑”代码**，C++ 侧完全回归“纯切片器能力 + 通用 `Operations` + 通用 MCP / 插件底座”。

---

## 6. 关键风险、安全边界与待确认决策

### 6.1 风险与安全约束

1. **OpenSCAD 外部拉取与许可合规**：`BundleOpenSCAD.cmake` 默认从 `files.openscad.org` 下载 `OpenSCAD-2026.11-RC0`（~Win64 ZIP）。离线 CI/内网构建必须提供开关隔离以免 configure 阶段阻塞，且发布包须保留 `OpenSCAD-NOTICE.txt`（运行侧已限制独立进程与内存上限并禁用 `include`/`use`/`import`）。
2. **API Key 与隐私红线**：`AIPrintAssistantCredentials` 必须独占使用 OS 级 `wxSecretStore`（按 `provider + datadir` SHA-256 隔离），严禁明文落盘、`McpJournal` 泄漏或注入 WebView JS；外部 LLM HTTP 必须经过 `Http::post_external()`，严格隔离本地打印机局域网 Token 与 Cookie。
3. **`LivePreview` 检查点并发冲突**：若在未关闭的 Preview 事务期间收到外部 MCP 或插件的 `Mutate` 调用，提交后必须立即失效当前 AI 检查点（显示 `"Changed manually"`），严禁后续 `Dismiss` 回滚外部变更。
4. **编码与构建规范**：所有新增 C++/Markdown 文件必须为 **UTF-8 无 BOM**，并遵循 [.agents/skills/build-snapmaker-orca/SKILL.md](file:///c:/gitlab/plugin/.agents/skills/build-snapmaker-orca/SKILL.md) 规范构建验证。

### 6.2 当前落地选型记录

1. **OpenSCAD 打包默认开关**：已在 [CMakeLists.txt](file:///c:/gitlab/plugin/CMakeLists.txt) 默认设为 `SNAPMAKER_BUNDLE_OPENSCAD=OFF`（避免内网/离线环境在 configure 阶段拉取外部安装包阻塞；需要随包捆绑时传入 `-DSNAPMAKER_BUNDLE_OPENSCAD=ON`）。
2. **默认 AI Provider 配置**：保留上游默认的 `Snapmaker AI Gateway`（`deepseek-flash`）及 5 个直连 Provider 配置。
3. **阶段 3 / Option B 交付范围**：已完成全量 MCP 融合（全量 **136** 工具中按 `AiAssistantToolPolicy` 暴露 `28+2` 个给内置 AI 助手、100% 经 `McpCore::call(..., {"ai_assistant", "builtin"})` 调用并记录至 `Agent Activity`、实时 `LivePreview` 失效推送、`ScreenCapture` 3D 视口截图与插件动态工具注入）；后续全面插件化与非 MCP C++ 代码退场规划见 [5.4 节 阶段 4（M-AI-4）](#54-阶段-4m-ai-4后续规划ai-助手全面插件化与非-mcp-c-代码退场)。

### 6.3 已知上游行为限制与性能观察

1. **OpenAI Chat Completions 通道不回传工具渲染图（上游既有设计）**：
   - 上游 `ratdouxdoux/OrcaSlicer` (`feature/ai-print-assistant`) 的 `chat_tool_result()`（及原版单测 `tests/libslic3r/test_ai_generated_model.cpp`：`// Chat-completions tool messages carry text only.`）明确仅在 **Anthropic** 协议（`!AI::uses_chat_completions(provider)`）下将 `model_generate_openscad` 渲染的 `view.png` 作为多模态图片传给模型。
   - `Snapmaker AI Gateway`（`deepseek-flash` / `glm-*`）、`DeepSeek`、`BigModel`、`OpenRouter` 等走 Chat Completions 的通道仅接收纯文本工具结果（`size_mm` / `triangles` / `summary`），模型侧看不到渲染预览图（注：外部 MCP 客户端通过 `ToolResult::ok_with_image` 仍可收到图片；内置助手在非 Anthropic 通道下 `AiTools.cpp` 当前仍会在文本 JSON 附带 `"rendered_view": "Attached..."` 提示，后续可按需收敛）。
2. **调用首个 MCP 工具前“首轮思考”耗时偏长的原因定位**：
   - 本地发送请求前的上下文准备（`ai_capture_print_context` + `ai_plate_context` + 28+2 个 MCP 工具 schema 序列化）仅毫秒级；真正等待集中在发出 HTTP 请求到收到首个完整 `tool_calls` 之间，原因包括：
     1. `AIPrintAssistantChat.cpp` 对 `Upstream::DeepSeek` / `BigModel` 无条件启用 `"thinking": {"type": "enabled"}` 与 `max_tokens: 64000`，每次工具轮次都会触发模型先执行大段内部思维链推理；
     2. `AIPrintAssistantDialog.cpp` 在发出请求后（未满 10s 且尚未收到首个 delta 时）即显示 `"Thinking..."`，实际包含了网关排队 / 首包延迟（TTFT），且前端必须等当前轮 SSE 流 `[DONE]` 完整结束后才开始调度 `tool_calls`；
     3. 对复杂建模请求（如手机支架），模型常在首次调用前先推演尺寸与约束，再加上系统提示词要求修改前先调用 `ai_context_snapshot`，即便用户消息已附带 `plate_context` 且盘面为空，仍会多消耗一整轮首轮思考往返。

---

## 7. 附录：其他备选 UI 方案说明与对比（归档）

> 以下方案已作为对比评估归档，不在主实施路线中采用；仅保留方案要点、未选原因与横向对比以备后续溯源。

### 7.1 已排除的 UI 挂载形态：`PagesPluginCapability` 顶层主标签页

- 定义于 [PagesPluginCapability.hpp](file:///c:/gitlab/plugin/src/slic3r/plugin/pluginTypes/pages/PagesPluginCapability.hpp) 与 [PluginPages.hpp](file:///c:/gitlab/plugin/src/slic3r/plugin/host/PluginPages.hpp)，挂载于主窗口顶部 `Notebook` Tab（与 Home / Prepare / Preview / Device 同级）。
- **排除原因**：切入该 Tab 会整页覆盖 3D 工作区，用户无法实时观察模型变化与 Live Preview 效果，不符合交互式 AI 打印助手场景。

### 7.2 备选方案 A：仅原生 C++ 侧边栏（不做插件化预留）

- **形态**：仅将上游 `AIPrintAssistantPanel` 挂在 `Plater::add_dock_pane`，不将算法能力开放至 `CommandCatalog` / `orca.host.tools`，也不考虑 WebView 演进契约。
- **未采用原因**：交付最快、零额外浏览器内存且可直接复用 `ai_print_assistant_tests`，但不符合“与 MCP / 插件底座深度共用一套能力”的目标，后续如需升级现代富文本流式 UI 或接入第三方 Agent 侧边栏插件会受限于 `wxHtmlWindow` 与单体耦合。

### 7.3 备选方案 B：首版即全量 WebView 插件化重写

- **形态**：跳过阶段 2 的原生面板直接用 HTML/CSS/JS + `orca.host.ui.create_dock_panel` 从零重做整套聊天、附件预览、Provider 设置、Activity 折叠与 Live Preview 交互面板。
- **未直接作为首版原因**（尽管 `PluginHostUi` 已完成与 `SLIC3R_WIDGET_INSPECTOR` 解耦）：
  1. 需一次性重写上游 `AIPrintAssistantDialog.cpp` 对等的 ~2,651 行复杂 UI 与状态机代码，无法直接复用现有 `AIChatMarkdown` / 面板单测，首版上线周期与联调风险高；
  2. 首版上线前必须先行补齐 `preview_*` / `settings_propose` / A+B+C 全部 MCP 接口、凭据与外网代理边界及 macOS/Linux `HostDockPanel` 验证；
  3. 常驻打开一个 Edge WebView2 渲染进程会额外占用约 60–120 MB 内存。

### 7.4 三方案横向对比速查表

| 评估维度 | 备选方案 A（纯原生静态路线） | 备选方案 B（首版即全量 WebView 插件重写） | **方案 C（已采纳：分层解耦 + 渐进插件化）** |
| --- | --- | --- | --- |
| **首版交付周期与风险** | 极快 / 低 | 慢 / 较高（需重写 ~2,651 行前端及全套宿主契约） | **快 / 可控**（阶段 1–2 先复用跑通，阶段 3 平滑开放插件通道） |
| **上游单测复用度** | 100% 复用 | 需新建 Python/JS/UI 联调测试 | **100% 保留** C++ 核心与面板单测基线 |
| **富文本与流式 UI 扩展性** | 受限于 `wxHtmlWindow` | 完整现代 HTML5/CSS/JS 生态 | **可渐进演进**：阶段 3 开放后可并存或平滑切换 |
| **MCP 与插件能力共享** | 弱（逻辑闭环留在私有面板内） | 强 | **极强**（所有核心算法/工具经 `CommandCatalog` 共用，底座零重复） |
| **默认内存开销** | 零额外进程内存 | 常驻增加 ~60–120 MB WebView 进程 | **按需**：默认轻量原生，开启 Web 插件扩展才按需加载 |
