# needs: gui
import orca

dialog = orca.host.ui.ProgressDialog("绑定", "正在检查", 10, orca.host.ui.PD_AUTO_HIDE | orca.host.ui.PD_CAN_ABORT)
assert dialog.is_open()
assert dialog.update(5, "一半") is True
assert dialog.pulse("脉冲") is True
dialog.start_pulse(200, "脉冲")
dialog.stop_pulse()
dialog.close()
assert dialog.is_open() is False
print("ok")
