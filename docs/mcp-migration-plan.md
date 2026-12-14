# Snapmaker_Orca MCP 能力移植与插件共底座实施计划

> **适用范围**：将上游 `OrcaSlicer/OrcaSlicer`（`main` 分支，参考提交 `d499ba2d`）的原生 C++ MCP 服务端与统一自动化框架移植至 `Snapmaker_Orca`（当前仓库 `c:\gitlab\plugin`），结合本地插件体系抽取统一的 `GUI/Operations` 共享底座，同时支撑外部 MCP 客户端、Python 插件系统与内置 AI 助手底座。MCP 两周年扩展协议（`tasks` / `Elicitation` / `Skills over MCP`）目前**暂缓实施**，统一收敛至文末 [第 8 节](#8-后续-mcp-新特性演进预留暂缓) 预留说明。

> [!NOTE]
> **当前实施状态（M0–M3 + 上游全非 CAD 能力同步 + M-AI 全量融合已完成）**
> - **已落地基座与对齐扩展（M0–M3 + Wave 1–3 上游同步 + M-AI）**：`libslic3r_automation`（M0，含 `McpJournal` / `McpReplay` / `ImageContent` / `McpCore::set_mutate_observer`）、GUI MCP 运行时与 **136 个原生工具（14 大分组：112 个上游对标工具 + 24 个零重叠 AI/高阶模型/混色/预览工具，同步语义增强 6 个既有上游工具与 12 个 AI 增强工具）**、Windows WGC/`PrintWindow` 截屏与实时 Matroska MKV 录屏（`ScreenCapture_win.cpp`、`MkvWriter`）、插件系统双向集成 `orca.register_operation()` / `orca.host.tools` 与向内置 AI 对话自动注入，以及共享操作层 **`src/slic3r/GUI/Operations/`（含 `AiPreviewOps` / `AiPreviewSession` 实时预览事务与 `ProjectOps`/`PresetOps`/`ObjectOps` 上游补齐）** 均已完成，详细接口参考见 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)。
> - **后续 MCP 新特性暂缓**：鉴于当前主流外部 AI 客户端对 MCP 两周年三项新扩展的支持尚不均衡（详见 [第 8 节](#8-后续-mcp-新特性演进预留暂缓)），且内置 AI 助手可直接同进程调用 `McpCore` 与 `GUI/Operations/`，新版协议扩展已从主线里程碑抽离并暂缓，待客户端生态成熟后作为 `McpProtocol` 纯增量启用。

---

## 1. 背景与目标

### 1.1 上游演进与侧边对话核心结论

结合对上游 `OrcaSlicer` 最新代码及前置侧边调研（*MCP Client Stdio Call Mechanism*）的分析，核心结论如下：

1. **上游已从“早期 CAD 专用 Socket”演进为全切片器原生 MCP 架构**：
   - 将 wx 无关逻辑抽离为静态库 `src/libslic3r_automation`，上层在 `src/slic3r/GUI/Mcp/` 与 `src/slic3r/GUI/Operations/` 实现统一自动化运行时，覆盖项目、模型对象、热床、预设、耗材、打印机、视图、插件、录屏等全切片器能力。
   - **双传输入口与 `--mcp-stdio` 懒启动机制**：
     - **HTTP 入口**（`McpEndpoint`）：绑定回环地址 `127.0.0.1:<port>/mcp`，采用 Stateless Streamable HTTP，使用随机 Bearer Token 鉴权（存储于 `<datadir>/mcp/token`，支持环境变量覆盖）。
     - **Stdio 入口**（`McpStdioBridge`）：通过 `--mcp-stdio` 启动轻量桥接进程。在 GUI 未启动时，直接利用静态注册的 `CommandCatalog` 在进程内离线应答 `initialize` / `server/discover` / `ping` / `tools/list`（`answer_offline()`）；仅在真正收到 `tools/call` 时，才读取 `<datadir>/mcp/server.json` 或按需拉起 GUI 实例并转发请求，避免普通对话误弹窗。
2. **上游与插件系统已深度双向融合**：
   - 底层沉淀 `GUI/Operations/` 纯 C++ 业务操作层，供 GUI、MCP 工具与 `orca.host` 共享；
   - 插件可通过 `orca.register_operation()` 动态注入 `plugin.<key>.<name>` 工具；
   - 插件可在 Worker 线程通过 `orca.host.tools` 反调 MCP 工具，并受 `PluginAuditManager` 独立 `tools` 权限与调用日志管控。
3. **上游对齐基线与后续协议演进方向**：
   - 上游已实现 `2026-07-28` Stateless Core（`server/discover`、per-request `_meta` 版本、`Mcp-Method` / `Mcp-Name` 请求头）与传统 `2025-11-25` / `2025-06-18` 握手兼容，并通过 `{status: "running" | "blocked_by_dialog", job}`、`app_wait` / `job_cancel` 与 `ModalTracker` + `dialog_answer` / `dialog_auto_answer` 支撑主流客户端（Claude Code / Cursor / Codex CLI / 内置 AI 助手）。
   - **MCP 两周年协议扩展**（`tasks` / `Elicitation` / `Skills over MCP`）目前受限于主流外部客户端支持度不均衡，已抽离至 [第 8 节](#8-后续-mcp-新特性演进预留暂缓) 作为后续演进预留，当前主线聚焦于稳定落地并验证 M0–M2。

### 1.2 本项目移植目标

- **零新增第三方 C++ 依赖**：复用仓库已有的 Boost 1.84（`boost::beast` / `boost::asio`）、`nlohmann/json`、`pybind11` 与 `Catch2 v3`。
- **MCP 与插件系统统一共享底座**：`libslic3r_automation` 保持纯 wx-free 新增目录，GUI 层将可复用业务逻辑下沉至 `src/slic3r/GUI/Operations/`，由 MCP 工具层与 Python 插件宿主层（`PluginHost*`）共同复用，保证能力语义与弹窗处理完全一致。
- **按需裁剪与去耦合**：剥离上游强绑定的 `SpeedDial` / `ActionRegistry` 命令面板及 `CAD`（Design Tab）模块，聚焦切片器核心场景与插件生态。
- **兼容主流 MCP 客户端并预留平滑演进**：全面支持 `2026-07-28` Stateless Core 与 `2025-11-25` / `2025-06-18` 协议握手及 `--mcp-stdio` 桥接，并为后续可选扩展保留清晰的 `McpProtocol` 增量接口（见 [第 8 节](#8-后续-mcp-新特性演进预留暂缓)）。

---

## 2. 现状差距分析（Baseline & Delta）

### 2.1 当前仓库基础与上游对照

| 模块 / 能力维度 | `Snapmaker_Orca` 现状 (`c:\gitlab\plugin`) | 上游 `OrcaSlicer` (`main` `d499ba2d`) | 移植与演进策略 |
| --- | --- | --- | --- |
| **依赖底座** | Boost 1.84（含 `boost/beast.hpp`）、`nlohmann/json`、`pybind11`、Catch2 v3 | 同源依赖 | **直接复用**，不新增第三方库 |
| **CLI 与入口** | `src/Snapmaker_Orca.cpp/.hpp` | `OrcaSlicer.cpp` 含 `--mcp` / `--mcp-port` / `--mcp-stdio` / `--run` | **适配移植**：在 `Snapmaker_Orca` 入口接入相同启动参数 |
| **自动化无 wx 核心** | **已落地**：`src/libslic3r_automation/`（含 `McpJournal`、`McpReplay`、`ImageContent`）+ `tests/automation/` | `src/libslic3r_automation/` 静态库 + `tests/automation/` | **已对齐**：独立 wx-free 编译，覆盖协议/目录/鉴权/守护/日志回放单测 |
| **共享操作层** | **已落地**：`src/slic3r/GUI/Operations/`（10 模块：`Outcome`、`UiThread` + `ProjectOps`、`PlateOps`、`PresetOps`、`PluginOps`、`FilamentOps`、`PreferenceOps`、`ObjectOps`、`PrinterOps`） | `GUI/Operations/*`（11 业务模块 + `Outcome` / `RunStatus`） | **共底座已对齐主力域**：MCP 工具与 Python 插件宿主已共用 `GUI/Operations/`；未纳入 `GizmoOps` 与独立 `ExportOps`/`InstallOps`（导出与安装已并入 `ProjectOps`/`PluginOps`/`PresetOps`） |
| **MCP 运行时与工具集** | **已落地**：`src/slic3r/GUI/Mcp/`（含 `ScreenCapture_win`、`MkvWriter`、`UiInspector`）+ **136 个原生工具（14 大分组：112 个上游非 CAD 工具 + 24 个 AI/高阶模型/混色/预览工具）**，详见 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html) | `McpEndpoint`、`AutomationRuntime`、`Tools/*`（139 个非 CAD 工具） | **上游非 CAD 核心路径与 AI 全能力已全量齐平**：按“语义增强原工具 + 零重叠补差”完成同步（见 [第 6 节](#6-能力差距评估支持内置-ai-助手--对标上游-orcaslicer)） |
| **命令面板 / SpeedDial** | 无 `ActionRegistry.hpp` / `SpeedDial.hpp` | `CommandCatalog` 与 `ActionRegistry` 互绑 | **去耦简化**：保留 `CommandCatalog` 统一注册与 `CommandSource` 机制，移除 `SpeedDial` 专属字段与 UI 耦合 |
| **插件系统集成** | **已落地**：`PluginOperations`、`PluginHostTools`、`McpPluginCaller`、`PluginTools`（6/6）、`tools` 审计权限 | 同源双向集成 | **已全量齐平**：双向调用、权限持久化、卸载即回收、`plugin_install_local` 与共享 `GUI/Operations/` 均已打通 |
| **GUI 观测、截图与回放** | **已落地**：`UiInspector`（8 个 GUI 工具，支持 `wx`/`menu`/`toolbar`/`gizmo`/`object_list`/`plate`/`webview` 多域遍历、`mouse_gesture`、`menu_invoke`、`webview_list`/`webview_run_javascript`）、`ScreenCapture_win`（Win32 WGC/`PrintWindow`）、`MkvWriter`（`recording_start`/`stop`/`status`）、`ModalTracker`（`dialog_*`）、`McpJournal`/`McpReplay` | `UiInspector`、`ModalTracker`、`ScreenCapture`、Web `page_agent.js` | **核心观测、手势、WebView JS 与录屏回放已全量齐平**；仅 [第 8 节](#8-后续-mcp-新特性演进预留暂缓) 协议扩展按需暂缓 |
| **MCP 两周年特性** | 暂缓 | 仅含 `2026-07-28` Stateless Core；无标准 `tasks` / `Elicitation` / `skills` | **抽离并暂缓**：已从主线里程碑移至 [第 8 节](#8-后续-mcp-新特性演进预留暂缓) 作为后续演进预留 |

### 2.2 关键差异化决策

1. **端口与发现文件隔离**：上游默认端口为 `13619`，软件内置 WebView 页面 HTTP 服务（`PAGE_HTTP_PORT`）占用了 `13629`，为避免与原版 OrcaSlicer 或内置页面服务冲突，Snapmaker_Orca 采用独立默认端口 `13639`（仍支持 `--mcp-port` 与偏好设置自定义）以及独立的 `<datadir>/mcp/server.json` 与 `token`。
2. **不强绑 CAD 与 SpeedDial**：本地不包含 `src/slic3r/GUI/CAD/` 与 `ActionRegistry`，所有 `CommandCatalog` 注册不依赖 `tool_atlas.json`，`Design` 工具族不做 `leave_out` 或统一标记为“当前版本不支持”。
3. **MCP 与插件系统共底座（`GUI/Operations/`）**：
   - 将可复用业务逻辑沉淀到 `src/slic3r/GUI/Operations/`，由 MCP 工具层（`GUI/Mcp/Tools/*Tools.cpp`）与 Python 插件宿主（`PluginHost*`）共同复用，保证插件原生 API 与 MCP 能力行为完全一致，同时避免侵入 `Plater.cpp` / `Tab.cpp` 内部细节。

---

## 3. 目标架构设计

```mermaid
flowchart TB
    subgraph Clients["外部客户端 / 内置 AI 助手"]
        HTTP_C["HTTP MCP Client\n(Claude Code / Cursor / Codex)"]
        STDIO_C["Stdio MCP Client\n(Claude Desktop / CLI)"]
        BUILTIN_AI["内置 AI 助手底座\n(同进程直调 McpCore / Operations)"]
    end

    subgraph Transport["传输与协议适配层"]
        BRIDGE["Snapmaker_Orca --mcp-stdio\n(McpStdioBridge: 离线握手/Tools/懒启动)"]
        ENDPOINT["McpEndpoint\n(127.0.0.1:13639/mcp, Bearer Token, Origin/Host 校验)"]
        PROTO["McpProtocol\n(2026-07-28 Stateless + Legacy 2025-11-25/06-18)"]
    end

    subgraph Core["libslic3r_automation (wx-free 核心)"]
        RUNTIME["AutomationRuntime & McpCore\n(参数校验 / 三态 Guard / 作用域 / ActivityLog)"]
        JOBS["JobRegistry\n(异步 Job 注册表 + app_wait / job_cancel)"]
        CATALOG["CommandCatalog\n(静态 NativeCommand + 动态插件源)"]
        INVOKER["UiInvoker (跨线程 wx 主线程封送)"]
    end

    subgraph AppLayer["共享业务底座与插件层"]
        TOOLS["GUI/Mcp/Tools/*Tools.cpp\n(MCP 薄适配层 + ModalTracker / dialog_*)"]
        OPS["src/slic3r/GUI/Operations/\n(统一共享业务底座：MCP 与插件共用)"]
        PLUGIN["src/slic3r/plugin/\nPluginHost* / PluginOperations / PluginHostTools\nPluginAuditManager (tools 权限)"]
        HOSTS["Plater / Tab / Sidebar / GCodeViewer / PrinterAgent"]
    end

    HTTP_C -- "Stateless Streamable HTTP" --> ENDPOINT
    STDIO_C -- "stdin/stdout JSON-RPC" --> BRIDGE
    BUILTIN_AI --> RUNTIME
    BRIDGE -. "tools/call 懒拉起并转发" .-> ENDPOINT
    BRIDGE -. "离线静态目录" .-> CATALOG
    ENDPOINT --> PROTO --> RUNTIME
    RUNTIME --> JOBS
    RUNTIME --> CATALOG
    RUNTIME --> INVOKER --> TOOLS --> OPS --> HOSTS
    PLUGIN --> OPS
    PLUGIN <--> |"双向调用 / 工具注入"| CATALOG
    PLUGIN --> RUNTIME
```

---

## 4. 分阶段实施计划与里程碑（M0 – M2）

### Phase 0（M0）：wx 无关自动化核心库与双传输基线（已完成）

- **阶段目标**：以纯新增目录方式建立可独立编译、独立单测的 `libslic3r_automation` 核心库及 HTTP / Stdio 双通道协议骨架，与现有 `libslic3r_gui` 业务层完全隔离。
- **核心工作项**：
  1. 新建 `src/libslic3r_automation/` 并接入 `src/CMakeLists.txt`（置于 wxWidgets 配置之前，确保零 wx 依赖编译约束）。
  2. 移植并裁剪核心组件：`CommandCatalog` / `CommandTypes`（去除 SpeedDial 耦合）、`McpArguments`、`McpCore`、`JobRegistry`、`UiInvoker`、`McpPaths`、`McpToken`、`McpSetup`、`McpServerInfo`。
  3. 移植 `McpHttpServer`（基于 Boost 1.84 `boost::beast`，绑定 `127.0.0.1:13639`，实现 `Host`/`Origin` 防 DNS Rebinding 校验、常时间比较 Bearer Token、防子进程句柄继承）。
  4. 移植 `McpProtocol`（实现 `2026-07-28` Stateless Core 的 `server/discover`、`Mcp-Method`/`Mcp-Name`、`ttlMs`/`cacheScope`，以及 `2025-11-25`/`2025-06-18` `initialize` 握手）。
  5. 移植 `McpStdioBridge`，实现 `--mcp-stdio` 离线 `CommandCatalog` 应答与读取 `<datadir>/mcp/server.json` 的按需拉起逻辑。
  6. 移植基础工具 `catalog_tools`（`tool_list` / `tool_describe` / `tool_call`）与探测工具（`app_state` / `app_wait`），并建立 `tests/automation/` 单测集。
- **里程碑验收标准（M0 Exit Criteria）**：
  - `libslic3r_automation` 与 `automation_tests` 在不链接 wxWidgets 的条件下编译通过；
  - 单元测试覆盖：`initialize` 与 `server/discover` 协议协商、Token 校验与 401/403 拒绝（非法 Token / 跨源 Origin / 非回环 Host）、`McpArguments` 校验与 `normalize_arguments`、离线模式下 `McpStdioBridge` 对 `tools/list` 的准确应答。
- **验证命令**：
  - 本地编译与自动化内核单测（Windows Release）：
    `.\build_release_vs2022.bat slicer`
    `ctest --test-dir build --output-on-failure -R "automation"`

---

### Phase 1（M1）：GUI 运行时、共享业务底座与弹窗对齐（已完成）

> [!NOTE]
> **已完成收口**：M1 先以薄适配工具跑通闭环，随后已完成与上游一致的收口——抽出统一的 `src/slic3r/GUI/Operations/` 共享底座（供 MCP 工具与 Python 插件宿主共同复用），并接入对齐上游的 `ModalTracker` 与 `dialog_answer` / `dialog_auto_answer` 弹窗处理机制。

- **阶段目标**：接入 GUI 侧 MCP 运行时、全量核心工具、`GUI/Operations/` 共享底座与统一弹窗追踪/应答机制，打通外部客户端与内置底座的端到端切片闭环。
- **核心工作项**：
  1. **宿主集成触点**：在 `src/CMakeLists.txt`、`src/Snapmaker_Orca.cpp`（`--mcp` / `--mcp-port` / `--mcp-stdio`）、`GUI_App.hpp/.cpp`（`AutomationRuntime`、`McpEndpoint` 与 `ModalTracker` 生命周期）及 `Preferences.cpp`（AI / MCP 设置页）完成接线。
  2. 在 `src/slic3r/GUI/Mcp/` 接入 `AutomationRuntime`、`McpEndpoint`、`ModalTracker` 与 `ActivityLog`。
  3. **统一共享业务底座与核心工具（`src/slic3r/GUI/Operations/` + `GUI/Mcp/Tools/*Tools.cpp`）**：
     - 抽取 `GUI/Operations/`（`Outcome`、`UiThread`、`PresetOps`、`ProjectOps`、`PlateOps`、`PluginOps`），作为 MCP 工具与插件宿主层共用基座；
     - 在 `GUI/Mcp/Tools/` 中提供 23 个原生工具，涵盖应用/任务/弹窗控制（`app_state`、`app_wait`、`job_cancel`、`dialog_answer`、`dialog_auto_answer`）、目录检索（`tool_list`、`tool_describe`、`tool_call`）、工程与盘面操作（`project_import` / `project_save` / `project_export_gcode`、`plate_arrange`、`plate_slice` 等）、预设与参数读写（`preset_list`、`preset_select`、`settings_get` / `settings_set`）及插件生命周期管理。
  4. 在 `Preferences` 增加 **AI / MCP 设置页**（默认关闭；显示端口、地址、Token 重置、一键生成 Claude Code / Cursor / Codex / Claude Desktop 配置片段）。
  5. 新增停靠面板 `AgentActivityPanel`（`View → Agent Activity`），实时展示自动化调用记录并脱敏敏感信息。
- **里程碑验收标准（M1 Exit Criteria）**：
  - 通过外部 AI 客户端分别经 **HTTP** 与 **`--mcp-stdio`（冷启动懒拉起 GUI）** 两种方式，完成最小闭环：“导入 STL → 修改层高/填充参数 → 触发切片 → 读取打印耗时/耗材用量 → 导出 G-code”；
  - 模态弹窗打开时，`Mutate` 类工具稳定返回 `blocked_by_dialog` 提示且不阻塞/不崩溃 wx 主线程，可通过 `dialog_answer` / `dialog_auto_answer` 安全处理；
  - `slic3rutils_tests` 中的 MCP 与 CommandCatalog 用例全部通过。
- **验证命令**：
  - `.\build_release_vs2022.bat slicer`
  - `ctest --test-dir build --output-on-failure -R "Mcp|CommandCatalog"`

---

### Phase 2（M2）：插件系统双向融合（已完成）

- **阶段目标**：打通 `src/slic3r/plugin/` 与 MCP 运行时及 `GUI/Operations/` 共享底座的双向通道，让插件既能复用切片器工具能力，也能作为工具提供者向 AI 暴露自定义能力。
- **核心工作项**：
  1. **插件提供 MCP 工具（Plugin → MCP）**：
     - 移植 `src/slic3r/plugin/PluginOperations.hpp/.cpp` 并在 `orca` Python 模块暴露 `orca.register_operation()`；
     - 在 `PluginManager` 加载/激活/卸载时自动 `stage()` / `activate()` / `remove_plugin()`，将其作为动态 `CommandSource` 挂载到 `CommandCatalog`（命名规范 `plugin.<plugin_key>.<name>`，可通过 `tool_list` / `tool_describe` / `tool_call` 发现和执行）。
  2. **插件调用 MCP 工具（MCP → Plugin，via `orca.host.tools`）**：
     - 移植 `src/slic3r/plugin/host/PluginHostTools.hpp/.cpp` 与 `src/slic3r/GUI/Mcp/McpPluginCaller.cpp`，在 Python 宿主模块暴露 `orca.host.tools.call()` / `list()` / `describe()`；
     - 即使外部 MCP HTTP 端点未开启，`admit_plugin_call()` 也支持按需拉起无端口 `AutomationRuntime` 执行调用；Python 插件宿主能力（`PluginHostPresets/Scene/Ui` 等）同步收敛复用 `GUI/Operations/`，确保插件原生 API 与 MCP 能力行为一致。
  3. **权限审计与生命周期管理**：
     - 在 `PluginAuditManager` 中新增 `tools` 权限项（支持 `orca.request_permissions(tools=True)` 声明及首次调用时弹窗授权）；在 `PluginsDialog` 权限页与 `AgentActivityPanel` 中可视化展示插件调用记录；
     - 严格隔离线程与生命周期：禁止在 UI 线程同步调用 `orca.host.tools`；插件卸载或权限撤销时立即停止接受其新调用并结束其作用域；
     - 在 `src/slic3r/GUI/Mcp/Tools/PluginTools.cpp` 中经 `PluginOps` 封装插件生命周期工具（`plugin_list`、`plugin_enable`、`plugin_reload`、`plugin_uninstall`、`plugin_refresh`）。
- **里程碑验收标准（M2 Exit Criteria）**：
  - 未声明 `tools` 权限的插件调用 `orca.host.tools.call()` 时抛出 `ToolError(code="tools_not_allowed")` 并触发安全授权提示，授权后可正常调用；
  - 示例插件注册的 `plugin.<key>.<name>` 操作可被 AI 通过 `tool_list` 发现并调用执行，插件卸载或禁用后立即从目录移除且无法再调用；
  - 新增并跑通插件工具双向调用的 C++/Python 集成测试。
- **验证命令**：
  - `.\build_release_vs2022.bat slicer`
  - `ctest --test-dir build --output-on-failure -R "plugin|Plugin"`

---

## 5. 里程碑总览与协议兼容性矩阵

### 5.1 里程碑总览表

| 里程碑 | 阶段名称 | 状态 | 核心交付物 | 前置依赖 | 核心验收门禁 |
| --- | --- | --- | --- | --- | --- |
| **M0** | wx 无关核心与双传输基线 | **已完成** | `libslic3r_automation`、`McpHttpServer`、`McpProtocol`、`McpStdioBridge`、`automation_tests` | 无 | 无 wx 编译通过；HTTP 鉴权/安全校验与 `--mcp-stdio` 离线 `tools/list` 测试全绿 |
| **M1** | GUI 接入、共享底座与弹窗对齐 | **已完成**（含 `Operations` 收口与 `dialog_*` 对齐） | `AutomationRuntime`、`McpEndpoint`、`Preferences` AI 页、`AgentActivityPanel`、`GUI/Operations/` 共享底座、`ModalTracker`、`dialog_answer`/`dialog_auto_answer`、首批 23 个原生工具 | M0 | 外部客户端通过 HTTP 与 Stdio 冷启动完成“导入→改参→切片→导出”闭环；插件与 MCP 共享同一套 `GUI/Operations/` 实现 |
| **M2** | 插件系统双向融合 | **已完成** | `PluginOperations`、`PluginHostTools`、`McpPluginCaller`、`PluginAuditManager` `tools` 权限、`PluginTools` | M1 | 插件动态工具可被发现执行且卸载即回收；`orca.host.tools` 受审计弹窗拦截与日志追踪 |
| **M3** | 上游全业务域能力对齐与接口参考手册 | **已完成**（含 Wave 1–3 上游同步） | 完成 `112` 个上游非 CAD 通用工具（`App`、`GUI`、`Project`、`Plate` 含自定义层 G-code 与 9 大类校准、`Objects` 贴地/测距/Brim/可变层高/子零件/拼装/缩放、`Preset` 导入导出/页面枚举/模式切换/厂商安装、`Recording` Win32 WGC + MJPEG MKV 录屏与回放）与 `ImageContent` 支持 | M2 | `automation_tests` / `mcp_catalog_tests` / `automation_gui` 全量校验通过 |
| **M-AI** | 内置 AI 打印助手与 MCP 全量融合（含 Option B） | **已完成** | 增强既有 `ObjectTools`/`FilamentTools`（含 `object_id` 与 `preview` 支持）+ 新增 24 个零重叠工具（`libslic3r_automation` 保持 100% 中立，全量 **136 个原生工具 / 14 大分组**）；内置 AI 助手在消费端通过 `AiAssistantToolPolicy` 白名单策略维持不变（暴露与上游全对齐的 **28 个核心原生 MCP 工具** + OpenSCAD 条件 2 个，硬屏蔽 8 个元/历史/事务提交工具，默认隔离 98 个工具与外部插件），并经 `McpCore::call(..., {"ai_assistant", "builtin"})` 记录到 `Agent Activity` | M3 | Release 构建全部通过；`mcp_catalog_tests.exe` 校验 **136/136（1617 断言 / 6 用例通过）**；CTest `plugin_audit`/`plugin_mcp`/`automation:`/`automation_gui:`/`ai_assistant:` **144/144 真实测试用例通过**（`#48` 系 Catch2 测试发现误采集 `StaticPrintConfigs` 初始化追踪输出所致） |

### 5.2 MCP 客户端协议兼容矩阵（当前基线）

> [!TIP]
> **主流客户端实测支持现状（2026-12 基线）**：**Claude Code** 为 MCP 两周年新扩展（`tasks` / `Elicitation` / `Skills`）的原生参考实现；**Cursor**（v2.4+）与 **VS Code / GitHub Copilot** 对扩展协议仍在持续演进与适配中；**Codex CLI** 等终端 Agent 仍以核心 `tools/list` + `tools/call` 为最小公约数基线。因此当前优先以 `2025-11-25` + `2026-07-28` Core 稳定交付，新特性留作按需开启的协议增量（见 [第 8 节](#8-后续-mcp-新特性演进预留暂缓)）。

| 客户端档位 | 握手与能力发现 | 长任务与异步执行 | 用户确认与弹窗处理 | 工作流指引获取 |
| --- | --- | --- | --- | --- |
| **2026 Stateless Core 客户端**<br>(`2026-07-28` 协议) | `POST /mcp` + per-request `_meta`、`server/discover` | `JobRegistry` + 短预算超时返回 `{status: "running", job}`，配合 `app_wait` / `job_cancel` | 高危/缺参通过显式控制参数与 `isError` 指引；模态阻塞由 `ModalTracker` + `dialog_answer` / `dialog_auto_answer` 处理 | 使用精简 `instructions` + `tool_describe` 与 `examples` |
| **传统握手客户端**<br>(`2025-11-25` / `2025-06-18` / `--mcp-stdio`) | 传统 `initialize` 握手或 `--mcp-stdio` 离线桥接按需拉起 GUI | 同步执行或退回 `app_wait` / `job_cancel` | 同上（显式参数 + `dialog_answer` / `dialog_auto_answer` 兜底） | 使用 `instructions` + `tool_describe` |
| **内置 AI 助手底座**<br>（同进程直调） | 同进程直连 `McpCore` 与 `GUI/Operations/` | 直接持有 `job_id` 与进度回调，调用 `jobs().cancel()` | 侧边栏 UI 渲染确认卡片，用户确认后直接重调对应操作 | 直接读取内置提示词/知识库工具 |

---

## 6. 能力差距评估：支持内置 AI 助手 & 对标上游 OrcaSlicer

### 6.1 支持内置 AI 助手所需底层能力差距（对标 `feature/ai-print-assistant`）

在底层调度骨架层面，目前已落地的 `McpCore`（含 `set_mutate_observer`）、`CommandCatalog`、`JobRegistry`、`UiInvoker`、`ModalTracker` 与 `GUI/Operations/` **已 100% 满足同进程内置 AI 助手、插件与外部客户端统一编排需求**。具体能力对照如下：

| 能力维度（对标 `feature/ai-print-assistant`, `f635eab`） | 当前底座状态 | 具体落地说明 |
| --- | --- | --- |
| **1. 工具目录、消费端策略隔离与 `Agent Activity`** | **已全量打通（Zero-Core-Leak）** | `libslic3r_automation` 核心层保持中立开放全量 **136** 工具（外部 MCP / Python 插件可通过 `orca.host.tools` 自定策略）；内置 AI 助手仅在消费端 `AIPrintAssistantDialog.cpp` 通过 `AiAssistantToolPolicy` 白名单放行 **28 个**核心原生 MCP 工具（含 `gizmo_open`、`plater_native_action`、`preview_status` 及按需 OpenSCAD，硬屏蔽 8 个高危/元工具，默认隔离 98 个工具与外部插件，确保上游能力同步**零影响** AI 助手业务行为），统一经非阻塞 Worker 线程调用 `McpCore::call(..., {"ai_assistant", "builtin"})` 实时写入 `Agent Activity` 与 `McpJournal` |
| **2. 基础切片与保护式改参闭环** | **已全量打通** | `project_*`、`preset_*`、`settings_*`、`plate_*`、`filament_*` 与 `ai_context_snapshot`、`settings_propose` 完整覆盖（含 18 项 `keep_default` 非阻塞确认码 `keep_default_confirmation_required` 转 UI 确认卡片恢复、Printer 只读保护及 `settings_propose` 跨作用域确认） |
| **3. 模型上下文、几何特征检测与编辑（M01–M21 + OpenSCAD）** | **已全量打通（只补差不重复）** | `ObjectTools`（`object_list`、`object_transform`、`object_delete` 含 `volume_id`、`object_clone`、`object_rename`、`object_mirror`、`object_split`、`object_add_primitive`、`object_set_filament`、`object_auto_orient`、`object_fix`）全面支持 `object_id` 与 `preview`；`Objects`/`Filament`/`View`/`Plate`/`AI` 补齐 12 个高阶造型/涂绘/布尔/切割/文字/修改器/混色/交接工具、`model_features_detect` 与 `model_generate_openscad`（支持接入活动 `LivePreview` 并附带渲染图） |
| **4. 高级参数检索与切片深度分析** | **已全量打通** | `settings_list` 全文检索、`plate_slice_stats`，以及 `slice_context_get`（Z 高度带刀路抽样）与 `gcode_read`（绑定 `slice_id` 有界读取）均已纳入 MCP |
| **5. 打印专家知识库**（`search_knowledge` / `snapmaker_knowledge.json`） | **已落地** | 已移植 `snapmaker_knowledge.json`，并在 `"AI"` 分组注册只读工具 `knowledge_search` 供内置助手、插件与外部客户端共同检索 |
| **6. 累计实时预览事务（`Apply / Dismiss / Revert` & 实时失效）** | **已全量打通** | 共享 `AiPreviewSession` 统一托管 `LivePreview`，`preview_status`/`preview_apply`/`preview_dismiss`/`preview_revert` 已开放至 MCP；外部 MCP/插件 `Mutate` 成功后经 `McpCore::set_mutate_observer` 立即推送面板更新为 `"Changed manually"` |
| **7. 多模态视觉上下文**（3D 视图 / 窗口截图） | **已满足且双向反哺** | `ScreenCapture`（`window_screenshot` / `window_save_screenshot`）与 `view_set` / `view_get` 已落地；`AIPrintAssistantPanel` 已集成 `"3D View"` 一键截图附件按钮 |

### 6.2 对标上游 `OrcaSlicer`（`main` `d499ba2d` / `4d70f355`）MCP 能力差距

架构内核（`libslic3r_automation`）、双纪元协议、安全机制、弹窗对齐（`ModalTracker` + `dialog_answer` / `dialog_auto_answer`）、Win32 WGC/`PrintWindow` 截图、MKV 真实时间戳录屏回放与插件双向融合已与上游高度对齐；完成 Wave 1–3 非 CAD 上游能力同步后，本地已累计注册 **136 个原生工具（14 大分组：112 个上游对标通用工具 + 24 个源于 `feature/ai-print-assistant` 的 AI/造型/混色/预览工具）**，完整接口文档见 [mcp-api-reference.html](file:///c:/gitlab/plugin/docs/mcp-api-reference.html)。

| 能力域 / 模块 | 本地现状 (`c:\gitlab\plugin`) | 上游 `OrcaSlicer`（非 CAD） | 差距与后续优先级说明 |
| --- | --- | --- | --- |
| **内核与传输协议**（`libslic3r_automation` / `Endpoint` / `StdioBridge`） | **已齐平**（含 `ImageContent`、`McpJournal`、`McpReplay`） | 同源内核与协议 | 本地已额外完成 `13639` 端口避让与 Windows `SO_EXCLUSIVEADDRUSE` |
| **插件双向融合 & `PluginTools`** | **6 / 6（100% 齐平）** | 6 个工具 + 双向通道 | 含 `plugin_install_local`、权限审计、动态工具注册与卸载回收，已全部齐平 |
| **弹窗、手势与 WebView 控制**（`DialogTools` + `GuiTools`） | **10 个**（`Dialogs` 2 + `GUI` 8） | 9–11 个工具 | 已齐平 `dialog_*`（2）与 `widget_list`（`wx`/`all`/`menu`/`toolbar`/`gizmo`/`object_list`/`plate`/`webview` 8 域遍历）、`widget_click`、`widget_set_value`、`keyboard_press`、`mouse_gesture`、`menu_invoke`、`webview_list`、`webview_run_javascript` |
| **目录 / 应用 / 工程 / 托盘 / 预设** | **49 个**（`Catalog` 3、`App` 10、`Project` 8、`Plate` 14、`Preset` 14） | 核心目录与配置全集 | 已齐平通知摘要 `app_state.notifications`、Boost.Log `app_log` / `app_set_log_level`、`app_benchmark_3d_scene`、`.zip` 导入、`sliced_3mf`/`gcode_3mf`（`all_plates`）/`toolpaths_obj`/`per_object` 导出、`plate_get/set_custom_gcode`、9 大类 `calibration_generate_test`、`preset_import/export`、`settings_list_pages`、`settings_set_mode`、`preset_list_vendors`、`preset_install_bundle` |
| **对象级编辑**（`ObjectTools` + `ObjectOps`） | **33 个**（24 既有/AI + 9 上游核心对齐） | 37 个工具 | 已补齐 `object_lay_on_face`、`object_measure`、`object_set_brim_ears`、`object_set_variable_layer_height`、`part_add`、`part_replace`、`object_assemble`、`object_drop`、`object_scale_to_fit`（保留 AI 原生 `object_text`/`object_paint_surface`/`object_boolean`/`object_cut`/`object_simplify`） |
| **耗材 / 设备 / 视图 / 录屏回放** | **26 个**（`Filament` 7、`Printer` 5、`View` 5、`Recording` 9） | 同等能力域 | 已补齐 Win32 WGC/`PrintWindow` 截屏与实时 Matroska MKV 录屏（`MkvWriter`：`recording_start` / `recording_stop` / `recording_status`）；仅未移植绑定第三方私有云/AMS 固件的直接下发打印与硬件标定接口 |

> **剩余上游差异说明**：除 [第 8 节](#8-后续-mcp-新特性演进预留暂缓) 暂缓的协议扩展（`tasks` / `Elicitation` / `skills`）、强绑定 CAD 模块的 `Design*Tools.cpp` 以及绑定第三方打印固件协议的远程下发打印接口外，当前 **136 个原生工具**已实现上游非 CAD 自动化能力的近全量齐平，同时通过 `AiAssistantToolPolicy` 对内置 AI 助手严格隔离，**不改变**原有 AI 助手业务行为。

---

## 7. 关键工程风险与规避策略

1. **GUI 业务层并发改动与职责边界风险**：
   - **风险**：若直接把复杂逻辑散落在 `Plater.cpp` / `Tab.cpp` 或工具适配层中重复编写，容易产生与业务演进的合并冲突，并导致插件 API 与 MCP 行为漂移。
   - **规避**：`libslic3r_automation` 保持 100% wx-free 物理隔离；可复用 GUI 业务逻辑统一沉淀在 `src/slic3r/GUI/Operations/`，由 MCP 工具层与 Python 插件宿主层共同调用，最小化侵入宿主业务文件。
2. **与原版 OrcaSlicer 端口 / 文件冲突**：
   - **风险**：若本机同时开启原版 OrcaSlicer 与 Snapmaker_Orca，默认端口 `13619` 或同一配置目录会导致绑定抢占与 Token 错乱。
   - **规避**：Snapmaker_Orca 使用独立默认端口（`13639`，避开上游 `13619` 与内置页面服务 `13629`）和自身独立的 `data_dir()`（`<datadir>/mcp/server.json` 与 `token`），并在多开本应用窗口时复用上游“3s 定时接管端口”逻辑。
3. **插件通过 `orca.host.tools` 绕过 Python 审计沙箱**：
   - **风险**：Python 的 `sys.addaudithook` 只审计 Python 代码层面的文件/网络/进程系统调用；而 `orca.host.tools` 调用的是宿主 C++ 代码，审计钩子无法自动拦截。
   - **规避**：必须参照上游，将 `tools` 设为独立高危权限（未显式批准一律拦截并队列弹窗），同时记录每一笔 `[MCP plugin]` 工具调用与路径参数到日志及 `AgentActivityPanel`，并在插件卸载/撤权时立即终止作用域。
4. **wx 主线程死锁与模态弹窗重入**：
   - **风险**：在 wx 主线程同步等待工具调用，或在 `ShowModal()` 嵌套事件循环期间执行 `Mutate` 修改项目，极易导致 UI 死锁或数据损坏。
   - **规避**：严格禁止在 UI 线程或插件页面 UI 回调中同步调用工具（`ScopedToolCallerThread` 限定仅在 Worker 线程调用）；所有变更类操作进入 `UiInvoker` 时必过三态 Guard（`Inspect` / `Recover` / `Mutate`），发现存在模态窗口或后台 Job 运行即按 `blocked_by_dialog` / `busy` 拒绝并交由 `dialog_answer` 处理。
5. **Windows 平台构造与权限细节**：
   - **风险**：Windows 下套接字句柄若被子进程（如切片/Python/打印进程）继承，会导致 GUI 退出后端口仍处于占用状态；同时 Token 文件权限不能依赖 POSIX `chmod 0600`。
   - **规避**：在 Windows socket 创建及 `--mcp-stdio` 拉起子进程时禁用句柄继承（`WSA_FLAG_NO_HANDLE_INHERIT` / `HANDLE_FLAG_INHERIT`）；`<datadir>/mcp/token` 使用 Windows 当前用户独占 DACL 创建；严格按仓库 `.agents/skills/build-snapmaker-orca/SKILL.md` 使用 `build_release_vs2022.bat slicer` 进行 Release 构建验证。

---

## 8. 后续 MCP 新特性演进预留（暂缓）

> [!NOTE]
> **抽离与暂缓原则**：以下能力均属于 `McpProtocol` / `SkillRegistry` 协议增强层，不依赖或返工当前已完成的 `GUI/Operations/`、136 个原生工具与插件双向融合底座。待主流外部 AI 客户端生态普遍支持，或外部 Agent 集成提出明确需求时，再按需增量启用。

- **暂缓原因**：
  1. **外部客户端生态尚未统一**：当前除 Claude Code 外，Cursor、VS Code、Codex CLI 等主流客户端对 MCP 两周年扩展的支持度参差不齐，核心 `tools/list` + `tools/call` 仍是通用最小公约数；
  2. **内置 AI 助手无需等待外部协议**：软件内置 AI 助手可直接同进程调用 `McpCore`、`JobRegistry` 与 `GUI/Operations/`，长任务控制、确认卡片与专家指引均可直接在应用内闭环。

| 预留特性 | 核心协议能力（未来启用方向） | 当前替代方案（已可用） | 备注与安全/兼容性约束 |
| --- | --- | --- | --- |
| **`io.modelcontextprotocol/tasks`（GA）** | 将 `JobRegistry` 扩展为标准 5 态机，实现 `tasks/get` / `tasks/update` / `tasks/cancel`，替代长耗时私有轮询（不实现已废弃的 2025 `tasks/list` / `tasks/result`） | `JobRegistry` + 短超时返回 `{status: "running", job}`，配合 `app_wait` / `job_cancel` | 启用后需保持对无 `tasks` 能力老客户端的 `app_wait` 降级分支 |
| **`Elicitation`（GA）** | 为不可逆/安全阀/多色映射歧义等场景提供 Form-mode / URL-mode 交互确认，与 `tasks`（`input_required`）联动 | 工具显式控制参数 + 结构化 `isError` 指引；`ModalTracker` + `dialog_answer` / `dialog_auto_answer`；内置助手侧边栏卡片确认 | 必须严格保留显式跳过参数，确保无头 CI 与批处理不阻塞 |
| **`io.modelcontextprotocol/skills`（SEP-2640）** | 新增 `SkillRegistry`、只读 `skill://` Resources 与 `skills/list`，分发内置切片指南及插件附带 `SKILL.md` | 精简 `instructions` + `tool_describe`；内置打印专家知识库已通过普通只读工具 `knowledge_search` 开放 | 需在 `skills/list` 暴露 SHA-256 摘要防静默篡改，随仓 Skill 须过 `skillevaluator validate --tiers 1` |

> **观测增强落地注记**：多模态窗口截图（`ScreenCapture` / `window_screenshot` / `window_save_screenshot`）与调用日志/会话回放（`McpJournal` / `McpReplay`）已于 M3 独立于上述三项扩展协议提前完成落地，可供内置 AI 助手与外部视觉调试直接使用。
