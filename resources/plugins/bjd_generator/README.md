# BJD 生成器 1.6.0

在支持 Pages 插件的 Snapmaker Orca 中打开 **File → Plugins → Install local plugin**，选择 [bjd_generator.py](bjd_generator.py)。启用插件和页面能力后，从顶栏打开「BJD 生成器」。

插件使用 `plugin-capability-port` 分支内置的 Python 3.12。保存模型需要后台线程，加入当前盘需要调用宿主工具。

## 运行测试

在仓库根目录执行以下命令。

```sh
python3 tests/plugin_host/test_bjd_page.py
node --test tests/plugin_host/test_bjd_geometry.cjs
```
