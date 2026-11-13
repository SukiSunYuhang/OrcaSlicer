# /// script
# requires-python = ">=3.12"
# dependencies = []
# [tool.orcaslicer.plugin]
# name = "Slicing Hook Probe"
# version = "0.1.0"
# description = "Records real slicing callbacks and optionally clears infill."
# author = "Snapmaker"
# ///

import json
from pathlib import Path

import orca


class HookProbe(orca.slicing.SlicingPipelineCapabilityBase):
    def get_name(self):
        return "slicing-hook-probe"

    def execute(self, ctx):
        settings = json.loads(self.get_config())
        stage = ctx.step.name
        event = {"stage": stage, "object": ctx.object is not None,
                 "print": ctx.print is not None, "host": ctx.host}
        if stage == "posPrepareInfill":
            regions = [region for layer in ctx.object.layers()
                       for region in layer.regions()]
            event["surfaces_before"] = sum(len(r.fill_surfaces.surfaces) for r in regions)
            if settings.get("clear_fill", False):
                for region in regions:
                    region.fill_surfaces.clear()
            event["surfaces_after"] = sum(len(r.fill_surfaces.surfaces) for r in regions)
        if stage == "psGCodePostProcess":
            with open(ctx.gcode_path, "a", encoding="utf-8") as output:
                output.write("; SNAPMAKER_HOOK_PROBE\n")
            event["layer_height"] = ctx.config_value("layer_height")
        trace = Path(orca.host.plugin.storage()) / "events.jsonl"
        with trace.open("a", encoding="utf-8") as output:
            output.write(json.dumps(event) + "\n")
        if settings.get("fail_at") == stage:
            raise RuntimeError("intentional hook probe failure")
        return orca.ExecutionResult.success()


@orca.plugin
class ProbePackage(orca.base):
    def register_capabilities(self):
        orca.register_capability(HookProbe)
