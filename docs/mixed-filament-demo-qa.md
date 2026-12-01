# 混色 Demo 的 Windows GUI 回放

以下路径以仓库根目录为基准。回放用独立配置和本地模型，打印机同步留给单独的设备测试。

## 启动

使用已配置依赖的 Windows Release 构建目录。更新代码后先构建，再打开可见窗口。每次回放使用新 `--datadir`，这样可以重复验证首次入口。

```powershell
cmake --build build --config Release --target Snapmaker_Orca --parallel 6
if ($LASTEXITCODE -ne 0) { throw 'Release build failed' }

$exe = (Resolve-Path 'build/src/Release/snapmaker-orca.exe').Path
$qaDir = (New-Item -ItemType Directory -Path ("build/mixed-demo-qa-" + [guid]::NewGuid().ToString('N'))).FullName
@'
{
  "app": {
    "language": "zh_CN", "privacy_policy_isagree": false, "stealth_mode": true,
    "dark_color_mode": "0", "window_mainframe": "32; 32; 1188; 794; 0"
  },
  "firstguide": {"finish": true},
  "models": [{"vendor": "Snapmaker", "model": "Snapmaker U1", "nozzle_diameter": "0.2;0.4;0.8"}],
  "presets": {"printer": "Snapmaker U1 (0.4 nozzle)"}
}
'@ | Set-Content -LiteralPath (Join-Path $qaDir 'Snapmaker_Orca.conf') -Encoding utf8NoBOM
$mesh = (Resolve-Path 'tests/data/20mm_cube.obj').Path
& $exe --datadir $qaDir $mesh
```

进入 **Prepare** 后确认打印盘上出现立方体。原始 OBJ 使用当前工程预设，部分现有 3MF 会弹出未知或自定义 G-code 提示。若 U1 默认显示 **0.2mm**，用 **Diameter** 切到 **0.4mm** 再验证套装入口。手动生成 JSON 时保留文件末尾的换行。

暗色回放另建一个独立数据目录，在上面的 JSON `app` 节点写入 `"dark_color_mode": "1"`。两个窗口分别核对布局和配色。

本轮对照使用独立链接的 `build/mixed-ui-parity/bin/snapmaker-orca.exe`。复用同一段启动命令，替换 `$exe` 即可，主窗口已有实例可以继续运行。构建修改过的语言资源时，用 `tools/msgfmt.exe --check-format -o resources/i18n/zh_CN/Snapmaker_Orca.mo localization/i18n/zh_CN/Snapmaker_Orca_zh_CN.po`。

## Computer Use

1. 用 `sky.list_windows` 按 `$exe` 的完整路径定位窗口。已验证的 Windows 视口为 **1188 × 794**。
2. 打开弹窗后，重新获取当前最内层弹窗的截图和截图 ID。用弹窗截图内的相对点操作，避免从主窗口 UIA 点击被遮挡或同名的控件。
3. 每次只执行一个动作，再刷新截图。新弹窗、菜单、切页和树展开后都使用新截图的 ID 与坐标。分组选材树先展开相应组，再双击目标叶节点。
4. 如果重启隔离窗口后出现 `foreground window did not report a process id`，重置 Node REPL，再导入 `@oai/sky` 并重新选择窗口。重置后重新获取截图。
5. 如果截图显示的是目标窗口后方的其他应用，先用 `sky.activate_window({ window: qaWindow })` 切前台，再刷新并检查窗口内容。

初始化 `@oai/sky` 后，在同一 Node REPL 会话里保留窗口和最新截图。按顺序执行两个代码段，先看截图，再填当前坐标。优先选最内层弹窗对应的截图，避免用主窗截图点原生确认框。

```javascript
const candidates = (await sky.list_windows()).filter(
  w => /SnapmakerOrca\\build\\mixed-ui-parity\\bin\\snapmaker-orca\.exe$/i.test(w.app)
);
if (candidates.length !== 1) throw Error("需要一个隔离 Demo 窗口");
const qaWindow = await sky.get_window({ id: candidates[0].id, app: candidates[0].app });
let qa = await sky.get_window_state({ window: qaWindow });
```

