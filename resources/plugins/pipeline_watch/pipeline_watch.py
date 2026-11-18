# -*- coding: utf-8 -*-
# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "切片观察台"
# description = "切片断点、分层产物、层检查器与最终 G-code。"
# author = "Snapmaker"
# version = "2.3.1"
# ///

import base64
import json
import math
from pathlib import Path
import shutil
import threading
import tempfile
import time

import orca

STEPS = (
    ("posSlice", "切片"), ("posPerimeters", "生成墙体"),
    ("posEstimateCurledExtrusions", "估计卷曲"), ("posPrepareInfill", "准备填充"),
    ("posInfill", "生成填充"), ("posIroning", "熨烫"), ("posContouring", "轮廓扩展点"),
    ("posSupportMaterial", "生成支撑"), ("posDetectOverhangsForLift", "检测抬升悬空"),
    ("psWipeTower", "擦料塔"), ("psSkirtBrim", "裙边与 Brim"),
    ("posSimplifyPath", "简化全部路径"), ("psGCodePostProcess", "G-code 后处理"),
)
MAX_BYTES = 2 * 1024 * 1024 * 1024
CHUNK_BYTES = 128 * 1024
PAGE_LEASE_SECONDS = 6
STAGE_BYTES = 48 * 1024 * 1024
STAGE_POINTS = 60_000
STAGE_CAPTURES = 1024
REFERENCE_LAYERS = 12
REFERENCE_POINTS_PER_LAYER = 256
STAGE_ORDER = {key: index for index, (key, _) in enumerate(STEPS)}
BREAKPOINTS = set(STAGE_ORDER)
EDITABLE = {"posPrepareInfill": "fill_surfaces"}
PRODUCTS = {
    "posSlice": ("slices",), "posPerimeters": ("outer_wall", "inner_wall", "thin_fills", "fill_surfaces"),
    "posEstimateCurledExtrusions": ("curl",), "posPrepareInfill": ("fill_surfaces",),
    "posInfill": ("fills",), "posIroning": ("ironing",), "posSupportMaterial": ("support",),
    "posDetectOverhangsForLift": ("lift",), "psWipeTower": ("tower",),
    "psSkirtBrim": ("skirt", "brim", "object_skirt"),
    "posSimplifyPath": ("outer_wall", "inner_wall", "fills", "ironing", "support"),
}
_lock = threading.RLock()
_changed = threading.Condition(_lock)
_state = {"run_id": 0, "status": "idle", "phase": "", "records": [], "gcode_bytes": 0, "gcode_revision": 0,
          "error": "", "preview_error": "", "pause": None, "action": None, "debug_notice": "", "debug_revision": 0}
_gcode = None
_armed = None
_debug = None
_pending = None
_captures = {}
_capture_bytes = 0


def _name(value):
    return str(getattr(value, "name", value))


def _begin(ctx=None):
    global _gcode, _armed, _debug, _pending, _capture_bytes
    with _changed:
        if _gcode is not None:
            _gcode.unlink(missing_ok=True)
        _gcode = None
        identity = (str(ctx.id), int(ctx.index)) if ctx is not None and hasattr(ctx, "index") else None
        _debug = None
        if _armed and time.monotonic() - _armed["seen"] < PAGE_LEASE_SECONDS:
            if _armed.get("identity") is None or _armed["identity"] == identity:
                _debug, _armed = _armed, None
        _pending = None
        _captures.clear()
        _capture_bytes = 0
        _state.update(run_id=_state["run_id"] + 1, status="running", phase="geometry", records=[], gcode_bytes=0, gcode_revision=0,
                      error="", preview_error="", pause=None, action=None, debug_notice="", debug_revision=0)
        _changed.notify_all()


def _measure(obj):
    if obj is None:
        return None
    layers = obj.layers()
    counts = {"layers": len(layers), "support_layers": len(obj.support_layers()),
              "slices": 0, "fill_surfaces": 0, "perimeters": 0, "fills": 0}
    for layer in layers:
        for region in layer.regions():
            for key in ("slices", "fill_surfaces", "perimeters", "fills"):
                counts[key] += int(getattr(region, key).size())
    return counts


def _checkpoint_objects(ctx):
    if ctx.object is not None:
        return [ctx.object]
    if ctx.print is not None:
        return ctx.print.objects()
    return []


def _xy_mm(x, y):
    return [round(orca.slicing.unscale(int(x)), 6), round(orca.slicing.unscale(int(y)), 6)]


def _reference_outlines(layers):
    count = min(len(layers), REFERENCE_LAYERS)
    if not count:
        return []
    reference = []
    for index in range(count):
        layer = layers[round(index * (len(layers) - 1) / max(1, count - 1))]
        remaining = REFERENCE_POINTS_PER_LAYER
        rings = []
        for island in layer.lslices():
            contour = island.contour
            size = contour.size()
            if size < 3:
                continue
            # Simplify returns new polygons in scaled units and keeps the host layer intact.
            candidates = (contour,) if size <= remaining else contour.simplify(0.15 / orca.slicing.unscale(1))
            for candidate in candidates:
                size = candidate.size()
                if 3 <= size <= remaining:
                    rings.append([_xy_mm(point.x, point.y) for point in candidate.points])
                    remaining -= size
            if remaining < 3:
                break
        if rings:
            reference.append({"z": round(float(layer.slice_z), 6), "rings": rings})
    return reference


