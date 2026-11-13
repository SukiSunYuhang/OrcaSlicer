# /// script
# requires-python = ">=3.12"
# dependencies = []
# [tool.orcaslicer.plugin]
# name = "Unrelated Slow Load"
# version = "0.1.0"
# description = "A Script package with a file-controlled import barrier."
# author = "Snapmaker"
# ///

from pathlib import Path
import time

import orca

storage = Path(Path(__file__).with_name("slow_load_storage.txt").read_text(encoding="utf-8"))
(storage / "entered").touch()
deadline = time.monotonic() + 10.0
while not (storage / "release").exists() and time.monotonic() < deadline:
    time.sleep(0.01)


class UnrelatedScript(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "unrelated-slow-script"

    def execute(self):
        return orca.ExecutionResult.success()


@orca.plugin
class UnrelatedPackage(orca.base):
    def register_capabilities(self):
        orca.register_capability(UnrelatedScript)
