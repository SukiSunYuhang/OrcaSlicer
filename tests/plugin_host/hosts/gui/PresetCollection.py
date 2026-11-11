# needs: gui
import orca

bundle = orca.host.preset_bundle()
for name in ("prints", "sla_prints", "filaments", "sla_materials", "printers"):
    collection = getattr(bundle, name)
    print(name, collection.size())
    selected = collection.get_selected_preset()
    assert selected.name == collection.selected_preset().name
    assert collection.get_selected_preset_name() == collection.selected_preset_name()
    assert collection.get_edited_preset().name == collection.edited_preset().name
    if collection.size() > 0:
        assert collection.preset(0).name == collection.preset_names()[0]
    assert collection.find_preset("no-such-preset") is None
print("ok")
