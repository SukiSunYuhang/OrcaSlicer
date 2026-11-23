assert fixture_print_object.id() > 0
layers = fixture_print_object.layers()
assert len(layers) == 2
assert layers[0].id == 0
supports = fixture_print_object.support_layers()
assert len(supports) == 1
model_object = fixture_print_object.model_object()
assert model_object is not None
assert model_object.name == "cube"
# PrintObject 的平面盒子用网格尺寸居中，不含副本的 (100, 100) 平移。
# 20 mm 对应 20_000_000 个缩放单位，一半是 10_000_000。
box = fixture_print_object.bounding_box()
assert box == (-10000000, -10000000, 10000000, 10000000)
assert fixture_print_object.object_skirt().size() == 0
trafo = fixture_print_object.trafo()
assert len(trafo) == 4 and len(trafo[0]) == 4
assert fixture_print_object.trafo_values() == trafo.tolist()
keys = fixture_print_object.config_keys()
assert len(keys) > 0
assert fixture_print_object.config_value(keys[0]) is not None
print("ok")
