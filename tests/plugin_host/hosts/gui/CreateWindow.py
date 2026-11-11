# needs: gui
# create_window 只在打开 SLIC3R_WIDGET_INSPECTOR 的构建里存在。
import orca

ui = orca.host.ui
if not hasattr(ui, "create_window"):
    raise SystemExit("create_window is compiled only when SLIC3R_WIDGET_INSPECTOR is on")
window = ui.create_window("<html><body>绑定示例</body></html>", "绑定", 480, 320)
window.post("你好")
assert window.is_open()
window.close()
print("ok")
