"""Page state/protocol tests; native graph dispatch is tested by Catch2 separately."""
import base64
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
PLUGIN = Path(os.environ.get("PIPELINE_PLUGIN", ROOT / "resources/plugins/pipeline_watch/pipeline_watch.py"))


class Capability:
    def post_message(self, data):
        self.messages.append(data)


class PageTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        host = types.SimpleNamespace(plugin=types.SimpleNamespace(storage=lambda: self.temp.name),
                                     model=lambda: types.SimpleNamespace(object_count=lambda: 1, id=lambda: 7, current_plate_index=lambda: 0),
                                     ui=types.SimpleNamespace(locked_object=lambda: {"busy": False}))
        sys.modules["orca"] = types.SimpleNamespace(
            slicing=types.SimpleNamespace(SlicingPipelineCapabilityBase=Capability),
            pages=types.SimpleNamespace(PagesPluginCapabilityBase=Capability),
            host=host, base=object, plugin=lambda c: c,
            ExecutionResult=types.SimpleNamespace(success=lambda *a: None))
        spec = importlib.util.spec_from_file_location("pipeline_page_under_test", PLUGIN)
        self.plugin = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.plugin)
        self.config_json = '{}'
        self.plugin.WatchPipeline.get_config = lambda _: self.config_json
        self.page = self.plugin.WatchPage()
        self.page.messages = []

    def tearDown(self):
        self.temp.cleanup()

    def ask(self, **data):
        if data.get("cmd") == "gcode_chunk" and "revision" not in data:
            data["revision"] = self.ask(cmd="status")["gcode_revision"]
        self.page.on_message(data)
        self.assertTrue(self.page.messages, "the actual page must reply through the bridge")
        return self.page.messages[-1]

    def test_status_exposes_thirteen_stages(self):
        reply = self.ask(cmd="status")
        self.assertTrue(reply["ok"])
        self.assertEqual(len(reply["stages"]), 13)
        self.assertEqual(reply["stages"][-1][0], "psGCodePostProcess")
        self.assertEqual(reply["objects"], 1)

    def test_chunk_errors_retain_request_identity_for_stale_reply_rejection(self):
        reply = self.ask(cmd="gcode_chunk", run_id=-1, revision=99, offset=128)
        self.assertFalse(reply["ok"])
        self.assertEqual(reply["run_id"], -1)
        self.assertEqual(reply["revision"], 99)
        self.assertEqual(reply["offset"], 128)

    def test_new_slice_discards_stale_result_and_old_chunks(self):
        before = self.ask(cmd="status")["run_id"]
        ctx = types.SimpleNamespace(code=types.SimpleNamespace(name="Ok"), msg="")
        self.plugin.WatchPipeline().on_lifecycle_event(types.SimpleNamespace(name="SliceStarted"), ctx)
        current = self.ask(cmd="status")
        self.assertGreater(current["run_id"], before)
        self.assertEqual(current["gcode_bytes"], 0)
        reply = self.ask(cmd="gcode_chunk", run_id=before, offset=0)
        self.assertFalse(reply["ok"])

    def test_post_callback_retains_gcode_and_bounds_chunk_access(self):
        path = Path(self.temp.name) / "native.gcode"
        content = b"G90\nM82\nG1 X10 E1\n"
        path.write_bytes(content)
        ctx = types.SimpleNamespace(step=types.SimpleNamespace(name="psGCodePostProcess"),
                                    object=None, print=None, gcode_path=str(path), host="Preview")
        self.plugin.WatchPipeline().execute(ctx)
        path.unlink()
        status = self.ask(cmd="status")
        self.assertEqual(status["gcode_bytes"], len(content))
        reply = self.ask(cmd="gcode_chunk", run_id=status["run_id"], offset=0)
        self.assertEqual(base64.b64decode(reply["data"]), content)
        self.assertTrue(reply["eof"])
        self.assertFalse(self.ask(cmd="gcode_chunk", run_id=status["run_id"], offset=-1)["ok"])
        self.assertFalse(self.ask(cmd="gcode_chunk", run_id=status["run_id"], offset="0")["ok"])

    def test_error_lifecycle_never_reports_success(self):
        ctx = types.SimpleNamespace(code=types.SimpleNamespace(name="Error"), msg="intentional failure")
        self.plugin.WatchPipeline().on_lifecycle_event(types.SimpleNamespace(name="GCodeExportFinished"), ctx)
        status = self.ask(cmd="status")
        self.assertEqual(status["status"], "error")
        self.assertIn("intentional failure", status["error"])

    def test_observation_size_limit_does_not_fail_native_slicing(self):
        self.plugin.MAX_BYTES = 16
        path = Path(self.temp.name) / "large.gcode"
        path.write_text("G1 X10 E1\n" * 3)
        hook = self.plugin.WatchPipeline()
        hook.execute(types.SimpleNamespace(step=types.SimpleNamespace(name="psGCodePostProcess"),
                                          object=None, gcode_path=str(path), host="Preview"))
        hook.on_lifecycle_event(types.SimpleNamespace(name="SlicingJobComplete"),
                                types.SimpleNamespace(code=types.SimpleNamespace(name="Ok"), msg=""))
        status = self.ask(cmd="status")
        self.assertEqual(status["status"], "complete")
        self.assertEqual(status["gcode_bytes"], 0)
        self.assertIn("预览", status["preview_error"])
        self.assertEqual(status["records"][-1]["key"], "psGCodePostProcess")
        self.assertTrue(path.exists())

    def test_observation_copy_failure_does_not_fail_native_slicing(self):
        hook = self.plugin.WatchPipeline()
        hook.execute(types.SimpleNamespace(step=types.SimpleNamespace(name="psGCodePostProcess"),
                                          object=None, gcode_path=str(Path(self.temp.name) / "missing"), host="Preview"))
        hook.on_lifecycle_event(types.SimpleNamespace(name="SlicingJobComplete"),
                                types.SimpleNamespace(code=types.SimpleNamespace(name="Ok"), msg=""))
        self.assertEqual(self.ask(cmd="status")["status"], "complete")
        self.assertTrue(self.ask(cmd="status")["preview_error"])

    def test_same_run_recapture_rejects_old_chunks(self):
        path = Path(self.temp.name) / "native.gcode"
        hook = self.plugin.WatchPipeline()
        ctx = types.SimpleNamespace(step=types.SimpleNamespace(name="psGCodePostProcess"),
                                    object=None, gcode_path=str(path), host="Preview")
        path.write_bytes(b"A" * 32)
        hook.execute(ctx)
        first = self.ask(cmd="status")
        hook.on_lifecycle_event(types.SimpleNamespace(name="SlicingJobComplete"),
                                types.SimpleNamespace(code=types.SimpleNamespace(name="Ok"), msg=""))
        path.write_bytes(b"B" * 32)
        hook.execute(ctx)
        current = self.ask(cmd="status")
        self.assertGreater(current["gcode_revision"], first["gcode_revision"])
        self.assertEqual(current["status"], "complete")
        self.assertFalse(self.ask(cmd="gcode_chunk", run_id=first["run_id"],
                                  revision=first["gcode_revision"], offset=16)["ok"])
        self.assertEqual(base64.b64decode(self.ask(cmd="gcode_chunk", run_id=current["run_id"], offset=16)["data"]), b"B" * 16)

    def test_partial_copy_is_removed_after_capture_failure(self):
        source = Path(self.temp.name) / "native.gcode"
        source.write_bytes(b"native")
        def fail_copy(src, dst):
            Path(dst).write_bytes(b"partial")
            raise OSError("disk full")
        with patch.object(self.plugin.shutil, "copyfile", fail_copy):
            self.plugin.WatchPipeline().execute(types.SimpleNamespace(
                step=types.SimpleNamespace(name="psGCodePostProcess"), object=None,
                gcode_path=str(source), host="Preview"))
        self.plugin._begin()
        self.assertEqual(sorted(p.name for p in Path(self.temp.name).iterdir()), ["native.gcode"])

    def test_status_remains_available_during_slow_capture(self):
        source = Path(self.temp.name) / "native.gcode"
        source.write_bytes(b"native")
        started, release, replied = threading.Event(), threading.Event(), threading.Event()
        real_copy = self.plugin.shutil.copyfile
        def slow_copy(src, dst):
            started.set()
            release.wait(2)
            return real_copy(src, dst)
        def status():
            self.ask(cmd="status")
            replied.set()
        worker = threading.Thread(target=lambda: self.plugin.WatchPipeline().execute(types.SimpleNamespace(
            step=types.SimpleNamespace(name="psGCodePostProcess"), object=None,
            gcode_path=str(source), host="Preview")))
        reader = threading.Thread(target=status)
        with patch.object(self.plugin.shutil, "copyfile", slow_copy):
            try:
                worker.start()
                self.assertTrue(started.wait(1))
                reader.start()
                self.assertTrue(replied.wait(.2), "UI status must not wait for the file copy")
            finally:
                release.set()
                worker.join(3)
                if reader.ident is not None:
                    reader.join(3)

    def test_cancelled_completion_clears_the_available_result(self):
        path = Path(self.temp.name) / "native.gcode"
        path.write_text("G1 X10 E1\n")
        hook = self.plugin.WatchPipeline()
        hook.execute(types.SimpleNamespace(step=types.SimpleNamespace(name="psGCodePostProcess"),
                                          object=None, print=None, gcode_path=str(path), host="Preview"))
        hook.on_lifecycle_event(types.SimpleNamespace(name="SlicingJobComplete"),
                                types.SimpleNamespace(code=types.SimpleNamespace(name="Warn"), msg="cancelled"))
        status = self.ask(cmd="status")
        self.assertEqual(status["status"], "cancelled")
        self.assertEqual(status["gcode_bytes"], 0)
        self.assertFalse(self.ask(cmd="gcode_chunk", run_id=status["run_id"], offset=0)["ok"])

    def test_multiple_objects_preserve_all_checkpoint_records(self):
        hook = self.plugin.WatchPipeline()
        for identity in (10, 20):
            obj = types.SimpleNamespace(id=lambda value=identity: value, layers=lambda: [], support_layers=lambda: [])
            hook.execute(types.SimpleNamespace(step=types.SimpleNamespace(name="posSlice"), object=obj))
        records = self.ask(cmd="status")["records"]
        self.assertEqual([row["object_id"] for row in records], [10, 20])

    def test_import_reports_operation_and_cancel_outcome(self):
        host = sys.modules["orca"].host
        host.import_model = lambda: 42
        host.import_status = lambda: {"id": 42, "status": "cancelled", "error": ""}
        reply = self.ask(cmd="import")
        self.assertEqual(reply["operation"], 42)
        self.assertEqual(self.ask(cmd="status")["import_state"]["status"], "cancelled")

    def test_page_observes_lifecycle_even_when_pipeline_capability_is_disabled(self):
        context = types.SimpleNamespace(code=types.SimpleNamespace(name="Ok"), msg="", job_id="job-1")
        hook = self.plugin.WatchPipeline()
        hook.on_lifecycle_event(types.SimpleNamespace(name="SliceStarted"), context)
        first = self.ask(cmd="status")["run_id"]
        self.page.on_lifecycle_event(types.SimpleNamespace(name="SliceStarted"), context)
        self.assertEqual(self.ask(cmd="status")["run_id"], first)
        context.job_id = "job-2"
        self.page.on_lifecycle_event(types.SimpleNamespace(name="SliceStarted"), context)
        self.assertGreater(self.ask(cmd="status")["run_id"], first)

    def test_disabled_edit_is_read_only_for_the_current_job(self):
        self.config_json = '{"allow_infill_edit": "true", "allow_slice_inset": true}'
        worker, stop, layers = self.start_paused_slice(previous=True)
        try:
            status = self.wait_for_pause()
            pause = status["pause"]
            self.assertIsNone(pause["edit_target"])
            token = dict(run_id=status["run_id"], checkpoint=pause["checkpoint"], page_id="test-page")
            self.config_json = '{"allow_infill_edit": true}'
            capture = status["captures"][-1]
            command = dict(target="fill_surfaces", layer=0, region=0, operation="clear")
            reply = self.ask(cmd="edit_layer", object_id=10, revision=capture["revision"], **command, **token)
            self.assertFalse(reply["ok"])
            self.assertIn("工艺", reply["error"])
            obj = types.SimpleNamespace(layers=lambda: layers)
            ctx = types.SimpleNamespace(step="posPrepareInfill", object=obj)
            with self.assertRaises(ValueError):
                self.plugin._edit_layer(ctx, obj, command, pause["edit_target"])
            self.assertEqual(len(layers[0].regions()[0].fill_surfaces.surfaces), 1)
            self.assertTrue(self.get_layer_snapshot(token, layer=0)["features"]["fill_surfaces"])
            self.assertTrue(self.ask(cmd="resume", **token)["ok"])
        finally:
            stop.set()
            worker.join(2)

        worker, stop, _ = self.start_paused_slice()
        try:
            self.assertEqual(self.wait_for_pause()["pause"]["edit_target"], "fill_surfaces")
        finally:
            stop.set()
            worker.join(2)

    def test_paused_stage_accepts_layer_requests_and_edits_before_continuing(self):
        self.config_json = '{"allow_infill_edit": true}'
        worker, stop, layers = self.start_paused_slice()
        try:
            status = self.wait_for_pause()
            token = {"run_id": status["run_id"], "checkpoint": status["pause"]["checkpoint"], "page_id": "test-page"}
            self.assertTrue(worker.is_alive())
            self.assertFalse(self.ask(cmd="resume", **{**token, "checkpoint": -1})["ok"])
            self.assertTrue(self.ask(cmd="capture_layer", object_id=10, layer=1, **token)["ok"])
            self.wait_for(lambda: any(item["layer"] == 1 for item in self.ask(cmd="status")["captures"]))
            snapshot = self.get_layer_snapshot(token, layer=1)
            self.assertEqual(snapshot["print_z"], 0.4)
            self.assertEqual(len(snapshot["features"]["slices"]), 1)
            self.assertEqual(len(snapshot["features"]["fill_surfaces"]), 1)
            revision = next(item["revision"] for item in self.ask(cmd="status")["captures"] if item["layer"] == 1)
            self.assertFalse(self.ask(cmd="edit_layer", object_id=10, layer=1, region=0, revision=revision-1,
                                      target="fill_surfaces", operation="clear", **token)["ok"])
            self.assertTrue(self.ask(cmd="edit_layer", object_id=10, layer=1, region=0, revision=revision,
                                     target="fill_surfaces", operation="inset", distance=-1, **token)["ok"])
            self.wait_for(lambda: self.ask(cmd="status")["action"] is None)
            self.assertIn("缩进距离", self.ask(cmd="status")["debug_notice"])
            self.assertTrue(self.ask(cmd="edit_layer", object_id=10, layer=1, region=0, revision=revision,
                                     target="fill_surfaces", operation="clear", **token)["ok"])
            self.wait_for(lambda: not layers[1].regions()[0].fill_surfaces.surfaces and self.ask(cmd="status")["action"] is None)
            self.assertTrue(worker.is_alive())
            self.assertTrue(self.ask(cmd="resume", **token)["ok"])
            worker.join(2)
            self.assertFalse(worker.is_alive())
            self.assertFalse(self.ask(cmd="edit_layer", object_id=10, layer=1, region=0,
                                      target="fill_surfaces", operation="clear", **token)["ok"])
            self.assertEqual(len(layers[0].regions()[0].fill_surfaces.surfaces), 1)
        finally:
            stop.set()
            worker.join(2)

    def test_stage_snapshot_contains_sampled_model_outlines_at_native_z(self):
        worker, stop, _ = self.start_paused_slice()
        try:
            status = self.wait_for_pause()
            token = {"run_id": status["run_id"], "checkpoint": status["pause"]["checkpoint"]}
            snapshot = self.get_layer_snapshot(token, layer=0)
            outline = snapshot["reference"]
            self.assertEqual([row["z"] for row in outline], [0.1, 0.3])
            self.assertEqual(outline[1]["rings"], [[[0, 0], [1, 0], [0, 1]]])
            self.assertEqual(snapshot["features"]["slices"][0]["z"], 0.1)
        finally:
            stop.set()
            worker.join(2)

    def test_layer_inspector_compares_same_object_and_layer_with_previous_checkpoint(self):
        worker, stop, _ = self.start_paused_slice(previous=True)
        try:
            status = self.wait_for_pause()
            token = {"run_id": status["run_id"], "checkpoint": status["pause"]["checkpoint"], "page_id": "test-page"}
            snapshot = self.get_layer_snapshot(token, layer=0)
            self.assertEqual(snapshot["neighbors"]["upper"]["id"], 1)
            self.assertEqual(snapshot["merged_islands"], {"count": 1, "area_mm2": 0.5})
            self.assertEqual(snapshot["regions"][0]["wall_loops"], "3")
            surface = snapshot["features"]["fill_surfaces"][0]
            self.assertEqual(surface["thickness"], 0.2)
            self.assertEqual(surface["bridge_angle"], 0.0)
            self.assertEqual(surface["extra_perimeters"], 1)
            comparison = snapshot["comparison"]
            self.assertEqual(comparison["previous_step"], "posSlice")
            self.assertEqual(comparison["rows"]["fill_surfaces"]["before"]["area_mm2"], 0)
            self.assertEqual(comparison["rows"]["fill_surfaces"]["after"]["area_mm2"], 0.5)
            self.assertTrue(self.ask(cmd="capture_layer", object_id=10, layer=1, **token)["ok"])
            self.wait_for(lambda: any(item["layer"] == 1 for item in self.ask(cmd="status")["captures"]))
            self.assertEqual(self.get_layer_snapshot(token, 1)["comparison"]["status"], "layer_not_captured")
        finally:
            stop.set()
            worker.join(2)

    def test_export_progress_phase_starts_with_native_event(self):
        self.plugin._begin()
        self.assertEqual(self.ask(cmd="status")["phase"], "geometry")
        event = types.SimpleNamespace(name="GCodeExportStarted")
        ctx = types.SimpleNamespace(code=types.SimpleNamespace(name="Ok"), msg="")
        self.plugin.WatchPipeline().on_lifecycle_event(event, ctx)
        self.assertEqual(self.ask(cmd="status")["phase"], "export")

    def test_lifecycle_timeline_ignores_duplicate_listeners_and_other_jobs(self):
        hook = self.plugin.WatchPipeline()
        ctx = types.SimpleNamespace(id="7", index=1, job_id="job-1", source="Slicing", code="Ok", msg="")
        for key in ("SliceStarted", "SliceGeometryFinished", "GCodeExportStarted", "GCodeExportFinished"):
            hook.on_lifecycle_event(key, ctx)
            self.page.on_lifecycle_event(key, ctx)
        hook.on_lifecycle_event("SlicingJobComplete", types.SimpleNamespace(**{**vars(ctx), "job_id": "old", "code": "Warn"}))
        self.page.on_lifecycle_event("GCodeExportFinished", types.SimpleNamespace(**{**vars(ctx), "source": "CachedGCode"}))
        self.page.on_lifecycle_event("SlicingJobComplete", types.SimpleNamespace(**{**vars(ctx), "job_id": "", "source": "Synthetic"}))
        self.assertEqual(self.ask(cmd="status")["status"], "running")
        path = Path(self.temp.name) / "slice.gcode"
        path.write_text("G1 X1 E1\n")
        hook.execute(types.SimpleNamespace(step="psGCodePostProcess", object=None, host="Preview",
                                          gcode_path=str(path), output_name="slice.gcode", job_id="job-1", plate_index=1))
        hook.on_lifecycle_event("SlicingJobComplete", ctx)
        status = self.ask(cmd="status")
        self.assertEqual([event["key"] for event in status["timeline"]],
                         ["SliceStarted", "SliceGeometryFinished", "GCodeExportStarted", "GCodeExportFinished",
                          "psGCodePostProcess", "SlicingJobComplete"])
        self.assertTrue(all(event["plate_index"] == 1 for event in status["timeline"]))
        self.assertEqual(status["records"][-1]["context"]["output_name"], "slice.gcode")
        self.assertEqual(status["status"], "complete")

    def test_explicit_preset_selection_is_required_for_model_and_slice_commands(self):
        host = sys.modules["orca"].host
        host.slicing_pipeline_status = lambda capability, name: {"selected": False, "enabled": True, "ready": False}
        requests = []
        host.reslice = lambda: requests.append("slice")
        host.add_cube = lambda size: requests.append(("cube", size))
        host.import_model = lambda: requests.append("import") or 1
        self.assertFalse(self.ask(cmd="status")["pipeline"]["selected"])
        for command in ("slice", "cube", "import"):
            with self.subTest(command=command):
                response = self.ask(cmd=command, page_id="test-page")
                self.assertFalse(response["ok"])
                self.assertIn("添加插件", response["error"])
        self.assertFalse(requests)
        host.slicing_pipeline_status = lambda capability, name: {"selected": False, "enabled": False, "ready": False}
        self.assertIn("文件 → 插件", self.ask(cmd="status")["pipeline_notice"])
        self.assertIn("文件 → 插件", self.ask(cmd="slice", page_id="test-page")["error"])
        host.slicing_pipeline_status = lambda capability, name: {"selected": True, "enabled": True, "ready": True}
        for command in ("cube", "import", "slice"):
            self.assertTrue(self.ask(cmd=command, page_id="test-page")["ok"])
        self.assertEqual(requests, [("cube", 20), "import", "slice"])

    def test_losing_preset_selection_releases_an_owned_breakpoint(self):
        worker, stop, _ = self.start_paused_slice()
        try:
            self.wait_for_pause()
            sys.modules["orca"].host.slicing_pipeline_status = lambda capability, name: {
                "selected": False, "enabled": True, "ready": False}
            self.assertTrue(self.ask(cmd="status", page_id="test-page")["pipeline_notice"])
            worker.join(1)
            self.assertFalse(worker.is_alive())
            self.assertIsNone(self.ask(cmd="status")["pause"])
        finally:
            stop.set()
            worker.join(2)

    def test_slice_inset_delegates_to_the_native_layer_and_rejects_clear(self):
        edits = []
        layer = types.SimpleNamespace(regions=lambda: [object()], inset_slice_region=lambda region, mm: edits.append((region, mm)))
        obj = types.SimpleNamespace(layers=lambda: [layer])
        ctx = types.SimpleNamespace(step="posSlice", object=obj)
        command = {"layer": 0, "region": 0, "target": "slices", "operation": "inset", "distance": 0.2}
        self.plugin._edit_layer(ctx, obj, command, "slices")
        self.assertEqual(edits, [(0, 0.2)])
        with self.assertRaises(ValueError):
            self.plugin._edit_layer(ctx, obj, {**command, "operation": "clear"}, "slices")
        self.assertEqual(edits, [(0, 0.2)])

    def test_unobserved_native_completion_is_not_a_slice_error(self):
        ctx = types.SimpleNamespace(job_id="job-1", index=0, id="7", source="Slicing", code="Ok", msg="")
        self.page.on_lifecycle_event("SliceStarted", ctx)
        self.page.on_lifecycle_event("SlicingJobComplete", ctx)
        status = self.ask(cmd="status")
        self.assertEqual(status["status"], "unobserved")
        self.assertEqual(status["timeline"][-1]["code"], "Ok")

    def test_native_cancellation_releases_paused_worker(self):
        worker, stop, _ = self.start_paused_slice()
        try:
            self.wait_for_pause()
            stop.set()
            worker.join(2)
            self.assertFalse(worker.is_alive())
            self.assertIsNone(self.ask(cmd="status")["pause"])
        finally:
            stop.set()
            worker.join(2)

    def test_page_disconnect_releases_pause_and_disarms_remaining_breakpoints(self):
        self.plugin.PAGE_LEASE_SECONDS = 0.3
        worker, stop, _ = self.start_paused_slice()
        try:
            self.wait_for_pause()
            worker.join(2)
            self.assertFalse(worker.is_alive())
            status = self.ask(cmd="status")
            self.assertIsNone(status["pause"])
            self.assertIn("连接", status["debug_notice"])
        finally:
            stop.set()
            worker.join(2)

    def start_paused_slice(self, previous=False):
        class Collection:
            def __init__(self, surfaces):
                self.surfaces = list(surfaces)

            def size(self):
                return len(self.surfaces)

            def clear(self):
                self.surfaces.clear()

        host = sys.modules["orca"].host
        sys.modules["orca"].slicing.unscale = lambda n: n / 1000
        host.reslice = lambda: self.plugin._begin(types.SimpleNamespace(id="7", index=0))

        def layer(index):
            points = [types.SimpleNamespace(x=x, y=y) for x, y in [(0, 0), (1000, 0), (0, 1000)]]
            surface = types.SimpleNamespace(surface_type="stInternal", thickness=0.2, bridge_angle=0.0,
                                            extra_perimeters=1,
                                            expolygon=types.SimpleNamespace(contour=types.SimpleNamespace(points=points, size=lambda: len(points)),
                                                                            holes=[], area=lambda: 500_000))
            region = types.SimpleNamespace(slices=Collection([surface]), fill_surfaces=Collection([surface]),
                                           perimeters=Collection([]), fills=Collection([]), thin_fills=Collection([]),
                                           config_value=lambda key: "3" if key == "wall_loops" else None)
            region.perimeters.flatten_wall_paths = region.fills.flatten_paths = region.thin_fills.flatten_paths = lambda: []
            return types.SimpleNamespace(id=index, print_z=(index + 1) * 0.2, slice_z=index * 0.2 + 0.1,
                                         height=0.2, regions=lambda: [region], island_count=1, lslices=lambda: [surface.expolygon])

        layers = [layer(0), layer(1)]
        layers[0].upper_layer = layers[1]
        layers[1].lower_layer = layers[0]
        obj = types.SimpleNamespace(id=lambda: 10, layers=lambda: layers, support_layers=lambda: [])
        stop = threading.Event()
        self.assertTrue(self.ask(cmd="slice", page_id="test-page", breakpoints=["posPrepareInfill"], layer=0)["ok"])
        ctx = types.SimpleNamespace(step=types.SimpleNamespace(name="posPrepareInfill"), object=obj, print=None,
                                    cancelled=stop.is_set)
        if previous:
            self.plugin.WatchPipeline().execute(types.SimpleNamespace(**{**vars(ctx), "step": "posSlice"}))
        worker = threading.Thread(target=self.plugin.WatchPipeline().execute, args=(ctx,), daemon=True)
        worker.start()
        return worker, stop, layers

    def wait_for(self, predicate):
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            result = predicate()
            if result:
                return result
            time.sleep(0.01)
        self.fail("worker did not reach the expected state")

    def wait_for_pause(self):
        return self.wait_for(lambda: (state if (state := self.ask(cmd="status", page_id="test-page")).get("pause") else None))

    def get_layer_snapshot(self, token, layer):
        response = self.ask(cmd="stage_chunk", object_id=10, layer=layer, offset=0, **token)
        self.assertTrue(response["ok"], response)
        self.assertTrue(response["eof"])
        return json.loads(base64.b64decode(response["data"]))


if __name__ == "__main__":
    unittest.main()