```javascript
const shot = qa.screenshots.at(-1); // 如果这一张是 tooltip，改选目标弹窗的截图。
await sky.click({ window: qa.window, screenshotId: shot.id, x, y });
qa = await sky.get_window_state({ window: qaWindow });
```

## 已走通的回放

| 步骤 | 操作 | 判断点 |
|---|---|---|
| 1 | 工程只有一根耗材时点 **Add Mixed Filament**，在补耗材确认框点 **OK**。 | 工程自动补第二根耗材，首次打开显示三个模式卡片。 |
| 2 | 进入 **Custom Mixing**，在 **Ratio** 切到 **Layer Preview**。切 **Gradient**，展开 **Advanced settings**。 | Ratio 的层预览可切换，渐变默认 **Min Stop Gap** 为 **10%**。 |
| 3 | 切 **Specified Colors → Decompose**。两次点实际打印耗材标题旁的 **+**，默认填入未选的项目耗材。点行内预设名称可打开选材树。再点 **Decompose Now**。 | 出现拆解映射，**Confirm** 可用。每行的移除图标在悬停或键盘聚焦时显示。 |
| 4 | 切 **Match**，点任一工程耗材徽标作为目标色，再切回 **Decompose**。 | 两根耗材且排除同色候选时，Match 显示无可用配方，**Confirm** 置灰。回到 Decompose 仍可看到既有结果。 |
| 5 | 确认拆解。回到主界面加第三根工程耗材，再打开混色入口。 | 观察到 2→2 应用成功。重开落在 **Decompose**，保留先前两根实际打印耗材。 |
| 6 | 对三根工程耗材重新计算拆解，点击确认。在 **3→2** 警告选择取消。 | 工程仍有三根物理耗材，拆解页结果仍在，可再次查看。 |
| 7 | 切套装页，检查 **CMYW** 第四色 **White**、**CMYG** 第四色 **Gray**，查看两个变体的帮助入口。计算 CMYG 并应用。 | 测试配置弹出官方预设未配置提示，允许使用 **Generic PLA** 回退。应用后主界面观察到四根物理耗材、两条混色配方。 |
| 8 | 点一条生成的混色配方。 | 打开编辑弹窗并落在 **Match**，配方随编辑入口载入。 |

## 构建后验收

代码复审完成后构建 Release 和测试目标，执行集中回归，再回放上表。Catch2 用例覆盖 8→2、6→3 收缩、稳定 ID、涂色和配置重映射、渐变间距的新旧格式往返，以及从同一设备快照读取型号和槽位。

```powershell
cmake --build build --config Release --target libslic3r_tests gateway_tests
if ($LASTEXITCODE -ne 0) { throw 'Test build failed' }
$tests = (Resolve-Path 'build/tests/libslic3r/Release/libslic3r_tests.exe').Path
& $tests '[MixedFilament],[MixedFilamentJSON]' --reporter compact
$gateway = (Resolve-Path 'build/tests/slic3rutils/Release/gateway_tests.exe').Path
& $gateway '[device]' --reporter compact
```

- **已通过的底层用例** · 8→2、6→3 的拆解保留槽位和重映射。

## Release 复验记录

