# 13 阶段切片观察台复测

代码基线：`plugin-capability-port` / `6cec1d2ca13288f184cdba52b87a650b896dc241`，已同步远端 `14c9df7098`。旧 Demo 保存在备份分支 `test_slicing_hooks_demo_20261110`。不需要在预设或 3MF 内手动注入插件配置。

## 1. 编译与自动检查

在本 checkout 根目录执行：

```sh
cmake -S . -B build -DBUILD_TESTS=OFF -DCMAKE_PREFIX_PATH="$PWD/build/deps-prefix"
ORCA_DEPS_PREFIX="$PWD/build/deps-prefix" CMAKE_PREFIX_PATH="$PWD/build/deps-prefix" orca-build
python3 tests/plugin_host/test_pipeline_page.py
node --test tests/plugin_host/test_pipeline_gcode.cjs tests/plugin_host/test_pipeline_viewer.cjs
uv pip install --python "$PWD/build/deps-prefix/libpython/bin/python3" \
  --target "$PWD/build/plugin-test-packages" -r tests/plugin_host/requirements.txt
python3 docs/qa/retest-slicing-hooks.py
```

自动检查：Python **14/14**；JS **18/18**（解析器 13 + 渲染器 5）；原生 **19/19**（Host 2 + 切片 17，其中 1 条为共用模型初始化场景），阶段事件 **13/13**。缺少测试二进制会报错，不会把 0 个测试算通过。

如果需要重新编译原生测试，在现有构建目录执行：

```sh
cmake -S . -B build -DBUILD_TESTS=ON -DCMAKE_PREFIX_PATH="$PWD/build/deps-prefix"
cmake --build build --config Release --target plugin_host_tests slicing_pipeline_tests --parallel 4
```

不要同时运行两个修改同一构建目录的编译。

Host 绑定测试在远端 NumPy 接口更新后需要 NumPy；依赖只装到 `build/plugin-test-packages`，复测脚本为测试进程设置路径，不修改全局 Python。观察台插件本身仍无额外依赖。

本机打开 `BUILD_TESTS=ON` 后构建全部目标，会在既有 `filament_dropdown_mapping_tests` / `filament_sort_tests` 遇到 `OpenGL.framework` 链接错误。本轮只单独构建上述两个插件测试目标，编译主程序前恢复 `BUILD_TESTS=OFF`；不声称所有仓库目标均构建通过。

## 2. 启动正确的程序

```sh
CMAKE_PREFIX_PATH="$PWD/build/deps-prefix" \
  build/src/Release/Snapmaker_Orca.app/Contents/MacOS/Snapmaker_Orca \
  --datadir "$PWD/build/pipeline-workbench-acceptance-2026-11-12/profile" --debug 5
```

这是独立验收配置，不是日常配置。恢复旧项目提示选择 No；预设更新选择取消，保留验收基线。确认程序来自本 checkout，避免打开已安装的另一个同名程序。

## 3. GUI 操作与预期

| 编号 | 操作 | 必须观察到 |
| --- | --- | --- |
| GUI-01 | File → Plugins → Install local plugin，选择 `resources/plugins/pipeline_watch/pipeline_watch.py`，启用两个能力 | 顶栏出现「流水线」；页面模型数来自宿主 |
| GUI-02 | 新项目，加入 20 mm 方块，再切片当前盘 | 模型数 1；任务完成；13/13；真实轨迹、层数和路径段数非空 |
| GUI-03 | 点「生成填充」阶段卡 | 实际回调次数、对象 ID、前后快照；不能只有静态流程图 |
| GUI-04 | 旋转、平移、缩放；选「单层」再拖层滑块；点「适应当前层」；切回「所有层」 | 单层轮廓连续，只含所选层；所有层恢复完整模型且层滑块禁用；播放仅作用于当前显示范围 |
| GUI-05 | 不改模型，再点切片当前盘 | 新任务编号；阶段重新经过 13/13；不是沿用 finished 缓存 |
| GUI-06 | 导入模型，先取消文件选择 | 显示已取消；对象数与任务编号不变；不自动切片 |
| GUI-07 | 导入一个 STL / OBJ / 3MF，再点击切片 | 导入完成后对象数更新；新任务得到本次轨迹；多对象卡片可多次回调 |
| GUI-08 | 插件管理中仅停用流水线观察能力，保留页面，再切片 | 页面不能继续把旧 13/13 和旧轨迹当新结果；提示未收到本次 G-code |
| GUI-09 | 重新启用流水线观察，再切片 | 新任务完整 13/13；错误状态恢复 |
| GUI-10 | 安装 2.2.0，重新切片梁圣大模型 | 原生切片完成；13/13；显示「完整路径」、1,875 层（沿用当前预设时）；所有层没有隔段点云，单层可放大检查连续轮廓 |

使用 0.08 mm 层高、0.1 mm 首层的 20 mm 方块时，原生对象为 250 层；预热挤出线不能再多算成一层。换预设后不要套用相同段数或层数。

