import orca

try:
    orca.host.plugin.storage()
except RuntimeError as error:
    assert "plugin callback" in str(error)
else:
    raise AssertionError("storage should refuse a bare script")
print("ok")
