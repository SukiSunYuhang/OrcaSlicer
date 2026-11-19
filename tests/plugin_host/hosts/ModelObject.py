obj = fixture_object
assert obj.id() > 0
assert obj.name == "cube"
assert obj.input_file == "cube.stl"
assert isinstance(obj.module_name, str)
assert obj.printable is True
assert obj.instance_count() == 1
assert obj.volume_count() == 1
assert len(obj.instances()) == 1
assert len(obj.volumes()) == 1
assert obj.instance(0).id() == fixture_instance.id()
assert obj.volume(0).id() == fixture_volume.id()
# 网格在物体坐标里是 [0, 20]³。副本平移到 (100, 100, 0)，所以放置后的盒子从这里算。
raw = obj.raw_mesh_bounding_box()
assert raw.defined is True
assert raw.min == (0.0, 0.0, 0.0)
assert raw.max == (20.0, 20.0, 20.0)
placed = obj.bounding_box()
assert placed.defined is True
assert placed.min == (100.0, 100.0, 0.0)
assert placed.max == (120.0, 120.0, 20.0)
assert obj.min_z() == 0
assert obj.max_z() == 20
assert obj.facets_count() == 12
assert obj.parts_count() == 1
assert obj.materials_count() == 1
assert obj.mesh_errors_count() == 0
assert obj.is_multiparts() is False
assert obj.is_cut() is False
assert obj.has_custom_layering() is False
assert obj.is_fdm_support_painted() is False
assert obj.is_seam_painted() is False
assert obj.is_mm_painted() is False
assert obj.is_fuzzy_skin_painted() is False
assert "extruder" in obj.config_keys()
assert obj.config_value("extruder") is not None
assert obj.config_value("no_such_key") is None
print("ok")
