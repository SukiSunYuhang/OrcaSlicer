import orca


def call(name):
    return getattr(orca.host, name)()


for name in ("gl_info", "selected_printer"):
    try:
        value = call(name)
    except RuntimeError as error:
        text = str(error)
        assert "UI thread" in text or "not running" in text
    else:
        assert value is None

for name in ("app_info", "plater", "model", "preset_bundle"):
    try:
        call(name)
    except RuntimeError as error:
        text = str(error)
        assert "UI thread" in text or "not running" in text or "not available" in text or "not initialized" in text
    else:
        raise AssertionError(name + " should refuse a headless process")
print("ok")
