# needs: gui
# plate_objects 只在打开 SLIC3R_WIDGET_INSPECTOR 的构建里存在。
import orca

ui = orca.host.ui
if not hasattr(ui, "plate_objects"):
    raise SystemExit("plate_objects is compiled only when SLIC3R_WIDGET_INSPECTOR is on")
objects = ui.plate_objects()
print("count", len(objects))
if objects:
    ui.lock_object(objects[0]["id"])
    locked = ui.locked_object()
    assert locked["id"] == objects[0]["id"]
    assert ui.selected_model()["id"] == locked["id"]
    print("print", ui.current_print())
    print("object", ui.selected_print_object())
    assert hasattr(ui, "set_object_orientation")
    assert hasattr(ui, "cut_object_by_plane")
    assert hasattr(ui, "arrange_plate")
ui.lock_object(0)
print("ok")
