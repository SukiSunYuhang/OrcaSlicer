keys = fixture_print_region.config_keys()
assert len(keys) > 0
assert fixture_print_region.config_value(keys[0]) is not None
assert fixture_print_region.config_value("no_such_key") is None
print("ok")