- 混色与 JSON 共 262 项，260 项通过，2 项为已有的预期失败。设备快照 15 项通过。
- Windows 主窗口截图为 **1176 × 788**。浅色复验了三列比例布局和层预览。浅色、暗色均复验了渐变高级设置展开后推荐卡的重绘与说明换行。暗色还复验了首页说明、循环配方和批量结果空态。循环中点耗材 2 会把 `12` 改为 `122`，并把占比更新为 33% / 67%。
- Match 输入 `XYZ123` 会就地提示需要六位 Hex，确认按钮置灰。切回拆解保留已经算好的结果。缺设备时点击同步显示连接提示，选 **Later** 回到拆解。
- CMYW 和 CMYG 均计算并写回。第四色分别为 White 和 Gray。测试配置使用 Generic PLA 回退，写回后从混色配方进入 **Edit Mix** 会恢复 Match 页和原配方。
- **8→2 回放** · 在 CMYW 写回后的测试工程中，点 **Filaments** 标题行的 **+** 四次。模型保持原混色，原混色编号由 5、6 移到 9、10。点 **Color Mixing** 标题行的 **+**，切到 **Decompose**，选两根实际耗材并计算。点 **Confirm** 后先取消 8→2 警告，确认工程仍有八根且结果保留。再次确认并应用，工程只剩物理槽 1、2 和混色 3、4。点 **Slice plate**，预览耗材统计只列出 1、2。
- 本机截图在 `build/mixed-demo-reviewed-screenshots/`。`dark-gradient-advanced.png` 记录渐变滚动状态，`light-decompose-warning.png` 记录默认取消的缩减确认，`light-decompose-sliced.png` 记录缩减后的本地切片。真实 U1 同步、实物打印和其他 DPI 仍待实机验收。

## PRD 第 49 版界面对照

复验在 Windows 中文界面，独立窗口的主截图为 **1176 × 788**。比例、匹配和批量页的弹窗截图均为 **1026 × 707**。下面的点位按控件位置描述，使用实时截图定位。[混色 PRD](https://snapmaker.feishu.cn/wiki/X7TxwbQOhi2MsBkt1WYc4sWvnCf)

| 回放 | 操作 | 观察 | 截图 |
|---|---|---|---|
| 首次入口 | 从准备页左侧耗材列表点「添加混色耗材」。确认补耗材。点首页左侧卡片的标题。 | 提示居中。补一根后出现三张整高卡片。左侧卡片进入比例。 | `01-sidebar.png`、`02-one-spool.png`、`03-home.png` |
| 自定义混色 | 先点比例页左侧预览右上角。切渐变，点同一位置，再展开高级设置。切循环，点耗材 2，再点预览切换。 | 三页图内按钮均可见，切换有层纹。高级设置最小色标间距为 10%，底栏固定。循环由 `12` 变为 `122`，占比变为 33% / 67%。 | `04-ratio-layer.png`、`05-gradient-advanced.png`、`07-cycle.png` |
| 拆解和匹配 | 切指定颜色，在拆解页点「实际用于打印的耗材丝」标题旁的 `+` 两次，再点「立即拆解」。切匹配。 | 中文说明随窄栏换行。批量页右栏显示两列选材，空态转为拆解映射。匹配页有目标色和效果两个预览。 | `06-decompose-empty.png`、`06-decompose-rows.png`、`06-decompose-result.png`、`08-match.png` |
| 官方套装与编辑 | 切 CMYW / CMYG，先看 CMYW，再切 CMYG，点「立即匹配」和「确定」。接受预设回退后，从侧栏点生成的混色。 | 两组第四色分别是白色和灰色，套装帮助入口可见。编辑标题与创建标题有区分，重新打开恢复匹配模式及配方。 | `09-cmyw.png`、`10-cmyg.png`、`10-cmyg-result.png`、`12-edit.png` |
| 暗色与键盘 | 用暗色隔离配置重开，打开补耗材确认并按 `Escape`，再次打开并确认。点首页右侧套装卡，再切比例页。点击预览切换后按 `Space`。 | `Escape` 关闭确认且保留原槽位。首页右卡默认打开 CMYW，帮助链接有下划线。比例按钮用鼠标切到层预览，保留焦点时可用空格切回颜色。 | `dark-one-spool.png`、`dark-home.png`、`dark-cmyw.png`、`dark-ratio.png`、`dark-ratio-layer.png` |

截图在 `build/mixed-ui-parity/screenshots/`。立方体的批量计算在一次 Computer Use 截图刷新内完成，未保留可复核的计算进度中间帧。
