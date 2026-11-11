objects = fixture_print.objects()
assert len(objects) == 1
assert fixture_print.model().object_count() == 1
assert fixture_print.canceled() is False
keys = fixture_print.config_keys()
assert "layer_height" in keys
assert fixture_print.config_value("layer_height") is not None
assert fixture_print.config_value("no_such_key") is None
print("ok")
