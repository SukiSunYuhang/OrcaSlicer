# needs: gui
import orca

bundle = orca.host.preset_bundle()
assert bundle.current_process_preset().name == bundle.current_print_preset().name
assert bundle.current_printer_preset().name
names = bundle.current_filament_preset_names()
presets = bundle.current_filament_presets()
assert len(presets) <= len(names)
keys = bundle.full_config_keys()
assert "layer_height" in keys
assert bundle.full_config_value("layer_height") is not None
print("ok")
