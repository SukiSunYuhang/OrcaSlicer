# 这些调用在没有 wx 应用时就能判定。参数不合法的，在进 UI 之前抛出文档里的那句。
# 参数合法的，源码先查 wxTheApp，抛出 "The application is not running" 或
# "OrcaSlicer application is not initialized"。这里不断言窗口、停靠面板或预设提交的成功路径。
import orca


def expect(call, exception, message):
    try:
        value = call()
    except exception as error:
        assert str(error) == message, str(error)
        return
    raise AssertionError(message + " was not raised, got " + repr(value))


ui = orca.host.ui
expect(lambda: ui.create_window("<p></p>", style=2), ValueError,
       "unsupported orca.host.ui.create_window style flags")
expect(lambda: ui.create_window("<p></p>"), RuntimeError, "The application is not running")
expect(lambda: ui.create_window("<p></p>", style=ui.WINDOW_MODAL), RuntimeError, "The application is not running")
expect(lambda: ui.create_dock_panel("<p></p>", dock="up"), ValueError,
       'orca.host.ui.create_dock_panel dock must be "left", "right", "bottom" or "float"')
expect(lambda: ui.create_dock_panel("<p></p>", dock="right"), RuntimeError, "The application is not running")
expect(lambda: ui.message("hello", buttons="maybe"), ValueError,
       "buttons must be ok, ok_cancel, yes_no or yes_no_cancel")
expect(lambda: ui.message("hello", icon="nope"), ValueError,
       "icon must be info, warning, error or question")
expect(lambda: ui.message("hello"), RuntimeError, "The application is not running")
expect(lambda: ui.push_notification(ui.NotificationLevel.RegularNotificationLevel, "hello"),
       RuntimeError, "The application is not running")
expect(lambda: ui.create_progress_dialog("title", "body"), RuntimeError, "The application is not running")
expect(lambda: ui.set_object_orientation(1, float("nan"), 0.0, 0.0), ValueError,
       "rotation angles must be finite numbers in radians")
expect(lambda: ui.set_object_orientation(1, 0.0, 0.0, 0.0, instance_index=-1), ValueError,
       "instance_index must be >= 0")
expect(lambda: ui.set_object_orientation(1, 0.0, 0.0, 0.0), RuntimeError, "The application is not running")
expect(lambda: ui.cut_object_by_plane(1, float("nan"), 0.0, 1.0, 0.0), ValueError,
       "cut plane normal and offset must be finite numbers")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 0.0, 0.0), ValueError,
       "cut plane normal must be non-zero")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 1.0, 0.0, instance_index=-1), ValueError,
       "instance_index must be >= 0")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 1.0, 0.0, keep_upper=False, keep_lower=False), ValueError,
       "at least one of keep_upper or keep_lower must be True")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 1.0, 0.0, connectors="bad"), ValueError,
       "connectors must be None or a sequence of dicts")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 1.0, 0.0, connectors=[{"pos": [0.0, 0.0, 0.0], "type": "glue"}]), ValueError,
       "connector type must be 'dowel' or 'plug'")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 1.0, 0.0, connectors=[{"pos": [0.0, 0.0, 0.0], "radius": 0.1}]), ValueError,
       "connector radius must be in (0.5, 25.0] mm")
expect(lambda: ui.cut_object_by_plane(1, 0.0, 0.0, 1.0, 0.0), RuntimeError, "The application is not running")
expect(lambda: ui.arrange_plate(), RuntimeError, "The application is not running")

expect(lambda: orca.host.add_cube(10), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.import_model(), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.reslice(), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.add_cube_and_slice(10), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.plater(), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.model(), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.preset_bundle(), RuntimeError, "OrcaSlicer application is not initialized")
expect(lambda: orca.host.app_info(), RuntimeError, "The application is not running")

assert orca.host.gl_info() is None
assert orca.host.selected_printer() is None
status = orca.host.import_status()
assert status["status"] == "idle"
assert status["error"] == ""
assert status["id"] == 0

# category 在事务和提交结果上，不在编辑器上。编辑器只有 type。
preset = orca.host.preset
assert preset.process.type == orca.host.PresetType.Print
assert preset.printer.type == orca.host.PresetType.Printer
assert preset.filament.type == orca.host.PresetType.Filament
expect(lambda: preset.filament.begin_update("Other"), ValueError,
       'begin_update on the filament editor takes (slot_number, preset_name="")')
expect(lambda: preset.process.begin_update(1), ValueError,
       "The slot_number form of begin_update() is only available on orca.host.preset.filament")
expect(lambda: preset.process.update(1, "layer_height", "0.2"), ValueError,
       "The slot_number form of update() is only available on orca.host.preset.filament")
expect(lambda: preset.process.begin_update(), RuntimeError, "The application is not running")
expect(lambda: preset.filament.begin_update(1), RuntimeError, "The application is not running")
expect(lambda: preset.printer.update("nozzle_diameter", "0.4"), RuntimeError, "The application is not running")
print("ok")
