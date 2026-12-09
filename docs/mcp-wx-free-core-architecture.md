# libslic3r_automation（wx-free 核心模块）运行机制与数据流架构

> **关联文档**：[Snapmaker_Orca MCP 移植与插件共底座实施计划](./mcp-migration-plan.md) · [MCP 功能体验指南](./mcp-experience-guide.html)

`wx-free` 核心模块位于 [src/libslic3r_automation/](../src/libslic3r_automation/CMakeLists.txt)，是一个**完全不依赖 wxWidgets 与 GUI 窗口体系**的 C++17 静态库。根据 [CMakeLists.txt](../src/libslic3r_automation/CMakeLists.txt#L38-L55)，它只链接 `libslic3r`、`boost_headeronly` 与 `nlohmann_json`（以及各平台基础系统库：Windows 下为 `ws2_32`、`bcrypt`、`Advapi32`；Unix 下为 `Threads::Threads`；macOS 下增加 `CoreFoundation`）。

它的核心架构原则是**依赖反转（Dependency Inversion）**：
- 核心库内部闭环负责：**传输安全门禁 → 协议解析与版本协商 → 命令目录检索 → 参数归一化与 Schema 校验 → 并发互斥与后台 Job 调度 → 跨线程主线程封送协议 → 审计活动日志**；
- 一切与 wx 主线程事件循环、模态弹窗状态、插件动态注册以及切片器具体业务（`Plater` / `PresetBundle` / `GUI::Ops`）相关的能力，均抽象为少数纯虚接口由上层 `libslic3r_gui`（或测试 Mock / 无头运行时）注入，因此整套核心可以**彻底脱离 GUI 独立运行与做毫秒级单元测试**。

---

## 1. 整体架构与端到端数据流

### 1.1 跨进程路由总览（进程 A 与进程 B）

```mermaid
flowchart LR
    subgraph Clients["外部客户端"]
        HTTP_IN["外部 HTTP MCP 客户端\nPOST http://127.0.0.1:13639/mcp"]
        STDIO_IN["外部 Stdio MCP 客户端\nstdin / stdout 行级 JSON-RPC"]
    end

    subgraph ProcA["进程 A（无 GUI 桥接进程）"]
        BRIDGE["McpStdioBridge\n离线应答 / 懒拉起 / HTTP 转发"]
        OFFLINE_PROTO["McpProtocol 实例 1\noffline_proto + 静态目录 + NoAppCaller"]
    end

    subgraph ProcB["进程 B（GUI 主进程）"]
        HTTPSRV["McpHttpServer\n127.0.0.1:13639/mcp"]
        GATE["McpEndpoint RequestGate\n关机排空保护"]
        PROTO["McpProtocol 实例 2\nJSON-RPC 协议分发"]
        CORE["McpCore\n核心调度与 GUI 适配层"]
    end

    HTTP_IN --> HTTPSRV
    STDIO_IN --> BRIDGE
    BRIDGE -- "仅 GUI 未启动且非 tools/call" --> OFFLINE_PROTO
    BRIDGE -- "HTTP POST（GUI 已启动转全部 / 未启动先拉起再转 tools/call）" --> HTTPSRV
    HTTPSRV --> GATE --> PROTO --> CORE
```

> **进程边界说明（为何有两份 `McpProtocol` 实例）**：
> - **进程 A（`--mcp-stdio` 无 GUI 桥接进程）**：入口在 [Snapmaker_Orca.cpp#L1081-L1122](../src/Snapmaker_Orca.cpp#L1081-L1122) 提前拦截，不初始化 GUI。收到请求时会优先探测或按需转发到运行中的 GUI 实例（[McpStdioBridge.cpp#L440-L441](../src/libslic3r_automation/McpStdioBridge.cpp#L440-L441)）：只要 GUI 已在运行，**所有请求（包括 `initialize` / `tools/list` / `tools/call`）都会直接走 HTTP 转发给进程 B 的 `McpHttpServer`**，不会经过进程 A 本地的 `offline_proto`；仅当 GUI 尚未启动且方法不是 `tools/call` 时，才使用进程 A 私有的 `McpProtocol` 实例 #1（`offline_proto`，搭配静态 `CommandCatalog` 与 `NoAppCaller`，见 [McpStdioBridge.cpp#L351-L368](../src/libslic3r_automation/McpStdioBridge.cpp#L351-L368)、[L462-L465](../src/libslic3r_automation/McpStdioBridge.cpp#L462-L465)）在内存直接应答，避免普通对话握手误拉起整个切片软件界面。
> - **进程 B（`--mcp` GUI 主进程）**：调试 GUI 时命中的永远是进程 B 内部的单一路线——无论是外部 HTTP 客户端直连还是进程 A 转发而来的请求，都必定先经过 `McpHttpServer` 安全门禁，再经 `RequestGate` 进入由 `McpEndpoint` 持有的 `McpProtocol` 实例 #2（[McpEndpoint.cpp#L125-L159](../src/slic3r/GUI/Mcp/McpEndpoint.cpp#L125-L159)），最终调度至 `McpCore`。

### 1.2 进程 B 内部端到端数据流（`libslic3r_automation` 与 `libslic3r_gui` 协作）

```mermaid
flowchart TD
    subgraph LayerEntry["接入与协议层"]
        HTTPSRV2["McpHttpServer\n[wx-free] 安全门禁"]
        GATE2["McpEndpoint RequestGate\n[GUI] 关机排空保护 (退出返回 503)"]
        PROTO2["McpProtocol 实例 2\n[wx-free] 协议与版本分流"]
        PLUGIN_IN["McpPluginCaller\n[GUI] Python 插件内调捷径"]
    end

    subgraph LayerCore["核心调度与状态层（libslic3r_automation）"]
        CATALOG["CommandCatalog\n静态目录 + 动态插件源"]
        ARGS["McpArguments\n参数归一化与校验"]
        CORE2["McpCore\n三态 Guard / 写互斥 / 45s 预算"]
        JOBS["JobRegistry\n5态任务表 / wait_for / cancel"]
        ACTLOG["ActivityLog\n密钥脱敏 + 500条环形日志"]
    end

    subgraph LayerExec["主线程封送、执行与观测层"]
        TOOLS["Mcp Tools 与 GUI Operations\n[GUI] 业务命令处理器"]
        INVOKER["UiInvoker\n[wx-free] CAS 状态机 + 模态守卫"]
        DISPATCH["WxDispatcher\n[GUI] CallAfter + ModalTracker"]
        PANEL["AgentActivityPanel\n[GUI] 实时活动日志面板"]
    end

    HTTPSRV2 -- "PostRequest" --> GATE2
    GATE2 -- "handle_post()" --> PROTO2
    PROTO2 -- "lookup() / 列表" --> CATALOG
    PROTO2 -- "normalize / validate" --> ARGS
    PROTO2 -- "ToolCaller::call()" --> CORE2
    PLUGIN_IN -- "跳过 HTTP 与 JSON-RPC" --> CORE2

    CORE2 --> CATALOG
    CORE2 --> ARGS
    CORE2 -- "Mutate 创建 / wait_for Job" --> JOBS
    CORE2 -- "记录调用结果与耗时" --> ACTLOG
    ACTLOG -. "listener 刷新" .-> PANEL

    CORE2 -- "Inspect/Recover 同步 或 Mutate 后台线程" --> TOOLS
    TOOLS -- "ctx.run_ui(guard, fn)" --> INVOKER
    INVOKER -- "post() / guard_state()" --> DISPATCH
    DISPATCH -. "主线程执行闭包" .-> TOOLS

    classDef core fill:#e8f3ff,stroke:#2b6cb0,color:#1a202c;
    classDef gui fill:#fff3e0,stroke:#c05621,color:#1a202c;
    class HTTPSRV2,PROTO2,CATALOG,ARGS,CORE2,JOBS,ACTLOG,INVOKER core;
    class GATE2,PLUGIN_IN,TOOLS,DISPATCH,PANEL gui;
```

> **图例说明**：蓝色节点属于 `libslic3r_automation`（`wx-free` 核心库），橙色节点属于 `libslic3r_gui`（上层 GUI 注入适配器与业务层）。两层按数据流自上而下穿过「接入协议 → 核心调度 → 主线程执行」，不再把跨层节点强行框进同一子图，避免布局错位。

### 1.3 三个依赖反转扩展点

上层只需实现以下三个核心抽象接口，即可把任意前端运行时接入 `libslic3r_automation`：

| 抽象接口 | 定义位置 | 核心虚方法 | GUI 生产环境实现 | 无头 / 单元测试替代 |
| :--- | :--- | :--- | :--- | :--- |
| `UiDispatcher` | [UiInvoker.hpp](../src/libslic3r_automation/UiInvoker.hpp#L23-L31) | `post(fn)`、`is_ui_thread()`、`is_closing()`、`guard_state()` | `AutomationRuntime::WxDispatcher`（[AutomationRuntime.cpp](../src/slic3r/GUI/Mcp/AutomationRuntime.cpp#L10-L41)，底层 `CallAfter` + `ModalTracker`） | `MockUiDispatcher`（[test_mcp_protocol.cpp](../tests/automation/test_mcp_protocol.cpp#L48-L82)）或单线程任务队列 |
| `CommandSource` | [CommandCatalog.hpp](../src/libslic3r_automation/CommandCatalog.hpp#L32-L38) | `list()`、`find(key)` | `PluginCommandSource`（[PluginOperations.cpp](../src/slic3r/plugin/PluginOperations.cpp#L138-L159)，挂载插件动态注册的工具） | `DynamicEchoSource`（[test_mcp_protocol.cpp](../tests/automation/test_mcp_protocol.cpp#L84-L108)）或直接省略 |
| `ToolCaller` | [CommandTypes.hpp](../src/libslic3r_automation/CommandTypes.hpp#L77-L82) | `call(tool, args, origin)` | `McpCore`（[McpCore.hpp](../src/libslic3r_automation/McpCore.hpp#L19-L26)） | `NoAppCaller`（[McpStdioBridge.cpp](../src/libslic3r_automation/McpStdioBridge.cpp#L67-L74)，用于无 GUI 离线握手） |

---

## 2. 子模块输入、输出与职责映射

| 子模块 | 关键文件 | 输入（Input） | 输出（Output） | 核心职责 |
| :--- | :--- | :--- | :--- | :--- |
| **安全 HTTP 传输** | [McpHttpServer.cpp](../src/libslic3r_automation/McpHttpServer.cpp)、[McpToken.cpp](../src/libslic3r_automation/McpToken.cpp) | TCP 原始 HTTP 请求（Body 上限 4 MiB，最大并发 32） | `PostRequest{body, protocol_version, method_header, name_header}`；回写 HTTP 响应 | 仅绑定 `127.0.0.1`（Windows 启用 `SO_EXCLUSIVEADDRUSE` 并禁用句柄继承）；执行 5 道顺序门禁与恒定时间 Bearer Token 鉴权；256-bit Token 读写与属主独占 ACL/权限控制 |
| **Stdio 桥接与发现** | [McpStdioBridge.cpp](../src/libslic3r_automation/McpStdioBridge.cpp)、[McpPaths.cpp](../src/libslic3r_automation/McpPaths.cpp)、[McpSetup.cpp](../src/libslic3r_automation/McpSetup.cpp) | `stdin` 逐行 JSON-RPC 字符串 + `--datadir` / `--mcp-port` | `stdout` 逐行 JSON-RPC 响应；各客户端配置片段（`agent_setup()`） | 无 GUI 时利用静态 `CommandCatalog` 离线应答 `initialize` / `tools/list` / `ping`；遇到 `tools/call` 时读取 `<datadir>/mcp/server.json` 与 `token`，必要时懒拉起 `--mcp` 并转发 HTTP POST |
| **协议状态机** | [McpProtocol.cpp](../src/libslic3r_automation/McpProtocol.cpp)、[McpOptions.hpp](../src/libslic3r_automation/McpOptions.hpp) | `PostRequest` | `PostReply{status, body}`（通知回 `202` 空体，请求回 `200`/`400` JSON-RPC） | 校验 JSON-RPC 2.0 报文；自动分流 **Modern (`2026-07-28`)** 与 **Legacy (`2025-11-25` / `2025-06-18`)**；校验 `Mcp-Method`/`Mcp-Name` 请求头；将 `ToolResult` 封装为含 `content`、`structuredContent` 与 `isError` 的响应 |
| **命令目录** | [CommandCatalog.cpp](../src/libslic3r_automation/CommandCatalog.cpp)、[CommandTypes.hpp](../src/libslic3r_automation/CommandTypes.hpp) | 静态 `NativeCommand`（`add`）、动态 `CommandSource`（`add_source`）与查询 `key` | `shared_ptr<const NativeCommand>`、`similar()` 候选列表 | 启动期注册并 `seal()` 冻结静态目录防运行时篡改；实时代理动态插件源查询；未命中时按子串与编辑距离生成 `did_you_mean` 推荐 |
| **参数清洗校验** | [McpArguments.cpp](../src/libslic3r_automation/McpArguments.cpp)、[McpArguments.hpp](../src/libslic3r_automation/McpArguments.hpp) | `NativeCommand::input_schema` + 原始 `nlohmann::json args` | 就地归一化后的 `args` + 错误消息（空串表示合法） | `normalize_arguments` 将 LLM 常见字符串化标量（如 `"true"` / `"3"` / `"0.2"`）按 Schema 转为 bool/int/number；`validate_arguments` 校验 `required`、`additionalProperties: false`、类型、`enum`、`minimum`/`maximum`、`minLength` |
| **执行调度中枢** | [McpCore.cpp](../src/libslic3r_automation/McpCore.cpp) | `(tool, raw_args, CallOrigin)` | `ToolResult{is_error, message, data}` | 维护活跃调用计数与 `drain()`；查目录并校验参数；按 `CommandGuard` 分流同步读路径与后台写路径；持有全局写互斥与 45s 响应预算；统一异常捕获并记入活动日志 |
| **异步任务表** | [JobRegistry.cpp](../src/libslic3r_automation/JobRegistry.cpp)、[JobRegistry.hpp](../src/libslic3r_automation/JobRegistry.hpp) | `create()` / `finish()` / `cancel()` / `wait_for()` | `job-<n>` 字符串 ID、`std::optional<JobRecord>` | 维护 5 态生命周期（`Working` / `InputRequired` / `Completed` / `Failed` / `Cancelled`）；上限 64 个运行中任务，保留最近 64 条已完成记录；通过条件变量支持阻塞等待与 `app_wait` |
| **跨线程主线程封送** | [UiInvoker.cpp](../src/libslic3r_automation/UiInvoker.cpp)、[UiInvoker.hpp](../src/libslic3r_automation/UiInvoker.hpp) | `(CommandGuard, std::function<void()> fn)` | 无返回值（失败或被拒时抛出 `ToolFailure`） | 把后台工作线程的 UI 访问安全封送到主线程并同步等待完成；内建 CAS 状态机、10s 排队超时安全放弃、关机保护与模态弹窗守卫 |
| **活动日志与脱敏** | [ActivityLog.cpp](../src/libslic3r_automation/ActivityLog.cpp)、[ActivityLog.hpp](../src/libslic3r_automation/ActivityLog.hpp) | `(source, client, tool, status, duration_ms, args)` | `std::vector<ActivityEntry>` + 监听回调 | 递归将键名含 `token` / `password` / `secret` / `api_key` / `apikey` / `authorization` 的值脱敏为 `"***"`；参数摘要截断至 240 字符，环形保存最近 500 条记录 |

---

## 3. 一条典型 `tools/call` 请求的完整数据流向

以下以“读取类命令（如 `app_state`）”与“耗时写入类命令（如 `plate_slice`）”作对比，说明一笔调用穿越核心模块的 5 个阶段。

### 阶段 1：入口封装与关停门控

1. **HTTP 直连入口**：`McpHttpServer` 的连接工作线程读取完整请求后，依次通过 5 道 HTTP 安全门禁（[McpHttpServer.cpp#L252-L310](../src/libslic3r_automation/McpHttpServer.cpp#L252-L310)），构造 `PostRequest` 投递给回调。
2. **GUI 关停门控（`RequestGate`）**：在 GUI 侧 [McpEndpoint.cpp#L138-L159](../src/slic3r/GUI/Mcp/McpEndpoint.cpp#L138-L159) 中，`RequestGate` 检查 `protocol != nullptr` 后递增在途请求计数 `active`（若软件正在关闭则直接返回 HTTP `503`），再交由 `McpProtocol::handle_post()`。
3. **Stdio 桥接入口**：`--mcp-stdio` 子进程中，`McpStdioBridge` 对非 `tools/call` 且未发现运行实例的握手请求直接调用 `answer_offline()` 本地应答；对 `tools/call` 先确保发现或拉起 GUI 实例，再通过 HTTP POST 转发到这里（[McpStdioBridge.cpp#L434-L473](../src/libslic3r_automation/McpStdioBridge.cpp#L434-L473)）。
4. **插件内调捷径**：Python 插件调用 `orca.host.tools.call()` 时，经 [McpPluginCaller.cpp#L68-L152](../src/slic3r/GUI/Mcp/McpPluginCaller.cpp#L68-L152) 校验「禁止 UI 线程同步调用」「嵌套递归深度 < 4」「插件上下文合法且未撤权」「`PluginAuditManager` 的 `tools` 审计权限通过」与参数 Schema 后，**跳过 HTTP 与 JSON-RPC 编解码**，直接调用 `McpCore::call()`。

### 阶段 2：协议解析与版本分流（`McpProtocol`）

[McpProtocol::handle_post()](../src/libslic3r_automation/McpProtocol.cpp#L346-L385) 负责把原始传输请求变成标准工具调用：
- 先校验合法 JSON 对象、`jsonrpc == "2.0"` 与非空 `method`；
- **Notification 处理**：若请求不带 `id`（例如 `notifications/initialized`），直接短路返回 `{202, ""}`；
- **协议纪元分流**：若为 `server/discover`，或者 `_meta["io.modelcontextprotocol/protocolVersion"]` 非空，或者 `MCP-Protocol-Version == "2026-07-28"`，进入无状态 `handle_modern()`（[L241-L296](../src/libslic3r_automation/McpProtocol.cpp#L241-L296)，响应自动附带 `_meta` 版本号与 `ttlMs = 300000`）；否则进入 `handle_legacy()`（[L298-L344](../src/libslic3r_automation/McpProtocol.cpp#L298-L344)，支持 `2025-11-25` / `2025-06-18` `initialize` 握手并记录客户端名称）；
- **Header 一致性校验与预检**：`Mcp-Method` 与 `Mcp-Name`（支持 RFC Base64 `=?UTF-8?B?...?=` 解码）必须与 Body 内的 `method` 和 `params.name` 一致，否则直接回 HTTP `400` / `-32020`；随后在 `call_tool()`（[L199-L239](../src/libslic3r_automation/McpProtocol.cpp#L199-L239)）查询 `CommandCatalog::lookup()` 并运行 `normalize_arguments()` + `validate_arguments()`；任一预检失败都会触发 `m_on_refused` 回调记录 `refused` 审计日志，并通过后再调用 `m_caller.call()`。

### 阶段 3：调度与同步/异步自适应分流（`McpCore`）

在 [McpCore::call()](../src/libslic3r_automation/McpCore.cpp#L66-L185) 中，所有调用先通过 `enter()` / `ScopeGuard(leave())` 纳入在途生命周期追踪（关机时立即返回 `code: "shutting_down"`），并在入口再次独立完成 `lookup` 与参数清洗校验（确保绕过 `McpProtocol` 直调 `McpCore` 的路径同样受保护）。之后依据命令定义的 `CommandGuard`（[CommandTypes.hpp#L12-L17](../src/libslic3r_automation/CommandTypes.hpp#L12-L17)）分为两条截然不同的执行路径：

1. **读 / 恢复路径（`CommandGuard::Inspect` / `CommandGuard::Recover`）**：
   - 如 `app_state`、`plate_list`、`dialog_answer`、`app_wait`；
   - **不抢占全局写锁**、**不创建后台 Job**，直接在当前工作线程同步调用 `command->run(args, ctx)`（[McpCore.cpp#L105-L117](../src/libslic3r_automation/McpCore.cpp#L105-L117)）；
   - 确保即便正在执行耗时切片或弹出模态对话框，客户端也随时能查询状态或回答弹窗。
2. **写入路径（`CommandGuard::Mutate`）**：
   - 如 `project_import`、`plate_slice`、`preset_select`；
   - 通过 `m_mutate_busy.compare_exchange_strong(false, true)` 获取**全局原子写互斥锁**，若已有另一笔写操作运行中，立即拒绝并返回 `code: "busy"`（[L119-L124](../src/libslic3r_automation/McpCore.cpp#L119-L124)）；
   - 调用 `m_jobs.create(tool)` 创建 `job-N`（初始状态 `Working`，受 64 并发上限保护），然后拉起独立 `.detach()` 后台线程执行 `command->run(args, ctx)`，并将 `ctx.is_cancelled()` 绑定到 `JobRegistry::is_cancelled(job_id)`（[L131-L168](../src/libslic3r_automation/McpCore.cpp#L131-L168)）；
   - 原请求线程随后调用 `m_jobs.wait_for(job_id, m_reply_budget)`（默认 **45 秒**）：
     - **45 秒内结束**：直接把 `rec->result` 同步返回给调用方；
     - **超出 45 秒仍在运行**：主动停止阻塞以免 HTTP 超时断开，立即返回 `{"status": "running", "job": "job-N"}`（[L178-L185](../src/libslic3r_automation/McpCore.cpp#L178-L185)）；后台线程继续执行直到结束，再自行调用 `m_jobs.finish()`、写入 `ActivityLog` 并释放 `m_mutate_busy`。客户端可通过 `app_wait` 轮询或 `job_cancel` 取消。

#### McpCore 与 JobRegistry 的协作明细

`McpCore` 通过持有的 `m_jobs`（`JobRegistry`），将所有 **`Mutate` 写操作**统一纳入「45 秒内同步返回、超时自动转后台并支持后续取结果/取消/关机排空」的生命周期托管（读/恢复类 `Inspect`/`Recover` 命令不调用 `create()`，仅将 `&m_jobs` 传入 `ToolContext`）：

| 阶段 | `McpCore` 调用的方法 | 具体作用 | 代码位置 |
| :--- | :--- | :--- | :--- |
| **1. 登记任务 & 限流** | `m_jobs.create(tool)` | 分配唯一 `job-N` ID 并以 `Working` 状态登记到 `m_running`；同时校验未关机且运行中任务数未达上限（`kMaxRunning = 64`） | [McpCore.cpp#L131-L146](../src/libslic3r_automation/McpCore.cpp#L131-L146)、[JobRegistry.cpp#L19-L37](../src/libslic3r_automation/JobRegistry.cpp#L19-L37) |
| **2. 绑定取消检查** | `m_jobs.is_cancelled(job_id)` | 将取消检查注入 `ToolContext::is_cancelled()` 供长任务轮询；若任务退出时已被标记取消且未报错，统一改写为 `code: "cancelled"` | [McpCore.cpp#L152-L155](../src/libslic3r_automation/McpCore.cpp#L152-L155)、[JobRegistry.cpp#L77-L86](../src/libslic3r_automation/JobRegistry.cpp#L77-L86) |
| **3. 限时等待 / 转后台** | `m_jobs.wait_for(job_id, m_reply_budget)` | 请求线程通过条件变量最多等待 **45 秒**：时间内结束则直接返回 `rec->result`，超时未完成则返回 `{"status": "running", "job": "job-N"}` | [McpCore.cpp#L178-L185](../src/libslic3r_automation/McpCore.cpp#L178-L185)、[JobRegistry.cpp#L100-L128](../src/libslic3r_automation/JobRegistry.cpp#L100-L128) |
| **4. 落盘终态 & 唤醒** | `m_jobs.finish(job_id, res)` | 后台线程跑完（或线程创建失败）时写入终态 `ToolResult`（`Completed` / `Failed` / `Cancelled`），移入 `m_finished`（保留最近 64 条）并 `notify_all()` | [McpCore.cpp#L164](../src/libslic3r_automation/McpCore.cpp#L164)、[McpCore.cpp#L171](../src/libslic3r_automation/McpCore.cpp#L171)、[JobRegistry.cpp#L39-L58](../src/libslic3r_automation/JobRegistry.cpp#L39-L58) |
| **5. 关机广播中止** | `m_jobs.shutdown()` | `McpCore::shutdown()` 时拒绝新建任务、置位 `m_stopping`、为所有运行中任务设置 `cancel_requested = true` 并唤醒 `wait_for` 等待者 | [McpCore.cpp#L39-L48](../src/libslic3r_automation/McpCore.cpp#L39-L48)、[JobRegistry.cpp#L136-L151](../src/libslic3r_automation/JobRegistry.cpp#L136-L151) |

> **为什么需要 `JobRegistry` 作为中介，而不是直接返回 `std::future`？**  
> 一旦超出 45 秒响应预算，原 HTTP 请求线程就会返回 `{status: "running", job}` 并结束；之后后台线程跑完时，原请求早已不在，结果必须由 `JobRegistry::m_finished`（保留最近 64 条终态记录）跨请求暂存。后续客户端通过新请求调用 `app_wait {"for": "job", "job": "job-N"}`（[AppTools.cpp#L93-L107](../src/slic3r/GUI/Mcp/Tools/AppTools.cpp#L93-L107)）或 `job_cancel`（[AppTools.cpp#L143-L150](../src/slic3r/GUI/Mcp/Tools/AppTools.cpp#L143-L150)）时，才能凭 `job_id` 回到同一个 `JobRegistry` 续接等待结果或触发取消。

### 阶段 4：跨线程主线程封送与模态弹窗守卫（`UiInvoker`）

无论是 HTTP Worker 线程中的 `Inspect`/`Recover` 命令，还是后台 Job 线程中的 `Mutate` 命令，都严禁直接操作 wx 控件或非线程安全文档状态，必须经由 `ctx.run_ui(guard, fn)`（[UiInvoker.cpp#L33-L99](../src/libslic3r_automation/UiInvoker.cpp#L33-L99)）封送至 UI 线程执行：

1. **三态原子防竞态状态机**：每次跨线程调用创建共享 `CallState`（包含 `std::atomic<int> state{Pending}`，状态可在 `Pending → Claimed` 或 `Pending → Abandoned` 间做单次 CAS 转换，以及 `std::promise<std::exception_ptr>`），通过 `m_dispatcher.post(...)` 投递到 UI 事件队列（GUI 下即 `wxGetApp().CallAfter`）。
2. **UI 线程前置模态守卫（`check_guard`）**：UI 线程把状态 CAS 从 `Pending` 抢占为 `Claimed` 后，在执行 `fn()` 前先调用 `check_guard(guard, dispatcher->guard_state())`（[UiInvoker.cpp#L13-L20](../src/libslic3r_automation/UiInvoker.cpp#L13-L20)）：
   - 当 `guard == CommandGuard::Mutate` 且 `modal_open == true`（由上层 `ModalTracker` 提供完整弹窗与按钮快照）时，立刻抛出 `ToolFailure("blocked_by_dialog", {"dialogs": ...})` 阻止写操作修改状态；
   - `Inspect` / `Recover` 不受模态阻塞拦截，因此可在原生或自定义弹窗嵌套事件循环期间正常读取界面状态或触发应答关闭。
3. **超时与关机安全放弃**：调用线程以 **50 ms** 为周期等待 `future`，同时检查 `m_stopping` / `is_closing()` 与超时截止时间（默认 **10 秒**）：
   - 若超时或进入关机时任务仍处于 `Pending`（尚未开始在 UI 线程执行），调用线程通过 CAS 将其置为 `Abandoned` 并直接抛出 `ui_timeout` / `shutting_down`；之后即便 UI 线程取到该闭包也会直接跳过，彻底杜绝“调用端以为已超时、UI 线程却在几秒后悄悄执行副作用”的隐患；
   - 若任务已被 UI 线程 `Claimed`（正在执行中），调用线程会等待 `fn()` 执行结束（关机时最多等待 2s，超时场景则等待结束）再返回，确保闭包捕获的栈引用不会悬空。

### 阶段 5：结果回传与日志回流

- `command->run()` 返回（或 `ToolFailure` / `std::exception` 捕获转化）得到的 `ToolResult` 回到 `McpCore`，先由 `ActivityLog::record()`（[ActivityLog.cpp#L69-L98](../src/libslic3r_automation/ActivityLog.cpp#L69-L98)）完成参数密钥脱敏与截断记录，并回调监听器刷新 `AgentActivityPanel`；
- 随后若走协议层，[McpProtocol::result_to_json()](../src/libslic3r_automation/McpProtocol.cpp#L150-L168) 将 `ToolResult` 统一序列化为同时包含 `content: [{type: "text", text: ...}]`（兼容旧客户端）、`structuredContent`（供现代客户端结构化消费）和 `isError` 的 JSON-RPC `result`，经 `McpHttpServer`（及前置 `McpStdioBridge`）回传客户端。

---

## 4. 监听循环、线程模型与有序关停

### 4.1 HTTP 双层阻塞监听循环（`McpHttpServer`）

源码位于 [McpHttpServer.cpp#L140-L343](../src/libslic3r_automation/McpHttpServer.cpp#L140-L343)，采用 **Boost.Asio + Boost.Beast 的同步阻塞「1 个 Accept 线程 + 每条连接 1 个 Worker 线程」模型**：

```mermaid
flowchart TD
    S["start(port)\n绑定 127.0.0.1 + SO_EXCLUSIVEADDRUSE + listen()"] --> A
    subgraph AcceptThread["外层循环（m_accept_thread，1 条线程）"]
        A["while (!m_stopping)\nacceptor.accept(sock) 阻塞等待新连接"] --> B{"m_active_workers >= 32\n或 m_stopping ?"}
        B -- "是" --> C["直接 sock.close() 拒接"] --> A
        B -- "否" --> D["++m_active_workers\n启动 detached Worker 线程"] --> A
    end

    D --> W1
    subgraph WorkerThread["内层循环（每连接 1 条 Worker 线程，Keep-Alive）"]
        W1["for (;;)\n重置 60s 读超时 + 4 MiB Body 限制"] --> W2["http::read() 阻塞读入一条请求"]
        W2 -- "EOF / 超时 / 读错" --> W6["退出循环，shutdown socket\nWorkerGuard 析构 --m_active_workers"]
        W2 -- "读到请求" --> W3["5 道顺序安全门禁\n/mcp -> POST -> Host -> Origin -> Bearer"]
        W3 -- "拦截" --> W5["http::write() 回写 401/403/404/405"]
        W3 -- "放行" --> W4["同步执行 m_handler(PostRequest)\n(RequestGate -> McpProtocol -> McpCore)"] --> W5["http::write() 回写 200/202/400"]
        W5 -- "keep_alive 且写成功" --> W1
        W5 -- "非 keep_alive 或写失败" --> W6
    end
```

关键工程细节：
1. **启动绑定与端口抢占重试**：只绑定 `127.0.0.1:<port>`；Windows 下启用 `SO_EXCLUSIVEADDRUSE` 并把 `address_in_use` / `access_denied` 都视为端口被占（[L162-L176](../src/libslic3r_automation/McpHttpServer.cpp#L162-L176)）。上层 [McpEndpoint::open()](../src/slic3r/GUI/Mcp/McpEndpoint.cpp#L75-L91) 若发现端口暂时被其他实例占用，会启动 **3 秒一次**的 `wxTimer` 自动重试接管端口。
2. **外层 Accept 循环与并发上限**：`m_accept_thread` 只做 `acceptor.accept(sock)`；在 `m_workers_mutex` 保护下检查 `m_active_workers < 32`（`kMaxConnections`），未超限则递增计数并派生一条 `std::thread` 处理该 TCP 连接（[L193-L226](../src/libslic3r_automation/McpHttpServer.cpp#L193-L226)）。
3. **内层 Keep-Alive 循环与 RAII 回收**：Worker 线程入口放置 `WorkerGuard`，确保无论正常断连或抛出异常都会递减 `m_active_workers` 并唤醒 `workers_cv`；同一 TCP 长连接循环读取多条请求，每轮设置 60s 读超时与 4 MiB Body 上限，直到客户端关闭、`keep_alive` 为假或超时退出。
4. **优雅停止与已知权衡**（`stop()`，[L332-L343](../src/libslic3r_automation/McpHttpServer.cpp#L332-L343)）：置 `m_stopping = true` 并直接 `acceptor.close()`，立刻打断阻塞中的 `accept()` 并 `join()` 回收监听线程；随后通过 `workers_cv.wait_for(..., 2s)` 等待在途 Worker 收尾。之所以选用“同步阻塞每连接一线程”而不是纯单线程异步状态机，是为了天然匹配本地低并发下 `McpCore::call` 最长 45s 的同步等待语义；对应权衡是：若客户端仍保持着一条空闲未关闭的 Keep-Alive 连接，`stop()` 并不会主动强关在途已 Accept 的 socket，而是最多等待这 2 秒超时返回。

### 4.2 Stdio 桥接管道循环（`McpStdioBridge`）

在 `--mcp-stdio` 模式下，桥接进程不监听任何端口，而是在主线程执行同步行级管道循环（[McpStdioBridge.cpp#L293-L506](../src/libslic3r_automation/McpStdioBridge.cpp#L293-L506)）：
1. **二进制 I/O 模式**：Windows 下初始化时对 `stdin` / `stdout` 调用 `_setmode(..., _O_BINARY)`，避免 `\r\n` 自动转义破坏换行分隔符（[L296-L301](../src/libslic3r_automation/McpStdioBridge.cpp#L296-L301)）。
2. **行读取分流**：主循环阻塞在 `while (std::getline(std::cin, line))`（[L419-L503](../src/libslic3r_automation/McpStdioBridge.cpp#L419-L503)）：
   - **已发现运行中的 GUI**：直接通过 `post_http()`（单次局部 `io_context` 异步状态机，[L113-L155](../src/libslic3r_automation/McpStdioBridge.cpp#L113-L155)）将整行转发至 `POST http://127.0.0.1:<port>/mcp`，分段超时为**连接 1s / 写 30s / 读 120s**；若返回 `401`（如用户点击过重置 Token），会自动重读一次发现文件与 Token 重试（[L451-L459](../src/libslic3r_automation/McpStdioBridge.cpp#L451-L459)）。
   - **尚无 GUI 实例**：
     - 非 `tools/call` 请求（`initialize` / `server/discover` / `ping` / `tools/list` 等）走 `answer_offline()` 直接内存回复并写回 `stdout`（[L463-L465](../src/libslic3r_automation/McpStdioBridge.cpp#L463-L465)）；
     - 真正收到 `tools/call` 时触发 `ensure_connected()`（[L375-L416](../src/libslic3r_automation/McpStdioBridge.cpp#L375-L416)）：懒拉起 `snapmaker-orca --mcp` 并每 250ms 轮询 `server.json` + `ping`（最长等 60s），连通后再转发调用。
3. **EOF 退出**：当上游客户端（如 Codex / Claude Code）关闭子进程 `stdin` 管道时，`std::getline` 返回 `false`，进程干净退出。

### 4.3 核心 4 类线程与有序关停排空

运行时共有 **4 类线程** 协作：
1. **HTTP Accept 线程**（1 条）：仅接收连接并受 32 并发上限约束；
2. **HTTP Connection Worker 线程**（≤ 32 条）：运行门禁、`McpProtocol`、同步 `Inspect`/`Recover` 以及 `Mutate` 的 45s `wait_for`；
3. **Mutate Job 线程**（同一时刻最多 1 条活跃）：执行 `Mutate` 工具主体，使慢任务在 45s 后自然转后台；
4. **wx UI 主线程**（宿主提供，不属于本库）：只通过 `UiInvoker` 执行短小且受守卫的闭包。

应用退出时（见 [GUI_App.cpp#L2562-L2571](../src/slic3r/GUI/GUI_App.cpp#L2562-L2571)）按严格顺序排空：
1. `m_mcp_endpoint->drain(2000ms)` → 置 `RequestGate::protocol = nullptr` 拒收新请求（返回 `503`），等待在途请求归零；
2. `m_mcp_endpoint->close()` → 调用 `McpHttpServer::stop()` 并清理 `<datadir>/mcp/server.json`；
3. `m_automation->drain(2000ms)` & `m_automation->stop()` → 触发 `McpCore::shutdown()`（通知 `UiInvoker` 放弃等待者并向所有运行中 Job 发送取消回调）及 `McpCore::drain()`（等待在途 `enter()` 计数与后台 Job 线程归零），之后才安全析构。

---

## 5. 多层安全门禁体系

安全设计横跨 Socket、HTTP、文件系统权限与执行内核四层，重点防御：**局域网暴露、本机端口劫持、浏览器 DNS Rebinding / CSRF 跨站操纵、计时侧信道猜解、本机 DoS 与敏感参数泄露**。

### 5.1 网络与 Socket 层防护（[McpHttpServer.cpp](../src/libslic3r_automation/McpHttpServer.cpp)）

- **仅监听回环地址**（[L153](../src/libslic3r_automation/McpHttpServer.cpp#L153)）：强制绑定 `127.0.0.1:<port>`（默认端口 `13639`，定义于 [McpOptions.hpp#L9](../src/libslic3r_automation/McpOptions.hpp#L9)，避开上游 `13619` 与软件内置 WebView 服务 `13629`），绝不监听 `0.0.0.0`。
- **Windows 独占端口防劫持**（[L162-L173](../src/libslic3r_automation/McpHttpServer.cpp#L162-L173)）：Windows 下显式设置 `SO_EXCLUSIVEADDRUSE`，防止本机其他进程借助 `SO_REUSEADDR` 重复绑定同一端口劫持 MCP 请求。
- **禁止句柄继承**（[L73-L80](../src/libslic3r_automation/McpHttpServer.cpp#L73-L80)、[L161](../src/libslic3r_automation/McpHttpServer.cpp#L161)、[L203-L205](../src/libslic3r_automation/McpHttpServer.cpp#L203-L205)）：Windows 下对监听 socket 与每个 `accept` 出的客户端 socket 均设置 `SetHandleInformation(..., HANDLE_FLAG_INHERIT, 0)`，防止切片子进程或插件子进程继承监听句柄导致退出后端口残留占用。
- **资源上限与禁用缓存**：最大并发连接 `kMaxConnections = 32`（超限即关闭）、单请求 Body 上限 `kMaxBodyBytes = 4 MiB`、单次读超时 `60s`，且所有 JSON 响应均携带 `Cache-Control: no-store`（[L86](../src/libslic3r_automation/McpHttpServer.cpp#L86)）。

### 5.2 HTTP 请求 5 道顺序门禁（[McpHttpServer.cpp#L252-L299](../src/libslic3r_automation/McpHttpServer.cpp#L252-L299)）

请求进入 `m_handler` 前必须按顺序通过以下 5 关，任一不满足即短路返回：

| 顺序 | 检查项 | 放行条件 | 拦截返回 | 防御目标 |
| :--- | :--- | :--- | :--- | :--- |
| 1 | **Path**（[L253-L258](../src/libslic3r_automation/McpHttpServer.cpp#L253-L258)） | 必须精确等于 `"/mcp"` | `404 Not Found` | 收缩路由暴露面，拒绝任意路径探测 |
| 2 | **Method**（[L261-L267](../src/libslic3r_automation/McpHttpServer.cpp#L261-L267)） | 必须为 `POST` | `405 Method Not Allowed`（附 `Allow: POST`） | 拒绝 `GET` 等简单请求引发探测或副作用 |
| 3 | **`Host` 头**（[L51-L71](../src/libslic3r_automation/McpHttpServer.cpp#L51-L71)、[L270-L275](../src/libslic3r_automation/McpHttpServer.cpp#L270-L275)） | 必须存在，去端口转小写后属于 `127.0.0.1` / `localhost` / `[::1]` / `::1` | `403 Forbidden`（`"Forbidden Host"`） | **防 DNS Rebinding**（攻击者域名解析回 `127.0.0.1` 后发起本地调用） |
| 4 | **`Origin` 头**（[L105-L122](../src/libslic3r_automation/McpHttpServer.cpp#L105-L122)、[L278-L283](../src/libslic3r_automation/McpHttpServer.cpp#L278-L283)） | 省略/为空时放行（兼容 CLI/桌面客户端）；若携带，须为 `http://` 或 `https://`、**严禁含 `@`（防 userinfo 欺骗）**且主机为回环地址 | `403 Forbidden`（`"Forbidden Origin"`） | **防浏览器 CSRF / 跨站操控**（拦截网页 `fetch` 偷偷请求本机切片服务） |
| 5 | **Bearer Token**（[L286-L299](../src/libslic3r_automation/McpHttpServer.cpp#L286-L299)） | `Authorization` 以忽略大小写 `"bearer "` 开头，且经 `constant_time_equals()` 比对一致 | `401 Unauthorized`（附 `WWW-Authenticate: Bearer`） | 本机身份鉴权 + **防计时侧信道猜解** |

其中 [constant_time_equals()](../src/libslic3r_automation/McpToken.cpp#L210-L218) 在长度一致后对所有字节做异或累加 `diff |= a[i] ^ b[i]`，不在首个不同字符处提前返回，避免攻击者通过响应耗时推断密钥前缀。

### 5.3 Token 生命周期与系统级权限（[McpToken.cpp](../src/libslic3r_automation/McpToken.cpp)）

- **256-bit 密码学随机数**（[L45-L77](../src/libslic3r_automation/McpToken.cpp#L45-L77)、[L143-L148](../src/libslic3r_automation/McpToken.cpp#L143-L148)）：Windows 调用 `BCryptGenRandom(..., BCRYPT_USE_SYSTEM_PREFERRED_RNG)`、POSIX 读取 `/dev/urandom`，生成 32 字节（64 位小写 hex）写入 `<data_dir>/mcp/token`。
- **当前用户独占 ACL / 文件权限**（`restrict_owner_only()`，[L79-L132](../src/libslic3r_automation/McpToken.cpp#L79-L132)）：
  - **Windows**：读取当前进程令牌的用户 SID（`OpenProcessToken` + `GetTokenInformation(TokenUser)`），构建仅授权该用户的 `GENERIC_READ | GENERIC_WRITE | DELETE` 显式 DACL，并以 `DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION` **断开父目录权限继承**；
  - **POSIX**：调用 `chmod(path, 0600)`。
- **环境变量覆盖与轮换**：[McpEndpoint::listen()](../src/slic3r/GUI/Mcp/McpEndpoint.cpp#L110-L117) 支持通过 `ORCA_MCP_TOKEN` 覆盖磁盘 Token（方便受控测试与自动化容器）；同时提供 `regenerate_token()`（[McpToken.cpp#L205-L208](../src/libslic3r_automation/McpToken.cpp#L205-L208)）用于用户一键轮换密钥。

### 5.4 下游协议、执行与审计纵深防线

1. **HTTP 头与 Body 一致性**（[McpProtocol.cpp#L252-L260](../src/libslic3r_automation/McpProtocol.cpp#L252-L260)、[L304-L306](../src/libslic3r_automation/McpProtocol.cpp#L304-L306)、[L331-L336](../src/libslic3r_automation/McpProtocol.cpp#L331-L336)）：强制校对 `Mcp-Method`/`Mcp-Name` 与 JSON-RPC `method`/`params.name`，不一致返回 HTTP `400` / `-32020`。
2. **Schema 强校验**（[McpArguments.cpp#L145-L229](../src/libslic3r_automation/McpArguments.cpp#L145-L229)）：拦截缺参、错类型、超边界数值、非法枚举与未声明多余字段。
3. **写互斥 + 模态弹窗拦截**：`McpCore::m_mutate_busy` 防止并发写状态撕裂；`UiInvoker::check_guard()` 在 `modal_open` 时阻断一切 `Mutate` 工具并返回 `blocked_by_dialog`。
4. **日志脱敏**（[ActivityLog.cpp#L23-L67](../src/libslic3r_automation/ActivityLog.cpp#L23-L67)）：`mask_secrets()` 递归扫描参数对象/数组，将 `token`、`password`、`secret`、`api_key`、`apikey`、`authorization` 相关字段统一遮罩为 `"***"` 后再入库展示。

---

## 6. wx-free 架构的典型应用与验证

### 应用 1：毫秒级无头单元测试（`automation_tests`）

正是因为 `libslic3r_automation` 不依赖 wxWidgets，[tests/automation/CMakeLists.txt#L7-L19](../tests/automation/CMakeLists.txt#L7-L19) 可以编译出一个**完全不链接 wxWidgets 与 `libslic3r_gui`** 的独立测试可执行文件 `automation_tests`（对比之下，同目录下的 [mcp_catalog_tests](../tests/automation/CMakeLists.txt#L25-L49) 必须查找 wxWidgets 并链接 `libslic3r_gui`）。

在 [tests/automation/test_mcp_protocol.cpp](../tests/automation/test_mcp_protocol.cpp) 中：
- **Mock 替换主线程与模态状态**（[L48-L82](../tests/automation/test_mcp_protocol.cpp#L48-L82)）：用 35 行 `MockUiDispatcher`（`post()` 启普通线程、`set_modal()` 内存模拟弹窗列表）替代整套 GUI 消息循环与 `ModalTracker`；
- **缩窄响应预算验证异步任务**（[L297-L360](../tests/automation/test_mcp_protocol.cpp#L297-L360)）：将 `McpCore` 的 `reply_budget` 设为 `50 ms`，用 180ms 模拟慢任务即可在 200ms 左右验证完整的「弹窗放行读 / 拦截写 → 关窗执行 → 超预算返回 `running` + `job_id` → `wait_for` 取回结果 → `ActivityLog` 脱敏」闭环；
- **真实网络栈安全门禁自测**（[L438-L489](../tests/automation/test_mcp_protocol.cpp#L438-L489)）：实起回环 `McpHttpServer`，一次性覆盖 `200` / `401` / `403 Origin` / `403 Host` / `404` / `405` 以及 Windows `SO_EXCLUSIVEADDRUSE` 端口抢占冲突检测。

实测执行 `ctest --test-dir build -C Release -R "automation:" --output-on-failure`（6/6 用例全部通过，总耗时 **1.20s**）：
- `automation:CommandCatalog`：0.02s–0.30s
- `automation:McpArguments`：0.01s–0.02s
- `automation:McpProtocol`：0.02s
- `automation:McpCore`：0.21s–0.22s（含用例内故意休眠的 180ms 模拟切片耗时）
- `automation:McpToken, McpPaths, and McpHttpServer security gates`：0.34s–0.36s
- `automation:McpSetup and bridge_headers helpers`：0.02s–0.03s

而必须依赖 `libslic3r_gui` / `wxWidgets` 运行时动态库的 `mcp_catalog_tests`（`automation_gui:*`），在不配置完整 GUI 运行时 DLL 路径时甚至无法脱离安装环境独立启动（会直接报 `Exit code 0xc0000135`）。

### 应用 2：`--mcp-stdio` 无 GUI 进程内离线握手

AI 客户端（如 Codex / Claude Code）在对话启动时拉起 `snapmaker-orca.exe --mcp-stdio`，但用户可能尚未触发任何切片操作。[McpStdioBridge.cpp#L67-L74](../src/libslic3r_automation/McpStdioBridge.cpp#L67-L74) 与 [L348-L368](../src/libslic3r_automation/McpStdioBridge.cpp#L348-L368) 直接用静态 `CommandCatalog` 和空桩 `NoAppCaller` 实例化 `McpProtocol`，**全程不初始化 wxWidgets、不创建 OpenGL 上下文、不弹出软件主窗口**即可完成 `initialize`、`ping` 和 `tools/list` 握手；直到 AI 真正调用 `tools/call` 时，才探测或按需拉起完整 GUI。

### 应用 3：向无头（Headless）云端 / CI 切片服务平滑扩展

若后续需要在无图形界面的 Linux 容器或自动化 CI 流水线中提供「导入 STL → 改参 → 切片输出 G-code」的纯命令行 MCP 服务，`McpHttpServer`、`McpToken`、`McpProtocol`、`McpArguments`、`McpCore`、`JobRegistry`、`ActivityLog` **无需改动一行代码**——只需实现一个轻量的单线程队列版 `UiDispatcher`（`guard_state()` 固定返回无弹窗），并在 `CommandCatalog` 中注册直接驱动 `libslic3r` 引擎的命令即可运行。
