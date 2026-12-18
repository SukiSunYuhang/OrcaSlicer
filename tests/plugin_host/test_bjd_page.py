"""Exercise Page registration, the binary mesh protocol and native import calls without a GUI."""
import base64
import importlib.util
import os
from pathlib import Path
from queue import Queue
import struct
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
PLUGIN = Path(os.environ.get("BJD_PLUGIN", ROOT / "resources/plugins/bjd_generator/bjd_generator.py"))


class Capability:
    def __init__(self):
        self.responses = Queue()

    def post_message(self, response):
        self.responses.put(response)


def tetrahedron(name="头壳"):
    def encoded(fmt, *values):
        return base64.b64encode(struct.pack(fmt, *values)).decode("ascii")

    return {
        "name": name,
        "color": "#F9EBEA",
        "positions": encoded("<12f", 10, -3, 4, 14, -3, 4, 10, 3, 4, 10, -3, 6),
        "indices": encoded("<12I", 0, 2, 1, 0, 1, 3, 1, 2, 3, 2, 0, 3),
    }


class BjdPageTest(unittest.TestCase):
    def setUp(self):
        storage = tempfile.TemporaryDirectory()
        self.addCleanup(storage.cleanup)
        self.root = Path(storage.name)
        self.tools = Mock()
        self.orca = SimpleNamespace(
            host=SimpleNamespace(plugin=SimpleNamespace(storage=lambda: storage.name), tools=self.tools),
            pages=SimpleNamespace(PagesPluginCapabilityBase=Capability),
            base=object, plugin=lambda cls: cls, request_permissions=Mock(), register_capability=Mock(),
        )
        with patch.dict(sys.modules, orca=self.orca):
            spec = importlib.util.spec_from_file_location("bjd_under_test", PLUGIN)
            self.plugin = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(self.plugin)
        self.page = self.plugin.BjdPage()

    def ask(self, **message):
        self.page.on_message(message)
        reply = self.page.responses.get(timeout=5)
        if reply.get("accepted"):
            self.assertEqual(reply["cmd"], message["cmd"])
            return self.page.responses.get(timeout=5)
        return reply

    def test_page_registration(self):
        self.plugin.BjdGenerator().register_capabilities()
        self.orca.request_permissions.assert_called_once_with(threading=True, tools=True)
        self.orca.register_capability.assert_called_once_with(self.plugin.BjdPage)
        self.assertEqual(self.page.get_name(), "BJD 生成器")
        self.assertIn("<head>", self.page.get_ui())

    def test_stls_and_single_3mf_are_grounded_and_separated(self):
        reply = self.ask(cmd="save", parts=[tetrahedron(), tetrahedron("头盖")])
        self.assertTrue(reply["ok"], reply)
        self.tools.call.assert_not_called()
        root = Path(reply["folder"])
        self.assertEqual(root.parent, self.root)
        self.assertEqual(reply["files"], ["01-头壳.stl", "02-头盖.stl"])
        stl = (root / reply["files"][0]).read_bytes()
        self.assertEqual(len(stl), 84 + 4 * 50)
        self.assertEqual(struct.unpack_from("<I", stl, 80), (4,))
        self.assertEqual(struct.unpack_from("<12fH", stl, 84), (0, 0, -1, -2, -3, 0, -2, 3, 0, 2, -3, 0, 0))
        with ZipFile(root / reply["project"]) as archive:
            self.assertIsNone(archive.testzip())
            self.assertIn("[Content_Types].xml", archive.namelist())
            target = ET.fromstring(archive.read("_rels/.rels"))[0].get("Target")
            model = ET.fromstring(archive.read(target.lstrip("/")))
        self.assertEqual(model.get("unit"), "millimeter")
        objects = model.findall("{*}resources/{*}object")
        items = model.findall("{*}build/{*}item")
        self.assertEqual([obj.get("name") for obj in objects], ["头壳", "头盖"])
        self.assertEqual([item.get("objectid") for item in items], [obj.get("id") for obj in objects])
        boxes = []
        for obj, item in zip(objects, items):
            dx, dy, dz = map(float, item.get("transform").split()[-3:])
            vertices = obj.findall(".//{*}vertex")
            self.assertEqual(len(obj.findall(".//{*}triangle")), 4)
            self.assertEqual(min(float(v.get("z")) for v in vertices) + dz, 0)
            self.assertGreaterEqual(min(float(v.get("x")) for v in vertices) + dx, 11)
            self.assertGreaterEqual(min(float(v.get("y")) for v in vertices) + dy, 11)
            boxes.append((dx, dy))
        self.assertTrue(abs(boxes[0][0] - boxes[1][0]) >= 15 or abs(boxes[0][1] - boxes[1][1]) >= 17)
        self.assertEqual(reply["footprint"], (abs(boxes[0][0] - boxes[1][0]) + 4, abs(boxes[0][1] - boxes[1][1]) + 6))

    def test_magnetic_head_and_replacement_ears_export_independent_objects(self):
        for style in ("猫耳", "兔耳"):
            ears = ["左" + style, "右" + style]
            for names in (["头壳", "头盖"] + ears, ears):
                with self.subTest(parts=names):
                    reply = self.ask(cmd="save", parts=[tetrahedron(name) for name in names])
                    self.assertTrue(reply["ok"], reply)
                    folder = Path(reply["folder"])
                    self.assertEqual(reply["files"], [f"{i:02}-{name}.stl" for i, name in enumerate(names, 1)])
                    with ZipFile(folder / reply["project"]) as archive:
                        model = ET.fromstring(archive.read("3D/3dmodel.model"))
                    objects = model.findall("{*}resources/{*}object")
                    self.assertEqual([obj.get("name") for obj in objects], names)
                    self.assertEqual(len(model.findall("{*}build/{*}item")), len(names))

    def test_3mf_materials_reuse_each_tint_without_changing_stl_geometry(self):
        original = self.ask(cmd="save", parts=[tetrahedron()])
        parts = [tetrahedron("下身"), dict(tetrahedron(), color="#1a009f"), dict(tetrahedron("头盖"), color="#1A009F")]
        reply = self.ask(cmd="save", parts=parts)
        self.assertTrue(reply["ok"], reply)
        with ZipFile(Path(reply["folder"]) / reply["project"]) as archive:
            model = ET.fromstring(archive.read("3D/3dmodel.model"))
        group = model.find("{*}resources/{*}basematerials")
        self.assertEqual([base.get("displaycolor") for base in group], ["#F9EBEA", "#1A009F"])
        objects = model.findall("{*}resources/{*}object")
        self.assertNotIn(group.get("id"), [obj.get("id") for obj in objects])
        self.assertEqual([obj.get("pid") for obj in objects], [group.get("id")] * 3)
        self.assertEqual([obj.get("pindex") for obj in objects], ["0", "1", "1"])
        stl = (Path(reply["folder"]) / reply["files"][1]).read_bytes()
        self.assertEqual(stl, (Path(original["folder"]) / original["files"][0]).read_bytes())

    def test_mixed_parts_stay_inside_reported_footprint_with_space_for_supports(self):
        self.check_layout([(88, 70), (99, 71), (65, 61), (54, 46)] + [(43, 32), (21, 21), (18, 34), (30, 71)] * 4)

    def test_third_scale_plate_with_independent_hands(self):
        # XY dimensions rounded to 0.01 mm for the default third-scale parts.
        body = [(87.61, 70.21), (98.87, 67.98)]
        for pair in [(42.98, 32), (20.44, 20.81), (32.05, 31.09), (45.73, 49.02), (29.08, 30.13), (35.81, 38.37)]:
            body.extend((pair, pair))
        feet = [(30.12, 69.62)] * 2
        head = [(64.7, 60.92), (54.41, 46.4)]
        hands = [(23.97, 38.73), (26.09, 34.30), (30.45, 32.27), (37.70, 42.97), (26.66, 32.00)]
        for plate in [[], [(21.99, 15.97)]]:
            for left in hands:
                for right in hands:
                    with self.subTest(plate=plate, left=left, right=right):
                        footprint = self.check_layout(body + [left, right] + feet + plate + head)
                        self.assertLessEqual(max(footprint), 250)

            # Standard hand pair with each ear style, in print orientation.
            for ears, shell, cap in [("elf", 90.88, 54.41), ("cat", 54.59, 54.41), ("rabbit", 54.59, 54.74)]:
                with self.subTest(plate=plate, ears=ears):
                    parts = body + [hands[0]] * 2 + feet + plate + [(shell, 60.92), (cap, 46.4)]
                    self.assertLessEqual(max(self.check_layout(parts)), 250)

            for ears, width in [("cat", 17.22), ("rabbit", 26.64)]:
                with self.subTest(plate=plate, detachable=ears):
                    parts = body + [hands[0]] * 2 + feet + plate + [(54.59, 60.92), (54.41, 46.40)]
                    self.assertLessEqual(max(self.check_layout(parts + [(width, 14.78)] * 2)), 250)

    def check_layout(self, sizes):
        meshes = [SimpleNamespace(width=w, depth=d) for w, d in sizes]
        tolerance = 1e-8
        centers, (width, depth) = self.plugin._layout(meshes)
        self.assertEqual(len(centers), len(meshes))
        boxes = []
        for i, m in enumerate(meshes):
            x, y = centers[i]
            left, right = x - m.width / 2, x + m.width / 2
            bottom, top = y - m.depth / 2, y + m.depth / 2
            self.assertGreaterEqual(min(left, bottom), 11 - tolerance)
            self.assertLessEqual(right, width + 11 + tolerance)
            self.assertLessEqual(top, depth + 11 + tolerance)
            for a, b, c, d in boxes:
                self.assertGreaterEqual(max(left - b, a - right, bottom - d, c - top), 11 - tolerance)
            boxes.append((left, right, bottom, top))
        return width, depth

    def test_invalid_meshes_never_reach_host_or_leave_partial_files(self):
        part = tetrahedron()
        invalid = [
            [], [part] * 33, [None], [tetrahedron("../input")], [dict(part, indices="#" * 64)],
            [dict(part, positions=base64.b64encode(struct.pack("<12f", *([float("nan")] * 12))).decode())],
            [dict(part, indices=base64.b64encode(struct.pack("<12I", *([4] * 12))).decode())],
            [part, dict(part, indices="A" * 64)],
        ]
        invalid.extend([dict(part, color=color)] for color in (None, 0, "#abc", "#12345g", "#ffffff00", '#fff"/>'))
        for parts in invalid:
            with self.subTest(parts=parts):
                self.assertFalse(self.ask(cmd="import", parts=parts)["ok"])
        with patch.object(self.plugin, "_MAX_BASE64", 127):
            self.assertFalse(self.ask(cmd="import", parts=[part])["ok"])
        self.assertFalse(self.ask(cmd="remove", parts=[part])["ok"])
        self.assertEqual(list(self.root.iterdir()), [])
        self.tools.call.assert_not_called()

    def test_import_runs_in_worker_and_waits_for_the_same_job(self):
        entered = threading.Event()
        resume = threading.Event()
        calls = []

        def host_call(name, args):
            calls.append((name, args, threading.current_thread()))
            if name == "project_import":
                entered.set()
                resume.wait(timeout=5)
                return {"status": "running", "job": "job-4"}
            if len(calls) == 2:
                return {"status": "working", "job": "job-4"}
            return {"imported_count": 1, "object_count": 3}

        self.tools.call.side_effect = host_call
        self.page.on_message({"cmd": "import", "parts": [tetrahedron()]})
        try:
            self.assertEqual(self.page.responses.get(timeout=5), {"cmd": "import", "accepted": True})
            self.assertTrue(entered.wait(timeout=5))
            self.assertFalse(self.ask(cmd="save", parts=[tetrahedron()])["ok"])
        finally:
            resume.set()
        reply = self.page.responses.get(timeout=5)
        self.assertTrue(reply["ok"], reply)
        self.assertEqual(reply["imported"], 1)
        self.assertEqual([name for name, _, _ in calls], ["project_import", "app_wait", "app_wait"])
        self.assertTrue(all(thread is not threading.current_thread() for _, _, thread in calls))
        self.assertEqual(calls[0][1], {"paths": [str(Path(reply["folder"]) / reply["project"])]})
        for _, args, _ in calls[1:]:
            self.assertEqual(args, {"for": "job", "job": "job-4", "timeout_s": 30})

    def test_refused_import_retains_saved_files_and_releases_lock(self):
        self.tools.call.side_effect = RuntimeError("busy")
        result = self.ask(cmd="import", parts=[tetrahedron()])
        self.assertFalse(result["ok"])
        self.assertIn("busy", result["error"])
        self.assertTrue((Path(result["folder"]) / result["project"]).exists())
        self.assertTrue(self.ask(cmd="save", parts=[tetrahedron()])["ok"])


if __name__ == "__main__":
    unittest.main()
