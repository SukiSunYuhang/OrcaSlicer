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
                 "print": ctx.print is not None, "host": ctx.host,
                 "config_version": self.get_config_version(),
                 "job_id": getattr(ctx, "job_id", ""),
                 "plate_index": getattr(ctx, "plate_index", -1)}
        if settings.get("inset_deck") and stage == "posSlice":
            layers = ctx.object.layers()
            event["first_layer_blocked"] = layers[0].slice_inset_unavailable_reason() is not None
            event["compensated_layer_blocked"] = layers[1].slice_inset_unavailable_reason() is not None
            try:
                layers[0].inset_slice_region(0, 0.25)
            except ValueError:
                event["first_layer_rejected"] = True

            deck = [layer for layer in layers if layer.slice_z > 6.0]
            event["edited_layer"] = deck[0].id
            try:
                deck[0].inset_slice_region(0, 5.0)
            except ValueError:
                event["vanished_surface_rejected"] = True
            for layer in deck:
                assert layer.slice_inset_unavailable_reason() is None
                layer.inset_slice_region(0, 2.0)
        if settings.get("inset_deck") and stage == "posPerimeters":
            event["late_inset_blocked"] = ctx.object.layers()[-1].slice_inset_unavailable_reason() is not None
        if settings.get("check_multipart") and stage == "posSlice":
            layer = ctx.object.layers()[-1]
            event["multipart_blocked"] = layer.slice_inset_unavailable_reason() is not None
            try:
                layer.inset_slice_region(0, 0.25)
            except ValueError:
                event["multipart_rejected"] = True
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

    def on_lifecycle_event(self, event, ctx):
        if event.name in ("SliceStarted", "SliceGeometryFinished",
                         "GCodeExportStarted", "GCodeExportFinished"):
            trace = Path(orca.host.plugin.storage()) / "lifecycle.jsonl"
            with trace.open("a", encoding="utf-8") as output:
                output.write(json.dumps({"event": event.name, "job_id": ctx.job_id,
                                         "plate_index": ctx.index, "source": ctx.source}) + "\n")


@orca.plugin
class ProbePackage(orca.base):
    def register_capabilities(self):
        orca.register_capability(HookProbe)