## 4. 明天调试：先打这四个断点

| 位置 | 观察变量 | 用途 |
| --- | --- | --- |
| `Print::notify_slicing_pipeline_step` | `step`, `object`, `full_config` | 原生算法实际到达阶段 |
| `fire_slicing_pipeline_hook` | `context.step`, `fn` | 统一核心分发 |
| `plugin_hooks::execute_pipeline` | `cap`, `ctx.step`, `result` | 能力选择 → GIL → Python 执行 |
| `WatchPipeline.execute` / `_record` | `ctx.step.name`, `_state`, `record` | 原生数据进入插件快照 |

填充修改专项再加 `PrintObject::prepare_infill` 的通知和 `PrintObject::infill` 的消费位置；后处理加 `run_post_process_scripts` 中 `psGCodePostProcess` 构造位置。第 13 阶段 `print/object` 为空，通过 `gcode_path` 修改工作副本。

GUI 旧结果问题加 `Plater::reslice`、`Print::pipeline_reslice_required`、`Print::invalidate_pipeline_cache`。导入问题加 `register_host_scene` 内 `import_model` 的 `CallAfter`。页面消息问题加 `WatchPage.on_message`。

## 5. 如何判定证据

查看当前 profile 的 `orca_plugins/plugin_data/pipeline_watch/events.jsonl`，按应用启动会话和 `run_id` 分组（重启后编号会从头开始）；单对象完整一轮应有 13 个不同的 `key`，最后是 `psGCodePostProcess`，`host=Preview` 且 `gcode_bytes>0`。

保存本次截图、JSON 和 G-code 时使用新的目录，避免覆盖历史失败证据。自动测试证明引擎行为；GUI 截图证明页面与真实宿主联通；两者均不能替代实际打印验证。

## 6. 大模型回归与证据范围

2.0.x 曾将观察台容量错误当作切片致命错误；2.1.0 已分离错误，但隔段抽样会丢失连续轮廓。2.2.0 保留每条轨迹的原始端点，以分批 GPU 缓冲显示完整路径，超预算只报预览错误。

重新从源码路径安装插件，确认标题版本 2.2.0，再启用两个能力；网页刷新不能更新已加载的 Python 模块。

11 月 13 日使用现场 669,904,130 字节 G-code，解析器交付 22,683,782 / 22,683,782 段、1,875 层，无断段且不保留整份段对象。浏览器实际 WebGL 验收使用同一真实文件，但宿主桥为替身，因此只证明渲染与交互，不能代替原生 GUI 重切及 13 阶段回调验收。证据目录：`build/pipeline-rendering-acceptance-2026-11-13/`。

## 7. 回调次数怎么理解

`posSlice`、墙体、填充等对象阶段：先处理该对象所有层，再回调一次。`psWipeTower`、`psSkirtBrim` 每盘一次；第 13 阶段对 Preview / File / 上传各自的工作副本执行。单层显示只是从最终 G-code 选择轨迹，不会重新触发算法钩子。`posContouring` 仍是扩展检查点。

对照源码：[填充分层循环与阶段回调](http://gitlab.s.com/snapmaker_orca/orca_platform_engineering/OrcaSlicer/-/blob/6cec1d2ca13288f184cdba52b87a650b896dc241/src/libslic3r/PrintObject.cpp#L558-573)、[显示范围选择](http://gitlab.s.com/snapmaker_orca/orca_platform_engineering/OrcaSlicer/-/blob/6cec1d2ca13288f184cdba52b87a650b896dc241/resources/plugins/pipeline_watch/pipeline_watch.py#L312-319)。

## 8. 本轮审查与尚未验证的范围

两位独立审查代理检查了 C++。已修正：无关插件加载阻塞切片、同名能力按错误 owner 判为活跃；查询与执行现在共用[精确归属解析](http://gitlab.s.com/snapmaker_orca/orca_platform_engineering/OrcaSlicer/-/blob/6cec1d2ca13288f184cdba52b87a650b896dc241/src/slic3r/plugin/PluginHooks.cpp#L59-103)。新增真实 Script 加载屏障，分别覆盖 named、自动发现、纯原生三条路径；还验证错 owner 不执行同名能力。

切片开始前等插件全部加载完成；切片中不安装或启停插件。能力列表尚未按任务冻结，中途变更后需重切。Windows / Linux、运行中取消与关闭、真实网络上传仍待验证。

本轮原生应用已安装 2.2.0 并导入梁圣模型；窗口坐标控制失败，未完成本轮原生 GUI 重切。浏览器替身验收已验证完整文件、单层 936 的 7,156 段连续轨迹、切回全层与禁用层滑块。不要把浏览器的 0/13 当作钩子失败：替身明确不执行 C++ 钩子。

截图位于上述证据目录：`browser-final-large-all.png`、`browser-final-large-single-middle.png`、`browser-final-all-after-single.png`。重切前按 GUI-01 重新安装，核对页面版本 2.2.0。
