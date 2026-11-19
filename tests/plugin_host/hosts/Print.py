objects = fixture_print.objects()
assert len(objects) == 1
assert fixture_print.model().object_count() == 1
assert fixture_print.canceled() is False
keys = fixture_print.config_keys()
assert "layer_height" in keys
# FullPrintConfig 的默认层高是 0.2，序列化走 ostringstream。
assert fixture_print.config_value("layer_height") == "0.2"
assert fixture_print.config_value("no_such_key") is None
# 夹具只 apply 了模型并手工加了两层，没有生成裙边、帽檐或擦拭塔。
assert fixture_print.skirt_preview().size() == 0
assert fixture_print.brim_preview() == []
assert fixture_print.wipe_tower_preview(0.2) == []
try:
    fixture_print.wipe_tower_preview(0.2, 0)
except ValueError as error:
    raise AssertionError("an empty tower must not trip the line budget: " + str(error))
print("ok")
