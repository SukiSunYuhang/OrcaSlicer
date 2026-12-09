# Snapmaker_Orca AI 助手移植实施计划（分层解耦与渐进插件化）

> **适用范围**：将 [`ratdouxdoux/OrcaSlicer` (`feature/ai-print-assistant`, `f635eab`)](https://github.com/ratdouxdoux/OrcaSlicer/tree/feature/ai-print-assistant) 中的内置 **AI 打印助手（AI Print Assistant）** 移植至 `Snapmaker_Orca`（当前仓库 `c:\gitlab\plugin`）。本文档主干严格采用**“分层解耦 + 渐进插件化（方案 C）”**单一路线落地实施；其他未采纳或归档对比的 UI 形态已统一抽离至文末 [第 7 节](#7-附录其他备选-ui-方案说明与对比归档)。

> [!NOTE]
> **核心架构定调**
> 1. **不新增 `MainFrame::m_workspace_sizer`**：直接复用 [Plater.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.hpp#L469-L474) 与 [Plater.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.cpp#L11590-L11650) 中已有的 `wxAuiManager` 停靠框架（`Plater::add_dock_pane` / `show_dock_pane` / `remove_dock_pane`）。
> 2. **固定采用分层解耦架构**：**算法、Live Preview 事务、凭据与外部 HTTPS 传输层**永久沉淀在 C++ 核心（`libslic3r` / `slic3r/Utils` / `GUI/Operations/`）；阶段 1–2 先挂载原生 `wxAuiManager` 停靠面板快速跑通核心闭环与全部单测，阶段 3 同步开放 MCP/插件底座融合，并基于已完成全平台解耦的 `PluginHostUi`（`orca.host.ui.create_dock_panel`）平滑支持现代 WebView 侧边栏插件扩展。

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
| **MCP 与插件共享底座** | 已落地 **85 个原生 MCP 工具（13 组）**、[mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)、10 个 `GUI/Operations/` 模块、`ScreenCapture`、`ModalTracker` 与 `PluginOperations` / `PluginHostTools` | **可直接复用并做双向融合**（参见 [mcp-migration-plan.md](file:///c:/gitlab/plugin/docs/mcp-migration-plan.md)） |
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

---

## 4. 完整文件清单、宿主改动与 MCP 增补列表

### 4.1 移植新增文件清单

| 层级 | 文件路径 | 职责与备注 |
| --- | --- | --- |
| **`libslic3r` 核心层**<br>（13 个文件，wx 无关） | `src/libslic3r/AIPrintAssistant.{hpp,cpp}`<br>`src/libslic3r/AIPrintAssistantCatalog.cpp`<br>`src/libslic3r/AIModelTools.{hpp,cpp}`<br>`src/libslic3r/AIModelFeatures.{hpp,cpp}`<br>`src/libslic3r/AIGeneratedModel.{hpp,cpp}`<br>`src/libslic3r/AISliceTools.{hpp,cpp}`<br>`src/libslic3r/AIKnowledgeBase.{hpp,cpp}` | 参数/模型/切片上下文提取、18 项 `keep_default` 与打印机设置保护、M01–M21 操作准备与 `LivePreview`、切片前几何特征检测、OpenSCAD 代码静态安全审计、切片 Z 高度带分析、G-code 有界读取、本地知识库检索 |
| **`slic3r/Utils` 通信与协议**<br>（10 个文件） | `src/slic3r/Utils/AIPrintAssistantProvider.{hpp,cpp}`<br>`src/slic3r/Utils/AIPrintAssistantChat.{hpp,cpp}`<br>`src/slic3r/Utils/AIPrintAssistantCredentials.{hpp,cpp}`<br>`src/slic3r/Utils/AIOpenSCAD.{hpp,cpp}`<br>`src/slic3r/Utils/AIChatMarkdown.{hpp,cpp}` | 6 个 Provider（Snapmaker AI Gateway / OpenRouter / Anthropic / DeepSeek / BigModel / BigModel Coding Plan）、14 工具 Schema、SSE 流式解码、Anthropic Prompt Cache、`wxSecretStore` 密钥存储、OpenSCAD 内存受限子进程沙箱、`wxHtmlWindow` Markdown 转换 |
| **`slic3r/GUI` 适配与面板**<br>（4 个文件） | `src/slic3r/GUI/AIModelTools.{hpp,cpp}`<br>`src/slic3r/GUI/AIPrintAssistantDialog.{hpp,cpp}` | 连接 `Plater` / `PartPlate` / `Gizmos` / `MixedFilament` 与 `LivePreview` 提交回滚、异步线程 `AIFeatureDetection`、停靠面板 `AIPrintAssistantPanel`（阶段 2 原生 UI 形态） |
| **资源与构建辅助**<br>（4 个文件） | `resources/ai_knowledge/snapmaker_knowledge.json`（~1.72 MiB）<br>`cmake/modules/BundleOpenSCAD.cmake`<br>`cmake/modules/CopyOpenSCAD.cmake`<br>`cmake/modules/OpenSCAD-NOTICE.txt` | Snapmaker 打印专家与机型知识库；Windows 平台可选 OpenSCAD（`2026.11-RC0`）SHA-256 校验与随包拷贝脚本 |
| **自动化单测**<br>（7 个文件） | `tests/libslic3r/test_ai_print_assistant.cpp`<br>`tests/libslic3r/test_ai_model_tools.cpp`<br>`tests/libslic3r/test_ai_model_features.cpp`<br>`tests/libslic3r/test_ai_generated_model.cpp`<br>`tests/libslic3r/test_ai_slice_tools.cpp`<br>`tests/libslic3r/test_ai_knowledge.cpp`<br>`tests/libslic3r/test_ai_chat_markdown.cpp` | 独立测试可执行目标 `ai_print_assistant_tests`（`ai_assistant:` 前缀，`fast` 标签），零网络与凭据依赖 |

### 4.2 既有宿主最小改动触点（无 `MainFrame::m_workspace_sizer`）

| 宿主文件 | 改动内容 | 设计意图 |
| --- | --- | --- |
| [Http.hpp](file:///c:/gitlab/plugin/src/slic3r/Utils/Http.hpp) / [Http.cpp](file:///c:/gitlab/plugin/src/slic3r/Utils/Http.cpp) | `Http(url, bool use_extra_headers = true)`；新增 `Http::post_external(std::string url)` | 外部 LLM API 隔离打印机/账号全局头，强制校验证书与主机名并在 Windows 启用 `CURLSSLOPT_NATIVE_CA` |
| [Plater.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.hpp#L471) / [Plater.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Plater.cpp#L11590-L11650) | `add_dock_pane(..., bool destroy_on_close = true)`；新增 `toggle_ai_print_assistant()` / `is_ai_print_assistant_shown()` 等面板托管接口（直接挂入 `m_aui_mgr`） | **直接复用既有 `wxAuiManager` 侧边栏框架**，替代上游 `MainFrame::m_workspace_sizer`；支持关闭保留对话历史 |
| [GLCanvas3D.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/GLCanvas3D.hpp) / [GLCanvas3D.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/GLCanvas3D.cpp) | 新增 `_render_ai_assistant_tab()` 及悬停动效成员 | 在 FFF 模式的 Prepare / Preview 3D 视口右边缘渲染呼出标签（面板已显示时自动隐藏） |
| [MainFrame.hpp](file:///c:/gitlab/plugin/src/slic3r/GUI/MainFrame.hpp) / [MainFrame.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/MainFrame.cpp) | 仅做主题切换（`UpdateDarkUIWin`）与窗口关闭/切页时的转发调用（调用 `m_plater` 挂载的助手面板） | **不引入额外布局器**，保持 `MainFrame` 布局代码零侵入 |
| `src/CMakeLists.txt`、`src/libslic3r/CMakeLists.txt`、`src/slic3r/CMakeLists.txt`、`tests/libslic3r/CMakeLists.txt` | 注册新增源码、Windows 链接 `bcrypt.lib` + `crypt32.lib`、新增 `SNAPMAKER_BUNDLE_OPENSCAD` 开关控制 `bundle_openscad`、注册 `ai_print_assistant_tests`（`PluginHostUi.{cpp,hpp}` 已先行从 `SLIC3R_WIDGET_INSPECTOR` 解耦） | 支持离线环境平滑编过，不影响现有构建与插件/MCP 目标 |

### 4.3 需补充的 MCP / 宿主能力完整清单（对照现有 85 个 MCP 工具）

> 本仓现有 **85 个原生 MCP 工具**已覆盖基础对象 CRUD/变换、预设读写检索、切片、多色槽位、UI 控件与截图（详见 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)）；对照上游 AI 助手的 **14 工具 + M01–M21 操作 + Live Preview 事务**，阶段 3 将按以下 4 类补齐并接入 `CommandCatalog`（其中 D 类用于开放插件化 WebView UI 控制预览事务）：

| 类别 | 建议 MCP 工具名 | 对标上游能力 | Guard 建议 | 能力说明 |
| --- | --- | --- | --- | --- |
| **A. 分析诊断与知识检索**（5 项，P1） | `knowledge_search` | `search_knowledge` | `Inspect` | 检索内置 `snapmaker_knowledge.json`（机型规格、错误码、维护、缺陷排查） |
| **A** | `model_features_detect` | `get_model_features` | `Inspect` | 切片前后台检测悬垂、桥接、浮空、薄壁、孔洞、窄缝、尖角等，返回 Feature ID 与包围盒（可接 `JobRegistry`） |
| **A** | `slice_context_get` | `get_slice_context` (S01–S03, S06) | `Inspect` | 切片新鲜度状态、按挤出角色拆分的耗时/耗材、切片前阻塞检查与 **Z 高度带**刀路统计抽样 |
| **A** | `gcode_read` | `read_gcode` (S04) | `Inspect` | 绑定当前有效切片 ID 的有界 G-code 行段读取（上限 200 行 / 64 KiB，禁止任意路径访问） |
| **A** | `ai_context_snapshot` | `get_print_context` / `get_model_context` | `Inspect` | 返回带稳定 ID、部件/实例层级、有效配置来源与只读/`keep_default` 标记的完整上下文 |
| **B. 进阶模型编辑、混合色与生成**（12 项，M01–M21 补差） | `object_drop_to_bed` | M02 `drop_to_bed` | `Mutate` | 将对象所有实例贴合热床表面 |
| **B** | `object_set_part_type`（+部件级 `add_primitive`） | M03 / M09 | `Mutate` | 对已有对象添加或切换部件角色：`solid` / `negative` / `modifier` / `support_blocker` / `support_enforcer` |
| **B** | `object_add_text` / `object_edit_text` | M04 / M05 | `Mutate` | 在平面上创建/编辑原生凹凸文字部件 |
| **B** | `object_paint_surface` | M11 `paint_surface` | `Mutate` | 按面法向和/或世界包围盒批量涂绘颜色/支撑/接缝/模糊皮肤通道 |
| **B** | `object_boolean` | M13 `boolean` | `Mutate` | 同对象两部件间并集/差集/交集布尔运算（受 50 万面保护上限约束） |
| **B** | `object_simplify` | M14 `simplify` | `Mutate` | 按 1%–95% 比例简化部件网格 |
| **B** | `object_cut` | M15 `cut` | `Mutate` | 按世界平面切分对象并保留上/下/双侧 |
| **B** | `object_add_feature_modifier` / `object_set_modifier_settings` | M20 / M21 | `Mutate` | 按 Feature ID 创建贴合棱柱（`mesh`）或包围盒（`box`）修改器并设置局部参数 |
| **B** | `filament_create_mix` / `filament_match_color` | M16 / M17 | `Mutate` | Snapmaker 混合挤出配方创建（百分比/层循环/渐变）与 RGB 目标色求解匹配 |
| **B** | `model_generate_openscad` / `model_get_source` | `generate_model` / `get_model_source` | `Mutate` / `Inspect` | OpenSCAD 沙箱安全生成/原地重建模型（禁止 `include`/`use`/`import`）及源码查询 |
| **C. 原生交互交接**（2 项） | `gizmo_open` | M18 `open_editor` | `Mutate` | 打开原生 3D 交互编辑器（Move/Rotate/Scale/Cut/Boolean/Paint/Text/ColorMixing/Repair 等 19 种） |
| **C** | `plater_native_action` | M19 `native_action` | `Mutate` | 补齐合并对象、拆分实例、铺满热床（Fill bed）与适配打印体积（Fit to volume） |
| **D. 预览事务与保护式改参**（开放插件 WebView UI 时必补） | `preview_status` / `preview_apply` / `preview_dismiss` / `preview_revert` | `LivePreview` | `Inspect` / `Mutate` | 累积检查点事务控制及手动修改 `"Changed manually"` 失效状态查询 |
| **D** | `settings_propose` | `propose_settings` (C06–C09) | `Mutate` | 受控作用域修改（Object / Global Process / Global Filament，禁写 Printer）、18 项 `keep_default` 确认拦截及归一化回滚 |

---

## 5. 方案 C 分阶段实施路线与验收门禁

### 5.1 阶段 1（M-AI-1）：安全网络地基、wx-free 算法内核与单测基线

1. 改造 `Http.{hpp,cpp}` 落地 `Http::post_external()`，确保不泄露内部请求头与严格校验证书。
2. 移植 `src/libslic3r/AI*`（13 文件）、`src/slic3r/Utils/AI*`（10 文件）、`resources/ai_knowledge/snapmaker_knowledge.json` 与 `cmake/modules/*OpenSCAD*`。
3. 在 `CMakeLists.txt` 新增可选开关 `SNAPMAKER_BUNDLE_OPENSCAD`（仅在开关开启或本地缓存存在时打包 `BundleOpenSCAD`，未打包时 `generate_model` 优雅提示缺少 `openscad.exe`）。
4. 注册并编译 `ai_print_assistant_tests`。

- **M-AI-1 验收门禁**：
  - 全部新增 C++ 文件确认 UTF-8 无 BOM（满足 `encoding_check`）；
  - Release 构建并执行 `ctest --test-dir build -C Release -R "^ai_assistant:" --output-on-failure` 全部通过（覆盖配置校验、M01–M21 模型变换与 `LivePreview`、特征检测、切片分析、知识库检索、Markdown 渲染、OpenSCAD 安全规则，无外部联网要求）。

### 5.2 阶段 2（M-AI-2）：复用 `Plater::add_dock_pane` 落地交互界面

1. 扩展 `Plater::add_dock_pane` 支持 `bool destroy_on_close = true`；在 `Plater` 中按 `dock="right"`、`destroy_on_close=false` 挂载 `AIPrintAssistantPanel`（复用 `wxAuiManager` 拖拽改宽、布局保存与 Prepare/Preview 显隐联动）。
2. 移植 `src/slic3r/GUI/AIModelTools.{hpp,cpp}`、`AIPrintAssistantDialog.{hpp,cpp}`，并在 `GLCanvas3D` 接入 `_render_ai_assistant_tab()` 与 `MainFrame` 主题联动。
3. 确认面板与既有的插件停靠窗格、`AgentActivityPanel` 以及明暗主题无缝共存。

- **M-AI-2 验收门禁**：
  - 按 [build-snapmaker-orca/SKILL.md](file:///c:/gitlab/plugin/.agents/skills/build-snapmaker-orca/SKILL.md) 完成 Release 增量构建（`Snapmaker_Orca`、`Snapmaker_Orca_app_gui`）；
  - 使用侧边栏 **Settings > Developer tools** 的离线上下文导出与 Proposal 导入功能，**在不连接外网和 API Key 的前提下**完整走通：视口边缘页签呼出 → 关闭保留历史 → 拖拽调宽与重启布局记忆 → Preview 事务的 **Apply changes / Dismiss / Revert** → 手动操作后触发 `"Changed manually"` 退出预览；
  - 确认现有 MCP 与插件 CTest 回归套件（20/20）无任何回退。

### 5.3 阶段 3（M-AI-3）：与 MCP / `GUI/Operations/` / 插件基座双向融合与 WebView 插件化开放

1. **AI 高阶能力接入 MCP 与插件底座**：将 [4.3 节](#43-需补充的-mcp--宿主能力完整清单对照现有-85-个-mcp-工具) 中的 A/B/C/D 类能力按需封装入 `GUI/Operations/` 与 `CommandCatalog`，使外部 Agent 与 `orca.host.tools` 共享同一套原子能力与三态 Guard。
2. **既有 MCP / 插件能力反哺 AI 助手**：
   - **一键捕获当前 3D 视口**：复用 [ScreenCapture.cpp](file:///c:/gitlab/plugin/src/slic3r/GUI/Mcp/ScreenCapture.cpp) 在附件栏增加“截取当前 3D 视图”按钮（复用现有 4 图 / 20 MiB 校验流）；
   - **插件工具协同与并发防护**：预留 `orca.register_operation()` 工具接入点，并在外部 MCP `Mutate` 工具执行时主动通知 pending 的 `LivePreview` 进入 `"Changed manually"`；
   - **开放 WebView 侧边栏插件化通道**：依托已解耦的 `PluginHostUi`（[3.2 节](#32-插件底座解耦与-webview-侧边栏演进契约codex_dock-模式)），按 [3.2 节](#32-插件底座解耦与-webview-侧边栏演进契约codex_dock-模式) 补齐 5 项轻量宿主触点与 macOS/Linux 校验后，即支持以 `codex_dock` 式 WebView 侧边栏插件扩展或替换前端表现层。
3. **文档与工具回归收口**：同步更新 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)、[mcp-migration-plan.md](file:///c:/gitlab/plugin/docs/mcp-migration-plan.md) 及 `tests/automation/test_mcp_catalog.cpp` 断言。

---

## 6. 关键风险、安全边界与待确认决策

### 6.1 风险与安全约束

1. **OpenSCAD 外部拉取与许可合规**：`BundleOpenSCAD.cmake` 默认从 `files.openscad.org` 下载 `OpenSCAD-2026.11-RC0`（~Win64 ZIP）。离线 CI/内网构建必须提供开关隔离以免 configure 阶段阻塞，且发布包须保留 `OpenSCAD-NOTICE.txt`（运行侧已限制独立进程与内存上限并禁用 `include`/`use`/`import`）。
2. **API Key 与隐私红线**：`AIPrintAssistantCredentials` 必须独占使用 OS 级 `wxSecretStore`（按 `provider + datadir` SHA-256 隔离），严禁明文落盘、`McpJournal` 泄漏或注入 WebView JS；外部 LLM HTTP 必须经过 `Http::post_external()`，严格隔离本地打印机局域网 Token 与 Cookie。
3. **`LivePreview` 检查点并发冲突**：若在未关闭的 Preview 事务期间收到外部 MCP 或插件的 `Mutate` 调用，提交后必须立即失效当前 AI 检查点（显示 `"Changed manually"`），严禁后续 `Dismiss` 回滚外部变更。
4. **编码与构建规范**：所有新增 C++/Markdown 文件必须为 **UTF-8 无 BOM**，并遵循 [.agents/skills/build-snapmaker-orca/SKILL.md](file:///c:/gitlab/plugin/.agents/skills/build-snapmaker-orca/SKILL.md) 规范构建验证。

### 6.2 启动实现前待确认的 3 项决策

1. **OpenSCAD 打包默认开关**：CMake 中 `SNAPMAKER_BUNDLE_OPENSCAD` 是否默认设为 `OFF`（或仅在检测到本地缓存压缩包 / 显式传 `-DSNAPMAKER_BUNDLE_OPENSCAD=ON` 时才下载打包）？
2. **默认 AI Provider 配置**：是否保留上游默认的 `Snapmaker AI Gateway`（`deepseek-flash`），还是调整为其他默认网关/模型？
3. **阶段 3 排期节奏**：M-AI-3（MCP 能力增补、`ScreenCapture` 截图复用与 WebView 宿主契约补齐）是紧随阶段 2 一并交付，还是在阶段 2 稳定上线后作为下一迭代独立排期？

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
