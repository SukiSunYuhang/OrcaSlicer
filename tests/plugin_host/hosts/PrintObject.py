assert fixture_print_object.id() > 0
layers = fixture_print_object.layers()
assert len(layers) == 2
assert layers[0].id == 0
supports = fixture_print_object.support_layers()
assert len(supports) == 1
model_object = fixture_print_object.model_object()
assert model_object is not None
assert model_object.name == "cube"
box = fixture_print_object.bounding_box()
assert len(box) == 4
trafo = fixture_print_object.trafo()
assert len(trafo) == 4 and len(trafo[0]) == 4
keys = fixture_print_object.config_keys()
assert len(keys) > 0
assert fixture_print_object.config_value(keys[0]) is not None
print("ok")