def _stage_snapshot(ctx, obj, layer_index, references):
    key = _name(ctx.step)
    rank = STAGE_ORDER[key]
    layers = obj.layers()
    model_count = len(layers)
    support = obj.support_layers() if rank >= STAGE_ORDER["posSupportMaterial"] else []
    layers = layers + support
    if not 0 <= layer_index < len(layers):
        raise ValueError("该检查点没有这一层")
    layer = layers[layer_index]
    features = {}
    remaining = STAGE_POINTS

    def add(category, points, *, region=None, rings=None, **info):
        nonlocal remaining
        remaining -= len(points) + sum(map(len, rings or []))
        if remaining < 0:
            raise ValueError("该层超出阶段预览点数上限")
        features.setdefault(category, []).append(dict(points=points, region=region, **info,
                                                      **({"rings": rings} if rings is not None else {})))

    def area(category, polygon, **info):
        rings = []
        available = remaining
        for ring in (polygon.contour, *polygon.holes):
            if hasattr(ring, "size") and ring.size() > available:
                raise ValueError("该层超出阶段预览点数上限")
            vertices = [_xy_mm(point.x, point.y) for point in ring.points]
            available -= len(vertices)
            if available < 0:
                raise ValueError("该层超出阶段预览点数上限")
            rings.append(vertices)
        add(category, rings[0], rings=rings[1:], **info)

    def paths(collection, category, region=None, **info):
        if collection is None:
            return
        entries = (collection.flatten_wall_paths() if category == "inner_wall"
                   else ((path, False) for path in collection.flatten_paths()))
        for path, outer in entries:
            if remaining < 2:
                raise ValueError("该层超出阶段预览点数上限")
            points = path.points_xy(remaining)
            if len(points) < 2:
                continue
            kind = category
            if outer:
                kind = "outer_wall"
            if category == "fills" and path.is_ironing:
                kind = "ironing"
            add(kind, [_xy_mm(x, y) for x, y in points], region=region,
                role=str(path.role), width=float(path.width), height=float(path.height),
                mm3_per_mm=float(path.mm3_per_mm), **info)

    if layer_index < model_count:
        for index, region in enumerate(layer.regions()):
            for category in ("slices", "fill_surfaces"):
                if category == "fill_surfaces" and rank < STAGE_ORDER["posPerimeters"]:
                    continue
                for surface in getattr(region, category).surfaces:
                    area(category, surface.expolygon, region=index, role=_name(surface.surface_type),
                         z=float(layer.slice_z if category == "slices" else layer.print_z))
            if rank >= STAGE_ORDER["posPerimeters"]:
                paths(region.perimeters, "inner_wall", index)
            if rank >= STAGE_ORDER["posInfill"]:
                paths(region.fills, "fills", index)
            elif rank >= STAGE_ORDER["posPerimeters"]:
                paths(region.thin_fills, "thin_fills", index)
        if rank >= STAGE_ORDER["posEstimateCurledExtrusions"] and hasattr(layer, "curl_lines"):
            for x, y, a, b, height in layer.curl_lines(remaining // 2):
                add("curl", [_xy_mm(x, y), _xy_mm(a, b)], height=float(height))
        if rank >= STAGE_ORDER["posDetectOverhangsForLift"] and hasattr(layer, "overhangs_for_lift"):
            for polygon in layer.overhangs_for_lift():
                area("lift", polygon)
    for support_layer in (support if layer_index < model_count else [layer]):
        if abs(support_layer.print_z - layer.print_z) < 1e-4 and hasattr(support_layer, "support_paths"):
            paths(support_layer.support_paths(), "support", z=float(support_layer.print_z))

    if rank >= STAGE_ORDER["psWipeTower"] and ctx.print is not None and hasattr(ctx.print, "wipe_tower_preview"):
        for x, y, a, b, width, tool in ctx.print.wipe_tower_preview(layer.print_z, remaining // 2):
            add("tower", [[x, y], [a, b]], width=width, tool=tool)
    if rank >= STAGE_ORDER["psSkirtBrim"] and ctx.print is not None and hasattr(ctx.print, "skirt_preview"):
        paths(ctx.print.skirt_preview(), "skirt")
        for collection in ctx.print.brim_preview():
            paths(collection, "brim")
        paths(obj.object_skirt(), "object_skirt")

    object_id = int(obj.id())
    if object_id not in references:
        references[object_id] = _reference_outlines(layers[:model_count])
    return dict(reference=references[object_id], layer_id=int(layer.id), print_z=float(layer.print_z), slice_z=float(layer.slice_z),
                height=float(layer.height), kind="model" if layer_index < model_count else "support",
                region_count=len(layer.regions()), features=features, products=PRODUCTS.get(key, ()))


def _save_layer(run, checkpoint, ctx, obj, layer, references):
    object_id = int(obj.id())
    try:
        value = _stage_snapshot(ctx, obj, layer, references)
    except Exception as exc:
        value = {"error": str(exc)}
    payload = json.dumps(value, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode("utf-8")
    global _capture_bytes
    key = (checkpoint, object_id, layer)
    with _lock:
        if _state["run_id"] != run:
            return
        old = _captures.get(key)
        size = _capture_bytes - (len(old[1]) if old else 0) + len(payload)
        if size > STAGE_BYTES or (old is None and len(_captures) >= STAGE_CAPTURES):
            _state["debug_notice"] = "本次阶段快照已达到容量上限"
            return
        _capture_bytes = size
        _state["debug_revision"] += 1
        _captures[key] = (_state["debug_revision"], payload)


def _edit_layer(ctx, obj, command):
    target = EDITABLE.get(_name(ctx.step))
    if target is None or command.get("target") != target or ctx.object is None:
        raise ValueError("这个断点没有可用的编辑操作")
    layers = obj.layers()
    layer_index = command["layer"]
    if not 0 <= layer_index < len(layers):
        raise ValueError("只支持编辑模型层")
    layer = layers[layer_index]
    regions = layer.regions()
    index = command.get("region")
    if type(index) is not int or not 0 <= index < len(regions):
        raise ValueError("请选择有效区域")
    collection = getattr(regions[index], target)
    operation = command.get("operation")
    if operation == "clear" and target == "fill_surfaces":
        collection.clear()
    elif operation == "inset":
        distance = command.get("distance")
        if type(distance) not in (int, float) or not math.isfinite(distance) or not 0.001 <= distance <= 5:
            raise ValueError("缩进距离需为 0.001–5 mm")
        delta = -round(distance / orca.slicing.unscale(1))
        replacements = []
        for surface in collection.surfaces:
            polygons = surface.expolygon.offset(delta)
            if len(polygons) != 1 or not polygons[0].is_valid():
                raise ValueError("缩进会使区域消失或分裂，请减小距离")
            replacements.append((surface, polygons[0]))
        if not replacements:
            raise ValueError("该区域没有可以缩进的几何")
        for surface, polygon in replacements:
            surface.expolygon = polygon
    else:
        raise ValueError("未知的层编辑操作")


def _release_debug(owner=None):
    global _armed, _pending
    with _changed:
        if _armed and (owner is None or _armed["owner"] == owner):
            _armed = None
        if _debug and (owner is None or _debug["owner"] == owner):
            _debug["detached"] = True
            _pending = None
        _changed.notify_all()


def _inspect_checkpoint(ctx, record, run):
    global _pending
    step = _name(ctx.step)
    final = step == "psGCodePostProcess"
    if final and ctx.host != "Preview":
        return
    expected_status = "captured" if final else "running"
    with _lock:
        debug = _debug
        if debug is None or debug.get("detached") or run != _state["run_id"] or _state["status"] != expected_status:
            return
    objects = {} if final else {int(obj.id()): obj for obj in _checkpoint_objects(ctx)}
    checkpoint = record["checkpoint"]
    last_id = debug.get("object_id")
    object_id = last_id if last_id in objects else next(iter(objects), None)
    rank = STAGE_ORDER[step]
    metadata = [{"id": identity, "layers": len(obj.layers()),
                 "support_layers": len(obj.support_layers()) if rank >= STAGE_ORDER["posSupportMaterial"] else 0}
                for identity, obj in objects.items()]
    with _lock:
        if run != _state["run_id"]:
            return
        record["objects"] = metadata
    references = {}
    if object_id is not None:
        obj = objects[object_id]
        obj_meta = next(item for item in metadata if item["id"] == object_id)
        count = obj_meta["layers"] + obj_meta["support_layers"]
        if count:
            _save_layer(run, checkpoint, ctx, obj, min(debug["layer"], count - 1), references)
    with _changed:
        if (run != _state["run_id"] or step not in debug["breakpoints"] or ctx.cancelled()
                or debug.get("detached") or time.monotonic() - debug["seen"] >= PAGE_LEASE_SECONDS):
            return
        _state.update(pause={"checkpoint": checkpoint, "step": step, "object_id": object_id,
                             "page_id": debug["owner"]}, debug_notice="")
    try:
        while True:
            with _changed:
                if run != _state["run_id"] or ctx.cancelled() or _state["status"] != expected_status:
                    return
                if debug.get("detached") or time.monotonic() - debug["seen"] >= PAGE_LEASE_SECONDS:
                    debug["detached"] = True
                    _state["debug_notice"] = "页面连接中断，已继续切片"
                    return
                if _pending is None:
                    # Condition.wait releases both the state lock and the Python GIL.
                    _changed.wait(0.1)
                    continue
                command, _pending = _pending, None
            action = command["cmd"]
            if action in ("resume", "finish"):
                if action == "finish":
                    debug["breakpoints"].clear()
                return
            try:
                identity, layer = command["object_id"], command["layer"]
                obj = objects[identity]
                if action == "edit_layer":
                    _edit_layer(ctx, obj, command)
                _save_layer(run, checkpoint, ctx, obj, layer, references)
                debug.update(object_id=identity, layer=layer)
                if action == "edit_layer":
                    with _lock:
                        _state["debug_notice"] = "修改已应用到本次切片"
            except Exception as exc:
                with _lock:
                    _state["debug_notice"] = str(exc)
            finally:
                with _lock:
                    if run == _state["run_id"]:
                        _state["action"] = None
    finally:
        with _changed:
            if run == _state["run_id"]:
                _pending = None
                _state.update(pause=None, action=None)
                _changed.notify_all()


def _record(ctx):
    global _gcode
    key = _name(ctx.step)
    if key not in dict(STEPS):
        return
    measured = _measure(ctx.object)
    object_id = None if ctx.object is None else int(ctx.object.id())
    with _lock:
        run = _state["run_id"]
    temporary = None
    previous_file = None
    try:
        if key == "psGCodePostProcess":
            source = Path(ctx.gcode_path)
            size = source.stat().st_size
            if size > MAX_BYTES:
                raise RuntimeError("仅插件预览不可用：G-code 超过 2 GiB，原生切片结果不受影响")
            with _lock:
                if _state["run_id"] == run and _state["status"] == "running":
                    _state["phase"] = "copy"
            storage = Path(orca.host.plugin.storage())
            storage.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(prefix="capture-", suffix=".tmp", dir=storage, delete=False) as file:
                temporary = Path(file.name)
            shutil.copyfile(source, temporary)
        with _lock:
            if _state["run_id"] != run:
                return
            previous = next((r["snapshot"] for r in reversed(_state["records"])
                             if r["object_id"] == object_id and r["snapshot"] is not None), None)
            record = {"key": key, "object_id": object_id, "previous": previous, "snapshot": measured,
                      "checkpoint": len(_state["records"])}
            if len(_state["records"]) >= 4096:
                raise RuntimeError("检查点记录超过 4096 条，请减少本次对象数量")
            if temporary is not None:
                revision = _state["gcode_revision"] + 1
                target = storage / ("run-" + str(run) + "-rev-" + str(revision) + ".gcode")
                temporary.replace(target)
                previous_file, _gcode = _gcode, target
                status = "complete" if _state["status"] == "complete" else "captured"
                _state.update(gcode_bytes=size, gcode_revision=revision, status=status, preview_error="")
                record.update(gcode_bytes=size, gcode_revision=revision, host=ctx.host)
            _state["records"].append(record)
            trace = Path(orca.host.plugin.storage()) / "events.jsonl"
            with trace.open("a", encoding="utf-8") as output:
                output.write(json.dumps({"run_id": run, **record}, ensure_ascii=False) + "\n")
            return record, run
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
        if previous_file is not None:
            previous_file.unlink(missing_ok=True)


_last_started_job = ""


def _lifecycle(event, ctx):
    global _last_started_job
    key, code = _name(event), _name(ctx.code)
    if key == "SliceStarted":
        identity = getattr(ctx, "job_id", "")
        with _lock:
            if identity and identity == _last_started_job:
                return
            _last_started_job = identity
            _begin(ctx)
    elif code == "Error" and key in ("SliceGeometryFinished", "GCodeExportFinished", "SlicingJobComplete"):
        with _lock:
            _state.update(status="error", error=ctx.msg or "宿主切片失败，请查看宿主错误提示", gcode_bytes=0)
    elif key == "GCodeExportStarted":
        with _lock:
            if _state["status"] == "running":
                _state["phase"] = "export"
    elif key == "SlicingJobComplete":
        with _lock:
            if code == "Warn":
                _state.update(status="cancelled", error=ctx.msg or "切片已取消", gcode_bytes=0)
            elif (_state["gcode_bytes"] or _state["preview_error"]) and _state["status"] != "error":
                _state["status"] = "complete"
            elif _state["status"] != "error":
                _state.update(status="error", error="切片结束，但未收到本次 G-code，请检查流水线观察能力是否启用", gcode_bytes=0)


class WatchPipeline(orca.slicing.SlicingPipelineCapabilityBase):
    def get_name(self):
        return "流水线观察"

    def execute(self, ctx):
        try:
            entry = _record(ctx)
        except Exception as exc:
            with _lock:
                message = "仅插件预览不可用，原生切片继续：" + str(exc)
                _state.update(preview_error=message, gcode_bytes=0)
                if len(_state["records"]) < 4096:
                    _state["records"].append({"key": _name(ctx.step), "object_id": None,
                                              "previous": None, "snapshot": None, "preview_error": message})
            return orca.ExecutionResult.success(message)
        if entry:
            try:
                _inspect_checkpoint(ctx, *entry)
            except Exception as exc:
                with _lock:
                    _state["debug_notice"] = "阶段检查器：" + str(exc)
        return orca.ExecutionResult.success("")

    def on_cancelled(self):
        _release_debug()

    def on_lifecycle_event(self, event, ctx):
        _lifecycle(event, ctx)


class WatchPage(orca.pages.PagesPluginCapabilityBase):
    def get_name(self):
        return "流水线"

    def get_ui(self):
        return HTML

    def on_cancelled(self):
        _release_debug()

    def on_lifecycle_event(self, event, ctx):
        _lifecycle(event, ctx)

    def on_message(self, data):
        global _armed, _pending
        cmd = data.get("cmd") if isinstance(data, dict) else None
        try:
            if cmd in ("status", "ready"):
                objects = int(orca.host.model().object_count())
                with _lock:
                    page_id = data.get("page_id")
                    now = time.monotonic()
                    if _debug and not _debug.get("detached") and page_id == _debug["owner"]:
                        if now - _debug["seen"] < PAGE_LEASE_SECONDS:
                            _debug["seen"] = now
                    if _armed and now - _armed["seen"] >= PAGE_LEASE_SECONDS:
                        _armed = None
                        _state["debug_notice"] = "等待宿主切片超时，请确认当前盘设置后重试"
                    reply = {**_state, "records": [dict(record) for record in _state["records"]],
                             "stages": STEPS, "objects": objects,
                             "captures": [{"checkpoint": key[0], "object_id": key[1], "layer": key[2], "revision": value[0]}
                                          for key, value in _captures.items()],
                             "import_state": getattr(orca.host, "import_status", lambda: {"id": 0, "status": "idle"})()}
                self.post_message({"ok": True, "cmd": "status", **reply})
            elif cmd in ("capture_layer", "edit_layer", "resume", "finish", "detach"):
                with _changed:
                    pause = _state["pause"]
                    if cmd == "detach":
                        if data.get("page_id"):
                            _release_debug(data["page_id"])
                    elif (_debug is None or _debug.get("detached") or pause is None or data.get("run_id") != _state["run_id"]
                          or data.get("checkpoint") != pause["checkpoint"] or data.get("page_id") != pause["page_id"]):
                        raise ValueError("该检查点已继续或属于其他任务")
                    else:
                        if _pending is not None or _state["action"] is not None:
                            raise ValueError("上一条操作正在处理")
                        if cmd in ("capture_layer", "edit_layer"):
                            if pause["step"] == "psGCodePostProcess":
                                raise ValueError("G-code 断点只支持查看")
                            if any(type(data.get(key)) is not int for key in ("object_id", "layer")):
                                raise ValueError("请选择对象和层")
                        if cmd == "edit_layer":
                            capture = _captures.get((pause["checkpoint"], data["object_id"], data["layer"]))
                            if capture is None or capture[0] != data.get("revision"):
                                raise ValueError("阶段快照已刷新，请重新查看这一层")
                        _state["action"] = cmd
                        _pending = dict(data)
                    _changed.notify_all()
                self.post_message({"ok": True, "cmd": cmd})
            elif cmd == "stage_chunk":
                with _lock:
                    key = (data.get("checkpoint"), data.get("object_id"), data.get("layer"))
                    if any(type(value) is not int for value in key) or data.get("run_id") != _state["run_id"] or key not in _captures:
                        raise ValueError("这个检查点未记录该层")
                    revision, payload = _captures[key]
                    offset = data.get("offset")
                    if data.get("revision", revision) != revision or type(offset) is not int or not 0 <= offset <= len(payload):
                        raise ValueError("阶段快照版本或偏移已失效")
                    chunk = payload[offset:offset + CHUNK_BYTES]
                    next_offset = offset + len(chunk)
                self.post_message({"ok": True, "cmd": cmd, "run_id": data["run_id"], "checkpoint": key[0],
                                   "object_id": key[1], "layer": key[2], "revision": revision, "offset": offset,
                                   "next_offset": next_offset, "eof": next_offset == len(payload),
                                   "data": base64.b64encode(chunk).decode("ascii")})
            elif cmd == "gcode_chunk":
                with _lock:
                    offset = data.get("offset")
                    if (data.get("run_id") != _state["run_id"] or data.get("revision") != _state["gcode_revision"]
                            or _gcode is None or not _state["gcode_bytes"]):
                        raise ValueError("结果已过期或尚未生成")
                    if type(offset) is not int or not 0 <= offset <= _state["gcode_bytes"]:
                        raise ValueError("无效的文件偏移")
                    with _gcode.open("rb") as stream:
                        stream.seek(offset)
                        chunk = stream.read(CHUNK_BYTES)
                    next_offset = offset + len(chunk)
                    self.post_message({"ok": True, "cmd": cmd, "run_id": _state["run_id"], "revision": _state["gcode_revision"], "offset": offset,
                                       "next_offset": next_offset, "eof": next_offset == _state["gcode_bytes"],
                                       "data": base64.b64encode(chunk).decode("ascii")})
            elif cmd in ("cube", "slice", "import"):
                with _lock:
                    if _state["pause"] is not None:
                        raise ValueError("请先继续当前断点")
                if cmd == "import":
                    operation = orca.host.import_model()
                    self.post_message({"ok": True, "cmd": cmd, "operation": operation})
                    return
                elif cmd == "cube":
                    orca.host.add_cube(20)
                else:
                    model = orca.host.model()
                    if not model.object_count():
                        raise ValueError("请先导入模型或加入方块")
                    page_id, steps, layer = data.get("page_id"), data.get("breakpoints", []), data.get("layer", 0)
                    if (not isinstance(steps, list) or any(not isinstance(step, str) or step not in BREAKPOINTS for step in steps)
                            or type(layer) is not int or layer < 0):
                        raise ValueError("断点或初始层无效")
                    if isinstance(page_id, str) and 0 < len(page_id) <= 96:
                        with _lock:
                            _state["debug_notice"] = ""
                            _armed = {"owner": page_id, "seen": time.monotonic(), "breakpoints": set(steps), "layer": layer,
                                      "identity": (str(model.id()), int(model.current_plate_index()))}
                    try:
                        orca.host.reslice()
                    except Exception:
                        with _lock:
                            _armed = None
                        raise
                self.post_message({"ok": True, "cmd": cmd})
            else:
                raise ValueError("未知的页面命令")
        except Exception as exc:
            self.post_message({"ok": False, "cmd": cmd, "error": str(exc),
                               **({key: data.get(key) for key in ("run_id", "revision", "offset")}
                                  if cmd == "gcode_chunk" else
                                  {key: data.get(key) for key in ("run_id", "checkpoint", "object_id", "layer", "revision", "offset")}
                                  if cmd == "stage_chunk" else {})})


@orca.plugin
class Pack(orca.base):
    def register_capabilities(self):
        orca.register_capability(WatchPipeline)
        orca.register_capability(WatchPage)


HTML = r'''<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<style>
*{box-sizing:border-box}body{margin:0;background:#f4f7fa;color:#253346;font:14px/1.7 -apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif}header{background:#fff;border-bottom:1px solid #dbe3ec;padding:16px 24px;display:flex;align-items:center;gap:20px;flex-wrap:wrap}h1{font-size:20px;margin:0}small,.muted{color:#64758b}button{background:#fff;border:1px solid #cbd6e2;color:#253346;border-radius:7px;padding:7px 13px;font:inherit;cursor:pointer}button.primary{background:#087f8c;color:white;border-color:#087f8c}button:disabled{opacity:.5;cursor:default}button[aria-pressed="true"]{background:#e7f7f5;border-color:#087f8c;color:#087f8c}main{display:grid;grid-template-columns:290px minmax(0,1fr);gap:18px;padding:20px;max-width:1800px;margin:auto}.panel{background:white;border:1px solid #dbe3ec;border-radius:12px;overflow:hidden}.panel-title{padding:12px 16px;border-bottom:1px solid #e8edf3;font-weight:600}#stages{padding:10px}button.stage{font-size:13px;line-height:1.25;width:100%;display:flex;gap:9px;align-items:center;padding:3px 8px;border-color:transparent;margin:1px 0;text-align:left}button.stage.active{background:#ecf8f7;border-color:#acd8d5}.dot{width:23px;height:23px;flex:none;border-radius:50%;background:#eaf0f6;color:#64758b;text-align:center;font-size:12px}.done .dot{background:#087f8c;color:#fff}.stage .key{font-size:9px;line-height:1.2;color:#6a7a8c;display:block;overflow-wrap:anywhere}.stage .times{margin-left:auto;color:#087f8c;font-size:11px}.right{min-width:0}#viewer{height:360px;min-height:260px;background:#111d2c;position:relative;border-radius:12px 12px 0 0;overflow:hidden}canvas{display:block;width:100%;height:100%;touch-action:none}#placeholder{position:absolute;inset:0;display:flex;justify-content:center;align-items:center;text-align:center;color:#a7b9ce;pointer-events:none;padding:20px}#status{color:#42637d;margin-left:auto}#error{color:#b42318;background:#fff0ed;padding:10px 20px;display:none;white-space:pre-wrap}.controls{padding:12px 16px;display:flex;gap:10px;align-items:center;flex-wrap:wrap}input[type=range]{min-width:100px;flex:1;accent-color:#087f8c}#details{padding:15px 18px;min-height:150px}#details h2{font-size:17px;margin:0 0 8px}.stats{display:grid;grid-template-columns:1fr 1fr;gap:12px}.stats table{width:100%;border-collapse:collapse;font-size:13px}.stats td{border-bottom:1px solid #edf1f5;padding:4px}code{font-family:ui-monospace,SFMono-Regular,monospace;overflow-wrap:anywhere}.badge{color:#087f8c;background:#e7f7f5;padding:3px 9px;border-radius:20px}.hint{padding:10px 16px;color:#64758b;border-top:1px solid #e8edf3;font-size:12px}#metrics{color:#b6c7da;position:absolute;left:15px;top:10px;font-size:12px;pointer-events:none}.label{font-size:12px;color:#64758b}#tools{font-size:12px;color:#597089}@media(max-width:850px){main{grid-template-columns:1fr;padding:10px}#stages{display:grid;grid-template-columns:repeat(3,1fr)}#viewer{height:360px}button.stage{font-size:12px}.stage .key{display:none}header{padding:12px}#status{margin-left:0}}@media(max-width:500px){#stages{grid-template-columns:repeat(2,1fr)}.stats{grid-template-columns:1fr}}
.view-tabs{margin-bottom:12px;padding:10px 12px}.view-tabs button{white-space:nowrap}
[hidden]{display:none!important}.divider{border-top:1px solid #e8edf3}.stage-breakpoint{display:flex;align-items:center;gap:4px}
.stage-breakpoint input{accent-color:#087f8c}.stage-breakpoint .stage{min-width:0}
#breakpointSetup{padding:10px 14px;display:grid;gap:5px}#breakpointSetup label{display:flex;align-items:center;gap:7px}
#breakpointSetup input[type=number],#insetDistance{width:84px}
#paused{background:#e7f7f5;border-bottom:1px solid #acd8d5;color:#15525b}
#paused strong{flex:1;min-width:170px}
#stageCanvas{height:390px;background:#111d2c;cursor:grab}#stageCanvas:active{cursor:grabbing}
#stageLayerNumber{width:76px}#stageLayer{min-width:110px}#stageLayerCount{min-width:52px}
#jobProgress{display:block;width:100%;height:8px;margin-top:8px;accent-color:#087f8c}
#placeholder{flex-direction:column;gap:10px}
#previewProgress{width:min(300px,78%);accent-color:#40cec1}
.camera-hint{flex:1;min-width:200px}
#stageMessage,#debugNotice{padding:8px 16px;color:#52647a;min-height:35px}
#stageInspector label{display:inline-flex;align-items:center;gap:5px}#stageInspector select,#stageInspector input[type=number]{font:inherit;padding:5px;border:1px solid #cbd6e2;border-radius:6px;background:#fff;color:#253346;max-width:240px}
#stageCategories{gap:6px 14px}#stageCategories label{padding:3px 6px;border-radius:4px}
.swatch{width:9px;height:9px;border-radius:3px;display:inline-block}
#layerFields{padding:12px 16px}#layerFields dl{margin:8px 0;display:grid;grid-template-columns:max-content 1fr;gap:4px 16px}
#layerFields dd{margin:0}#layerFields table{width:100%;border-collapse:collapse}
#layerFields td,#layerFields th{padding:5px;text-align:left;border-bottom:1px solid #edf1f5}
#itemValues{max-height:180px;overflow:auto;background:#f4f7fa;padding:8px 12px;border-radius:6px;white-space:pre-wrap}
@media(max-width:850px){#breakpointSetup{grid-template-columns:repeat(2,minmax(0,1fr))}#stageCanvas{height:300px}}
</style></head><body>
<header><div><h1>切片观察台 <small>Pipeline · 2.3.1</small></h1><small>阶段结果 · 层检查器 · 真实 G-code</small></div><button id="import">导入模型</button><button id="cube">加入 20 mm 方块</button><button id="slice" class="primary">切片当前盘</button><span class="badge" id="objects">— 个对象</span><span id="status">正在连接宿主…</span></header>
<div id="error" role="alert"></div><main>
<aside class="panel"><div class="panel-title">切片流程 <span id="arrived" class="muted">0 / 13</span>
<progress id="jobProgress" max="13" value="0" aria-label="已到达的切片阶段"></progress></div>
<div id="breakpointSetup"><label><input id="debug" type="checkbox">在勾选的阶段暂停</label>
<label>初始模型层 <input id="initialLayer" type="number" min="1" step="1" value="1" aria-label="初始模型层"></label>
<small>勾选阶段左侧的方框设置断点。</small></div>
<div id="stages"></div><div class="hint">对象阶段按对象回调，整盘阶段按盘回调。</div></aside>
<div class="right">
<nav class="panel controls view-tabs"><button id="stageView" aria-pressed="true">阶段结果</button><button id="gcodeView" aria-pressed="false">最终 G-code</button></nav>
<div class="panel controls" id="paused" hidden><strong id="pauseLabel"></strong><button id="resume" class="primary">继续</button><button id="finish">运行至结束</button></div>
<div id="debugNotice" role="status" class="divider" hidden></div>
<section class="panel" id="stageInspector">
<div class="controls">
<button id="stageOnly" aria-pressed="true">本阶段产物</button><button id="cumulative" aria-pressed="false">截至当前阶段</button>
<label>对象 <select id="stageObject" aria-label="阶段对象"></select></label>
<label id="spacePicker" hidden>坐标 <select id="stageSpace" aria-label="阶段坐标"></select></label>
<button id="stageOrbit" aria-pressed="true">3D</button><button id="stageTop" aria-pressed="false">俯视</button>
<button id="stageFit">适应视图</button>
</div>
<div class="controls divider">
<label id="stageLayerKindPicker" hidden><select id="stageLayerKind" aria-label="层类型"><option value="model">模型层</option><option value="support">支撑层</option></select></label>
<span id="stageLayerLabel">模型层</span><input id="stageLayer" type="range" min="1" max="1" value="1" aria-label="拖动选层" disabled>
<input id="stageLayerNumber" type="number" min="1" max="1" step="1" value="1" aria-label="输入层号" disabled>
<span id="stageLayerCount" class="label">/ —</span>
</div>
<canvas id="stageCanvas" aria-label="阶段产物三维视图"></canvas>
<div id="stageMessage" role="status">开始切片后，可选择检查点查看记录。</div>
<div class="controls divider">
<label id="stageReferenceControl" hidden><input id="stageReference" type="checkbox" checked>模型参考轮廓</label>
<small class="camera-hint">左键旋转 · 右键或 Shift 拖动平移 · 滚轮缩放</small>
</div>
<div id="stageCategories" class="controls divider"></div>
<div id="layerFields" class="divider"><strong>层检查器</strong><div id="layerData"></div>
<details id="geometryItem" hidden><summary>查看单个轮廓或路径</summary>
<div class="controls"><label>内容 <select id="itemCategory" aria-label="几何类别"></select></label>
<label>编号 <input id="itemIndex" type="number" min="1" step="1" value="1" aria-label="几何编号"></label></div>
<pre id="itemValues"></pre></details></div>
<div id="stageEdit" class="controls divider" hidden>
<label>区域 <select id="editRegion" aria-label="编辑区域"></select></label>
<label>向内缩进 <input id="insetDistance" type="number" min="0.001" max="5" step="0.05" value="0.2"> mm</label>
<button id="applyInset">应用缩进</button><button id="clearFill">清空该区填充</button>
</div>
</section>
<section class="panel" id="gcodePanel" hidden><div id="viewer"><canvas id="canvas" aria-label="G-code 三维轨迹"></canvas><div id="placeholder" role="status"><span id="previewStatus">切片完成后在这里查看真实 G-code</span><progress id="previewProgress" aria-label="G-code 预览读取进度" max="100" hidden></progress></div><div id="metrics"></div></div>
<div class="controls"><button id="play" disabled>播放</button><input id="seek" type="range" min="0" max="1000" value="1000" aria-label="播放进度" disabled><span id="progress" class="label">—</span><button id="fit">适应视图</button><label><input id="travel" type="checkbox">空驶</label></div>
<div class="controls"><span>显示模式</span><button id="allLayers" aria-pressed="true">所有层</button><button id="singleLayer" aria-pressed="false">单层</button><span>选择层</span><input id="layer" type="range" min="0" max="0" value="0" aria-label="选择层" disabled><span id="layerText">—</span><button id="top" disabled>俯视</button><span id="tools"></span></div>
<div class="hint">左键拖动旋转 · 右键 / Shift 拖动平移 · 滚轮缩放。完整 G-code 路径中心线，不抽样；播放按轨迹段推进，不代表真实打印时间。</div></section>
<section class="panel" style="margin-top:16px"><div id="details">选择左侧检查点，查看阶段完成时的统计快照。</div></section></div></main>
<script id="stage-inspector">
(() => {
'use strict';
const $ = id => document.getElementById(id);
const features = {
  slices: ['截面', '#83a1be', 'model'], outer_wall: ['外墙', '#40cec1', 'model'],
  inner_wall: ['内墙及墙体路径', '#7aabff', 'model'], fill_surfaces: ['待填充区域', '#f1b76a', 'model'],
  fills: ['填充路径', '#e3ed8e', 'model'], ironing: ['熨烫', '#f2a4d2', 'model'],
  curl: ['卷曲估计', '#ff7d55', 'model'], support: ['支撑路径', '#8adea2', 'model'],
  lift: ['抬升悬空区域', '#f6854a', 'model'], tower: ['常规擦料塔规划', '#c7a2fa', 'tower'],
  skirt: ['整盘裙边规划', '#6ac6fb', 'plate'], brim: ['对象 Brim 规划', '#bde28b', 'plate'],
  thin_fills: ['墙间窄缝路径', '#91acee', 'model'],
  object_skirt: ['对象裙边规划', '#6ac6fb', 'object_plan']
};
const spaces = {model: '对象坐标', plate: '整盘平面规划', tower: '塔局部坐标', object_plan: '对象平面规划'};
const editable = {posPrepareInfill: 'fill_surfaces'};
const clamp = (v, a, b) => Math.max(a, Math.min(b, v));
const node = (tag, text) => {
  const element = document.createElement(tag);
  element.textContent = text;
  return element;
};

function replaceOptions(select, values, selected) {
  const key = JSON.stringify(values);
  if (select.dataset.options !== key) {
    select.replaceChildren(...values.map(([value, label]) => new Option(label, value)));
    select.dataset.options = key;
  }
  select.value = String(selected);
}

window.createStageInspector = function(post, pageId) {
  const canvas = $('stageCanvas');
  const context = canvas.getContext('2d');
  const modeChoices = {stage: new Map(), cumulative: new Map()};
  let state = null, step = '', record = null, objectId = null, layer = 0, space = 'model';
  let mode = 'stage', data = null, loaded = '', loading = null, requested = '', failed = '', editBusy = false;
  let camera = null, drag = null, viewKey = '', lastData = null;
  let yaw = -.65, elevation = .65;
  let layerKind = 'model', preferredLayer = 0, modelLayers = 0, supportLayers = 0;
  let scrubTimer = null, capturePending = false;

  const topElevation = Math.PI / 2;
  const layerCount = () => layerKind === 'support' ? supportLayers : modelLayers;
  const layerOffset = () => layerKind === 'support' ? modelLayers : 0;

  function currentCapture() {
    return state.captures.find(item => item.checkpoint === record?.checkpoint && item.object_id === objectId && item.layer === layer);
  }

  function isActive() {
    return Boolean(state?.pause && state.pause.page_id === pageId && state.pause.checkpoint === record?.checkpoint);
  }

  function command(cmd, extra = {}) {
    post({cmd, run_id: state.run_id, checkpoint: record.checkpoint, object_id: objectId, layer, ...extra});
  }

  function visible(name) {
    return modeChoices[mode].get(name) ?? (mode === 'cumulative' || data.products.includes(name));
  }

  function rowsInSpace() {
    return Object.entries(data?.features || {}).filter(([key]) => features[key]?.[2] === space);
  }

  function referenceRings() {
    return space === 'model' && $('stageReference').checked ? data?.reference || [] : [];
  }

  function rowZ(row) {
    return space === 'plate' || space === 'object_plan' ? 0 : row.z ?? data.print_z;
  }

  function projection() {
    const c = Math.cos(yaw), s = Math.sin(yaw);
    const vertical = Math.sin(elevation), depth = Math.cos(elevation);
    return (x, y, z) => [x * c - y * s, (x * s + y * c) * vertical + z * depth];
  }

  function fit() {
    if (!data) return false;
    const low = [Infinity, Infinity, Infinity], high = [-Infinity, -Infinity, -Infinity];
    const include = (ring, z) => {
      for (const [x,y] of ring) {
        low[0] = Math.min(low[0], x); high[0] = Math.max(high[0], x);
        low[1] = Math.min(low[1], y); high[1] = Math.max(high[1], y);
        low[2] = Math.min(low[2], z); high[2] = Math.max(high[2], z);
      }
    };
    for (const [, rows] of rowsInSpace()) for (const row of rows) include(row.points, rowZ(row));
    for (const slice of referenceRings()) for (const ring of slice.rings) include(ring, slice.z);
    const {width, height} = canvas.getBoundingClientRect();
    if (!Number.isFinite(low[0]) || !width || !height) {
      camera = null;
      return false;
    }
    low[2] = Math.min(0, low[2]);
    const center = low.map((value, i) => (value + high[i]) / 2);
    const project = projection();
    let w = .1, h = .1;
    for (const x of [low[0], high[0]]) for (const y of [low[1], high[1]]) for (const z of [low[2], high[2]]) {
      const [u, v] = project(x-center[0], y-center[1], z-center[2]);
      w = Math.max(w, 2*Math.abs(u)); h = Math.max(h, 2*Math.abs(v));
    }
    camera = {low, high, center, scale: .8 * Math.min(width / w, height / h), panX: 0, panY: 0};
    return true;
  }

  function draw() {
    if (!context || canvas.clientWidth === 0) return;
    const {width, height} = canvas.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const pixelWidth = Math.round(width*dpr), pixelHeight = Math.round(height*dpr);
    if (canvas.width !== pixelWidth) canvas.width = pixelWidth;
    if (canvas.height !== pixelHeight) canvas.height = pixelHeight;
    context.setTransform(dpr,0,0,dpr,0,0);
    context.globalAlpha = 1;
    context.fillStyle = '#111d2c';
    context.fillRect(0, 0, width, height);
    if (!data || (!camera && !fit())) return;
    const {center, scale, panX, panY, low, high} = camera;
    const project = projection();
    function trace(ring, z, closed) {
      ring.forEach(([x, y], i) => {
        const [u, v] = project(x-center[0], y-center[1], z-center[2]);
        const sx = panX + width / 2 + u * scale, sy = panY + height / 2 - v * scale;
        if (i === 0) context.moveTo(sx, sy); else context.lineTo(sx, sy);
      });
      if (closed) context.closePath();
    }
    context.beginPath();
    trace([[low[0],low[1]],[high[0],low[1]],[high[0],high[1]],[low[0],high[1]]], 0, true);
    context.strokeStyle = '#526781';
    context.lineWidth = 1;
    context.globalAlpha = .62;
    context.stroke();
    context.strokeStyle = '#7d9db6';
    context.globalAlpha = .35;
    for (const slice of referenceRings()) {
      context.beginPath();
      for (const ring of slice.rings) trace(ring, slice.z, true);
      context.stroke();
    }

    const region = $('stageEdit').hidden ? null : Number($('editRegion').value);
    for (const [name, rows] of rowsInSpace().sort(([a], [b]) => Number(data.products.includes(a)) - Number(data.products.includes(b)))) {
      if (!visible(name)) continue;
      const active = data.products.includes(name);
      for (const row of rows) {
        context.beginPath();
        const z = rowZ(row);
        trace(row.points, z, Boolean(row.rings));
        for (const ring of row.rings || []) trace(ring, z, true);
        const alpha = (active || mode === 'cumulative' ? 1 : .45) *
          (region === null || row.region === null || row.region === region ? 1 : .32);
        if (row.rings) {
          context.globalAlpha = alpha * .23;
          context.fillStyle = features[name][1];
          context.fill('evenodd');
        }
        context.globalAlpha = alpha;
        context.strokeStyle = features[name][1];
        context.lineWidth = active ? 1.6 : 1.15;
        context.stroke();
      }
    }
    context.globalAlpha = 1;
  }

  function refreshCamera() {
    $('stageTop').setAttribute('aria-pressed', elevation === topElevation);
    $('stageOrbit').setAttribute('aria-pressed', elevation !== topElevation);
    fit();
    draw();
  }

  function showData() {
    const controls = $('stageCategories'), fields = $('layerData');
    const drawChanged = lastData !== data;
    if (drawChanged) { controls.replaceChildren(); fields.replaceChildren(); lastData = data; }
    if (!data || data.error) {
      $('stageEdit').hidden = true;
      $('geometryItem').hidden = true;
      $('spacePicker').hidden = true;
      $('stageReferenceControl').hidden = true;
      draw();
      return;
    }
    $('stageOnly').setAttribute('aria-pressed', mode === 'stage');
    $('cumulative').setAttribute('aria-pressed', mode === 'cumulative');
    const frames = [...new Set(['model', ...Object.keys(data.features).map(key => features[key][2])])];
    if (!frames.includes(space)) space = 'model';
    $('spacePicker').hidden = frames.length < 2;
    replaceOptions($('stageSpace'), frames.map(value => [value, spaces[value]]), space);
    $('stageReferenceControl').hidden = space !== 'model' || !data.reference?.length;
    controls.replaceChildren();
    for (const [name, rows] of rowsInSpace()) {
      const label = document.createElement('label'), checkbox = document.createElement('input');
      checkbox.type = 'checkbox'; checkbox.checked = visible(name);
      const swatch = node('span', ''); swatch.className = 'swatch'; swatch.style.background = features[name][1];
      label.append(checkbox, swatch, document.createTextNode(features[name][0] + ' · ' + rows.length));
      checkbox.onchange = () => { modeChoices[mode].set(name, checkbox.checked); draw(); };
      controls.append(label);
    }
    if (drawChanged) {
      const values = document.createElement('dl');
      const mm = n => n === null ? '—' : Number(n.toFixed(4)) + ' mm';
      for (const [label, val] of [['Layer ID', data.layer_id], ['类型', data.kind === 'model' ? '模型层' : '支撑层'],
                                 ['打印 Z', mm(data.print_z)], ['切片 Z', mm(data.kind === 'support' && data.slice_z < 0 ? null : data.slice_z)],
                                 ['层高', mm(data.height)], ['区域数', data.region_count]]) {
        values.append(node('dt', label), node('dd', val));
      }
      fields.append(values);
      const table = document.createElement('table');
      const header = table.createTHead().insertRow();
      for (const label of ['区域', '内容', '类型', '数量']) header.append(node('th', label));
      const groups = new Map();
      for (const [name, rows] of Object.entries(data.features)) for (const row of rows) {
        const key = JSON.stringify([row.region === null ? '—' : row.region + 1, features[name][0], row.role || '—']);
        groups.set(key, (groups.get(key) || 0) + 1);
      }
      const body = table.createTBody();
      for (const [key, count] of groups) {
        const tr = body.insertRow();
        for (const cell of [...JSON.parse(key), count]) tr.append(node('td', cell));
      }
      fields.append(table);
      renderItem();
    }
    const target = editable[step];
    const editRegions = [...new Set((data.features[target] || []).map(row => row.region))].filter(Number.isInteger);
    $('stageEdit').hidden = !isActive() || record.object_id !== objectId || data.kind !== 'model' || !editRegions.length || scrubTimer !== null;
    $('clearFill').hidden = target !== 'fill_surfaces';
    $('applyInset').disabled = $('clearFill').disabled = editBusy || Boolean(state.action);
    if (!$('stageEdit').hidden) {
      const select = $('editRegion');
      const current = editRegions.includes(Number(select.value)) ? Number(select.value) : editRegions[0];
      replaceOptions(select, editRegions.map(index => [index, '区域 ' + (index+1)]), current);
    }
    const key = objectId + ':' + space;
    if (!camera || key !== viewKey) {
      viewKey = key;
      fit();
    }
    draw();
  }

  function renderItem() {
    const categories = Object.keys(data?.features || {});
    $('geometryItem').hidden = !categories.length;
    if (!categories.length) return;
    const category = $('itemCategory');
    const name = categories.includes(category.value) ? category.value : categories[0];
    replaceOptions(category, categories.map(key => [key, features[key][0]]), name);
    const rows = data.features[name], index = $('itemIndex');
    index.max = rows.length;
    index.value = clamp(Math.trunc(Number(index.value) || 1), 1, rows.length);
    if ($('geometryItem').open) {
      const row = rows[Number(index.value)-1];
      $('itemValues').textContent = Object.entries(row).map(([key,value]) => key + '  ' + JSON.stringify(value)).join('\n');
    }
  }

  function syncLayerControls(force = false) {
    const kind = $('stageLayerKind'), slider = $('stageLayer'), input = $('stageLayerNumber');
    $('stageLayerKindPicker').hidden = !supportLayers;
    $('stageLayerLabel').hidden = Boolean(supportLayers);
    kind.value = layerKind;
    const count = layerCount(), value = String(count ? layer - layerOffset() + 1 : 1);
    $('stageLayerCount').textContent = count ? '/ ' + count.toLocaleString() : '/ —';
    input.disabled = slider.disabled = count === 0;
    input.max = slider.max = String(count || 1);
    if (force || scrubTimer === null) {
      slider.value = value;
      if (force || document.activeElement !== input) input.value = value;
    }
  }

  function chooseLayer(raw) {
    clearTimeout(scrubTimer);
    scrubTimer = null;
    if (!layerCount()) return;
    const number = raw === '' ? layer - layerOffset() + 1 : Math.trunc(Number(raw));
    const next = clamp(Number.isFinite(number) ? number : 1, 1, layerCount());
    preferredLayer = next - 1;
    layer = layerOffset() + preferredLayer;
    syncLayerControls(true);
    update(state, step, true);
  }

  function update(nextState, selected, force = false) {
    if (state?.run_id !== nextState.run_id) {
      data = null; loaded = ''; loading = null; requested = ''; failed = ''; camera = null; editBusy = false;
      clearTimeout(scrubTimer);
      scrubTimer = null;
      layerKind = 'model';
      capturePending = false;
      preferredLayer = Math.max(0, (Math.trunc(Number($('initialLayer').value)) || 1) - 1);
    }
    if (step !== selected && scrubTimer !== null) {
      clearTimeout(scrubTimer);
      scrubTimer = null;
    }
    const refresh = force || state?.debug_revision !== nextState.debug_revision ||
      state?.pause?.checkpoint !== nextState.pause?.checkpoint || state?.action !== nextState.action ||
      step !== selected || !record?.objects;
    state = nextState;
    step = selected;
    const paused = state.pause?.page_id === pageId;
    $('paused').hidden = !paused;
    $('resume').disabled = $('finish').disabled = Boolean(state.action) || editBusy;
    $('pauseLabel').textContent = paused ? '已暂停 · ' + state.stages.find(([key]) => key === state.pause.step)?.[1] : '';
    $('debugNotice').hidden = !state.debug_notice;
    $('debugNotice').textContent = state.debug_notice;
    if (!refresh) return;
    const list = state.records.filter(row => row.key === selected && row.objects?.length);
    const objects = new Map();
    for (const row of list) for (const obj of row.objects) objects.set(obj.id, {row, obj});
    if (!objects.has(objectId)) objectId = objects.keys().next().value ?? null;
    record = objects.get(objectId)?.row;
    const object = objects.get(objectId)?.obj;
    replaceOptions($('stageObject'), [...objects.keys()].map(id => [id, '对象 ' + id]), objectId);
    $('stageObject').disabled = !objects.size;
    if (!record) {
      data = null; loaded = ''; loading = null;
      modelLayers = supportLayers = 0;
      syncLayerControls();
      $('stageMessage').textContent = state.records.some(row => row.key === step)
        ? '这一阶段没有层快照。请从本页启动切片，或查看最终 G-code。' : '尚未到达该检查点。';
      showData();
      return;
    }
    modelLayers = object.layers;
    supportLayers = object.support_layers;
    if (!supportLayers || (layerKind === 'model' && modelLayers === 0)) {
      layerKind = supportLayers ? 'support' : 'model';
    }
    const n = layerCount();
    layer = layerOffset() + clamp(preferredLayer, 0, Math.max(0, n - 1));
    syncLayerControls();
    const capture = currentCapture();
    const key = [state.run_id, record.checkpoint, objectId, layer].join(':');
    const identity = key + ':' + capture?.revision;
    if (loading && loading.identity !== identity) loading = null;
    if (loaded !== identity) {
      data = null;
      loaded = '';
      if (capture && loading?.identity !== identity && failed !== identity) {
        loading = {identity, checkpoint: record.checkpoint, object_id: objectId, layer, revision: capture.revision,
                   run_id: state.run_id, offset: 0, decoder: new TextDecoder(), parts: []};
        $('stageMessage').textContent = '正在读取层快照…';
        requestChunk();
      } else if (!capture) {
        loading = null;
        if (isActive() && n) {
          $('stageMessage').textContent = '切片线程正在读取这一层…';
          if (requested !== key && !capturePending && !state.action && scrubTimer === null) {
            requested = key;
            capturePending = true;
            command('capture_layer');
          }
        } else {
          $('stageMessage').textContent = '这个断点未记录该层。可在对应阶段暂停时读取，或切片前选择初始层。';
        }
      }
    }
    showData();
  }

  function requestChunk() {
    const {checkpoint, object_id, layer, revision, run_id, offset} = loading;
    post({cmd: 'stage_chunk', checkpoint, object_id, layer, revision, run_id, offset});
  }

  function message(reply) {
    if (reply.cmd !== 'stage_chunk') {
      if (reply.cmd === 'edit_layer') {
        editBusy = false;
        if (reply.ok) state.action = 'edit_layer';
        update(state, step, true);
      }
      if (reply.cmd === 'capture_layer') {
        capturePending = false;
        if (reply.ok) state.action = 'capture_layer';
        else {
          update(state, step, true);
          post({cmd: 'status'});
        }
      }
      if (reply.ok) post({cmd: 'status'});
      return;
    }
    if (!loading || state.run_id !== loading.run_id || record?.checkpoint !== loading.checkpoint ||
        objectId !== loading.object_id || layer !== loading.layer || currentCapture()?.revision !== loading.revision ||
        ['checkpoint', 'object_id', 'layer', 'revision', 'run_id', 'offset'].some(key => loading[key] !== reply[key])) return;
    const request = loading;
    try {
      if (!reply.ok) throw Error(reply.error);
      request.parts.push(request.decoder.decode(Uint8Array.from(atob(reply.data), c => c.charCodeAt(0)), {stream: !reply.eof}));
      request.offset = reply.next_offset;
      if (!reply.eof) { requestChunk(); return; }
      data = JSON.parse(request.parts.join(''));
      loaded = request.identity;
      const names = Object.keys(data.features || {});
      if (!data.error && mode === 'stage') {
        space = features[data.products.find(name => names.includes(name))]?.[2] || 'model';
      }
      const label = state.stages.find(([key]) => key === step)?.[1] || step;
      $('stageMessage').textContent = data.error || (names.some(name => data.products.includes(name))
        ? label + ' · Z ' + data.print_z.toFixed(3) + ' mm'
        : label + ' · 所选层无本阶段产物，可查看累计结果');
      loading = null;
      showData();
    } catch (e) {
      failed = request.identity;
      loading = null;
      $('stageMessage').textContent = e.message;
    }
  }

  for (const [id, value] of [['stageOnly', 'stage'], ['cumulative', 'cumulative']]) $(id).onclick = () => {
    mode = value;
    const product = data?.products?.find(name => data.features[name]?.length);
    space = value === 'stage' && product ? features[product][2] : 'model';
    showData();
  };
  $('stageObject').onchange = () => { objectId = Number($('stageObject').value); update(state, step, true); };
  $('stageLayer').oninput = () => {
    const value = $('stageLayer').value;
    $('stageLayerNumber').value = value;
    $('stageEdit').hidden = true;
    clearTimeout(scrubTimer);
    scrubTimer = setTimeout(() => chooseLayer(value), 130);
  };
  $('stageLayer').onchange = () => chooseLayer($('stageLayer').value);
  $('stageLayerNumber').onchange = () => chooseLayer($('stageLayerNumber').value);
  $('stageLayerNumber').onkeydown = event => {
    if (event.key === 'Enter') chooseLayer($('stageLayerNumber').value);
  };
  $('stageLayerKind').onchange = () => {
    layerKind = $('stageLayerKind').value;
    chooseLayer('1');
  };
  $('stageSpace').onchange = () => { space = $('stageSpace').value; showData(); };
  $('stageFit').onclick = refreshCamera;
  $('stageReference').onchange = refreshCamera;
  $('stageOrbit').onclick = () => { yaw = -.65; elevation = .65; refreshCamera(); };
  $('stageTop').onclick = () => { yaw = 0; elevation = topElevation; refreshCamera(); };
  $('geometryItem').ontoggle = renderItem;
  $('itemCategory').onchange = () => { $('itemIndex').value = 1; renderItem(); };
  $('itemIndex').onchange = renderItem;
  $('editRegion').onchange = draw;
  for (const [id, cmd] of [['resume','resume'],['finish','finish']]) $(id).onclick = () => {
    if (state.pause?.page_id === pageId) post({cmd, run_id: state.run_id, checkpoint: state.pause.checkpoint});
  };
  for (const [id, operation] of [['applyInset','inset'],['clearFill','clear']]) $(id).onclick = () => {
    const capture = currentCapture();
    if (!isActive() || editBusy || state.action || scrubTimer !== null || !capture || loaded !==
        [state.run_id, record.checkpoint, objectId, layer, capture.revision].join(':')) return;
    editBusy = true;
    $('applyInset').disabled = $('clearFill').disabled = true;
    $('resume').disabled = $('finish').disabled = true;
    command('edit_layer', {revision:capture.revision, target:editable[step], operation, region:Number($('editRegion').value),
                           distance:Number($('insetDistance').value)});
  };
  canvas.addEventListener('pointerdown', e => {
    if (!camera || (e.button !== 0 && e.button !== 2)) return;
    drag = {x:e.clientX, y:e.clientY, pan:e.button === 2 || e.shiftKey};
    canvas.setPointerCapture(e.pointerId);
  });
  canvas.addEventListener('pointermove', e => {
    if (!drag || !camera) return;
    const dx = e.clientX-drag.x, dy = e.clientY-drag.y;
    if (!dx && !dy) return;
    if (drag.pan) {
      camera.panX += dx;
      camera.panY += dy;
    } else {
      yaw += dx * .008;
      elevation = clamp(elevation + dy * .008, -topElevation, topElevation);
      $('stageTop').setAttribute('aria-pressed', elevation === topElevation && yaw === 0);
      $('stageOrbit').setAttribute('aria-pressed', elevation !== topElevation || yaw !== 0);
    }
    drag.x = e.clientX;
    drag.y = e.clientY;
    draw();
  });
  canvas.addEventListener('contextmenu', e => e.preventDefault());
  canvas.addEventListener('lostpointercapture', () => drag = null);
  canvas.addEventListener('wheel', e => {
    if (!camera) return;
    e.preventDefault();
    camera.scale = clamp(camera.scale*Math.exp(-e.deltaY/450), .05, 5000);
    draw();
  }, {passive:false});
  window.addEventListener('resize', draw);
  return {update, message, draw, fit};
};
})();
</script>
<script id="gcode-core">
// GCODE_CORE_BEGIN
(function(root){
'use strict';
function createGcodeParser(limit=1000000, options={}){
 let pending="",lineNumber=0,totalSegments=0,stride=1,finished=false,lastSegment=null;
 let pos=[0,0,0], origin=[0,0,0], absolute=true, eAbsolute=true, scale=1, tool=0, ePos={}, layer=-1, feature='', plane=17, centerAbsolute=false;
 const annotatedLayers=options.annotatedLayers!==false;
 const segments=[],layers=[],tools=new Set(), min=[Infinity,Infinity,Infinity],max=[-Infinity,-Infinity,-Infinity];
 function add(a,b,extrude,line){
  if(!a.concat(b).every(Number.isFinite)) throw Error('非有限的 G-code 坐标，行 '+line);
  if(Math.hypot(...b.map((v,i)=>v-a[i]))<1e-8) return;
  const source_index=totalSegments++;
  lastSegment={a,b,extrude,tool,layer,line,feature,source_index};
  if(layer<0 && extrude && !annotatedLayers){layer=0;layers.push({z:b[2],start:source_index});}
  tools.add(tool);
  if(extrude && (!annotatedLayers || layer>=0)){
   const bounds=layer>=0?(layers[layer].bounds??={min:[Infinity,Infinity,Infinity],max:[-Infinity,-Infinity,-Infinity]}):null;
   for(let i=0;i<3;i++){const lo=Math.min(a[i],b[i]),hi=Math.max(a[i],b[i]);min[i]=Math.min(min[i],lo);max[i]=Math.max(max[i],hi);if(bounds){bounds.min[i]=Math.min(bounds.min[i],lo);bounds.max[i]=Math.max(bounds.max[i],hi);}}
  }
  if(options.onSegment){options.onSegment({a,b,extrude,tool,layer,line,feature,source_index});return;}
  if(options.sample){
   if(source_index%stride) return;
   if(segments.length>=limit){stride*=2;let write=0;for(const segment of segments)if(segment.source_index%stride===0)segments[write++]=segment;segments.length=write;}
   if(source_index%stride) return;
  }else if(segments.length>=limit) throw Error('轨迹超过 '+limit+' 段，未显示截断结果');
  segments.push({a:a.slice(),b:b.slice(),extrude,tool,layer,line,feature,source_index});
 }
 function consume(line){
  const n=lineNumber++;let comment=line.indexOf(';');
  if(comment>=0){let c=line.slice(comment+1).trim();if(/^(LAYER_CHANGE|CHANGE_LAYER)$/.test(c)){layer++;layers.push({z:pos[2],start:totalSegments});}let z=c.match(/^Z:\s*([-+\d.eE]+)/);if(z&&layers[layer])layers[layer].z=Number(z[1]);if(c.startsWith('TYPE:'))feature=c.slice(5);line=line.slice(0,comment);}
  line=line.replace(/\([^)]*\)/g,'').replace(/^\s*N\d+\s*/i,'').split('*')[0].trim();
  let command=line.match(/^([GMT])\s*(\d+(?:\.\d+)?)/i);if(!command)return;
  let kind=command[1].toUpperCase(),code=Number(command[2]),v={};
  for(const m of line.slice(command[0].length).matchAll(/([XYZEFIJKR])\s*([-+]?(?:\d*\.\d+|\d+\.?\d*))/gi)){let number=Number(m[2]);if(!Number.isFinite(number))throw Error('无效参数，行 '+(n+1));v[m[1].toUpperCase()]=number;}
  if(kind==='T'){tool=code;return;}
  if(kind==='M'){if(code===82)eAbsolute=true;if(code===83)eAbsolute=false;return;}
  if(code===20){scale=25.4;return;}if(code===21){scale=1;return;}
  if(code===90){absolute=true;return;}if(code===91){absolute=false;return;}
  if(code===90.1){centerAbsolute=true;return;}if(code===91.1){centerAbsolute=false;return;}
  if([17,18,19].includes(code)){plane=code;return;}
  if(code===92){['X','Y','Z'].forEach((k,i)=>{if(k in v)origin[i]=pos[i]-v[k]*scale});if('E'in v)ePos[tool]=v.E*scale;return;}
  if(![0,1,2,3].includes(code))return;
  let end=pos.map((p,i)=>{let k='XYZ'[i];return k in v?(absolute?v[k]*scale+origin[i]:p+v[k]*scale):p}),oldE=ePos[tool]||0;
  let nextE=('E'in v)?(eAbsolute?v.E*scale:oldE+v.E*scale):oldE,extrude=nextE>oldE+1e-8;
  if(code===2||code===3){
   if(plane!==17)throw Error('暂不支持非 XY 平面的圆弧，行 '+(n+1));
   let cx,cy,clockwise=code===2;
   if('I'in v||'J'in v){cx=centerAbsolute?(v.I||0)*scale+origin[0]:pos[0]+(v.I||0)*scale;cy=centerAbsolute?(v.J||0)*scale+origin[1]:pos[1]+(v.J||0)*scale;}
   else if('R'in v){let dx=end[0]-pos[0],dy=end[1]-pos[1],d=Math.hypot(dx,dy),r=Math.abs(v.R*scale);if(d<1e-8||d>2*r+1e-6)throw Error('无效 R 圆弧，行 '+(n+1));let sign=(clockwise?-1:1)*(v.R<0?-1:1),h=Math.sqrt(Math.max(0,r*r-d*d/4));cx=(pos[0]+end[0])/2-sign*dy*h/d;cy=(pos[1]+end[1])/2+sign*dx*h/d;}
   else throw Error('圆弧缺少 I/J 或 R，行 '+(n+1));
   let radius=Math.hypot(pos[0]-cx,pos[1]-cy),finishRadius=Math.hypot(end[0]-cx,end[1]-cy);
   if(radius<1e-8||Math.abs(radius-finishRadius)>Math.max(.05,radius*.01))throw Error('圆弧半径不一致，行 '+(n+1));
   let start=Math.atan2(pos[1]-cy,pos[0]-cx),sweep=Math.atan2(end[1]-cy,end[0]-cx)-start;
   if(clockwise){while(sweep>=-1e-10)sweep-=2*Math.PI;}else{while(sweep<=1e-10)sweep+=2*Math.PI;}
   let count=Math.max(1,Math.ceil(Math.abs(sweep)/(Math.PI/36)));if(count>4096)throw Error('圆弧过于复杂');let prev=pos.slice();
   for(let j=1;j<=count;j++){let t=j/count,a=start+sweep*t,b=j===count?end.slice():[cx+radius*Math.cos(a),cy+radius*Math.sin(a),pos[2]+(end[2]-pos[2])*t];add(prev,b,extrude,n+1);prev=b;}
  }else add(pos,end,extrude,n+1);
  pos=end;ePos[tool]=nextE;
 }
 function feed(text){
  if(finished)throw Error('解析器已结束');
  const lines=(pending+text).split('\n');pending=lines.pop();
  if(pending.length>1048576)throw Error('G-code 单行过长');
  for(const line of lines)consume(line.replace(/\r$/,''));
 }
 function finish(){
  if(!finished){if(pending)consume(pending.replace(/\r$/,''));pending='';finished=true;
   if(!Number.isFinite(min[0]))throw Error('文件中没有可显示的挤出轨迹');
   if(!layers.length)layers.push({z:0,start:0});
   if(options.sample&&lastSegment&&segments.at(-1)?.source_index!==lastSegment.source_index){if(segments.length>=limit)segments.pop();segments.push({...lastSegment,a:lastSegment.a.slice(),b:lastSegment.b.slice()});}
   if(!options.onSegment){let index=0;for(const layer of layers){while(index<segments.length&&segments[index].source_index<layer.start)index++;layer.start=index;}}
  }
  return {segments,layers,tools:[...tools],min,max,total_segments:totalSegments,sample_stride:stride};
 }
 return {feed,finish};
}
function parseGcode(text,limit=1000000){
 const parser=createGcodeParser(limit,{annotatedLayers:/;\s*(?:LAYER_CHANGE|CHANGE_LAYER)\s*(?:\r?\n|$)/.test(text)});
 parser.feed(text);return parser.finish();
}
function selectGcodeRange(data,mode,layer,progress=1000){
 if(mode!=='all'&&mode!=='single')throw Error('未知的图层模式');
 const index=Math.max(0,Math.min(data.layers.length-1,Math.floor(Number(layer)||0)));
 const begin=mode==='single'?(data.layers[index]?.start??0):0;
 const fullEnd=mode==='single'?(data.layers[index+1]?.start??data.total_segments):data.total_segments;
 const fraction=Math.max(0,Math.min(1000,Number(progress)||0))/1000;
 return {begin,end:begin+Math.ceil((fullEnd-begin)*fraction),fullEnd};
}
root.createGcodeParser=createGcodeParser;
root.parseGcode=parseGcode;
root.selectGcodeRange=selectGcodeRange;
})(typeof module!=='undefined'?module.exports:window);
// GCODE_CORE_END
</script>
<script id="viewer-code">
// VIEWER_CORE_BEGIN
(function(root){
'use strict';
const PALETTE=[[.22,.83,.74],[1,.66,.3],[.53,.68,1],[1,.42,.57],[.76,.56,1],[.85,.89,.35]];
function multiply(a,b){const r=new Float32Array(16);for(let c=0;c<4;c++)for(let i=0;i<4;i++)for(let k=0;k<4;k++)r[c*4+i]+=a[k*4+i]*b[c*4+k];return r;}
function normalize(a){const n=Math.hypot(...a)||1;return a.map(x=>x/n);}
function cross(a,b){return[a[1]*b[2]-a[2]*b[1],a[2]*b[0]-a[0]*b[2],a[0]*b[1]-a[1]*b[0]];}
function dot(a,b){return a.reduce((s,v,i)=>s+v*b[i],0);}
function lowerBound(values,n){let l=0,r=values.length;while(l<r){let m=(l+r)>>1;if(values[m]<n)l=m+1;else r=m;}return l;}
class PipelineViewer{
 constructor(canvas,options={}){
  this.canvas=canvas;
  this.gl=canvas.getContext('webgl',{antialias:true,preserveDrawingBuffer:true});
  if(!this.gl)throw Error('当前 WebView 无法使用 WebGL，阶段统计仍可查看');
  this.batchSize=options.batchSize??20000;
  this.maxBytes=options.maxBytes??768*1024*1024;
  this.groups=[];this.pending=new Map();this.pendingCount=0;this.segmentCount=0;
  this.data=null;this.range={begin:0,end:0,showTravel:false};
  this.yaw=-.8;this.pitch=.85;this.distance=80;this.center=[0,0,0];this.radius=40;this.depthRadius=40;this.orthographic=false;
  const g=this.gl;
  const shader=(type,source)=>{const s=g.createShader(type);g.shaderSource(s,source);g.compileShader(s);if(!g.getShaderParameter(s,g.COMPILE_STATUS))throw Error(g.getShaderInfoLog(s));return s;};
  this.program=g.createProgram();
  g.attachShader(this.program,shader(g.VERTEX_SHADER,'attribute vec3 p;uniform mat4 m;void main(){gl_Position=m*vec4(p,1.);}'));
  g.attachShader(this.program,shader(g.FRAGMENT_SHADER,'precision mediump float;uniform vec3 color;void main(){gl_FragColor=vec4(color,1.);}'));
  g.linkProgram(this.program);
  if(!g.getProgramParameter(this.program,g.LINK_STATUS))throw Error('无法链接轨迹着色器');
  g.useProgram(this.program);this.p=g.getAttribLocation(this.program,'p');
  this.m=g.getUniformLocation(this.program,'m');this.color=g.getUniformLocation(this.program,'color');
  g.enableVertexAttribArray(this.p);g.enable(g.DEPTH_TEST);
  let drag=null;
  canvas.addEventListener('contextmenu',e=>e.preventDefault());
  canvas.addEventListener('pointerdown',e=>{canvas.setPointerCapture(e.pointerId);drag={x:e.clientX,y:e.clientY,pan:e.button===2||e.shiftKey};});
  canvas.addEventListener('pointermove',e=>{
   if(!drag)return;
   const dx=e.clientX-drag.x,dy=e.clientY-drag.y;drag.x=e.clientX;drag.y=e.clientY;
   if(drag.pan){const {x,y}=this.basis();for(let i=0;i<3;i++)this.center[i]+=(-dx*x[i]+dy*y[i])*this.distance/600;}
   else{if(this.orthographic){this.distance=Math.max(this.distance,this.depthRadius*2.8);this.radius=this.depthRadius;}this.orthographic=false;this.yaw-=dx*.008;this.pitch=Math.min(1.55,Math.max(.05,this.pitch+dy*.008));}
   this.draw();
  });
  ['pointerup','pointercancel','lostpointercapture'].forEach(event=>canvas.addEventListener(event,()=>drag=null));
  canvas.addEventListener('wheel',e=>{e.preventDefault();this.distance=Math.max(.2,Math.min(100000,this.distance*Math.exp(e.deltaY*.001)));this.draw();},{passive:false});
  if(typeof ResizeObserver!=='undefined')new ResizeObserver(()=>this.draw()).observe(canvas);
 }
 clear(){
  for(const group of this.groups)this.gl.deleteBuffer(group.positions);
  this.groups=[];this.pending.clear();this.pendingCount=0;this.segmentCount=0;this.data=null;
  this.range={begin:0,end:0,showTravel:false};this.draw();
 }
 begin(){this.clear();}
 append(segment){
  try{
   // 24 bytes of positions in GPU storage plus a 4-byte source index in JS.
   if((this.segmentCount+1)*28>this.maxBytes||segment.source_index>0xffffffff)throw Error('完整轨迹预览超过内存上限；原生 G-code 保持完整');
   const key=segment.tool+':'+Number(segment.extrude);
   let group=this.pending.get(key);
   if(!group){group={p:[],i:[],tool:segment.tool,extrude:segment.extrude};this.pending.set(key,group);}
   group.p.push(...segment.a,...segment.b);group.i.push(segment.source_index);
   this.segmentCount++;this.pendingCount++;
   if(this.pendingCount>=this.batchSize)this.flush();
  }catch(e){this.clear();throw e;}
 }
 flush(){
  const g=this.gl;
  try{
   for(const group of this.pending.values()){
    const buffer=g.createBuffer();
    if(!buffer)throw Error('GPU 显存不足，无法建立完整预览');
    try{
     g.bindBuffer(g.ARRAY_BUFFER,buffer);g.bufferData(g.ARRAY_BUFFER,new Float32Array(group.p),g.STATIC_DRAW);
     if(g.getError()!==g.NO_ERROR)throw Error('GPU 显存分配失败，未显示缺失轨迹');
     const color=group.extrude?PALETTE[group.tool%PALETTE.length]:[.30,.38,.48];
     this.groups.push({positions:buffer,indices:new Uint32Array(group.i),tool:group.tool,extrude:group.extrude,color:new Float32Array(color)});
    }catch(e){g.deleteBuffer(buffer);throw e;}
   }
   this.pending.clear();this.pendingCount=0;
  }catch(e){this.clear();throw e;}
 }
 finish(data){
  this.flush();
  if(this.segmentCount!==data.total_segments){this.clear();throw Error('完整轨迹段数校验失败');}
  this.data=data;this.range={begin:0,end:data.total_segments,showTravel:false};this.fit();
 }
 getStats(){return{segments:this.segmentCount,batches:this.groups.length,geometryBytes:this.segmentCount*28};}
 setRange(range,redraw=true){this.range=range;if(redraw)this.draw();}
 basis(){
  const z=normalize([Math.cos(this.yaw)*Math.cos(this.pitch),Math.sin(this.yaw)*Math.cos(this.pitch),Math.sin(this.pitch)]);
  const up=Math.abs(z[2])>.999?[0,1,0]:[0,0,1],x=normalize(cross(up,z)),y=cross(z,x);
  return{x,y,z};
 }
 fit(options={}){
  if(!this.data)return;
  const bounds=options.bounds??this.data;
  this.center=bounds.min.map((x,i)=>(x+bounds.max[i])/2);
  const span=bounds.max.map((v,i)=>v-bounds.min[i]);
  this.depthRadius=Math.max(2,Math.hypot(...span)/2);
  this.orthographic=!!options.top;this.yaw=options.top?0:-.8;this.pitch=options.top?Math.PI/2:.85;
  if(options.top)this.center[2]=options.z??this.center[2];
  this.radius=Math.max(2,Math.hypot(...(options.top?span.slice(0,2):span))/2);
  const aspect=Math.max(.01,this.canvas.clientWidth/Math.max(1,this.canvas.clientHeight));
  const halfFov=Math.min(Math.PI/8,Math.atan(Math.tan(Math.PI/8)*aspect));
  this.distance=this.radius/Math.sin(halfFov)*1.1;this.draw();
 }
 viewProjection(w,h){
  const depthPadding=this.orthographic?this.depthRadius*2:0;
  const {x,y,z}=this.basis(),eye=this.center.map((v,i)=>v+(this.distance+depthPadding)*z[i]);
  const view=[x[0],y[0],z[0],0,x[1],y[1],z[1],0,x[2],y[2],z[2],0,-dot(x,eye),-dot(y,eye),-dot(z,eye),1];
  const near=Math.max(.01,this.distance/10000),far=this.distance+depthPadding+this.depthRadius*4,aspect=w/h;
  let projection;
  if(this.orthographic){const halfH=this.distance*Math.tan(Math.PI/8),halfW=halfH*aspect;projection=[1/halfW,0,0,0,0,1/halfH,0,0,0,0,-2/(far-near),0,0,0,-(far+near)/(far-near),1];}
  else{const f=1/Math.tan(Math.PI/8);projection=[f/aspect,0,0,0,0,f,0,0,0,0,(far+near)/(near-far),-1,0,0,2*far*near/(near-far),0];}
  return multiply(projection,view);
 }
 draw(){
  const g=this.gl,c=this.canvas,dpr=1; // A full CSS pixel keeps path centerlines readable on Retina displays.
  const w=Math.max(1,Math.round(c.clientWidth*dpr)),h=Math.max(1,Math.round(c.clientHeight*dpr));
  if(c.width!==w||c.height!==h){c.width=w;c.height=h;}
  g.viewport(0,0,w,h);g.clearColor(.067,.114,.173,1);g.clear(g.COLOR_BUFFER_BIT|g.DEPTH_BUFFER_BIT);
  if(!this.data)return;
  g.useProgram(this.program);g.uniformMatrix4fv(this.m,false,this.viewProjection(w,h));
  for(const group of this.groups){
   if(!group.extrude&&!this.range.showTravel)continue;
   const start=lowerBound(group.indices,this.range.begin),stop=lowerBound(group.indices,this.range.end);
   if(stop<=start)continue;
   g.bindBuffer(g.ARRAY_BUFFER,group.positions);g.vertexAttribPointer(this.p,3,g.FLOAT,false,0,0);
   g.uniform3fv(this.color,group.color);g.drawArrays(g.LINES,start*2,(stop-start)*2);
  }
 }
}
root.PipelineViewer=PipelineViewer;
})(typeof module!=='undefined'?module.exports:window);
// VIEWER_CORE_END

(function(){
'use strict';
const $=id=>document.getElementById(id);
const pageId = Date.now().toString(36) + '-' + Math.random().toString(36).slice(2);
const breakpoints = new Set(['posSlice', 'posPrepareInfill', 'posInfill']);
const Viewer=window.PipelineViewer;
let viewer=null;try{viewer=new Viewer($('canvas'));}catch(e){$('previewStatus').textContent=e.message;}
let viewMode='all', panel='stage', lastPause='', stagesKey='', previewFailure='';
let state=null,selected='posSlice',loaded='',loading=null,pendingRun=null,playing=false,lastFrame=0,responded=Date.now(),lastImport='',importMessage='',pendingLabel='';
const inspector = window.createStageInspector(post, pageId);
function error(text){$('error').textContent=text||'';$('error').style.display=text?'block':'none';}
function post(data){
 if(!window.orca){error('页面尚未连接宿主');return false;}
 window.orca.postMessage({...data,page_id:pageId});return true;
}
function setPanel(value){
 panel=value;
 $('stageInspector').hidden=panel!=='stage';$('gcodePanel').hidden=panel!=='gcode';
 $('stageView').setAttribute('aria-pressed',panel==='stage');$('gcodeView').setAttribute('aria-pressed',panel==='gcode');
 if(panel==='stage'){stop();inspector.draw();}
 else if(viewer?.data)renderViewer(true);
}
$('stageView').onclick=()=>{setPanel('stage');if(state)renderStatus(state);};
$('gcodeView').onclick=()=>{setPanel('gcode');if(state)renderStatus(state);};
function stop(){playing=false;$('play').textContent='播放';}
function showPreviewStatus(text, progress, waiting = false) {
 $('placeholder').style.display = 'flex';
 $('previewStatus').textContent = text;
 const bar = $('previewProgress');
 bar.hidden = !waiting && progress === undefined;
 if (progress === undefined) bar.removeAttribute('value');
 else bar.value = progress;
}
function clearResult(){
 stop();
 $('play').disabled=true;$('top').disabled=true;$('layer').disabled=true;$('seek').disabled=true;
 loaded='';loading=null;previewFailure='';
 if(viewer)viewer.clear();
 $('metrics').textContent='';$('tools').textContent='';$('progress').textContent='—';$('layerText').textContent='—';
 showPreviewStatus('切片完成后在这里查看真实 G-code');
}
function renderPreviewStatus(data, arrived, total) {
 if (viewer?.data) return;
 if (previewFailure || data.preview_error || data.status === 'error' || data.status === 'cancelled') {
  showPreviewStatus(previewFailure || data.preview_error || data.error || '本次切片未完成');
 } else if (loading) {
  const pct = Math.min(100, Math.floor(100 * loading.offset / loading.size));
  showPreviewStatus('正在读取 G-code · ' + pct + '%', pct);
 } else if (pendingRun === data.run_id) {
  showPreviewStatus(pendingLabel, undefined, pendingLabel.includes('等待宿主'));
 } else if (data.pause && data.pause.step !== 'psGCodePostProcess') {
  showPreviewStatus('切片已暂停 · 继续后生成 G-code');
 } else if (['running','captured'].includes(data.status)) {
  const labels = {export:'正在生成 G-code', copy:'正在准备 G-code 预览文件'};
  showPreviewStatus(labels[data.phase] || '正在切片 · 已到达 ' + arrived + ' / ' + total + ' 个阶段', undefined, true);
 } else {
  showPreviewStatus('切片完成后在这里查看真实 G-code');
 }
}
const notes={
 posContouring:'本分支的轮廓扩展点沿用已生成的层数据。',
 psWipeTower:'塔局部坐标显示当前打印 Z 的计划挤出。',
 psSkirtBrim:'裙边和对象 Brim 按平面计划显示，独立于选中层。',
 posDetectOverhangsForLift:'色块标出抬升检测生成的悬空区域。',
 posSimplifyPath:'本阶段视图显示简化后的墙、填充和支撑。对照上一个检查点查看简化变化。'
};
function textNode(tag,text){const node=document.createElement(tag);node.textContent=text;return node;}
function details(){let node=$('details');node.replaceChildren();if(!state)return;let records=state.records.filter(r=>r.key===selected),stage=state.stages.find(s=>s[0]===selected);node.append(textNode('h2',stage?stage[1]:selected),textNode('code',selected));if(!records.length){node.append(textNode('p','本次尚未收到这个检查点。'));return;}let r=records.at(-1);node.append(textNode('p','本次 '+records.length+' 次'+(selected.startsWith('pos')?'对象阶段':'整盘阶段')+'回调 · '+(r.object_id===null?'整盘 / G-code':'对象 '+r.object_id)));node.append(textNode('small','这是整个阶段完成后的检查点，不是逐层调用。'));
 let columns=document.createElement('div');columns.className='stats';for(const [label,data] of [['上一个对象检查点',r.previous],['当前检查点',r.snapshot]]){let box=document.createElement('div');box.append(textNode('strong',label));if(data){let table=document.createElement('table');for(const [k,v] of Object.entries(data)){let tr=document.createElement('tr');tr.append(textNode('td',k),textNode('td',v));table.append(tr);}box.append(table);}else box.append(textNode('p','未提供'));columns.append(box);}node.append(columns);node.append(textNode('small',notes[selected]||'统计为阶段完成时快照，非函数逐项入参。'));if(r.gcode_bytes)node.append(textNode('p','已捕获 '+r.gcode_bytes.toLocaleString()+' 字节真实 G-code · '+r.host));
}
function renderStatus(data){let oldRun=state?.run_id,oldRevision=state?.gcode_revision;state=data;responded=Date.now();$('objects').textContent=data.objects+' 个对象';
 if(oldRun!==undefined&&oldRun!==data.run_id){clearResult();pendingRun=null;importMessage='';error('');}else if(oldRevision!==undefined&&oldRevision!==data.gcode_revision){clearResult();}
 let labels={idle:'等待切片',running:'正在原生切片',captured:'G-code 已捕获，等待宿主完成',complete:'本次切片完成',error:'本次切片失败',cancelled:'本次切片已取消'};$('status').textContent='任务 '+data.run_id+' · '+(data.pause?'已暂停':labels[data.status]||data.status);
 const imp=data.import_state||{id:0,status:'idle'}, importKey=imp.id+':'+imp.status;
 if(importKey!==lastImport){lastImport=importKey;if(imp.status==='complete'){pendingRun=data.run_id;pendingLabel='模型已导入，请点击切片当前盘';clearResult();importMessage='';error('');}else if(imp.status==='cancelled'){importMessage='已取消导入，现有模型不变';}else if(imp.status==='error'){importMessage='模型导入失败';error(imp.error||importMessage);}else if(['open','queued'].includes(imp.status)){importMessage='正在选择或导入模型…';}}
 if(pendingRun===data.run_id&&data.debug_notice?.includes('等待宿主切片超时')){pendingRun=null;error(data.debug_notice);}
 let busy=['running','captured'].includes(data.status)||['open','queued'].includes(imp.status);
 for(const id of ['slice','cube','import','debug','initialLayer'])$(id).disabled=busy;
 if(data.status==='error'||data.status==='cancelled'){if(loaded||loading)clearResult();error(data.error||labels[data.status]);pendingRun=null;}
 if(data.status==='complete'&&data.preview_error){if(loaded||loading)clearResult();error(data.preview_error);}
 if(pendingRun===data.run_id){state={...data,records:[],captures:[]};$('status').textContent=pendingLabel||'等待新的切片任务，请检查宿主提示';}
 const pauseKey=data.pause ? data.run_id+':'+data.pause.checkpoint : '';
 const finalReady=!data.pause||data.pause.step==='psGCodePostProcess';
 if(pauseKey && pauseKey!==lastPause && data.pause.page_id===pageId){selected=data.pause.step;setPanel(finalReady?'gcode':'stage');}
 lastPause=pauseKey;
 $('gcodeView').disabled=!finalReady;
 const counts=new Map();
 for(const row of state.records)counts.set(row.key,(counts.get(row.key)||0)+1);
 const total = data.stages.length;
 $('arrived').textContent = counts.size + ' / ' + total;
 $('jobProgress').max = total;
 $('jobProgress').value = counts.size;
 const key=JSON.stringify([selected,busy,[...counts]]);
 if(stagesKey!==key){
  stagesKey=key;$('stages').replaceChildren();
  data.stages.forEach(([step,label],i)=>{
   const row=document.createElement('div');row.className='stage-breakpoint';
   const count=counts.get(step)||0,b=document.createElement('button');
   b.className='stage'+(count?' done':'')+(selected===step?' active':'');
   {
    const toggle=document.createElement('input');toggle.type='checkbox';toggle.checked=breakpoints.has(step);toggle.disabled=busy;
    toggle.setAttribute('aria-label','在'+label+'暂停');
    toggle.onchange=()=>{if(toggle.checked){breakpoints.add(step);$('debug').checked=true;}else breakpoints.delete(step);};
    row.append(toggle);
   }
   const dot=textNode('span',count?'✓':String(i+1));dot.className='dot';
   const name=document.createElement('span');name.append(textNode('span',label));const code=textNode('span',step);code.className='key';name.append(code);
   const times=textNode('span',count?count+' 次':'');times.className='times';b.append(dot,name,times);
   b.onclick=()=>{selected=step;setPanel(step==='psGCodePostProcess'&&finalReady?'gcode':'stage');renderStatus(state);};
   row.append(b);$('stages').append(row);
  });
  details();
 }
 inspector.update({...state,captures:state.captures||[]},selected);
 if(importMessage&&!['running','captured'].includes(data.status))$('status').textContent=importMessage;
 const identity = data.run_id + ':' + data.gcode_revision + ':' + data.gcode_bytes;
 if (panel === 'gcode' && (data.status === 'complete' || data.pause?.step === 'psGCodePostProcess') &&
     data.gcode_bytes && loaded !== identity && !loading && pendingRun !== data.run_id) {
  if (!viewer) {
   loaded = identity;
   previewFailure = '当前 WebView 不支持 WebGL，仍可查看阶段记录';
  } else {
   viewer.begin();
   loading = {run:data.run_id, revision:data.gcode_revision, size:data.gcode_bytes, identity, offset:0,
              decoder:new TextDecoder(), parser:createGcodeParser(1000000,{onSegment:segment=>viewer.append(segment)})};
   post({cmd:'gcode_chunk', run_id:data.run_id, revision:data.gcode_revision, offset:0});
  }
 }
 renderPreviewStatus(data, counts.size, total);
}
function failPreview(message, identity) {
 loaded = identity;
 loading = null;
 viewer?.clear();
 previewFailure = message;
 showPreviewStatus(message);
}
function chunk(data) {
 if (!loading || data.run_id !== loading.run || data.revision !== loading.revision || data.offset !== loading.offset) return;
 const current = loading;
 try {
  const bytes = Uint8Array.from(atob(data.data), c => c.charCodeAt(0));
  current.parser.feed(current.decoder.decode(bytes, {stream:!data.eof}));
  current.offset = data.next_offset;
  if (!data.eof) {
   const pct = Math.min(99, Math.floor(100 * current.offset / current.size));
   showPreviewStatus('正在读取 G-code · ' + pct + '%', pct);
   post({cmd:'gcode_chunk', run_id:current.run, revision:current.revision, offset:current.offset});
   return;
  }
  const metadata = current.parser.finish();
  viewer.finish(metadata);
  loaded = current.identity;
  loading = null;
  $('layer').max = String(metadata.layers.length - 1);
  $('layer').value = '0';
  $('seek').value = '1000';
  $('placeholder').style.display = 'none';
  $('play').disabled = $('top').disabled = $('seek').disabled = false;
  renderViewer(true);
  $('tools').textContent = metadata.tools.map(t => 'T' + t).join(' / ');
 } catch (e) {
  failPreview('原生切片完成，插件预览不可用 · ' + e.message, current.identity);
 }
}
for(const id of ['import','cube','slice'])$(id).onclick=()=>{
 error('');importMessage='';
 if(id==='slice'||id==='cube'){
  pendingRun=state?.run_id;pendingLabel=id==='slice'?'已请求切片，等待宿主启动…':'方块已加入，请点击切片当前盘';
  clearResult();$('status').textContent=pendingLabel;
 }
 if(id==='slice'){
  selected='posSlice';setPanel('stage');
  post({cmd:id,breakpoints:$('debug').checked?[...breakpoints]:[],layer:Math.max(0,(Math.trunc(Number($('initialLayer').value))||1)-1)});
 }else post({cmd:id});
};
function renderViewer(fit=false){
 $('allLayers').setAttribute('aria-pressed',String(viewMode==='all'));
 $('singleLayer').setAttribute('aria-pressed',String(viewMode==='single'));
 const data=viewer?.data;
 $('layer').disabled=!data||viewMode!=='single';
 if(!data)return;
 const layer=Number($('layer').value),range=selectGcodeRange(data,viewMode,layer,Number($('seek').value));
 if(viewMode==='single')viewer.center[2]=data.layers[layer].z;
 viewer.setRange({...range,showTravel:$('travel').checked},!fit);
 if(fit)viewer.fit({top:viewMode==='single',z:data.layers[layer].z,bounds:viewMode==='single'?data.layers[layer].bounds:undefined});
 $('fit').textContent=viewMode==='single'?'适应当前层':'适应模型';
 $('progress').textContent=(range.end-range.begin).toLocaleString()+' / '+(range.fullEnd-range.begin).toLocaleString()+' 段';
 $('layerText').textContent=viewMode==='all'?'全部 '+data.layers.length+' 层':(layer+1)+' / '+data.layers.length+' · Z '+data.layers[layer].z.toFixed(2)+' mm';
 $('metrics').textContent='完整路径 '+data.total_segments.toLocaleString()+' 段 · '+data.layers.length+' 层 · '+(viewMode==='all'?'所有层':'单层 '+(layer+1))+' · 不抽样';
}
for(const [id,mode] of [['allLayers','all'],['singleLayer','single']])$(id).onclick=()=>{stop();viewMode=mode;$('seek').value='1000';renderViewer(true);};
$('fit').onclick=()=>renderViewer(true);
$('top').onclick=()=>{if(viewer?.data)viewer.fit({top:true,z:viewMode==='single'?viewer.data.layers[Number($('layer').value)].z:undefined,bounds:viewMode==='single'?viewer.data.layers[Number($('layer').value)].bounds:undefined});};
for(const id of ['layer','seek','travel'])$(id).oninput=()=>{stop();renderViewer();};
$('play').onclick=()=>{if(!viewer?.data)return;if(playing){stop();return;}if(Number($('seek').value)>=1000)$('seek').value='0';playing=true;$('play').textContent='暂停';lastFrame=performance.now();requestAnimationFrame(animate);};
function animate(t){if(!playing)return;let speed=Math.max(1,1000/30);$('seek').value=String(Math.min(1000,Number($('seek').value)+(t-lastFrame)/1000*speed));lastFrame=t;renderViewer();if(Number($('seek').value)>=1000)stop();else requestAnimationFrame(animate);}
function connect(attempt){
 if(!window.orca){if(attempt>0)setTimeout(()=>connect(attempt-1),50);else error('页面消息桥未就绪，请检查 Pages 能力是否启用');return;}
 window.orca.onMessage(data=>{
  if(!data)return;
  if(['stage_chunk','edit_layer','capture_layer','resume','finish'].includes(data.cmd)){
   inspector.message(data);
   if(data.ok===false&&data.cmd!=='stage_chunk')error(data.error||'阶段操作失败');
   return;
  }
  if(data.ok===false){
   if(data.cmd==='gcode_chunk'){
    if(!loading||data.run_id!==loading.run||data.revision!==loading.revision||data.offset!==loading.offset)return;
    failPreview(data.error || '原生切片完成，插件预览不可用', loading.identity);
    return;
   }else pendingRun=null;
   error(data.error||'宿主调用失败');return;
  }
  if(data.cmd==='status')renderStatus(data);
  if(data.cmd==='gcode_chunk')chunk(data);
 });
 post({cmd:'status'});
 setInterval(()=>{post({cmd:'status'});if(Date.now()-responded>10000)$('status').textContent='宿主尚未回复，请检查插件是否启用';},750);
 window.addEventListener('pagehide',()=>post({cmd:'detach'}));
}
connect(100);
})();
</script></body></html>'''
