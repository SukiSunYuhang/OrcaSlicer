# needs: gui
# 会弹出对话框，点确定后才返回。
import orca

answer = orca.host.ui.message("绑定示例", "Host API", "ok", "info")
assert answer == "ok"
print("ok")
