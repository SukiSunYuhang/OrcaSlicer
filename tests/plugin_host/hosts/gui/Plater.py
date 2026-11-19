# needs: gui
import orca

plater = orca.host.plater()
model = plater.model()
assert model.object_count() == orca.host.model().object_count()
print("project_dirty", plater.is_project_dirty())
print("presets_dirty", plater.is_presets_dirty())
print("snapshot", plater.inside_snapshot_capture())
print("project", plater.project_path())
assert hasattr(plater, "export_3mf_copy")
print("ok")
