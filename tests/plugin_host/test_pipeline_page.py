"""Page state/protocol tests; native graph dispatch is tested by Catch2 separately."""
import base64
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
import threading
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
                                     model=lambda: types.SimpleNamespace(object_count=lambda: 1),
                                     ui=types.SimpleNamespace(locked_object=lambda: {"busy": False}))
        sys.modules["orca"] = types.SimpleNamespace(
            slicing=types.SimpleNamespace(SlicingPipelineCapabilityBase=Capability),
            pages=types.SimpleNamespace(PagesPluginCapabilityBase=Capability),
            host=host, base=object, plugin=lambda c: c,
            ExecutionResult=types.SimpleNamespace(success=lambda *a: None))
        spec = importlib.util.spec_from_file_location("pipeline_page_under_test", PLUGIN)
        self.plugin = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.plugin)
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


if __name__ == "__main__":
    unittest.main()
