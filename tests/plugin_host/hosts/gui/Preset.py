# needs: gui
# 在已经打开的编辑器里读当前预设，不修改。
import orca

preset = orca.host.preset_bundle().current_process_preset()
print("name", preset.name)
print("type", preset.type)
print("alias", preset.alias)
print("file", preset.file)
print("default", preset.is_default)
print("external", preset.is_external)
print("system", preset.is_system)
print("visible", preset.is_visible)
print("dirty", preset.is_dirty)
print("compatible", preset.is_compatible)
print("embedded", preset.is_project_embedded)
print("user", preset.is_user())
print("label", preset.label())
keys = preset.config_keys()
print("keys", len(keys))
if keys:
    print("value", preset.config_value(keys[0]))
print("missing", preset.config_value("no_such_key"))
print("ok")
