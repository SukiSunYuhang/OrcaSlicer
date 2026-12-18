# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "BJD 生成器"
# description = "设计球关节娃娃的头部和身体，调色并试装，保存 STL 和 3MF 或加入当前项目。"
# author = "BJD Generator contributors"
# version = "1.6.0"
# ///

import base64
from datetime import datetime
import math
from pathlib import Path
import re
import struct
import threading
from typing import NamedTuple
from zipfile import ZipFile, ZIP_DEFLATED

import orca


# The WebView sends little-endian Float32 XYZ and Uint32 triangle triples.
# A triple is 12 bytes, exactly 16 Base64 characters with no padding.
_MAX_BASE64 = 16 * 1024 * 1024
_PROJECT = "BJD.3mf"
_FACET = struct.Struct("<12fH")


class _Mesh(NamedTuple):
    name: str
    color: str
    vertices: list[tuple[float, float, float]]
    indices: bytes
    width: float
    depth: float


def _decode_parts(parts):
    if not isinstance(parts, list) or not 1 <= len(parts) <= 32:
        raise ValueError("请选择 1 至 32 个零件")
    remaining = _MAX_BASE64
    meshes = []
    for part in parts:
        name = part.get("name") if isinstance(part, dict) else None
        if not isinstance(name, str) or not re.fullmatch(r"[\w ()（）+·-]{1,40}", name) or not name.strip():
            raise ValueError("零件名称无效")

        color = part.get("color")
        if not isinstance(color, str) or not re.fullmatch(r"#[0-9A-Fa-f]{6}", color):
            raise ValueError(f"{name} 的颜色应为六位十六进制色值")

        buffers = []
        for field in ("positions", "indices"):
            encoded = part.get(field)
            if not isinstance(encoded, str) or len(encoded) < 64 or len(encoded) % 16:
                raise ValueError(f"{name} 的网格数据不完整")
            remaining -= len(encoded)
            if remaining < 0:
                raise ValueError("网格超过 12 MiB，请分批导出")
            raw = base64.b64decode(encoded, validate=True)
            if len(raw) % 12:
                raise ValueError(f"{name} 的网格编码无效")
            buffers.append(raw)

        positions, indices = buffers
        points = list(struct.iter_unpack("<3f", positions))
        if any(not -1000 <= coord <= 1000 for point in points for coord in point):
            raise ValueError(f"{name} 的坐标超出范围")
        if any(i >= len(points) for (i,) in struct.iter_unpack("<I", indices)):
            raise ValueError(f"{name} 含无效顶点索引")

        xs, ys, zs = zip(*points)
        x0, y0, z0 = min(xs), min(ys), min(zs)
        width, depth = max(xs) - x0, max(ys) - y0
        cx, cy = x0 + width / 2, y0 + depth / 2
        vertices = [(x - cx, y - cy, z - z0) for x, y, z in points]
        meshes.append(_Mesh(name, color.upper(), vertices, indices, width, depth))
    return meshes


def _stl(mesh):
    count = len(mesh.indices) // 12
    out = bytearray(84 + _FACET.size * count)
    struct.pack_into("<80sI", out, 0, b"BJD", count)
    offset = 84
    for i, j, k in struct.iter_unpack("<3I", mesh.indices):
        a, b, c = mesh.vertices[i], mesh.vertices[j], mesh.vertices[k]
        ux, uy, uz = b[0] - a[0], b[1] - a[1], b[2] - a[2]
        vx, vy, vz = c[0] - a[0], c[1] - a[1], c[2] - a[2]
        nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
        length = math.hypot(nx, ny, nz)
        if not length:
            raise ValueError(f"{mesh.name} 含退化三角形")
        _FACET.pack_into(out, offset, nx / length, ny / length, nz / length, *a, *b, *c, 0)
        offset += _FACET.size
    return out


def _layout(meshes):
    # Start either with the longest pieces (feet) or with bulky pieces
    # that are hard to fit into a narrow gap. Keep print orientations fixed.
    sizes = [(i, m.width, m.depth) for i, m in enumerate(meshes)]
    longest = _pack(sorted(sizes, key=lambda m: -max(m[1], m[2])))
    broadest = _pack(sorted(sizes, key=lambda m: -m[1] * m[2] * min(m[1], m[2])))

    def footprint(layout):
        return max(layout[1]), math.prod(layout[1])

    best = min(longest, broadest, key=footprint)
    # Splayed ears can push a third-scale set into the brim allowance
    # on a 270 mm bed. Try more orders only for the larger footprints.
    if max(best[1]) <= 250:
        return best

    candidates = [
        best,
        _pack(sorted(sizes, key=lambda m: -min(m[1], m[2]))),
        _pack(sorted(sizes, key=lambda m: -m[1])),
    ]
    # Search from the other axis as well. Transpose the final centres
    # back so the printed parts keep their original orientation.
    swapped = [(i, d, w) for i, w, d in sizes]
    for priority in (lambda m: m[1] * m[2], lambda m: m[1], lambda m: m[1] + m[2]):
        centers, (depth, width) = _pack(sorted(swapped, key=priority, reverse=True))
        candidates.append(({i: (x, y) for i, (y, x) in centers.items()}, (width, depth)))
    # The last two loose ears need small gaps between the larger parts.
    # Retain more intermediate placements only for crowded plates.
    if min(max(size) for _, size in candidates) > 250:
        for priority in (lambda m: min(m[1], m[2]), lambda m: m[2]):
            candidates.append(_pack(sorted(sizes, key=priority, reverse=True), keep=112))
    return min(candidates, key=footprint)


def _pack(ordered, keep=28):
    # A 9 mm gap still allowed adjacent grid supports to intersect around
    # the wrists. Leave room for both supports and first-layer adhesion.
    gap = 11
    # Keep a few alternative bottom-left placements so longer parts can
    # fit beside the torso. Never rearrange the user's other plate objects.
    layouts = [([], {}, 0, 0)]
    for idx, w, d in ordered:
        seen = set()
        choices = []
        for boxes, centers, width, depth in layouts:
            for x in [0] + [right + gap for _, right, _, _ in boxes]:
                # Visit near edges in order. Stop at the first gap deep enough
                # for this part, including clearance on both sides.
                y = 0
                for left, right, near, back in boxes:
                    if y + d + gap <= near:
                        break
                    if x < right + gap and x + w + gap > left:
                        y = max(y, back + gap)
                new_width, new_depth = max(width, x + w), max(depth, y + d)
                key = (x, y, new_width, new_depth)
                if key in seen:
                    continue
                seen.add(key)
                # Favour a short longest edge without growing the other axis unchecked.
                cost = max(new_width, new_depth) + min(new_width, new_depth) / 4
                score = (cost, new_width * new_depth, y, x)
                # Some 3MF readers keep absolute XY. Inset the layout from
                # the origin to clear the bed boundary and leave a brim.
                center = (gap + x + w / 2, gap + y + d / 2)
                placed = sorted(boxes + [(x, x + w, y, y + d)], key=lambda box: box[2])
                candidate = (placed, {**centers, idx: center}, new_width, new_depth)
                choices.append((score, candidate))
        choices.sort(key=lambda item: item[0])
        layouts = [layout for _, layout in choices[:keep]]
    _, centers, width, depth = layouts[0]
    return centers, (width, depth)


_CONTENT_TYPES = """<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
<Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/>
</Types>"""
_RELATIONSHIPS = """<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
<Relationship Target="/3D/3dmodel.model" Id="rel-1" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>
</Relationships>"""


def _write_3mf(path, meshes):
    centers, footprint = _layout(meshes)
    with ZipFile(path, "x", ZIP_DEFLATED, compresslevel=2) as archive:
        archive.writestr("[Content_Types].xml", _CONTENT_TYPES)
        archive.writestr("_rels/.rels", _RELATIONSHIPS)
        with archive.open("3D/3dmodel.model", "w") as xml:
            xml.write(b'<model unit="millimeter" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02"><resources>')
            # One core material group carries the preview colours. Keep object
            # IDs and the build layout independent of the selected palette.
            group = len(meshes) + 1
            colors = list(dict.fromkeys(mesh.color for mesh in meshes))
            xml.write(f'<basematerials id="{group}">'.encode())
            for color in colors:
                xml.write(f'<base name="BJD {color}" displaycolor="{color}"/>'.encode())
            xml.write(b"</basematerials>")
            for i, mesh in enumerate(meshes, 1):
                material = colors.index(mesh.color)
                xml.write(f'<object id="{i}" type="model" name="{mesh.name}" pid="{group}" pindex="{material}"><mesh><vertices>'.encode())
                xml.write(b"".join(b'<vertex x="%.9g" y="%.9g" z="%.9g"/>\n' % p for p in mesh.vertices))
                xml.write(b"</vertices><triangles>")
                xml.write(b"".join(b'<triangle v1="%d" v2="%d" v3="%d"/>\n' % t for t in struct.iter_unpack("<3I", mesh.indices)))
                xml.write(b"</triangles></mesh></object>")
            xml.write(b"</resources><build>")
            for i in range(len(meshes)):
                x, y = centers[i]
                xml.write(f'<item objectid="{i + 1}" transform="1 0 0 0 1 0 0 0 1 {x:.6f} {y:.6f} 0"/>'.encode())
            xml.write(b"</build></model>")
    return footprint


def _save(parts):
    meshes = _decode_parts(parts)
    folder = Path(orca.host.plugin.storage()) / datetime.now().strftime("BJD-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    files = []
    try:
        for i, mesh in enumerate(meshes, 1):
            filename = f"{i:02d}-{mesh.name}.stl"
            files.append(filename)
            (folder / filename).write_bytes(_stl(mesh))
        footprint = _write_3mf(folder / _PROJECT, meshes)
    except Exception:
        for filename in files + [_PROJECT]:
            (folder / filename).unlink(missing_ok=True)
        folder.rmdir()
        raise
    return folder, files, footprint


def _import_project(path):
    call = orca.host.tools.call
    result = call("project_import", {"paths": [str(path)]})
    # Long imports return a job ID. Wait on that job instead of re-importing.
    while result.get("status") in ("running", "working", "input_required"):
        result = call("app_wait", {"for": "job", "job": result["job"], "timeout_s": 30})
    return result["imported_count"]


class BjdPage(orca.pages.PagesPluginCapabilityBase):
    def __init__(self):
        super().__init__()
        self._busy = threading.Lock()

    def get_name(self):
        return "BJD 生成器"

    def get_ui(self):
        return HTML

    def on_message(self, data):
        cmd = data.get("cmd") if isinstance(data, dict) else None
        if cmd not in ("save", "import"):
            self.post_message({"ok": False, "error": "未知的导出命令"})
            return
        if not self._busy.acquire(blocking=False):
            self.post_message({"cmd": cmd, "ok": False, "error": "正在导出，请稍候"})
            return
        try:
            # Page callbacks run on the UI thread, where tools.call is forbidden.
            self.post_message({"cmd": cmd, "accepted": True})
            threading.Thread(target=self._export, args=(cmd, data.get("parts")), daemon=False).start()
        except (RuntimeError, OSError) as exc:
            self._busy.release()
            self.post_message({"cmd": cmd, "ok": False, "error": str(exc)})

    def _export(self, cmd, parts):
        reply = {"cmd": cmd, "ok": False}
        try:
            folder, files, footprint = _save(parts)
            reply.update(folder=str(folder), files=files, project=_PROJECT, footprint=footprint)
            imported = _import_project(folder / _PROJECT) if cmd == "import" else 0
            reply.update(ok=True, imported=imported)
        except (ValueError, OSError, RuntimeError) as exc:
            reply["error"] = str(exc)
        finally:
            self._busy.release()
        self.post_message(reply)


@orca.plugin
class BjdGenerator(orca.base):
    def register_capabilities(self):
        orca.request_permissions(threading=True, tools=True)
        orca.register_capability(BjdPage)


HTML = r"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>BJD 生成器</title>
<style>
:root {
    --bg:#fff; --ink:#203534; --faint:#657975; --line:#dde6e4; --pad:#f0f5f4;
    --accent:#087b73; --active:#def3ef; --track:#dce8e6; --warn:#935813;
    --panel:clamp(336px,30vw,418px); --gutter:clamp(16px,1.7vw,26px);
}
:root[data-orca-theme="dark"] {
    color-scheme:dark; --bg:#1f2a2b; --ink:#ebf3f2; --faint:#a9bfbd; --line:#3b4b4a;
    --pad:#293737; --accent:#61d5c5; --active:#224744; --track:#415654; --warn:#ffc678;
}
* { box-sizing:border-box }
body {
    margin:0; height:100vh; display:grid; grid-template-rows:60px 1fr;
    color:var(--ink); background:var(--bg); user-select:none;
    font:14px/1.5 system-ui,"PingFang SC","Microsoft YaHei",sans-serif;
}
button,input,select { font:inherit; color:inherit }
button,select { cursor:pointer }
button {
    display:inline-flex; justify-content:center; align-items:center; gap:7px; white-space:nowrap;
    border:1px solid var(--line); background:var(--bg); border-radius:8px; padding:0 12px;
    height:36px; font-weight:550; transition:background .12s;
}
button:hover { background:var(--pad); color:var(--accent) }
:focus-visible { outline:2px solid var(--accent); outline-offset:2px }
button:disabled { cursor:wait; opacity:.56 }
svg { width:18px; height:18px; flex-shrink:0; stroke:currentColor; fill:none; stroke-width:1.65; stroke-linejoin:round; stroke-linecap:round }
header, .row, .bar, h1, h2 { display:flex; align-items:center }
h1,h2,p { margin:0 }
.row { justify-content:space-between; gap:10px }
header { padding:0 var(--gutter); border-bottom:1px solid var(--line); gap:34px }
h1 { font-size:17px; font-weight:650; letter-spacing:.4px; gap:10px }
h1 svg { border-radius:9px; color:white; background:#087b73; padding:5px; width:32px; height:32px }
.bar { gap:3px; background:var(--pad); padding:3px; border-radius:9px }
.bar button { flex:1; border:0; color:var(--faint); background:none; border-radius:6px; height:30px }
.bar button:hover { color:var(--ink) }
.bar [aria-pressed=true] { color:var(--accent); background:var(--bg); box-shadow:0 1px 4px #183d3618 }
#modes button { min-width:84px }
#compat { margin-left:auto; color:var(--faint); font-size:12px; text-align:right }
#compat.warning { color:var(--warn) }
main { display:grid; min-height:0; grid-template-columns:minmax(0,1fr) var(--panel) }
.stage {
    position:relative; overflow:hidden; color:#24413e;
    background:radial-gradient(ellipse at 46% 38%,#f3f7f6 0%,#e5eeed 52%,#d5e2e1 100%);
}
:root[data-orca-theme="dark"] .stage { background:radial-gradient(ellipse at 46% 38%,#46585a,#273639); color:#e0edec }
canvas { position:absolute; inset:0; width:100%; height:100%; display:block; cursor:grab }
canvas:active { cursor:grabbing }
.stage-top,.stage-bottom {
    position:absolute; left:20px; right:20px; display:flex; align-items:center; gap:10px;
    justify-content:space-between; pointer-events:none;
}
.stage-top { top:18px }
.stage-bottom { bottom:18px; align-items:flex-end }
.stage button,.stage .bar { pointer-events:auto }
.stage .bar, #explode, .zoom {
    border-radius:10px; background:var(--bg); border:1px solid #70928b30; box-shadow:0 2px 8px #1f37320a;
    color:var(--ink);
}
.stage .bar button { padding:0 12px; color:var(--ink); height:29px; font-size:13px; font-weight:500 }
.stage .bar button:hover,.zoom button:hover { background:var(--pad) }
.stage .bar button[aria-pressed=true],#explode[aria-pressed=true] { background:var(--active); color:var(--accent) }
#explode { font-size:13px; height:37px }
.zoom { display:flex; padding:3px }
.zoom button { border:0; width:31px; height:30px; padding:0 }
.dims { font-size:12px; font-variant-numeric:tabular-nums; line-height:1.75 }
.dims strong { display:block; font-size:14px; font-weight:600 }
.controls { align-self:center; font-size:12px; opacity:.78 }
.cropped ~ .stage-bottom .controls { display:none }
.cropped ~ .stage-bottom .dims { color:var(--ink); background:var(--bg); padding:6px 11px; border-radius:9px; opacity:.94 }
aside { display:flex; flex-direction:column; min-height:0; border-left:1px solid var(--line) }
.settings { flex:1; min-height:0; overflow-y:auto; padding:18px var(--gutter) 12px }
h2 { font-size:16px; font-weight:650; gap:8px }
.text { border:none; color:var(--faint); height:27px; font-size:12px; padding:0 5px; gap:4px; font-weight:450 }
.text svg { width:15px; height:15px }
#paletteToggle { height:30px; padding:0 9px; font-size:13px; gap:6px; margin-left:auto }
#paletteToggle[aria-expanded=true] { border-color:var(--accent); color:var(--accent); background:var(--active) }
.chip {
    display:inline-block; flex:none; width:17px; height:17px; border-radius:50%;
    box-shadow:inset 0 0 0 1px #25383530, 0 1px 2px #0001;
}
#palette { margin-top:14px }
#scope { height:36px }
#scope label { display:flex; align-items:center; gap:7px; cursor:pointer }
#syncColors { accent-color:var(--accent); width:16px; height:16px; margin:0 }
#scopeText { font-size:12px; color:var(--faint) }
#targets button { padding:0 11px; font-size:13px }
#swatches {
    display:grid; grid-template-columns:repeat(3,minmax(0,1fr)); gap:8px;
    margin:14px 0 18px;
}
#swatches button { justify-content:flex-start; height:47px; font-size:13px; padding:0 6%; font-weight:500 }
#swatches .chip { height:27px; width:27px }
#swatches [aria-pressed=true] { border-color:var(--accent); color:var(--accent); background:var(--active); font-weight:650 }
#colorRow { display:flex; gap:8px; align-items:center; border-top:1px solid var(--line); padding-top:16px; margin-bottom:8px }
#colorRow label { font-size:12px; color:var(--faint) }
#picker {
    appearance:none; -webkit-appearance:none; height:34px; width:43px; border:0; border-radius:7px;
    padding:0; background:none; cursor:pointer; overflow:hidden;
}
#picker::-webkit-color-swatch-wrapper { padding:0 }
#picker::-webkit-color-swatch { border:1px solid #213d3c36; border-radius:7px }
#hex {
    width:94px; height:33px; padding:0 8px; letter-spacing:.3px; font:14px ui-monospace,monospace;
    border-radius:7px; border:1px solid var(--line); background:var(--bg); user-select:text;
}
#hex[aria-invalid=true] { border-color:var(--warn) }
#hexError { color:var(--warn) }
#recall { margin-left:auto; padding:0 2px; color:var(--accent) }
#channels .param { grid-template-columns:35px minmax(0,1fr) 52px; min-height:40px }
#channels input[type=range] { height:7px; box-shadow:inset 0 0 0 1px #213d3c17 }
#channels input[type=range]::-webkit-slider-thumb { height:16px; width:16px; border:2px solid var(--bg); background:var(--accent); box-shadow:0 0 0 1px var(--accent) }
#colorHint { margin-top:10px }
#sizes { display:flex; gap:8px; margin:13px 0 18px }
#sizes button { flex:1; height:42px; gap:7px; padding:0 5px }
#sizes small { color:var(--faint); font-size:12px; font-weight:400 }
#sizes [aria-pressed=true] { color:var(--accent); border-color:var(--accent); background:var(--active) }
#sizes [aria-pressed=true] small { color:inherit }
#groups { display:flex; gap:8px; border-bottom:1px solid var(--line); margin-bottom:19px }
#groups button { flex:1; position:relative; padding:0; border:0; height:40px; color:var(--faint); border-radius:0; font-weight:500 }
#groups [aria-pressed=true] { font-weight:650; color:var(--accent) }
#groups [aria-pressed=true]::after {
    content:""; position:absolute; bottom:-1px; height:3px; background:var(--accent); width:70%; border-radius:4px;
}
#presets { margin-bottom:17px }
#connectors,#phases,#mounts { margin-bottom:10px }
#phases button { padding:0 2px; font-size:13px }
#presets button { padding:0 3px; font-size:13px }
#presets.ears button { height:78px; flex-direction:column; gap:4px }
#presets.ears svg { width:38px; height:36px; stroke-width:1.65 }
#presets.ears [aria-pressed=true] path:first-child { fill:var(--active) }
.faceEdit #presets.ears button { height:60px; gap:2px }
.faceEdit #presets.ears svg { width:30px; height:29px }
#mounts + .handLabel { font-size:13px }
#mounts + .handLabel button { padding-left:0 }
.handLabel { margin-bottom:7px; font-weight:600 }
.handLabel button { color:var(--accent); padding-right:0 }
.handChoices { display:grid; grid-template-columns:repeat(5,minmax(0,1fr)); gap:6px; margin-bottom:15px }
.handChoices button { height:76px; flex-direction:column; gap:5px; font-size:12px; padding:0 }
.handChoices svg { width:31px; height:37px; stroke-width:1.5 }
#rightHand svg { transform:scaleX(-1) }
.handChoices [aria-pressed=true] { border-color:var(--accent); color:var(--accent); background:var(--active) }
@media (max-height:760px) {
    .handChoices { margin-bottom:7px }
    .handChoices button { height:58px; gap:2px }
    .handChoices svg { width:24px; height:28px }
}
.param { display:grid; grid-template-columns:68px minmax(0,1fr) 71px; align-items:center; gap:10px; min-height:45px }
.param label { font-size:13px }
input[type=range] {
    appearance:none; -webkit-appearance:none; width:100%; cursor:pointer; height:4px; border-radius:3px;
    margin:0; background:linear-gradient(90deg,var(--accent) var(--value),var(--track) var(--value));
}
input[type=range]::-webkit-slider-thumb {
    -webkit-appearance:none; width:14px; height:14px; background:var(--bg); border-radius:50%;
    border:2px solid var(--accent); box-shadow:0 1px 3px #2a584c38;
}
input[type=range]::-moz-range-thumb { width:11px; height:11px; background:var(--bg); border-radius:50%; border:2px solid var(--accent) }
.amount {
    display:flex; align-items:center; gap:3px; border:1px solid var(--line); padding:4px 7px 4px 3px;
    color:var(--faint); font-size:12px; height:30px; border-radius:6px;
}
.amount:focus-within { border-color:var(--accent) }
.amount input { width:100%; padding:0; color:var(--ink); text-align:right; font-size:13px; border:0; background:none; outline:none; appearance:textfield }
.amount input::-webkit-inner-spin-button,.amount input::-webkit-outer-spin-button { -webkit-appearance:none; margin:0 }
.hint { font-size:12px; color:var(--faint); line-height:1.75 }
#hint { margin-top:12px }
#reading { display:block; color:var(--accent); font-weight:600; font-variant-numeric:tabular-nums }
.export { padding:16px var(--gutter) 18px; border-top:1px solid var(--line) }
.export label { font-size:13px; font-weight:600 }
#inspect { color:var(--accent); padding:0 }
select { background:var(--bg); border:1px solid var(--line); border-radius:6px; padding:5px 9px; width:48%; font-size:13px }
.export p { margin:8px 0 11px }
.export #layHead { display:flex; align-items:center; gap:7px; font-weight:400; margin-top:9px; cursor:pointer }
#flat { margin:0; width:15px; height:15px; accent-color:var(--accent); cursor:pointer }
.actions { display:grid; grid-template-columns:1fr 1.3fr; gap:10px }
.actions button { height:40px }
.primary { background:#087b73; color:white; border-color:transparent }
.primary:hover { background:#076b64; color:white }
#notice {
    position:absolute; left:50%; bottom:82px; transform:translateX(-50%); background:var(--bg); color:var(--ink);
    width:min(92%,510px); border-radius:12px; border:1px solid var(--line); padding:12px 16px;
    box-shadow:0 5px 24px #1a373117; font-size:13px;
}
#notice.bad { color:var(--warn) }
#path { display:block; width:100%; font-size:12px; word-break:break-all; color:var(--faint); user-select:text; margin-top:4px }
[hidden] { display:none!important }
@media (min-width:700px) and (max-height:925px) {
    .faceEdit #groups { margin-bottom:10px }
    .faceEdit #presets { margin-bottom:8px }
    .faceEdit .handLabel { margin-bottom:2px }
    .faceEdit .param { min-height:clamp(33px,calc(10vh - 45px),45px) }
    .faceEdit #hint { margin-top:6px; line-height:1.5 }
}
@media (min-width:700px) and (max-height:799px) {
    .faceEdit #sizes { margin:6px 0 5px }
    .faceEdit #sizes button,.faceEdit #groups button { height:34px }
    .faceEdit #groups { margin-bottom:4px }
    .faceEdit #hint { margin-top:3px }
    .faceEdit #presets { margin-bottom:4px }
    .faceEdit #presets.ears button { height:52px }
    .faceEdit #mounts { margin-bottom:3px }
}
@media (max-width:1080px) { .controls { display:none } }
@media (max-width:950px) {
    header { gap:16px } #compat { max-width:200px } #modes button { min-width:64px; padding:0 7px }
    .stage-top,.stage-bottom { left:10px; right:10px } .stage .bar button { padding:0 8px }
}
@media (max-height:745px) {
    body { grid-template-rows:49px 1fr } .settings { padding-top:10px } #sizes { margin:8px 0 }
    .param { min-height:38px } #groups { margin-bottom:10px } #presets { margin-bottom:8px }
    .export { padding-top:10px; padding-bottom:10px } .export p { margin:6px 0 8px }
}
@media (max-height:760px) {
    #palette { margin-top:8px } #swatches { margin:8px 0 11px; gap:5px }
    #swatches button { height:38px } #swatches .chip { height:23px; width:23px }
    #colorRow { padding-top:10px; margin-bottom:3px }
    #channels .param { min-height:33px } #colorHint { margin-top:6px }
}
@media (max-height:650px) {
    .settings { padding-top:7px } .param { min-height:35px } #hint { margin-top:6px }
    #connectors,#phases,.handLabel { margin-bottom:5px }
    #swatches button { height:34px } #colorHint { margin-top:3px }
    #sizes button { height:34px } #groups button { height:34px }
    .export { padding-top:8px; padding-bottom:8px } .export .hint { line-height:1.45 }
}
@media (max-width:782px) { #compat { display:none } }
@media (max-width:699px) {
    body { display:block; overflow:auto } header { height:55px; justify-content:space-between }
    #compat { display:none } main { display:block } .stage { height:55vh; min-height:350px }
    aside { border:0 } .settings { overflow:visible } #modes button { padding:0 7px }
    .dims strong { font-size:12px } .dims { font-size:11px }
}
@media (max-width:498px) {
    h1 { font-size:15px; gap:6px } h1 svg { display:none }
    #modes button { min-width:52px; padding:0 5px } #modes svg { display:none }
    .stage .bar button { padding:0 6px } #explode { padding:0 8px }
}
@media (max-width:380px) {
    #groups { gap:4px } #groups button { font-size:13px }
    #swatches button { gap:5px; font-size:12px } #swatches .chip { width:21px; height:21px }
    #paletteToggle { padding:0 6px } #colorRow { gap:5px }
    .stage-bottom { gap:4px } .cropped ~ .stage-bottom .dims { padding:4px 6px }
    #picker { width:32px } #hex { width:85px }
}
</style>
</head>
<body>
<header>
    <h1><svg viewBox="0 0 24 24"><path d="M12 2 22 7.5v9L12 22 2 16.5v-9L12 2ZM2 7.5l10 5.6 10-5.6M12 13v9M7 5l10 5.6"/><circle cx="12" cy="13" r="2.2" fill="#087b73"/></svg>BJD 生成器</h1>
    <div class="bar" id="modes" aria-label="模型">
        <button data-mode="head"><svg viewBox="0 0 24 24"><path d="M5 11C4 4 8 2 12 2s8 2 7 9c2-1 2 4-.5 4-1 4-5 7-6.5 7s-5.5-3-6.5-7C3 15 3 10 5 11Z M8 12h1m6 0h1m-5 5h2"/></svg>头部</button>
        <button data-mode="body"><svg viewBox="0 0 24 24"><path d="M9 2v3L3 8l1 4 3-1 1 6-1 5h10l-1-5 1-6 3 1 1-4-6-3V2M8 17h8M9 5l3 3 3-3"/></svg>身体</button>
        <button data-mode="fit"><svg viewBox="0 0 24 24"><circle cx="12" cy="4" r="2.2"/><path d="M4 8l8 2 8-2m-8 2v5m-5 7 5-7 5 7"/></svg>试装</button>
    </div>
    <span id="compat"></span>
</header>
<main>
    <section class="stage" aria-label="模型预览">
        <canvas id="preview" aria-label="旋转、缩放和移动模型的三维预览"></canvas>
        <div class="stage-top">
            <div class="bar" id="views">
                <button data-view="front">正面</button><button data-view="side">侧面</button>
                <button data-view="back">背面</button><button data-view="iso">斜视</button>
            </div>
            <button id="explode" aria-pressed="false"><svg viewBox="0 0 24 24"><path d="m2 7 10-5 10 5-10 5L2 7Zm0 5 10 5 10-5M2 17l10 5 10-5"/></svg>分件预览</button>
        </div>
        <div class="stage-bottom">
            <div class="dims"><strong id="title"></strong><span id="measure"></span></div>
            <span class="controls">拖动旋转　右键平移　滚轮缩放</span>
            <div class="zoom">
                <button id="less" title="缩小" aria-label="缩小"><svg viewBox="0 0 24 24"><path d="M5 12h14"/></svg></button>
                <button id="fit" title="恢复正视图" aria-label="恢复正视图"><svg viewBox="0 0 24 24"><path d="M4 9V4h5m6 0h5v5M4 15v5h5m6 0h5v-5M9 9h6v6H9z"/></svg></button>
                <button id="more" title="放大" aria-label="放大"><svg viewBox="0 0 24 24"><path d="M5 12h14M12 5v14"/></svg></button>
            </div>
        </div>
        <div id="notice" role="status" hidden>
            <div class="row"><b id="result"></b><button id="close" class="text" aria-label="关闭提示">关闭</button></div>
            <span id="path"></span>
        </div>
    </section>
    <aside>
        <section class="settings">
            <div class="row">
                <h2 id="partTitle"></h2>
                <button id="paletteToggle" aria-expanded="false" aria-controls="palette">
                    <span class="chip" id="tint"></span><span id="toggleText">调色盘</span>
                </button>
                <button id="reset" class="text"><svg viewBox="0 0 24 24"><path d="M3 5v6h6M3 11a9 9 0 1 1 2 7"/></svg><span id="resetText">恢复默认</span></button>
            </div>
            <div id="shapePanel">
                <div id="sizes" aria-label="基础尺寸">
                    <button data-size="3">三分 <small>1/3</small></button>
                    <button data-size="4">四分 <small>1/4</small></button>
                    <button data-size="6">六分 <small>1/6</small></button>
                </div>
                <div id="groups" aria-label="调整部位"></div>
                <div id="presets" class="bar" aria-label="造型预设"></div>
                <div id="fields"></div>
                <p id="hint" class="hint"><span id="reading"></span><span id="instructions"></span></p>
            </div>
            <section id="palette" aria-label="调色盘" hidden>
                <div class="row" id="scope">
                    <label title="勾选后，头部和身体都会使用当前颜色"><input id="syncColors" type="checkbox" checked>头身同色</label>
                    <span id="scopeText"></span>
                    <div id="targets" class="bar" role="group" aria-label="单独调色" hidden>
                        <button data-zone="head"><span class="chip"></span>头部</button>
                        <button data-zone="body"><span class="chip"></span>身体</button>
                    </div>
                </div>
                <div id="swatches" role="group" aria-label="参考肤色"></div>
                <div id="colorRow">
                    <input type="color" id="picker" aria-label="自定义颜色" title="打开系统取色器">
                    <label for="hex">HEX</label>
                    <input id="hex" spellcheck="false" autocomplete="off" aria-describedby="hexError" aria-label="十六进制色值">
                    <button class="text" id="recall" hidden><span class="chip"></span>上次自调</button>
                </div>
                <p class="hint" id="hexError" role="alert" hidden>请输入六位色值，例如 #F0F4FE。按 Esc 恢复当前颜色。</p>
                <div id="channels"></div>
                <p id="colorHint" class="hint">色卡为屏幕近似色。3MF 记录显示色，STL 只含形状。打印颜色取决于实际材料。</p>
            </section>
        </section>
        <section class="export">
            <div class="row">
                <label for="output">导出零件</label>
                <button class="text" id="inspect" hidden aria-pressed="false">单件查看</button>
                <select id="output"></select>
            </div>
            <label id="layHead"><input type="checkbox" id="flat" checked>头壳切面贴盘，面部朝上</label>
            <p class="hint" id="exportHint"></p>
            <div class="actions">
                <button id="save" title="保存分件 STL 和整组 3MF"><svg viewBox="0 0 24 24"><path d="M12 3v12m-5-5 5 5 5-5M4 16v4h16v-4"/></svg>保存文件</button>
                <button id="import" class="primary"><svg viewBox="0 0 24 24"><path d="M9 9h6m-3-3v6M7 4 3 17h18L17 4M3 17v3h18v-3"/></svg>加入当前盘</button>
            </div>
        </section>
    </aside>
</main>
<script id="bjd-options">
// Slider descriptors: key, label, minimum, maximum, default, unit, increment.
const groups = {
    head: [
        {
            name:'脸型', fields:[
                ['faceWidth','脸宽',90,110,100], ['faceLength','脸长',92,110,100], ['jaw','下颌宽度',82,118,100],
                ['clearance','装配间隙',0.15,0.6,0.3,'mm',0.05]
            ],
            shapes:{标准:[100,100,100], 圆脸:[106,93,111], 瓜子脸:[97,107,84]},
            measure:(_,face)=>'头盖浅槽　Ø'+face.pocket.diameter.toFixed(2)+' × 深 '+face.pocket.depth.toFixed(2)+' mm',
            hint:'装配间隙用于颈窝和定位孔，按成品单侧值设置。间隙较大时浅槽会变浅，请按上方尺寸选磁铁。'
        },
        {
            name:'眼眶', focus:'眼眶', fields:[
                ['eyeSize','整体大小',85,115,100], ['eyeWidth','横向长度',85,115,100], ['eyeHeight','纵向宽度',32,130,100],
                ['eyeShape','圆润度',-100,100,0,''], ['eyeTilt','眼尾角度',-12,12,3,'°'], ['eyeArc','笑眼弧度',0,100,0],
                ['eyeSpacing','眼距',92,108,100]
            ],
            shapes:{杏眼:[100,100,100,0,3,0], 圆眼:[105,91,119,90,0,0], 上挑:[100,110,90,-55,10,0],
                下垂:[100,102,105,15,-7,0], 眯眯眼:[100,107,35,-45,1,90]},
            measure:(_,{eye})=>'开口 '+eye.width.toFixed(1)+' × '+eye.height.toFixed(1)+' mm　中央开合 '+eye.gap.toFixed(1)+' mm　眼距 '+eye.spacing.toFixed(1)+' mm',
            hint:'选「眯眯眼」后，调纵向宽度改变开合，调笑眼弧度改变弯曲程度。'
        },
        {
            name:'鼻子', focus:'鼻唇', fields:[
                ['noseSize','大小',82,118,100], ['noseHeight','隆起高度',65,130,100], ['noseShape','鼻尖形状',-100,100,0,''],
                ['alarWidth','鼻翼宽度',85,115,100], ['nostrilDepth','鼻孔深度',50,150,100],
                ['noseBlend','参考轮廓',0,100,0]
            ],
            shapes:{自然:[100,100,0,100,100,0], 参考鼻:[100,100,0,100,100,100], 小翘鼻:[87,92,84,100,100,0], 直鼻:[103,118,-62,100,100,0]},
            hint:'「自然」沿用 1.4。增大参考轮廓，让鼻翼更饱满。仰视可看清鼻孔凹窝。'
        },
        {
            name:'嘴巴', focus:'鼻唇', fields:[
                ['mouthWidth','嘴宽',80,120,100], ['lipHeight','整体唇厚',75,125,100], ['smile','嘴角弧度',-100,100,12,''],
                ['upperLip','上唇厚度',60,140,100], ['lipBow','唇峰起伏',40,160,100],
                ['lowerLip','下唇厚度',60,140,100], ['lowerCurve','下唇弧度',40,160,100],
                ['lipBlend','参考轮廓',0,100,0]
            ],
            shapes:{自然:[100,100,12,100,100,100,100,0], 参考唇:[100,100,12,100,100,100,100,100],
                微笑:[110,93,86,100,100,100,100,0], 嘟嘴:[84,122,-40,100,100,100,100,0], 花瓣唇:[98,100,26,115,150,94,115,0]},
            hint:'「自然」沿用 1.4。增大参考轮廓，让下唇中央更圆润。'
        },
        {
            name:'耳朵', ears:true, fields:[
                ['earType','耳型',0,3,0,''], ['earLength','耳长',80,125,100], ['earAngle','外展角度',-12,18,0,'°'],
                ['earMount','安装方式',0,1,0,''],
                ['magnetDiameter','磁铁直径',2,8,3,'mm',.1], ['magnetThickness','磁铁厚度',.5,3,1,'mm',.1],
                ['magnetGap','单侧余量',.05,.20,.10,'mm',.05]
            ],
            shapes:{人耳:[0], 精灵耳:[1], 猫耳:[2], 兔耳:[3]},
            measure:p=>p.earType<2 ? '侧耳 · 与头壳一体' : '头顶 · 与头盖一体',
            hint:'人耳和精灵耳在头壳两侧。猫耳和兔耳在头盖上。两类互换时请同时导出头壳和头盖。'
        }
    ],
    body: [
        {
            name:'躯干', focus:'臀胯', fields:[
                ['height','体型比例',90,110,100], ['shoulders','肩宽',90,110,100], ['chest','胸部深度',85,115,100],
                ['waist','腰围',82,118,100], ['hips','胯宽',90,110,100]
            ],
            shapes:{标准:[100,100,100,100,100], 加深:[100,100,115,100,100], 纤细:[103,95,90,88,94]},
            hint:'三分体的标准与加深上身，前后深度约 70.2 和 77.3 mm。体型比例调整全身，保留同分颈球直径。'
        },
        {
            name:'四肢', fields:[
                ['armLength','臂长',85,115,100], ['legLength','腿长',85,115,100], ['limbWidth','四肢粗细',85,115,100]
            ],
            shapes:{标准:[100,100,100], 修长:[106,111,92], 短圆:[90,89,108]},
            hint:'腿长同步调整大腿和小腿，分段微调请用「腿部」。四肢粗细会同时调整关节球和对应的球窝。'
        },
        {
            name:'腿部', detail:'双腿', fields:[
                ['thighLength','大腿长度',85,115,100], ['thighWidth','大腿粗细',85,115,100],
                ['calfLength','小腿长度',85,115,100], ['calfWidth','小腿粗细',85,115,100]
            ],
            shapes:{均衡:[100,100,100,100], 长小腿:[96,100,110,94], 丰盈:[100,110,100,105]},
            measure:p=>{
                const {thigh,calf}=legLengths(p), unit=3*p.scale*p.height/100;
                return '髋至膝 '+(thigh*unit).toFixed(1)+' mm　膝至踝 '+(calf*unit).toFixed(1)+' mm';
            },
            hint:'长度按站姿关节中心的高度差计算。以「四肢」设置为基准，左右同步微调。粗细只改变腿型，关节尺寸不变。'
        },
        {
            name:'关节', fields:[
                ['cord','穿绳孔径',4,7,5,'mm',0.1], ['pin','横销孔径',1.8,3.2,2.4,'mm',0.1], ['clearance','关节间隙',0.15,0.6,0.3,'mm',0.05]
            ],
            measure:p=>'穿绳孔 Ø'+(p.cord*3*p.scale).toFixed(2)+' mm　横销孔 Ø'+(p.pin*3*p.scale).toFixed(2)+' mm',
            hint:'滑块按三分体设置，孔径随分数换算。间隙为成品单侧值。手腕、脚踝用横销固定，建议先试打。'
        },
        {
            name:'手型', fields:[
                ['leftHand','左手',0,4,0], ['rightHand','右手',0,4,0]
            ],
            choices:['自然','持物','响指','比心','比耶'],
            measure:p=>'腕球 Ø'+(17.7*3*p.scale*p.height*p.limbWidth/10000).toFixed(2)+' mm',
            hint:'选择手型即可放大查看。左右手可分别设置。放大预览时指尖向上，导出范围和方向保持原设定。'
        },
        {
            name:'脚型', detail:'双脚', fields:[
                ['footLength','脚长',90,110,100], ['footWidth','前掌宽度',90,110,100]
            ],
            shapes:{标准:[100,100], 修长:[106,94], 短圆:[94,106]},
            hint:'左右脚一起调整。腿长和踝球不受影响。选鞋时请核对脚背高度，并给鞋内衬留空间。'
        },
        {
            name:'颈部', fields:[
                ['neckType','连接方式',0,1,0],
                ['hookWidth','挂钩外宽',8.8,12.1,11,'mm',.1],
                ['hookWire','线径',1.3,2.6,2.2,'mm',.1],
                ['slotGap','单侧余量',.15,.45,.30,'mm',.05]
            ],
            connectors:['圆形颈球','S 钩脖卡'],
            hint:'颈球与同分头壳的球窝配合。可在「关节」设置穿绳孔和间隙。'
        }
    ],
    fit: [
        {
            name:'关节试装', fields:[
                ['turn','转头',-45,45,0,'°'], ['lift','抬臂',0,100,0,'°'],
                ['bendArm','屈肘',0,120,0,'°'], ['sit','屈髋',0,90,0,'°'], ['bendKnee','屈膝',0,110,0,'°']
            ],
            shapes:{站姿:[0,0,0,0,0], 抬臂:[18,55,85,0,0], 坐姿:[0,10,24,90,90]},
            hint:'试装沿用头部和身体的造型，临时用同一分数对齐。角度仅用于预览，未模拟弹力绳、摩擦或碰撞限位。'
        }
    ]
};
function defaults(mode) {
    const p={scale:mode==='head' ? 1/4 : 1/3};
    for (const {fields} of groups[mode]) for (const [key,,,,value] of fields) p[key]=value;
    return p;
}
// Vertical distances to the midpoint of the double knee hinge, before
// scaling. Overall leg length and the two local edits are multiplicative.
function legLengths(p) {
    return {thigh:146*p.legLength*p.thighLength/10000, calf:142*p.legLength*p.calfLength/10000};
}
// The neck sets the interface independently of body proportions.
function neckRadius(scale) {
    return scale===1/3 ? 13.2 : 36*scale;
}

const earPair=-2; // Output menu: -1 is all parts, non-negative values are single parts.

// Keep purchased magnets in millimetres. A smaller head can temporarily
// limit a large pair without changing the settings of the other scale.
function earMagnetSpec(p) {
    const [maxDiameter,maxThickness]=p.scale===1/6 ? [4,2] : p.scale===1/4 ? [6,2.5] : [8,3];
    const diameter=Math.min(p.magnetDiameter,maxDiameter);
    const thickness=Math.min(p.magnetThickness,maxThickness);
    return {diameter,thickness,maxDiameter,maxThickness,
        bore:diameter+2*p.magnetGap,depth:thickness+.05};
}

// A single loose plate fits either the open neck (head off) or the seat
// in the skull. Both receivers follow the same slightly forward pull.
const plateSeat={
    tilt:.32, shoulder:.44, pilotX:.65, pilotY:.411, depth:.18,
    rimX:.833, rimY:.605, thickness:.30
};
function neckPoint(x,y,z,angle=plateSeat.tilt) {
    const c=Math.cos(angle),s=Math.sin(angle);
    return [x,c*y-s*z,s*y+c*z];
}
function skullShoulder(radius,gap) {
    return 1.16*radius+gap;
}
// Wire dimensions follow the neck when switching scales. The slider
// shows finished millimetres. Slot clearance is a per-side print allowance.
function hookSize(mm,scale) {
    return Math.round(10*mm*neckRadius(scale)/13.2)/10;
}
function hookSpec(p) {
    const width=hookSize(p.hookWidth,p.scale), wire=hookSize(p.hookWire,p.scale);
    return {width,wire,length:width+2*p.slotGap,opening:wire+2*p.slotGap};
}
function ellipseRadius(c,s,rx,ry) {
    return 1/Math.hypot(c/rx,s/ry);
}

// Cubic B-spline weights for the face, abdomen and finger guides.
function basis(t) {
    const u=1-t;
    return [u*u*u/6,2/3-t*t*(1-.5*t),2/3-u*u*(1-.5*u),t*t*t/6];
}

// Screen references sampled from published doll resin comparisons.
// Keep the hex triplets independent of lighting, scale and printable geometry.
const palette = [
    ['纯白','#FFFFFF'], ['MIA 白','#F0F4FE'], ['MIA 粉','#FCF2F0'],
    ['粉白','#F9EBEA'], ['黄白','#F6F1DE'], ['普肌','#F9E2C6'],
    ['浅烧','#E4BCB2'], ['咖啡','#CBA98C'], ['烧肌','#885F49']
];
const baseColor = '#F9EBEA';
function rgb(hex) {
    return [1,3,5].map(i=>parseInt(hex.slice(i,i+2),16));
}
function hexColor(channels) {
    return '#'+channels.map(c=>c.toString(16).padStart(2,'0')).join('').toUpperCase();
}
function parseColor(input) {
    const text=input.trim();
    return /^#?[0-9A-Fa-f]{6}$/.test(text) ? '#'+text.slice(-6).toUpperCase() : null;
}
</script>
<script id="bjd-head">
// The quarter-scale head is modelled upright, looking along -Y.
// The back plate and the face share the same oblique parting plane.
function makeHead(p,draft=false) {
    const {sin,cos,exp,abs,sqrt,hypot,atan2,PI,max,min} = Math;
    const scale=neckRadius(p.scale)/9, fit=p.clearance/scale;
    const width=p.faceWidth/100, seat=9+fit;
    // Extra clearance on small heads consumes the web between the neck
    // and the lower pocket, and the outer walls of the locating holes.
    const relief=max(0,fit-.45);
    const blend=(a,b,t)=>a+(b-a)*t;
    const smooth=t=>t<0 ? 0 : t>1 ? 1 : t*t*(3-2*t);
    const g=x=>exp(-x*x);
    const fade=t=>t<=0 ? 0 : t>=1 ? 1 : t*t*t*(10+t*(6*t-15));
    let vertices=[], triangles=[];
    function point(x,y,z) {
        vertices.push(scale*x,scale*y,scale*z);
        return vertices.length/3-1;
    }
    function quad(a,b,c,d,flip) {
        if (flip) triangles.push(a,d,c,a,c,b);
        else triangles.push(a,b,c,a,c,d);
    }
    function join(a,b,flip=false) {
        for (let i=0;i<a.length;i++) {
            const j=(i+1)%a.length;
            if (min(a[i],a[j],b[j],b[i])>=0) quad(a[i],a[j],b[j],b[i],flip);
        }
    }
    function finish(name) {
        const mesh={name,isHead:true,positions:new Float32Array(vertices),indices:new Uint32Array(triangles)};
        vertices=[];
        triangles=[];
        return mesh;
    }
    // Keep the dense rows on the lips, eyes and ear folds.
    function steps(start,segments) {
        const result=[start];
        for (const [end,samples,rate=.46] of segments) {
            const count=draft ? Math.ceil(samples*rate) : samples;
            for (let i=1;i<count;i++) result.push(blend(start,end,i/count));
            result.push(end);
            start=end;
        }
        return result;
    }
    // Keep two thirds of the side meridians in the draft. They carry
    // the turn below the ear, especially on a short, broad jaw.
    const half=steps(0,[[0.056,7,.72],[0.32,30,.67],[0.94,36,.53],[1.4,22],[PI/2,9,2/3],[2.3,36,2/3],[PI,25]]);
    const angles=half.concat(half.slice(1,-1).reverse().map(a=>2*PI-a));
    const n=angles.length;
    const levels=steps(-22.65,[[-19.5,12,.61],[-12.4,45,.65],[-10,14,.64],[3,47,.55],[10,12,.54],[23.2,21]]);
    const low=levels.indexOf(-10), high=levels.indexOf(3);
    const left=half.indexOf(0.056), right=half.indexOf(0.94);
    const sy=cos(.6), sz=sin(.6), cy=6.19, cz=6.5;
    const rx=18.55*width, rz=20.235;
    const innerX=rx-6.98, innerZ=rz-9.35;
    // Preserve stock around each pocket while thinning the diagonal spans.
    function openingAt(a) {
        const s=sin(a), c=cos(a);
        return [(rx-3.07-3.91*g((c/.29)**2))*s,(rz-3.10-6.25*g((s/.331)**2))*c];
    }
    function seam(x,v,d) {
        return [x,cy-sz*v+sy*d,cz+sy*v+sz*d];
    }
    // Uniform cubic sections, in 3 mm steps of the facial parameter.
    // Columns are half width, front Y/Z and side Y/Z. The first two
    // curl under the chin. The last meets the oblique cap.
    const profile=[
        [11.24, -4.08,-22.77, 6.57,-17.22],
        [11.73, -9.39,-23.96, 3.45,-17.92],
        [12.32,-11.91,-21.90, 1.12,-17.03],
        [13.91,-12.15,-18.80,  .42,-15.40],
        [15.31,-13.20,-15.80,  .58,-13.04],
        [16.03,-13.65,-12.80, 1.16,-10.72],
        [16.53,-12.64, -9.80, 1.92, -8.82],
        [17.00,-11.47, -6.80, 2.55, -6.78],
        [17.46,-10.64, -3.80, 2.99, -4.42],
        [18.08,-12.74,  -.80, 3.48, -2.53],
        [18.33,-15.36,  2.20, 3.96,  -.86],
        [18.48,-15.98,  5.20, 4.41,   .76],
        [18.57,-16.01,  8.20, 4.88,  2.10],
        [18.62,-15.68, 11.20, 5.18,  3.26],
        [18.65,-14.91, 14.20, 5.49,  4.11],
        [18.65,-12.96, 17.20, 5.79,  5.03],
        [18.61, -9.68, 20.20, 6.02,  5.83],
        [18.55, -5.24, 23.20, 6.19,  6.50]
    ];

    const liningProfile=[
        [-16,6,-3,4.3,-7.2,10.1,-5.6],
        [-12,9.7,-6.8,3.5,-6.48,10.3,-5.05],
        [-10,12.1,-7.15,3.1,-5.8,10.43,-4.73],
        [ -6,13.7,-6.6,3,-4.3,10.58,-4.24],
        [ -3,14.25,-6.2,3,-2.6,10.64,-3.96],
        [  0,14.72,-7.75,3,-.6,10.71,-3.63],
        [  3,14.85,-10.4,3.1,.6,10.8,-3.29],
        [  7,14.3,-11.4,3.25,1.57,10.97,-2.97],
        [ 12,13.24,-9.5,3.8,3,11.35,-2.69],
        [ 16,12,-6.03,4.4,4.32,11.66,-2.57],
        [ 20,11.65,-2.63,5.2,5.45,11.99,-2.52],
        [ 23.2,11.57,.04,6.19,6.5,12.33,-2.48],
        [ 26,11.52,2.72,7.13,7.54,12.65,-2.47]
    ];
    function section(v,inside) {
        if (!inside) {
            // Evaluate the same cubic radius on both sides of the chin.
            const t=(v+27.8)/3, k=Math.floor(t), weights=basis(t-k);
            let radius=0;
            for (let i=0;i<4;i++) radius+=weights[i]*profile[max(0,min(k+i-1,profile.length-1))][0];
            return [radius];
        }
        const rows=liningProfile;
        let k=1;
        while (rows[k+1][0]<v) k++;
        const a=rows[k-1], b=rows[k], c=rows[k+1], d=rows[k+2];
        const h=c[0]-b[0], t=(v-b[0])/h;
        function value(i) {
            const m=h*(c[i]-a[i])/(c[0]-a[0]), q=h*(d[i]-b[i])/(d[0]-b[0]);
            return blend(b[i],c[i],smooth(t))+t*(1-t)*(m*(1-t)-q*t);
        }
        return [value(1),value(2),value(3),value(4),value(5),value(6)];
    }
    function features(u,z) {
        // Brow, lower orbit, cheek pads and the taper above the chin.
        const pair=(x,w)=>g((u-x)/w)+g((u+x)/w);
        let h=.39*pair(9.3,5.1)*g((z-2.2)/1.9)
            -.55*pair(7.5,5.4)*g((z+3.1)/3.98)
            -.61*pair(8.25,3.85)*g((z+.72)/2.09)
            +.28*g(u/4.15)*g((z-.31)/2.7)
            +1.09*pair(13.3,3.1)*g((z+1.37)/3.48)
            +1.28*pair(9.6,6.3)*g((z+11.45)/6.13)
            +.26*g(u/3.82)*g((z+21.15)/1.92);
        // The two reference profiles share the tissue above the upper lip.
        // Cross-fade there so a lip edit cannot move the floor of the nose.
        const k=blend(p.lipBlend,p.noseBlend,fade((z+13.35)/2.05))/100;
        const x=u*100/p.noseSize, t=(z+9.3)*100/p.noseSize, tip=p.noseShape/100;
        const wing=x*100/p.alarWidth, hole=p.nostrilDepth/100;
        const bridge=2.45*g(x/2.89)*g((t-5.35)/5.25)+1.68*g(x/2.31)*g((t-2.12)/3.27);
        const nostril=t+1.36-.36*(wing-1.52);
        let nose=3.116*g(x/(2.48+.31*tip))*g((t-.33*tip)/(1.97+.17*tip))
            +1.16*g((wing-2.16)/.92)*g((t+.4)/1.23)
            +.63*g(x/.74)*g((t+1.5)/.76)
            -.81*hole*g((wing-1.61)/.57)*g(nostril/.44)
            -.22*g((wing-2.96)/.53)*g((t+.63)/1.15);
        if (k) {
            // Round the midline, curl the nostril under the tip and
            // taper the crease around each wing towards the cheek.
            const w=sqrt(wing*wing+.16), d=w-1.42;
            const arch=t+.94-.36*d+.52*d*d-.18*tip;
            const fold=w-3.16-.026*(t+.33)+.227*(t+.33)**2;
            const round=2*g(x/(3.09+.31*tip))*g((t-.71-.33*tip)/(1.53+.17*tip))
                +1.89*g((x/(2.77+.24*tip))**2)*g((t+.76-.33*tip)/1.22)
                +1.38*g((w-2.48+.207*t)/.89)*g((t+.03)/1.21)
                +.70*g(x/.80)*g((t+1.43)/.51)
                -.62*g(fold/.34)*g((t+.33)/1.11)
                -hole*(1.33*g(d/.57)*g(arch/.355)-.44*g(d/.63)*g((arch+.10)/.27))
                +.73*g((w-1.46)/1.24)*g((t-1.55)/1.29)
                -.54*g(x/1.37)*g((t+2.32)/1.16)
                -.42*g((w-1.91)/1.29)*g((t+1.42)/.55);
            nose=blend(nose,round,k);
        }
        h+=p.noseHeight/100*(bridge+nose);

        // Move the seam itself with the expression. Each lip edit tapers
        // to zero at that seam, so it cannot pull the opposite lip along.
        const m=u/(3.87*p.mouthWidth/100);
        const peaks=g((m-.31)/.22)+g((m+.31)/.22);
        const line=-15.59-.293*k+(.285-.010*k)*peaks+(1.93*p.smile/100-.91+.145*k)*m*m;
        const lip=(z-line)*100/p.lipHeight;
        const soft=g((m/.747)**2);
        let mouth=.63*g(u/3.6)*g((z+13.68)/2.74)
            +.066*pair(.84,.71)*g((z+12.79)/.98)
            -.16*g(u/.59)*g((z+12.39)/.62)
            +soft*(1.57*g((lip-1.05+.11*g(m/.16))/1.3)
                +1.85*g(((z+17.04-.37*m*m)*100/p.lipHeight)/1.47)
                -.37*g(lip/.39)-.49*g((z+18.85-.62*m*m)/.69))
            -.38*g((m-.96)/.236)*g(lip/.88);
        if (k) {
            const rounded=1.73*g(u/2.69)*g((z+12.83)/2.52)
                +.97*g(u/5.10)*g((z+16.02)/2.94)
                -.60*g(u/1.11)*g((z+12.76)/.70)
                +.078*g(m/.13)*g((z+13.21)/.85)
                +g((m/.90)**2)*(.57*g((lip-1.16+.12*g(m/.16))/1.29)-.43*g(lip/.47))
                +g((m/.52)**2)*(.80*g(((z+18.65-.23*m*m)*100/p.lipHeight)/.88)-.59*g((z+19.42-.73*m*m)/.49)*g(m/.73))
                +.98*g((m/.72)**2)*g((lip+1.78-.37*m*m)/1.06)
                -.56*g((m-.87)/.19)*g((lip+.59)/.71)
                -.285*g(m/.79)*g((z+19.02)/3.35);
            mouth=blend(mouth,rounded,k);
        }
        const upper=fade(lip/.92), lower=fade(-lip/.92);
        const bow=(p.lipBow-100)/100, curve=(p.lowerCurve-100)/100;
        mouth+=upper*soft*(
            (p.upperLip-100)/100*(1.16*g((lip-1.55)/1.20)+.49*g((lip-2.26)/.86))
            +.67*bow*(peaks-.35*g(m/.18))*g((lip-1.72)/.95));
        mouth+=lower*soft*(
            (p.lowerLip-100)/100*(1.15*g((lip+1.91)/1.49)+.67*g((lip+2.66)/1.02))
            +curve*(.82*g(m/.39)-1.07*g((m-.61)/.25))*g((lip+2.91)/1.24));
        return h+mouth;
    }
    const seatY=8.15, seatZ=-17.03;
    function seatEdge(a) {
        return .075-.495*cos(a)+.098*sin(a)**4-.07*relief*smooth(-cos(a))*g(sin(a)/.38);
    }
    function chinEdge(a) {
        const phi=seatEdge(a), r=seat*cos(phi)+.66;
        return [r*sin(a),seatY-r*cos(a),seatZ+seat*sin(phi)-.14];
    }
    // Build the large, soft shapes before adding the small features.
    // One periodic spline runs across both cheeks and around the nape.
    // Changing the sample density at the mouth or ear does not change it.
    const columns=24, da=2*PI/columns;
    function control(a,i) {
        const c=cos(a), s=sin(a), q=max(0,c);
        const [r,front,z0,dy,dz]=profile[i], tip=i/(profile.length-1);
        const lower=smooth((-z0-4)/16);
        const jaw=1+(p.jaw/100-1)*lower*smooth((c+.55)/1.05);
        // Spread the change in jaw width along the meridian from the
        // fixed socket to the cheek. The side rails have less room to turn.
        const frontWeight=smooth(q/.9);
        const span=blend(6.7,4.6,frontWeight);
        const w=blend(1,width*jaw,smooth((i+1.12)/span));
        const widen=1-.032*g((z0+14)/6.6);
        let x=w*r*s*(1+(widen-1)*s*s)-s*.68*g((abs(Math.atan2(s,c))-1.74)/.4)*g((z0+4)/12);
        let y=dy+(front-dy)*c;
        const level=smooth((z0+18)/8)*(1-smooth((z0-7)/16.2));
        let z=blend(z0,dz,(1-c)*(1-level*smooth(q/.71)));
        z+=q*(1.24*s*s+1.97*(1-g(s/.404)))*g((z0+22.7)/5.04)*smooth((i+1)/2.24);
        z+=min(z0+6,0)*(p.faceLength/100-1)*smooth((c+.22)/1.22)*smooth((i+1)/2);
        if (c<0) {
            // A Bezier meridian from the neck lip to the parting line
            // avoids pinching many parallel rows into the back of the head.
            const [x0,y0,h0]=chinEdge(a), [x1,y1,h1]=seam(rx*s,rz*c,0);
            const t=(i+1)/profile.length, b=1-t;
            const d=h1-h0, spread=s*s;
            const arc=(a,b0,c,d)=>a*b*b*b+3*b0*t*b*b+3*c*t*t*b+d*t*t*t;
            const k=smooth(-c/.67);
            x=blend(x,arc(x0,blend(x0,x1,.74),x1,x1),k);
            y=blend(dy-c*(17.52-dy),arc(y0,y0-6.94*spread+.91,y1-2.66*spread-.24,y1),k);
            z=blend(blend(dz,-11.85+1.66*tip,-c),arc(h0,h0+d*.39,h1-d*.22,h1),k);
        }
        const side=s*s*fade((c+.7)/.71);
        x+=side*s*.59*g((i-2.1)/2);
        return [x,y,z];
    }
    const cage=Array.from({length:columns},(_,j)=>{
        const a=j*da, rail=profile.map((_,i)=>control(a,i));
        rail.unshift(chinEdge(a));
        // Interpolate the jaw angle between the fixed neck and the
        // moving cheek, matching the tangent where it meets the cheek.
        const c=cos(a), weight=fade((.83-c)/.65)*fade((c+.84)/.53);
        const bottom=rail[0], top=rail[6];
        const side=fade((.42-c)/.85);
        const tangent=[blend((top[0]-bottom[0])*1.15,7.32*sin(a),.79*side),
            (top[1]-bottom[1])*(1.54-.48*side),-3.35+2.56*side];
        if (weight>0) for (let i=1;i<6;i++) {
            const t=i/6;
            for (let k=0;k<3;k++) {
                const d=6*(rail[7][k]-top[k]);
                const v=blend(bottom[k],top[k],smooth(t))+t*(1-t)*(tangent[k]*(1-t)-d*t);
                rail[i][k]=blend(rail[i][k],v,weight);
            }
        }
        // Soften the change in slope around the chin without moving
        // the bottom edge, the lip centre or the ear attachment.
        const blendChin=fade((1-c)/.21)*fade((c-.18)/.38);
        for (const i of [3,4]) {
            rail[i][1]+=blendChin*.12*(rail[i-1][1]+rail[i+1][1]-2*rail[i][1]);
        }
        const end=rail.length-1;
        rail[end]=seam(rx*sin(a),rz*cos(a),0);
        rail.push(rail[end].map((v,k)=>2*v-rail[end-1][k]));
        rail.unshift(rail[0].map((v,k)=>2*v-rail[1][k]));
        return rail;
    });
    function surface(a,v) {
        const u=a/da, h=(v+30.8)/3, i=Math.floor(u), j=min(profile.length-1,Math.floor(h));
        const s=basis(u-i), t=basis(h-j);
        let x=0,y=0,z=0;
        for (let l=0;l<4;l++) {
            const rail=cage[(columns+i+l-1)%columns];
            for (let m=0;m<4;m++) {
                const p=rail[j+m], d=s[l]*t[m];
                x+=d*p[0];
                y+=d*p[1];
                z+=d*p[2];
            }
        }
        // Compensate for contraction of the ring under cubic averaging.
        x*=1.01149;
        return [x,y,z];
    }
    function skin(a,v,inside,row=section(v,inside),lid=0) {
        if (inside) return lining(a,v,row);
        const c=cos(a), s=sin(a);
        if (v===23.2) return seam(rx*s,rz*c,0);
        const p=surface(a,v);
        if (v>0 || v< -15.8) {
            const edge=v>0 ? seam(rx*s,rz*c,0) : chinEdge(a);
            const q=surface(a,v>0 ? 23.2 : -30.8);
            const k=v>0 ? smooth(v/23.2) : smooth((-15.8-v)/15);
            for (let i=0;i<3;i++) p[i]+=k*(edge[i]-q[i]);
        }
        if (c>0) {
            const factor=(1-smooth((v-7)/16.2))*fade(c/.83)*fade((v+30.8)/6);
            p[1]-=factor*(features(abs(s)*row[0],v)+lid+1.89*s*s*g((v-9)/9));
        }
        return p;
    }

    function lining(a,v,row) {
        const [r,front,ySide,zSide,yBack,zBack]=row;
        const c=cos(a), s=sin(a), u=abs(s);
        if (v===23.2) return seam(...openingAt(a),0);
        const w=blend(r*width,innerX,smooth((v+3)/11));
        let x=w*s;
        const q=max(0,c);
        let y=blend(ySide,c>0 ? front : yBack,abs(c));
        let z=blend(zSide,c>0 ? v : zBack,abs(c));
        if (abs(c)<.23) {
            // Match the tangents of the side patch to both meridians.
            const d=(.23-abs(c))**2/.92;
            y+=d*(front+yBack-2*ySide);
            z+=d*(v+zBack-2*zSide);
        }
        // Blend the front of the inner wall into the lower oblique rim.
        z-=7.72*smooth((v-5)/18.2)*q;
        const weight=blend(smooth((v+10)/21),smooth((v-3)/20.2),smooth((c+.37)/.81));
        const [ox,ov]=openingAt(a);
        x+=weight*(ox-innerX*s);
        y-=sz*weight*(ov-innerZ*c);
        z+=sy*weight*(ov-innerZ*c);
        return [x,y,z];
    }
    // Inset an almond-shaped opening within a rectangular patch. The lid
    // and its flared inner seat use corresponding rings all the way around.
    function orbit(grid,side,inside,eye) {
        const boundary=[];
        const add=(i,j)=>boundary.push([half[i],levels[j],grid[j][side>0 ? i : n-i]]);
        for (let i=left;i<right;i++) add(i,low);
        for (let j=low;j<high;j++) add(right,j);
        for (let i=right;i>left;i--) add(i,high);
        for (let j=high;j>low;j--) add(left,j);
        const a0=.5*p.eyeSpacing/100, z0=-3.64;
        const w=.211*p.eyeWidth*p.eyeSize/10000, h=1.64*p.eyeHeight*p.eyeSize/10000;
        const tilt=Math.tan(p.eyeTilt*PI/180)*w*15.4;
        // Bend both edges of the slit together, easing back to zero
        // before reaching the brow, nose and cheek patch boundaries.
        function arch(a,z) {
            const x=(a-a0)/w;
            const curve=max(0,1-x*x)**1.55;
            return z+.0105*p.eyeArc*curve*fade((z+7.8)/3.3)*fade((3-z)/4.35);
        }
        const rays=boundary.map(([a,z])=>{
            const dx=(a-a0)/w, dy=(z-z0-tilt*dx)/max(1.46,h);
            const b=atan2(dy,dx), x=cos(b), y=sin(b);
            const da=w*x, dz=h*(y*(1-(.295-.00235*p.eyeShape)*x*x)+.11*y*y)+tilt*x;
            const u=a0+da, v=z0+dz;
            return {a,z,u,v,x,y,span:hypot((a-u)*15.4,z-v)};
        });
        let last=boundary.map(b=>b[2]);
        const layers=draft ? (inside ? 5 : 18) : (inside ? 10 : 29);
        for (let k=layers-1;k>=0;k--) {
            const u=k/layers;
            const t=inside ? u**1.47 : .48*u+.52*smooth(u);
            const ring=rays.map(({a,z,u,v,x,y,span},i)=>{
                const d=span*t;
                const b=side*blend(u,a,t), height=arch(abs(b),blend(v,z,t));
                if (inside) {
                    const j=eye[i]*3;
                    const [x0,y0,z0]=skin(side*u,arch(u,v),true);
                    const [x1,y1,z1]=skin(b,height,true);
                    const edge=1-smooth(t);
                    // Keep the eye seat recessed when scaling down the head.
                    const inner=vertices[j+1]/scale+max(.64,.88/scale);
                    const dish=1-smooth(d/3.7);
                    return point(x1+(vertices[j]/scale-x0)*edge,
                        blend(y1,inner+.40*d+.13*d*d,dish),
                        z1+(vertices[j+2]/scale-z0)*edge);
                }
                const lid=(.51+.21*y)*g((d-.32)/.83)
                    -.24*max(0,-y)*g((d-1.33)/.64)
                    -.46*max(0,x)*g(y/.31)*g((d-.55)/1.33)
                    -.25*max(0,y)*g((d-1.38)/.53)
                    +.15*g((d-1.92)/.65)*max(0,y);
                return point(...skin(b,height,false,section(height,false),lid*(1-smooth(t))));
            });
            join(last,ring,inside !== (side<0));
            last=ring;
        }
        return last;
    }
    // Side ears are part of the face. Animal ears replace them on the cap.
    const crownEars=p.earType>=2;
    const earAngle=(p.earAngle+[0,51,24,13][p.earType])*PI/180;
    const earLength=p.earLength/100;
    const earLeft=half.indexOf(1.4), earRight=half.indexOf(2.3);
    const earLow=levels.findIndex(v=>v>=-13.83), earHigh=levels.findIndex(v=>v>=16.28);
    // The pinna grows out of a small recessed attachment. Roll the helix
    // back over its base, then sculpt the concha and the inner folds.
    function ear(grid,side) {
        const edge=[];
        const add=(i,j)=>{
            const a=half[i], v=levels[j];
            const b=atan2((v+3.45)/(v < -3.45 ? 10 : 19),(a-1.83)/.43);
            edge.push({a,v,id:grid[j][side>0 ? i : n-i],u:cos(b),h:sin(b)});
        };
        for (let i=earLeft;i<earRight;i++) add(i,earLow);
        for (let j=earLow;j<earHigh;j++) add(earRight,j);
        for (let i=earRight;i>earLeft;i--) add(i,earHigh);
        for (let j=earHigh;j>earLow;j--) add(earLeft,j);
        let last=edge.map(q=>q.id);
        function layer(fn) {
            const ring=edge.map(fn);
            join(last,ring,side<0);
            last=ring;
        }
        // In the ear's own plane U runs from the temple towards the
        // free rim. The upper helix is wider than the rounded lobule.
        function pinna(u,h,d) {
            const lobe=g((h+.84)/.28);
            let x=18.66+1.49*h-.49*h*h+(2.58+.38*h)*u+.70*d+.20*lobe;
            let y=8.25+.76*h-1.93*h*h+(3.23-.36*h)*u-.72*d-.025*lobe;
            let z=-5.67+7.10*h+.42*u;
            if (p.earType===1) {
                // Carry the raised helix and its inner fold out to the point.
                // Its back slopes forward, clear of the cap's parting plane.
                const along=max(0,.72*u+.694*h), across=.694*u-.72*h;
                const length=11.7*earLength*along**2*(1.87-.87*along)*g(across/.79);
                const rise=length*cos(earAngle);
                x+=length*sin(earAngle);
                y-=rise*.72;
                z+=rise;
            }
            const lower=smooth((-z-4)/16)*.35;
            return [side*x*width*(1+(p.jaw/100-1)*lower),y,z];
        }
        // Seat the front edge on the temple. Roll only the upper and
        // posterior rim over its base, with a soft transition to the lobe.
        const folds=draft ? 10 : 21;
        const sweep=edge.map(({a,v,u,h})=>{
            const base=1.84+.195*u, level=-3.19+(h<0 ? 7.42 : 13.42)*h+2.1*u;
            const scalp=t=>skin(side*blend(a,base,t),blend(v,level,t),false);
            const root=scalp(1);
            const roll=smooth((u+.74)/.93);
            const section=(r,d)=>pinna(u*r,h*r,d);
            const rails=[scalp(.55),scalp(.77),root];
            const rim=section(.82,.65+.32*g((h+.05)/.21));
            for (const [r,d,t] of [[.65,-1.32,.18],[.88,-1.03,.37],[1.02,-.71,.58],
                [1.04,.12,.74],[.96,.85,.87]]) {
                const full=section(r,d);
                rails.push(full.map((q,k)=>blend(blend(root[k],rim[k],t),q,roll)));
            }
            rails.push(relief(.82*u,.82*h,.82),relief(.78*u,.78*h,.78));
            return {scalp,rails};
        });
        for (let j=1;j<=6;j++) layer((_,i)=>point(...sweep[i].scalp(.55*j/6)));
        const steps=draft ? 2 : 4;
        for (let j=0;j<7*steps;j++) {
            const k=Math.floor(j/steps), w=basis(j/steps-k);
            layer((_,i)=>{
                const rail=sweep[i].rails;
                const f=l=>w[0]*rail[k][l]+w[1]*rail[k+1][l]+w[2]*rail[k+2][l]+w[3]*rail[k+3][l];
                return point(f(0),f(1),f(2));
            });
        }
        function relief(u,h,r) {
            const ridge=.22+.19*h-1.17*h*h;
            const helix=1.16*smooth((r-.52)/.32);
            const antihelix=1.01*g((u-ridge)/.252)*g((h-.11)/.59);
            const fork=.55*g((h-.18+.81*u)/.158)*g((u-.015)/.22);
            const tragus=1.76*g((u+.58)/.269)*g((h+.053)/.185);
            const lobe=1.25*g((u+.11)/.52)*g((h+.676)/.233);
            const bowl=.61*g((u+.21)/.30)*g((h+.073)/.245);
            const d=blend(-.18+helix+antihelix+fork+tragus+lobe-bowl,.95+smooth((-u-.24)/.55)*(.62*g((h+.052)/.19)-.39),
                smooth((r-.50)/.32));
            const hollow=p.earType===1 ? .57*g((u-h)/.29)*g((u+h-.81)/.205) : 0;
            return pinna(u,h,d-hollow);
        }
        for (let i=folds;i>0;i--) {
            const r=.82*i/folds;
            layer(({u,h})=>point(...relief(u*r,h*r,r)));
        }
        const pole=point(...relief(0,0,0));
        for (let i=0;i<last.length;i++) {
            const a=last[i], b=last[(i+1)%last.length];
            if (side<0) triangles.push(b,a,pole);
            else triangles.push(a,b,pole);
        }
    }
    function shell(inside,eyes) {
        const grid=levels.map((v,j)=>{
            if (inside && v < -12) return null;
            const row=section(v,inside);
            return angles.map((a,i)=>{
                const column=min(i,n-i);
                if (!inside && !crownEars && j>earLow && j<earHigh && column>earLeft && column<earRight) return -1;
                if (j>low && j<high && column>left && column<right) return -1;
                return point(...skin(a,v,inside,row));
            });
        });
        for (let j=1;j<grid.length;j++) {
            const a=grid[j-1], b=grid[j];
            if (a) join(a,b,inside);
        }
        if (!inside && !crownEars) for (const s of [1,-1]) ear(grid,s);
        return {bottom:grid.find(Boolean),top:grid[grid.length-1],
            eyes:[1,-1].map((s,i)=>orbit(grid,s,inside,inside && eyes[i]))};
    }
    const outer=shell(false), skinCount=vertices.length/3, inner=shell(true,outer.eyes);
    outer.eyes.forEach((row,i)=>join(row,inner.eyes[i],i===1));

    // Both interfaces have a spherical cup. The S hook version has an
    // oval bore and a level shoulder perpendicular to the pull direction.
    const pilotX=9*plateSeat.pilotX+fit, pilotY=9*plateSeat.pilotY+fit;
    const slots=angles.map(a=>{
        const s=sin(a), c=cos(a), start=seatEdge(a);
        if (p.neckType) {
            const r=ellipseRadius(s,c,pilotX,pilotY);
            return {a,delta:0,start,end:Math.acos(r/seat)};
        }
        const q=1/Math.pow(s**4+c**4,.25);
        const dx=1.86*s*q, dy=-2.25-5.32*c*q;
        const b=atan2(dx,-dy);
        return {a,delta:atan2(sin(b-a),cos(b-a)),start,end:Math.acos(hypot(dx,dy)/seat)};
    });
    let last=outer.bottom;
    // Continue the same sheet under the chin up to the neck seat.
    const curl=draft ? 16 : 24;
    for (let i=1;i<curl;i++) {
        const v=blend(-22.65,-30.8,i/curl), row=section(v,false);
        collar(angles.map(a=>point(...skin(a,v,false,row))));
    }
    function collar(row) {
        join(row,last);
        last=row;
    }
    function socket(x,y,z,t=1) {
        if (p.neckType) [x,y,z]=neckPoint(x,y,z,plateSeat.tilt*t);
        return point(x,seatY+y,seatZ+z);
    }
    const arcs=draft ? 11 : 23;
    for (let i=-1;i<=arcs;i++) {
        const t=max(0,i)/arcs;
        collar(slots.map(({a,delta,start,end})=>{
            const b=a+delta*t, e=blend(start,end,t);
            const r=seat*cos(e)+(i<0 ? .66 : 0);
            return socket(r*sin(b),-r*cos(b),seat*sin(e)-(i<0 ? .14 : 0),t);
        }));
    }
    if (p.neckType) {
        for (const [x,y] of [[pilotX,pilotY],[9*plateSeat.rimX+.11,9*plateSeat.rimY+.06]]) {
            collar(angles.map(a=>{
                const s=sin(a),c=cos(a),r=ellipseRadius(s,c,x,y);
                return socket(r*s,-r*c,skullShoulder(9,fit));
            }));
        }
    } else {
        for (const [w,h,d] of [[1.86,5.32,1.42],[2.12,5.48,1.84],[3.15,5.78,1.81]]) {
            collar(angles.map(a=>{
                const s=sin(a), c=cos(a), q=1/Math.pow(s**4+c**4,.25);
                const dx=1.86*s*q, dy=-2.25-5.32*c*q;
                return point(w*s*q,seatY-2.25-h*c*q,seatZ+sqrt(seat*seat-dx*dx-dy*dy)+d);
            }));
        }
    }
    collar(inner.bottom);

    // Partition the annulus into four radial patches. Their shared edges
    // surround two blind magnet pockets and a pair of locating bosses.
    const pocketRadius=3.59, pocketDepth=1.32-relief;
    function rim(seamEdge,opening,cap) {
        // A narrow land along the edge keeps the long radial triangles
        // around the recesses from distorting the outer silhouette.
        const outline=angles.map(a=>point(...seam((rx-.066)*sin(a),(rz-.066)*cos(a),0)));
        join(seamEdge,outline,cap);
        const rails=new Array(n), patches=[];
        const index=i=>i%n;
        const wrap=a=>atan2(sin(a),cos(a));
        for (let k=0;k<4;k++) {
            const a=k*PI/2;
            const ids=angles.map((b,i)=>[wrap(b-a),i]).filter(([d])=>abs(d)<.37)
                .sort(([a],[b])=>a-b).map(([,i])=>i);
            patches.push(ids);
            ids.slice(1,-1).forEach(i=>rails[i]=null);
        }
        for (let i=0;i<n;i++) {
            if (rails[i]===null) continue;
            const b=angles[i], [ox,ov]=openingAt(b);
            const rail=[outline[i]];
            for (let j=1;j<8;j++)
                rail.push(point(...seam(blend((rx-.066)*sin(b),ox,j/8),blend((rz-.066)*cos(b),ov,j/8),0)));
            rail.push(opening[i]);
            rails[i]=rail;
        }
        rails.forEach((rail,i)=>{
            const other=rails[index(i+1)];
            if (rail && other) for (let j=0;j<8;j++) quad(rail[j],other[j],other[j+1],rail[j+1],cap);
        });
        patches.forEach((ids,k)=>{
            const edge=ids.map(i=>outline[i]).concat(rails[ids[ids.length-1]].slice(1,-1),
                ids.slice().reverse().map(i=>opening[i]),rails[ids[0]].slice(1,-1).reverse());
            const x0=(rx-3.22-.4*relief)*sin(k*PI/2), v0=(rz-4.68)*cos(k*PI/2);
            const rays=edge.map(i=>{
                const x=vertices[3*i]/scale-x0;
                const v=(vertices[3*i+2]/scale-cz)*sy-(vertices[3*i+1]/scale-cy)*sz-v0;
                const r=hypot(x,v);
                return [x/r,v/r];
            });
            let last=edge;
            const magnet=k%2===0;
            const rings=magnet ? [[3.7,0],[pocketRadius,.12],[pocketRadius,pocketDepth]] :
                cap ? [[1.68,0],[1.64,-1.15],[1.41,-1.64],[1.04,-2.03],[.61,-2.22]] :
                    [[1.76+fit,0],[1.68+fit,.21],[1.68+fit,2.24+fit]];
            const sign=cap ? 1 : -1;
            for (const [r,d] of rings) {
                const ring=rays.map(([x,v])=>point(...seam(x0+r*x,v0+r*v,sign*d)));
                join(last,ring,cap);
                last=ring;
            }
            const pole=point(...seam(x0,v0,cap && !magnet ? -2.29 : sign*rings[rings.length-1][1]));
            for (let i=0;i<last.length;i++) {
                const a=last[i], b=last[(i+1)%last.length];
                if (cap) triangles.push(b,a,pole);
                else triangles.push(a,b,pole);
            }
        });
    }
    rim(outer.top,inner.top,false);
    const face=finish('头壳');
    face.skinCount=skinCount;
    face.neckCenter=[0,seatY*scale,seatZ*scale];
    face.printNormal=[sy,sz];
    face.pocket={diameter:2*scale*pocketRadius,depth:scale*pocketDepth};
    // Measure the projected outer aperture after applying all facial controls.
    const xs=outer.eyes[0].map(i=>face.positions[i*3]);
    const zs=outer.eyes[0].map(i=>face.positions[i*3+2]);
    const spacing=max(...xs)+min(...xs), cuts=[];
    for (let i=0;i<xs.length;i++) {
        const j=(i+1)%xs.length, mid=spacing/2;
        if ((xs[i]<mid)!==(xs[j]<mid)) cuts.push(blend(zs[i],zs[j],(mid-xs[i])/(xs[j]-xs[i])));
    }
    face.eye={width:max(...xs)-min(...xs),height:max(...zs)-min(...zs),spacing,gap:max(...cuts)-min(...cuts)};
    // A common tangent frame keeps both ear styles on the same seats.
    // Work in head units here, but keep the disc and print clearances in mm.
    const magnetic=crownEars && p.earMount===1;
    const mount=magnetic ? makeMount() : null;
    function makeMount() {
        const spec=earMagnetSpec(p), radius=spec.bore/(2*scale), depth=spec.depth/scale;
        const a=.645,b=.56;
        const center=seam(rx*sin(a)*cos(b),rz*cos(a)*cos(b),20.2*sin(b));
        // Gradient of the ellipsoid in world coordinates, then a horizontal
        // cross axis and its perpendicular in the seating plane.
        const gx=sin(a)*cos(b)/rx, gv=cos(a)*cos(b)/rz, gd=sin(b)/20.2;
        const norm=hypot(gx,gv,gd);
        const nx=gx/norm, ny=(sy*gd-sz*gv)/norm, nz=(sy*gv+sz*gd)/norm;
        const horizontal=hypot(nx,nz), c=nz/horizontal, s=nx/horizontal;
        const base=.56, rise=1.34, flat=max(2.48,radius+1.10), boss=flat+.80, foot=boss+1.76;
        function frame(side) {
            return [[c,0,-side*s],[-side*ny*s,horizontal,-ny*c],[side*nx,ny,nz]];
        }
        function place(side,x,y,z) {
            const d=horizontal*z-ny*y;
            return point(side*(center[0]+c*x+s*d),center[1]+horizontal*y+ny*z,center[2]-s*x+c*d);
        }
        // Extend the uncut dome up to the fillet. Solve its quadratic
        // along the seat normal, with zero height at the tangent point.
        function scalpHeight(x,y) {
            const dx=(c*x-ny*s*y)/rx, dz=-s*x-ny*c*y;
            const v=(sy*dz-sz*horizontal*y)/rz, d=(sz*dz+sy*horizontal*y)/20.2;
            const u=gx/(norm*rx), w=gv/(norm*rz), t=gd/(norm*20.2);
            const b=norm+u*dx+w*v+t*d, k=dx*dx+v*v+d*d;
            return -k/(b+sqrt(b*b-(u*u+w*w+t*t)*k));
        }
        // One flat clocks the ear. The cap carries the key, the ear carries
        // a relieved socket. The two annular shoulders bear the load.
        function pocket(side,rays,outer,ear) {
            const flip=(side<0)!==ear;
            let last=outer;
            function ring(height,r,limit=r) {
                const row=rays.map(({u,v})=>{
                    const k=v>0 ? min(r,limit/v) : r;
                    return place(side,k*u,k*v,base+height);
                });
                join(last,row,flip);
                last=row;
            }
            const play=ear ? .20/scale : 0, top=rise+(ear ? .08/scale : 0);
            if (ear) ring(0,boss+play+.18,flat+play+.18);
            ring(ear ? .18 : 0,boss+play,flat+play);
            if (!ear) ring(top-.18,boss,flat);
            ring(top,boss+play-(ear ? 0 : .18),flat+play-(ear ? 0 : .18));
            const dir=ear ? 1 : -1;
            ring(top,radius+.12);
            ring(top+dir*.12,radius);
            ring(top+dir*depth,radius);
            const pole=place(side,0,0,base+top+dir*depth);
            for (let i=0;i<last.length;i++) {
                const a=last[i], b=last[(i+1)%last.length];
                if (flip) triangles.push(b,a,pole);
                else triangles.push(a,b,pole);
            }
        }
        function seat(side,edge) {
            for (const e of edge) {
                const i=e.id*3;
                const x=side*vertices[i]/scale-center[0],y=vertices[i+1]/scale-center[1],z=vertices[i+2]/scale-center[2];
                const a=c*x-s*z,b=horizontal*y-ny*(s*x+c*z);
                e.r=hypot(a,b);
                e.u=a/e.r;
                e.v=b/e.r;
            }
            let row=edge.map(e=>e.id);
            const land=foot+.06, outer=min(land+2.7,min(...edge.map(e=>e.r))-.12);
            const spans=draft ? 3 : 6, steps=draft ? 7 : 14;
            // Concentric rows keep the blend circular even where the
            // surrounding cap grid is unevenly spaced.
            for (let i=-spans+1;i<=steps;i++) {
                const next=edge.map(({r,u,v})=>{
                    const d=i<0 ? blend(outer,r,-i/spans) : blend(outer,land,i/steps);
                    const z=blend(scalpHeight(d*u,d*v),base,fade(i/steps));
                    return place(side,d*u,d*v,z);
                });
                join(row,next,side<0);
                row=next;
            }
            pocket(side,edge,row,false);
        }
        function ear(side) {
            const rabbit=p.earType===3, count=draft ? 48 : 104;
            const rays=Array.from({length:count},(_,i)=>({u:cos(2*PI*i/count),v:sin(2*PI*i/count)}));
            const sole=rays.map(({u,v})=>place(side,(foot-.14)*u,(foot-.14)*v,base));
            let row=sole;
            const length=(rabbit ? 33.4 : 16.05)*earLength;
            const tilt=earAngle-atan2(nx,nz);
            const height=length*cos(tilt)*horizontal;
            const floor=rise+.08/scale+depth;
            const rows=draft ? 25 : 56;
            // Grow out along the key before leaning away from the head.
            // Delay the concha until it clears the back of the blind bore.
            for (let i=0;i<rows;i++) {
                const progress=i/rows;
                const t=.16/height+(1-.16/height)*sin(PI*progress*(.48+.52*progress)/2);
                const h=t*height, root=max(2.1,.72*floor);
                const softness=fade((h-1.28)/(1.6*floor+1.45)), lean=fade((h-root)/(floor+1.4));
                const envelope=rabbit ? sqrt(1-t**5) : sqrt((1-t)*(1-.38*t));
                const a=blend(foot,envelope*(rabbit ? 4.45+1.18*sin(PI*t) : 7.32),softness);
                const b=blend(foot,envelope*(rabbit ? 3.55 : 4.63),softness);
                const hollow=fade((h-floor-.52/scale)/min(4.4,height*.24))*fade((1-t)/.19);
                const shift=length*t*sin(tilt)*lean+(rabbit ? .63*sin(PI*t)*lean : 0);
                const back=((rabbit ? 4.0 : .84)*t*t-ny*h)*lean/horizontal;
                const next=rays.map(({u,v})=>{
                    const f=max(0,-v);
                    const bowl=v+hollow*(1.31*f**5-.14*f*f);
                    const twist=u*envelope*sin(PI*t)*lean*(rabbit ? .92 : 1.63);
                    return place(side,shift+a*u,back+b*bowl-twist,base+h);
                });
                join(row,next,side<0);
                row=next;
            }
            const tip=place(side,length*sin(tilt),((rabbit ? 4.0 : .84)-ny*height)/horizontal,base+height);
            for (let i=0;i<count;i++) {
                const a=row[i],b=row[(i+1)%count];
                if (side<0) triangles.push(b,a,tip);
                else triangles.push(a,b,tip);
            }
            const exposedCount=vertices.length/3;
            pocket(side,rays,sole,true);
            const mesh=finish((side>0 ? '左' : '右')+(rabbit ? '兔耳' : '猫耳'));
            mesh.exposedCount=exposedCount;
            mesh.earFrame=frame(side);
            const origin=[side*center[0],center[1],center[2]].map((x,i)=>scale*(x+(base+rise)*mesh.earFrame[2][i]));
            mesh.earSeat={origin,span:[3*foot*scale,3*foot*scale]};
            return mesh;
        }
        return {seat,ear};
    }

    // On the outer dome replace two rectangles with rings growing directly
    // out of the cap. The inside, locating pins and magnet seats stay fixed.
    function dome(inside) {
        const ears=!inside && crownEars;
        const height=inside ? 17.54 : 20.2;
        const count=draft ? 19 : 38, step=PI/(2*count);
        const rabbit=p.earType===3 && !magnetic;
        const start=magnetic ? left : half.findIndex(a=>a>=.14);
        const end=magnetic ? earLeft : half.findIndex(a=>a>=(rabbit ? .96 : 1.36));
        const bottom=draft ? 1 : 2, top=(magnetic ? 26 : 24)/(draft ? 2 : 1);
        const grid=[];
        for (let j=0;j<count;j++) {
            const b=step*j, d=height*sin(b), t=smooth((d-1.7)/7);
            const ring=angles.map((a,i)=>{
                const column=min(i,n-i);
                if (ears && j>bottom && j<top && column>start && column<end) return -1;
                const [ox,ov]=openingAt(a);
                const x=inside ? blend(ox,(rx-2.68)*sin(a),t) : rx*sin(a);
                const v=inside ? blend(ov,(rz-2.68)*cos(a),t) : rz*cos(a);
                return point(...seam(x*cos(b),v*cos(b),d));
            });
            if (j) join(grid[j-1],ring,inside);
            grid.push(ring);
        }
        const pole=point(...seam(0,0,height));
        const last=grid[count-1];
        for (let i=0;i<n;i++) {
            const a=last[i], b=last[(i+1)%n];
            if (inside) triangles.push(b,a,pole);
            else triangles.push(a,b,pole);
        }
        if (ears) for (const side of [1,-1]) crownEar(side);
        return grid[0];

        function crownEar(side) {
            const a0=rabbit ? .545 : .76, da=rabbit ? .273 : .438;
            const b0=rabbit ? .54 : .51, db=rabbit ? .167 : .213;
            const length=(rabbit ? 34 : 15.7)*earLength;
            const edge=[];
            const add=(i,j)=>{
                const a=half[i], b=step*j;
                const angle=atan2((b-b0)/db,(a-a0)/da);
                edge.push({a,b,u:cos(angle),v:sin(angle),id:grid[j][side>0 ? i : n-i]});
            };
            for (let i=start;i<end;i++) add(i,bottom);
            for (let j=bottom;j<top;j++) add(end,j);
            for (let i=end;i>start;i--) add(i,top);
            for (let j=top;j>bottom;j--) add(start,j);
            if (magnetic) return mount.seat(side,edge);
            let row=edge.map(e=>e.id);
            function layer(fn) {
                const ring=edge.map(fn);
                join(row,ring,side<0);
                row=ring;
            }
            function scalp(a,b) {
                return seam(rx*sin(a)*cos(b),rz*cos(a)*cos(b),height*sin(b));
            }
            const steps=draft ? 3 : 6;
            for (let j=1;j<=steps;j++) {
                const t=j/steps;
                layer(({a,b,u,v})=>{
                    const [x,y,z]=scalp(blend(a,a0+1.21*da*u,t),blend(b,b0+1.21*db*v,t));
                    return point(side*x,y,z);
                });
            }
            function loft(u,v,t,roll) {
                const r=roll+(rabbit ? sqrt(1-t**5)*(1+.25*sin(PI*t)+.31*t*t) :
                    sqrt((1-t)*(1-.38*t))*(1-.075*sin(PI*t)));
                const hollow=fade((t-.028)/.223)*fade((.973-t)/.184);
                const front=max(0,-v);
                const bowl=v+hollow*(1.36*front**5-.14*front**2);
                const [x,y,z]=scalp(a0+da*u*r,b0+db*bowl*r);
                const turn=u*r*sin(PI*t)*(rabbit ? 1.25 : 2.05);
                const spread=length*sin(earAngle)*t+(rabbit ? .67*sin(PI*t) : 0);
                return point(side*(x+spread),y+(rabbit ? 4.2*t*t : .91*t)-turn,z+length*cos(earAngle)*t);
            }
            // Start tangent to the scalp and turn into the ear wall, then
            // concentrate the last rows around the rounded tip.
            const fillet=draft ? 5 : 10, rows=draft ? 22 : 53;
            for (let j=1;j<=fillet;j++) {
                const a=PI*j/(2*fillet);
                layer(({u,v})=>loft(u,v,.08*(1-cos(a)),.21*(1-sin(a))));
            }
            for (let j=1;j<rows;j++) {
                const t=.08+.92*sin(PI*j/(2*rows));
                layer(({u,v})=>loft(u,v,t,0));
            }
            const tip=loft(0,0,1,0);
            for (let i=0;i<row.length;i++) {
                const a=row[i], b=row[(i+1)%row.length];
                if (side<0) triangles.push(b,a,tip);
                else triangles.push(a,b,tip);
            }
        }
    }
    // The front of a cupped ear can face the cap centre. Mark the
    // complete outer surface so the viewer shades it as exposed skin.
    const capEdge=dome(false), capSkinCount=vertices.length/3;
    rim(capEdge,dome(true),true);
    const cap=finish('头盖');
    cap.exposedCount=capSkinCount;
    return magnetic ? [face,cap,mount.ear(1),mount.ear(-1)] : [face,cap];
}
</script>
<script id="bjd-body">
// The 1/3 pattern uses millimetres. Only the finished radial clearance is
// independent of doll size. The neck matches the head across body proportions.
function makeBody(p,draft=false,legPreviewBase) {
    const {sqrt, sin, cos, exp, asin, acos, PI, min, max, abs, hypot} = Math;
    const unit = 3*p.scale*p.height/100, gap = p.clearance/unit;
    const bore = p.cord*50/p.height, neck = neckRadius(p.scale)/unit;
    const w = p.limbWidth/100, fullness = (p.chest-100)/15, waist = p.waist/100, hips = p.hips/100;
    const lengths = legLengths(p);
    const ankleZ = 27, kneeZ = ankleZ+lengths.calf, hipZ = kneeZ+lengths.thigh;
    const baseZ = hipZ+84, shoulderZ = baseZ+54.35, neckZ = baseZ+109.06, neckY = 2.8;
    const elbowZ = shoulderZ-102*p.armLength/100, wristZ = elbowZ-91*p.armLength/100;
    const hipX = 25.6*hips, shoulderX = 51.325*p.shoulders/100;
    const waistBall = 28.86*(.95+.05*waist), waistY = -6.95, waistZ = baseZ-1.6;
    const shoulderBall = 16*w, hipBall = min(21.2*w,hipX-3.7);
    const smooth = t => t<0 ? 0 : t>1 ? 1 : t*t*(3-2*t);
    const mix = (a,b,t) => a+(b-a)*t;
    const bell = t => exp(-t*t);
    const meshes = [];
    let verts = [], faces = [];
    function vertex(x,y,z) {
        verts.push(x,y,z);
        return verts.length/3-1;
    }
    function finish(name, joints, side=0) {
        const positions = new Float32Array(verts.length);
        for (let i=0;i<verts.length;i++) positions[i]=verts[i]*unit;
        const indices = new Uint32Array(faces);
        if (side>=0) meshes.push({name:joints ? '左'+name : name, positions, indices, joints, side:1});
        if (joints && side<=0) {
            const mirrored = positions.slice(), reversed = indices.slice();
            for (let i=0; i<mirrored.length; i+=3) mirrored[i] *= -1;
            for (let i=0; i<reversed.length; i+=3) {
                reversed[i] = indices[i+1];
                reversed[i+1] = indices[i];
            }
            meshes.push({name:'右'+name,positions:mirrored,indices:reversed,joints,side:-1});
        }
        verts = [];
        faces = [];
    }
    const circle = (n,phase=0) => Array.from({length:n},(_,i) => phase+2*PI*i/n);
    function join(a,b,flipFrom=Infinity) {
        for (let i=0;i<a.length;i++) {
            const j = (i+1)%a.length;
            if (a[i]===null || a[j]===null || b[i]===null || b[j]===null) continue;
            if (i<flipFrom) faces.push(a[i],a[j],b[j], a[i],b[j],b[i]);
            else faces.push(a[i],a[j],b[i], a[j],b[j],b[i]);
        }
    }
    function oval(angles,x,y,z,rx,ry=rx) {
        return angles.map(t=>vertex(x+rx*cos(t),y+ry*sin(t),z));
    }
    // Interpolate anatomical cross sections with cubic Hermite tangents.
    function sections(rows,subdivisions,emit) {
        for (let i=0;i<rows.length-1;i++) {
            const a=rows[max(0,i-1)], b=rows[i], c=rows[i+1], d=rows[min(rows.length-1,i+2)];
            for (let j=0;j<subdivisions;j++) {
                const t=j/subdivisions, s=1-t;
                emit(b.map((v,k)=>mix(v,c[k],t*t*(1+2*s))+0.5*s*t*(s*(c[k]-a[k])-t*(d[k]-v))));
            }
        }
        emit(rows[rows.length-1]);
    }
    // A run of rings goes up the outside, around the ball, down the
    // continuous elastic channel and back through the matching concave seat.
    function tube(flipFrom) {
        let first, last;
        return {
            add(ring) {
                if (last) join(last,ring,flipFrom);
                else first=ring;
                last=ring;
            },
            close() { join(last,first,flipFrom); }
        };
    }
    function sphere(angles,loft,x,y,z,r,start,end,count) {
        for (let i=0;i<=count;i++) {
            const a=mix(start,end,i/count);
            loft.add(oval(angles,x,y,z+r*sin(a),r*cos(a)));
        }
    }
    // Smooth only the shared webs of branching lofts. Follow the
    // quadrilateral edges, leaving the open ends of the patches fixed.
    function fair(patches,passes,support=[]) {
        const neighbors=new Map(), weights=new Map();
        function link(i,j) {
            if (!neighbors.has(i)) neighbors.set(i,new Set());
            if (!neighbors.has(j)) neighbors.set(j,new Set());
            neighbors.get(i).add(j);
            neighbors.get(j).add(i);
        }
        for (const rows of patches) {
            for (let j=0;j<rows.length;j++) {
                const row=rows[j];
                for (let i=0;i<row.length;i++) {
                    weights.set(row[i],smooth((rows.length-1-j)/(rows.length-1)));
                    link(row[i],row[(i+1)%row.length]);
                    if (j>0) link(row[i],rows[j-1][i]);
                }
            }
        }
        for (let j=0;j<support.length;j++) {
            const row=support[j];
            for (let i=0;i<row.length;i++) {
                const a=row[i], b=row[(i+1)%row.length];
                if (a===null) continue;
                if (b!==null) link(a,b);
                if (j>0 && support[j-1][i]!==null) link(a,support[j-1][i]);
            }
        }
        // Blend the base of the thumb into adjacent palm rows as well.
        if (support.length) {
            const depth=draft?4:8;
            let front=patches[0][0];
            for (let i=1;i<depth;i++) {
                const next=[];
                for (const p of front) {
                    for (const q of neighbors.get(p)) {
                        if (weights.has(q) || neighbors.get(q).size<4) continue;
                        weights.set(q,smooth(1-i/depth));
                        next.push(q);
                    }
                }
                front=next;
            }
        }
        const nodes=[];
        for (const [i,adjacent] of neighbors)
            if (weights.get(i)) nodes.push({id:3*i,weight:.69*weights.get(i),links:Array.from(adjacent,k=>3*k)});
        const next=new Float64Array(nodes.length*3);
        for (let step=0;step<passes;step++) {
            for (let i=0;i<nodes.length;i++) {
                const {id,links,weight}=nodes[i];
                let x=0,y=0,z=0;
                for (const j of links) {
                    x+=verts[j];
                    y+=verts[j+1];
                    z+=verts[j+2];
                }
                next[3*i]=mix(verts[id],x/links.length,weight);
                next[3*i+1]=mix(verts[id+1],y/links.length,weight);
                next[3*i+2]=mix(verts[id+2],z/links.length,weight);
            }
            for (let i=0;i<nodes.length;i++) {
                const id=nodes[i].id;
                verts[id]=next[3*i];
                verts[id+1]=next[3*i+1];
                verts[id+2]=next[3*i+2];
            }
        }
    }
    const torsoAngles=circle(draft ? 72 : 144,-PI/2);
    function trunk() {
        const loft=tube(), shoulder=shoulderBall+gap;
        const rimX=shoulderX-.47*shoulderBall;
        const shoulderShift=rimX-43.74;
        const waistR=waistBall+gap;
        const opening=asin((baseZ-waistZ)/waistR);
        const arc=a=>opening+(.187+.012*cos(a)**2)*cos(2*a)**2;
        // Concave lower seat. Raise the centre of each quadrant to give
        // the abdomen room to pivot under the scalloped lower edge.
        for (let j=0;j<=18;j++) {
            loft.add(torsoAngles.map(a=>{
                const phi=mix(.786,arc(a),j/18), r=waistR*cos(phi);
                return vertex(r*cos(a),waistY+r*sin(a),waistZ+waistR*sin(phi));
            }));
        }
        const profile=[
            // Level, half-width, front, back and depth at the sides.
            [10,35.13,-38.16,25.2,-6.2],[13,36.64,-39.68,25.7,-6.2],
            [18,38.47,-41.26,25.86,-6.11],[25,39.3,-39.35,26.56,-5.7],
            [34,40.5,-34.51,27.29,-4.31],[43,42.6,-30.42,26.21,-2.44],
            [54.35,43.72,-24.05,23.32,-.4],[63,43.64,-20.86,22.31,.92],
            [68,43.5,-17.06,20.1,1.8],[70,41.7,-15.51,19.35,2.3],
            [73,33,-13.68,18.35,2.4],[76,20.08,-11.66,17.18,2.54],
            [80,15.22,-10.14,16.78,2.85],[86,13.73,-10,16.53,3],
            [91,13.39,-10.6,16.4,3],[97,13.36,-11.05,16.3,2.8],
            [105,13.46,-10.62,16.25,2.8]
        ];
        function station(z) {
            let i=1;
            while (profile[i+1][0]<z) i++;
            const a=profile[i-1], b=profile[i], c=profile[i+1], d=profile[i+2];
            const h=c[0]-b[0], t=(z-b[0])/h;
            function f(j) {
                const p=h*(c[j]-a[j])/(c[0]-a[0]), q=h*(d[j]-b[j])/(d[0]-b[0]);
                return mix(b[j],c[j],smooth(t))+t*(1-t)*(p*(1-t)-q*t);
            }
            return [f(1),f(2),f(3),f(4)];
        }
        function contour(a,z,row) {
            const [rx,front,back,dy]=row, s=sin(a), c=cos(a), u=abs(c);
            const clavicle=bell((z-60.5-10*u)/2.4);
            const low=1-smooth((z-30)/39);
            const x=(rx+shoulderShift*(.48+.52*smooth((z-17)/23))*(1-smooth((z-69)/10)))
                *c*(1+(.14+.2*low)*s*s);
            const w=abs(x);
            let y=dy+(s<0?dy-front:back-dy)*s*(1+(.12+.32*low)*c*c);
            if (s<0) {
                const rise=bell((z-17.1)/16.8);
                const depth=2.37+(fullness<0?1.6:7.52)*fullness;
                const hollow=1.21*bell(w/3.2)*bell((z-56)/9.3);
                const tendon=1.31*bell((sqrt(w*w+2.4)-4.5-.24*(z-62))/2.8)*bell((z-75)/15);
                const pad=max(0,-fullness)*(1.63+.66*max(0,1/unit-1))*bell(w/12)*bell((z-11.4)/6.63);
                y+=s*(pad+depth*rise*bell((sqrt(w*w+2.4)-16.9)/13.7)+1.53*min(0,fullness)*rise
                    +2.22*clavicle*(1-bell(w/5.8))+tendon-hollow-1.05*bell(w/4.6)*bell((z-29)/12.4));
            } else {
                // Keep material over the rear of the inclined hook passage.
                if (p.neckType) y+=.9*s*bell(w/10.2)*bell((z-77)/7.4);
                // Preserve stock behind the waist seat on the smaller bodies.
                const pad=1.65*max(0,1/unit-1)*bell(w/11)*bell((z-13)/9);
                y-=s*(2.27*bell(w/9.56)*bell((z-14)/17.41)+.57*bell(w/4.1)*bell((z-32)/22)-pad);
            }
            return [x,y];
        }
        const bottom=station(13), above=station(13.15);
        for (let j=1;j<=9;j++) {
            const t=j/9;
            loft.add(torsoAngles.map(a=>{
                const phi=arc(a), r=waistR*cos(phi), h=waistR*sin(phi)+waistZ-baseZ;
                const [x,y]=contour(a,13,bottom);
                const [xt,yt]=contour(a,13.15,above);
                const x0=r*cos(a), y0=waistY+r*sin(a), span=max(2.65,1.13*hypot(x-x0,y-y0));
                const d=1.2*(13-h)/.15;
                function fillet(u,v,s,k) {
                    return mix(u,v,smooth(t))+t*(1-t)*(span*s*(1-t)-d*(k-v)*t);
                }
                return vertex(fillet(x0,x,cos(a),xt),fillet(y0,y,sin(a),yt),baseZ+mix(h,13,t*t*(1.8-.8*t)));
            }));
        }
        function skin(z) {
            const row=station(z);
            loft.add(torsoAngles.map(a=>vertex(...contour(a,z,row),baseZ+z)));
        }
        for (let i=1;i<13;i++) skin(mix(13,34.35,i/13));
        // The socket patch spans both sides of one hollow chest. The two
        // shoulder holes, neck and waist share the same interior space.
        function shoulders(inside) {
            const rows=[], count=draft?14:26, k=draft?11:21;
            const q=torsoAngles.length/4;
            for (let j=0;j<=count;j++) {
                const t=(2*j/count-1), h=t*(inside?15:20);
                const z=h+54.35, section=station(z);
                const row=torsoAngles.map((a,i)=>{
                    if (j>0 && j<count && abs(i%(2*q)-q)<k) return null;
                    if (!inside) return vertex(...contour(a,z,section),baseZ+z);
                    const w=min(31.3+.44*shoulderShift,shoulderX-shoulder-3.8)-6.6*max(0,t)**3;
                    const r=14.48-3.11*t+1.4*t*t;
                    return vertex(w*cos(a),r*sin(a)*(1+.26*cos(a)**2)-1.34+2*t,baseZ+z);
                });
                rows.push(row);
            }
            for (const row of inside ? rows.slice().reverse() : rows) loft.add(row);
            return [q,3*q].map(i=>{
                const ring=[];
                for (let u=i-k;u<i+k;u++) ring.push(rows[0][u]);
                for (let j=0;j<count;j++) ring.push(rows[j][i+k]);
                for (let u=i+k;u>i-k;u--) ring.push(rows[count][u]);
                for (let j=count;j>0;j--) ring.push(rows[j][i-k]);
                return ring;
            });
        }
        const exterior=shoulders(false);
        for (const z of [75,75.7,76.5,77.3,78.4,79.6,81,82.6,84.5,86.5,88.5,90.5,92.6]) skin(z);
        const neckBand=(z,x,y,offset=0)=>loft.add(oval(torsoAngles,0,neckY+offset,z,x,y));
        const start=-.445;
        const entry=neckZ+neck*sin(start);
        const last=station(92.6);
        for (let i=1;i<7;i++) {
            const t=i/7, dy=neck*cos(start);
            loft.add(torsoAngles.map(a=>{
                const [x,y]=contour(a,92.6,last);
                const k=mix(smooth(t),t,.51);
                const r=dy-.026*neck*sin(t*PI);
                return vertex(mix(x,r*cos(a),k),mix(y,neckY+r*sin(a),k),mix(baseZ+92.6,entry,t));
            }));
        }
        if (p.neckType) {
            // Stop the bearing at a flat ledge. The oval pilot prevents
            // the resting plate from following the hook as it turns.
            const {tilt,shoulder,pilotX,depth}=plateSeat;
            const lip=asin(shoulder);
            for (let j=0;j<=19;j++) {
                const t=j/19, phi=mix(start,lip,t), r=neck*cos(phi);
                loft.add(torsoAngles.map(a=>{
                    const [x,y,z]=neckPoint(r*cos(a),r*sin(a),neck*sin(phi),tilt*t);
                    return vertex(x,neckY+y,neckZ+z);
                }));
            }
            const hole=(x,y,z,angle=tilt)=>loft.add(torsoAngles.map(a=>{
                const c=cos(a),s=sin(a),r=ellipseRadius(c,s,x,y);
                const [u,v,h]=neckPoint(c*r,s*r,z,angle);
                return vertex(u,neckY+v,neckZ+h);
            }));
            const x=neck*pilotX+gap, y=.516*neck;
            hole(x,y,neck*shoulder);
            hole(x,y,neck*(shoulder-depth)-gap);
            hole(.635*neck,.56*neck,0,tilt*.55);
            // Follow the lower bend of the hook below the inclined rim.
            loft.add(oval(torsoAngles,0,neckY+.16*neck,neckZ-.54*neck,.63*neck,.555*neck));
            loft.add(oval(torsoAngles,0,neckY+.26*neck,neckZ-1.05*neck,.62*neck,.49*neck));
            loft.add(oval(torsoAngles,0,neckY+.37*neck,neckZ-1.62*neck,.64*neck,.416*neck));
            // A broad lower bend travels in the inclined opening even
            // before the top of the hook reaches the slot. Round off
            // the back of the channel where it opens into the torso.
            function throat(z,rx,ry,back) {
                loft.add(torsoAngles.map(a=>{
                    const c=cos(a),s=sin(a);
                    const y=s+.435*max(0,s)*c*c;
                    return vertex(rx*c,neckY+back+ry*(y-1),z);
                }));
            }
            throat(neckZ-2.02*neck,.709*neck,.45*neck,min(.867*neck,12.16));
            throat(baseZ+78.4,10.46,7.88,min(.975*neck,12.19));
            throat(baseZ+73.6,11.9,10.18,min(.981*neck,13.49));
            neckBand(baseZ+70.9,16.2,11.53,max(0,.984*neck-11.53));
        } else {
            // Opposing U-shaped reliefs on the neck leave room to tip the cord.
            const groove=a=>.445+.112*cos(a)**2+.34*bell(sin(a)/.193);
            for (let i=0;i<=23;i++) {
                loft.add(torsoAngles.map(a=>{
                    const phi=mix(start,acos(groove(a)),i/23), r=neck*cos(phi);
                    return vertex(r*cos(a),neckY+r*sin(a),neckZ+neck*sin(phi));
                }));
            }
            for (const t of [.31,.63,1]) {
                loft.add(torsoAngles.map(a=>{
                    const q=groove(a);
                    return vertex(neck*mix(q,.551,t)*cos(a),neckY+neck*mix(q,.431,t)*sin(a),
                        neckZ+neck*mix(sqrt(1-q*q),.22,t));
                }));
            }
            neckBand(neckZ-.8*neck,neck*.55,neck*.435);
            neckBand(baseZ+85.6,7.62,6.23);
            neckBand(baseZ+78.4,8.77,7.85);
            neckBand(baseZ+73.6,11.6,9.52);
            neckBand(baseZ+70.9,16.2,11.53);
        }
        const interior=shoulders(true);
        for (let i=1;i<=13;i++) {
            const t=i/13, z=mix(39.35,24.5,t);
            const x=min(31.3+.44*shoulderShift,shoulderX-shoulder-3.8);
            loft.add(torsoAngles.map(a=>{
                const u=cos(a), s=sin(a);
                const r=mix(x,29.62+.25*shoulderShift,t);
                const depth=23.84+6*max(0,fullness)*bell((abs(u)-.48)/.38);
                const dy=mix(-3.34,-7.63,t);
                const y=dy+s*mix(18.99*(1+.26*u*u),s<0?depth:19.6,smooth(t));
                return vertex(r*u,y,baseZ+z);
            }));
        }
        loft.add(oval(torsoAngles,0,waistY,baseZ+21.85,26.42,23.33));
        loft.close();

        const lip=acos((shoulderX-rimX)/shoulder);
        for (let i=0;i<2;i++) {
            const side=1-2*i;
            const dirs=exterior[i].map(id=>{
                const y=verts[id*3+1], z=verts[id*3+2]-shoulderZ, r=hypot(y,z);
                return [y/r,z/r];
            });
            let previous=exterior[i];
            function add(next) { join(previous,next); previous=next; }
            const edge=shoulder*sin(lip);
            for (let j=1;j<=10;j++) {
                const t=j/10;
                add(dirs.map(([dy,dz],k)=>{
                    const id=exterior[i][k]*3;
                    const y=mix(verts[id+1],dy*(edge+.78),t);
                    const z=mix(verts[id+2]-shoulderZ,dz*(edge+.78),t);
                    // Re-evaluate the chest surface here to keep the edge of
                    // the rectangular parameter patch tangent to the shell.
                    const row=station(z+54.35);
                    let lo=-PI/2, hi=PI/2;
                    for (let n=0;n<(draft?9:13);n++) {
                        const mid=(lo+hi)/2;
                        if (contour(mid,z+54.35,row)[1]<y) lo=mid;
                        else hi=mid;
                    }
                    const wall=contour((lo+hi)/2,z+54.35,row)[0];
                    const weight=smooth(t/.57)*(1-smooth((hypot(y,z)-edge-.78)/10.4));
                    const x=mix(wall,rimX-.45,weight);
                    return vertex(side*x,y,shoulderZ+z);
                }));
            }
            const ring=(x,r)=>dirs.map(([dy,dz])=>vertex(side*x,r*dy,shoulderZ+r*dz));
            for (let j=0;j<=14;j++) {
                const phi=mix(lip,asin(.537*shoulderBall/shoulder),j/14);
                add(ring(shoulderX-shoulder*cos(phi),shoulder*sin(phi)));
            }
            add(ring(shoulderX-1.06*shoulder,.532*shoulderBall));
            join(previous,interior[i]);
        }
        finish('上身');
        meshes[0].neckCenter=[0,neckY*unit,neckZ*unit];
    }

    function neckPlate() {
        const {depth,shoulder,rimX,rimY,pilotX,pilotY,thickness}=plateSeat;
        const spec=hookSpec(p);
        const end=spec.opening/(2*unit), straight=(spec.length-spec.opening)/(2*unit);
        const drop=.37*spec.wire/unit, top=neck*thickness;
        const loft=tube();
        const samples=circle(draft?96:192).map(a=>{
            const c=cos(a), s=sin(a);
            // Ray against a true capsule. A round wire of the specified
            // width has the same allowance at the ends and on the flats.
            const slot=abs(s)*straight>=abs(c)*end ? end/abs(s)
                : straight*abs(c)+sqrt(end*end-(straight*s)**2);
            const rim=neck*ellipseRadius(c,s,rimX,rimY);
            const pilot=neck*ellipseRadius(c,s,pilotX,pilotY);
            return {c,s,slot,rim,pilot};
        });
        function ring(profile) {
            loft.add(samples.map(q=>{
                const [d,h]=profile(q);
                const [u,v,z]=neckPoint(d*q.c,d*q.s,h+neck*shoulder);
                return vertex(u,neckY+v,neckZ+z);
            }));
        }
        ring(({pilot})=>[pilot-.026*neck,-depth*neck]);
        ring(({pilot})=>[pilot,-(depth-.035)*neck]);
        ring(({pilot})=>[pilot,0]);
        ring(({rim})=>[rim-.014*neck,0]);
        ring(({rim})=>[rim,.04*neck]);
        // Across the long opening, two radiused saddles carry the wire
        // after a quarter-turn. Maintain stock underneath each saddle.
        const panels=draft ? 6 : 12;
        for (let j=0;j<=panels;j++) {
            ring(({c,rim,slot})=>{
                const d=mix(rim,slot,j/panels), x=c*d;
                const notch=max(0,sqrt(max(0,end*end-x*x))-(end-drop));
                return [d,top-notch];
            });
        }
        ring(({slot})=>[slot,-depth*neck]);
        loft.close();
        finish('S钩脖卡');
        const plate=meshes[meshes.length-1];
        plate.hook=spec;
        plate.bedNormal=[sin(plateSeat.tilt),-cos(plateSeat.tilt)];
    }
    function pelvis() {
        // Mirror the quad diagonals around the sagittal plane. Otherwise
        // the same sparse preview rings leave a ridge on just one side.
        // Keep this small patch at full resolution during a drag so the
        // join at the waist remains in the same place on release.
        const pelvisAngles=circle(144,-PI/2);
        const half=pelvisAngles.length/2;
        const loft=tube(half);
        // One shared bridge divides the pelvis into left and right seats.
        // The two smaller inner loops open into the common elastic channel.
        const rx=46.04*hips, ry=30.5*hips, rise=5.833*hips;
        const belt=[];
        // Two overlapping lobes give the lower back a horizontal tangent
        // on the centreline. Share the profile with the first waist ring.
        const glutes=c=>bell((c-.47)/.34)+bell((c+.47)/.34)-.21*bell(c/.125);
        function split(inner) {
            const h=inner?29:32, z=hipZ+h;
            const y=inner?15.7:ry, x=inner?hipX+10:rx;
            const ring=pelvisAngles.map(a=>{
                const s=sin(a), c=cos(a);
                const back=inner?0:rise*glutes(c)*max(0,s);
                return vertex(x*c,y*s+back,z);
            });
            loft.add(ring);
            if (!inner) belt.push(ring);
            const bridge=[];
            for (let i=1;i<31;i++) {
                const t=i/31;
                bridge.push(vertex(0,y*(1-2*t),z-(inner?0:17)*sin(PI*t)));
            }
            return [ring.slice(0,half+1).concat(bridge),ring.slice(half).concat(ring[0],bridge.reverse())];
        }
        const outer=split(false);
        // Run a continuous cubic profile from the hips through the waist
        // to the equator. At the top the tangent is vertical and the
        // curvature matches the sphere. Only the bearing is circular.
        const r=waistBall, pitch=(waistZ-hipZ-32)/6, arc=pitch*pitch/(6*r);
        const width=25.4*(.28+.72*waist), depth=22.14*(.42+.58*waist);
        const rows=[
            // Half width, half depth, centre Y and lower back fullness.
            [rx,ry,0,rise],
            [42.26*hips,29.36*hips,-1.17,2.98*hips],
            [35.58*hips,26.18*hips,-3.38,.52*hips],
            [width+2.17,depth+.95,-4.79,0],
            [width-.79,depth-.52,-5.94,0],
            [r-2*arc,r-2*arc,waistY,0],
            [r+arc,r+arc,waistY,0],
            [r-2*arc,r-2*arc,waistY,0]
        ];
        rows.unshift(rows[0].map((u,i)=>2*u-rows[1][i]));
        // Inset the exposed part of the ball. The recess fades away
        // before the load-bearing band inside the upper torso.
        function flank(a,z) {
            const above=(z-waistZ)/r;
            const span=.39+.08*sin(a)**2;
            return (.61+1.79*sin(a)**2)*bell((above+.11)/span)
                *(1-smooth((above-.035)/.32));
        }
        const count=9;
        for (let j=1;j<6*count;j++) {
            const k=Math.floor(j/count), t=j/count-k, z=32+pitch*j/count;
            const b=rows.slice(k,k+4);
            const weights=basis(t);
            const [x,y,dy,back]=b[0].map((_,i)=>b.reduce((sum,row,n)=>sum+weights[n]*row[i],0));
            const row=pelvisAngles.map(a=>{
                const c=cos(a), s=sin(a), u=x*c;
                const taper=1-smooth((z-57)/23);
                const navel=1.89*bell(u/2.3)*bell((z-50.2)/2.52);
                const abdomen=1.46*bell(u/12.36)*bell((z-47.3)/8.91);
                const oblique=.68*bell((abs(u)-15.2-.44*(55-z))/6.45)*bell((z-58)/11.64);
                const spine=.91*bell(u/6.7)*bell((z-65)/11.4);
                const curve=s<0 ? (abdomen-navel+oblique)*taper : back*glutes(c)-spine*taper;
                const d=flank(a,hipZ+z);
                return vertex(u-c*d,dy+(y+curve-d)*s,hipZ+z);
            });
            loft.add(row);
            if (j<=count+3) belt.push(row);
        }
        for (let j=0;j<=26;j++) {
            const t=.907*j/26, z=waistZ+r*sin(t);
            loft.add(pelvisAngles.map(a=>{
                const radius=r*cos(t)-flank(a,z);
                return vertex(radius*cos(a),waistY+radius*sin(a),z);
            }));
        }
        loft.add(oval(pelvisAngles,0,waistY,waistZ+r*.706,16.24,15.35));
        for (const [z,x,y,dy] of [[86,21.1,18.8,waistY],[65,18.6,13.39,-5.98],
            [52,22.6,15.8,-4],[42,30.2,17.3,-2],[33,hipX+9.4,16.6,0]]) {
            loft.add(oval(pelvisAngles,0,dy,hipZ+z,x,y));
        }
        const inner=split(true), patches=[belt];
        for (let i=0;i<2;i++) {
            const side=1-2*i, x=hipX*side, r=hipBall+gap;
            const angles=outer[i].map(id=>Math.atan2(verts[3*id+1],verts[3*id]-x));
            const leg=tube(i===0 ? Infinity : 0);
            leg.add(inner[i]);
            // The raised front edge clears the thigh in flexion. Sweep
            // the rear lower in the middle, rising toward both sides.
            const rim=angles.map(a=>{
                const c=side*cos(a), s=sin(a), front=max(0,-s);
                const rear=max(0,s);
                return .161+.319*max(0,c)**2+.105*max(0,-c)**2-.077*rear*rear+.74*front*front+.228*front*max(0,-c);
            });
            for (let j=0;j<=17;j++) {
                leg.add(angles.map((a,k)=>{
                    const phi=mix(acos(.46*hipBall/r),rim[k],j/17);
                    return vertex(x+r*cos(phi)*cos(a),r*cos(phi)*sin(a),hipZ+r*sin(phi));
                }));
            }
            // Carry each rear outline from the cup to the waist with a
            // cubic tangent to the belt. Pull the bridge in more gently
            // so the two sides meet without a ridge down the centre.
            const guides=angles.map((a,k)=>{
                const id=3*outer[i][k], c=side*cos(a), s=sin(a);
                const lip=min(hipX-.82,r*cos(rim[k])+1.94);
                const start=[x+side*lip*c,lip*s,hipZ+r*sin(rim[k])];
                const end=verts.slice(id,id+3), dz=end[2]-start[2];
                const lower=[start[0]+side*max(0,c)*5.87,start[1]+9.51*max(0,s),start[2]+dz*.224];
                const upper=end.slice();
                const weight=smooth((s+.65)/.89)*smooth(side*end[0]/16);
                if (k<=half) {
                    const next=3*belt[1][(i*half+k)%pelvisAngles.length];
                    for (let m=0;m<3;m++) upper[m]+=(end[m]-verts[next+m])*.35*dz*count/pitch;
                }
                return t=>{
                    const h=sin(t*PI), q=1-t;
                    const curve=m=>q**3*start[m]+3*t*q*(q*lower[m]+t*upper[m])+t**3*end[m];
                    const u=mix(start[0],end[0],t)+side*3.4*h*max(0,c);
                    const v=mix(start[1],end[1],t)+s*h*(s>0 ? 6.8 : 1.03);
                    return [mix(u,curve(0),weight),mix(v,curve(1),weight),mix(mix(start[2],end[2],t),curve(2),weight)];
                };
            });
            // Round only the outside lip. The spherical contact surface and
            // its edge stay at the selected running clearance.
            const steps=20;
            for (let j=0;j<3;j++) {
                const t=j/3;
                leg.add(guides.map((sample,k)=>{
                    const p=sample(0), q=sample(1/steps), a=angles[k];
                    const d=.91*(1-t)**2;
                    return vertex(mix(p[0],q[0],t*t)-d*cos(a),mix(p[1],q[1],t*t)-d*sin(a),mix(p[2],q[2],t*t));
                }));
            }
            const haunch=[];
            for (let j=1;j<steps;j++) {
                const row=guides.map(sample=>vertex(...sample(j/steps)));
                leg.add(row);
                haunch.push(row);
            }
            leg.add(outer[i]);
            patches.push([outer[i],...haunch.reverse()]);
        }
        fair(patches,49);
        finish('下身');
    }
    const angles=circle(draft ? 36 : 72);
    const hip=[hipX,0,hipZ,hipBall], shoulder=[shoulderX,0,shoulderZ,shoulderBall];
    const elbowX=max(shoulderX+15.3,48.8*hips+12.3*w+5.1);
    // Leave room for the folded thumb even at the widest thigh setting.
    const wrist=[max(shoulderX+24,elbowX+6.6,hipX+2.5+47*w),-7,wristZ,8.85*w];
    const ankle=[hipX+6,0,ankleZ,11.65*w];
    const elbowHigh=[elbowX,3.8,elbowZ+6.45*w,10.23*w];
    const elbowLow=[elbowX,3.8,elbowZ-6.45*w,10.23*w];
    const kneeHigh=[hipX+2,-3,kneeZ+10.85*w,14.55*w];
    const kneeLow=[hipX+2,-3,kneeZ-10.85*w,14.0*w];

    // Pivots are stored in the coordinates of the printable parts. Each
    // chain runs from the distal hinge towards the torso, in rotation order.
    function hinge(center,axis,key,ratio) {
        return {center:center.slice(0,3).map(v=>v*unit),axis,key,ratio};
    }
    const arm=[hinge(shoulder,1,'lift',-1)];
    const elbow=[hinge(elbowHigh,0,'bendArm',-.5),...arm];
    const forearm=[hinge(elbowLow,0,'bendArm',-.5),...elbow];
    const thigh=[hinge(hip,0,'sit',-1)];
    const knee=[hinge(kneeHigh,0,'bendKnee',.5),...thigh];
    const shin=[hinge(kneeLow,0,'bendKnee',.5),...knee];

    // A superelliptic aperture extends between the cord bore and one
    // side of a ball. The longer side faces the direction of flexion.
    function slotRadius(a,halfWidth,forward,backward) {
        return (abs(cos(a)/halfWidth)**6+abs(sin(a)/(sin(a)>0?forward:backward))**6)**(-1/6);
    }
    function slotAngle(a,r,dir) {
        const width=max(1.08*bore,.231*r);
        const reach=min(.92*r,r-.78/unit);
        const d=slotRadius(a,width,dir>0 ? reach : width,dir>0 ? width : reach);
        return acos(d/r);
    }
    function link(name,lower,upper,dir,joints) {
        const [x,y,z,r]=lower, [,,top,R]=upper;
        const loft=tube();
        const band=(z,r,offset=0)=>loft.add(oval(angles,x,y+offset,z,r));
        // Round the outer face of the kneecap or elbow between the cups.
        function surface(a,h,radius) {
            const v=sin(a), u=(2*h-top-z)/(top-z);
            const crown=(dir>0 ? .21 : .15)*max(0,1-u*u)**2*max(0,-dir*v)**2;
            return vertex(x+cos(a)*radius,y+v*(radius+crown*r),h);
        }
        function end(h,radius,sign) {
            for (let i=0;i<=20;i++) {
                loft.add(angles.map(a=>{
                    const t=(sign<0 ? 20-i : i)/20;
                    const b=sign*mix(-.38,slotAngle(a,radius,dir),t);
                    return surface(a,h+radius*sin(b),radius*cos(b));
                }));
            }
        }
        end(z,r,-1);
        const bottom=z+r*sin(.38), ceiling=top-R*sin(.38);
        for (let i=1;i<11;i++) {
            const t=i/11;
            const size=mix(r,R,t)*cos(.38), bulge=sin(t*PI);
            loft.add(angles.map(a=>surface(a,mix(bottom,ceiling,t),size*(1-.048*bulge))));
        }
        end(top,R,1);
        function slotWall(h,radius,sign) {
            loft.add(angles.map(a=>{
                const k=slotAngle(a,radius,dir), d=radius*cos(k);
                return vertex(x+.9*d*cos(a),y+.9*d*sin(a),h+sign*(.31*radius*sin(k)-.08*radius));
            }));
        }
        slotWall(top,R,1);
        band(mix(top,z,.44),bore,.12*r*dir);
        band(mix(top,z,.56),bore,.12*r*dir);
        slotWall(z,r,-1);
        loft.close();
        finish(name,joints);
    }
    // A shoulder rotates about its transverse axis. Bend its channel from
    // the arm into the torso and open a longitudinal slot towards the crown.
    function shoulderEnd(loft) {
        const [x,y,z,r]=shoulder;
        function ring(b,tilt,a) {
            const u=r*sin(b), v=r*cos(b);
            return vertex(x-u*sin(tilt)+v*cos(a)*cos(tilt),y+v*sin(a),
                z+u*cos(tilt)+v*cos(a)*sin(tilt));
        }
        for (let i=0;i<=16;i++) {
            const t=i/16;
            loft.add(angles.map(a=>ring(mix(-.855,.284,t),mix(.56,PI/2,t),a)));
        }
        for (let i=1;i<=17;i++) {
            loft.add(angles.map(a=>ring(mix(.284,slotAngle(a+PI/2,r,1),i/17),PI/2,a)));
        }
        for (let i=14;i>=0;i--) {
            const b=PI*.5*i/14, inner=mix(bore,.348*r,i/14);
            loft.add(angles.map(a=>vertex(x+r*(.58*cos(b)-.265)+inner*cos(a)*cos(b),y+inner*sin(a),
                z+r*(.58*sin(b)-.594)+inner*cos(a)*sin(b))));
        }
    }
    // Trim the front of the thigh below a longer spherical arc. This
    // keeps the hip seated as the thigh swings into a sitting position.
    const hipCut=a=>.42+.532*max(0,-sin(a))**1.55;
    function hipEnd(loft) {
        const [x,y,z,r]=hip;
        for (let i=0;i<=25;i++) {
            loft.add(angles.map(a=>{
                const b=mix(-hipCut(a),slotAngle(a,r,-1),i/25);
                return vertex(x+r*cos(b)*cos(a),y+r*cos(b)*sin(a),z+r*sin(b));
            }));
        }
        loft.add(oval(angles,x,y-.23*r,z+.06*r,.363*r));
        loft.add(oval(angles,x,y,z-.48*r,.38*r));
    }
    function shaft(name,lower,upper,joints,profile,girth=100) {
        const [x,y,z,r]=lower, [u,v,h,R]=upper;
        const acromial=upper===shoulder, proximal=acromial || upper===hip;
        const start=z+.225*(r+gap), end=h-(acromial ? 1.26*R : proximal ? .51*R : .225*(R+gap));
        const loft=tube();
        const edge=r+gap+1.64;
        const top=acromial ? .752*R : proximal ? .92*R : R+gap+1.64;
        const dx=acromial ? .467*R : 0;
        const skin=[[0,edge-.43,edge-.43,0,0],[.037,edge,edge,0,0],
            ...profile.map(([t,a,b,dx,dy])=>[t,w*a,w*b,dx*w,dy*w]),
            [.965,top+.34,top+.34,dx,0],[1,top,top,dx,0]];
        // Scallop each sleeve in the bending plane and keep the tubular
        // wall centred over the entire spherical bearing.
        const cutoff=a=>.074+.596*sin(a)**2;
        sections(skin,draft?2:4,([t,a,b,du,dv])=>{
            const f=smooth(t), cx=mix(x,u,f)+du, cy=mix(y,v,f)+dv;
            // Fade local shaping to zero before either bearing. The ball,
            // cup, slot and elastic channel retain their fitted dimensions.
            const focus=smooth((t-.065)/.36)*smooth((.95-t)/.27);
            const scale=1+(girth/100-1)*focus;
            const width=upper===hip ? min(a*scale,cx-1.12) : a*scale;
            const bottom=(r+gap)*(1-smooth(t/.19));
            const top=proximal?0:(R+gap)*(1-smooth((1-t)/.19));
            loft.add(angles.map(angle=>{
                const phi=cutoff(angle);
                const relief=upper===hip ? R*smooth((t-.76)/.24) : 0;
                const d=(bottom+top)*(1-cos(phi))+relief*(cos(.42)-cos(hipCut(angle)));
                const dz=(bottom-top)*(sin(phi)-.225)+relief*(sin(.42)-sin(hipCut(angle)));
                return vertex(cx+(width-d)*cos(angle),cy+(b*scale-d)*sin(angle),mix(start,end,t)+dz);
            }));
        });
        function cup(cx,cy,cz,ball,dir) {
            const radius=ball+gap;
            const mouth=asin(max(.408*ball,1.21*bore)/radius);
            for (let i=0;i<=16;i++) {
                loft.add(angles.map(a=>{
                    const lip=cutoff(a);
                    const t=(dir>0?16-i:i)/16;
                    const phi=dir*mix(lip,PI/2-mouth,t);
                    return vertex(cx+radius*cos(phi)*cos(a),cy+radius*cos(phi)*sin(a),cz+radius*sin(phi));
                }));
            }
        }
        if (acromial) shoulderEnd(loft);
        else if (upper===hip) hipEnd(loft);
        else cup(u,v,h,R,-1);
        // Leave a wider lumen in the middle of each hollow segment.
        const stub=acromial ? .49*R : 0;
        const wide=upper===hip?7.81*w:upper===kneeLow?6.54*w:4.65*w;
        loft.add(oval(angles,u+stub,v,h-1.38*(R+gap),max(bore,wide*.9)));
        loft.add(oval(angles,mix(x,u+stub,.62),mix(y,v,.62),mix(start,end,.62),wide));
        loft.add(oval(angles,mix(x,u+stub,.32),mix(y,v,.32),mix(start,end,.32),max(bore,wide*.87)));
        loft.add(oval(angles,x,y,z+1.37*(r+gap),bore));
        cup(x,y,z,r,1);
        loft.close();
        finish(name,joints);
    }
    // Wrist and ankle ends have an open cord slot, a closed floor and
    // a transverse hole through both cheeks. No exit in the palm or sole.
    function terminalBall([x,y,z,r],end=-.677) {
        const angles=terminalAngles;
        const width=max(.282*r,bore);
        // The slot's largest radius is cbrt(length^3 + width^3). Leave
        // stock at the ends even on a slim wrist with a large cord.
        const length=min(.793*r,max(width,Math.cbrt((r-1.38/unit)**3-width**3)));
        const pin=p.pin*50/p.height;
        const n=angles.length, m=n/2, span=11, rows=12;
        const at=(i)=>(i+n)%n;
        function wall(inside) {
            const rings=[];
            for (let j=0;j<=rows;j++) {
                const t=.355*(2*j/rows-1);
                rings.push(angles.map((a,i)=>{
                    if (j>0 && j<rows && min(i,n-i,abs(i-m))<span) return null;
                    const d=inside ? slotRadius(a,width,length,length) : r*cos(t);
                    return vertex(x+d*cos(a),y+d*sin(a),z+r*sin(t));
                }));
            }
            for (let j=0;j<rows;j++) {
                if (inside) join(rings[j+1],rings[j]);
                else join(rings[j],rings[j+1]);
            }
            const holes=[0,m].map(k=>{
                const side=k===0?1:-1;
                const edge=[];
                const add=(i,j)=>{
                    const id=rings[j][at(i)], v=side*(verts[id*3+1]-y), h=verts[id*3+2]-z;
                    const a=Math.atan2(2*j/rows-1,(i-k)/span);
                    edge.push({id,v,h,dy:cos(a),dz:sin(a)});
                };
                for (let i=k-span;i<k+span;i++) add(i,0);
                for (let j=0;j<rows;j++) add(k+span,j);
                for (let i=k+span;i>k-span;i--) add(i,rows);
                for (let j=rows;j>0;j--) add(k-span,j);
                let last=edge.map(e=>e.id);
                for (let step=1;step<=8;step++) {
                    const ring=edge.map(({v,h,dy,dz})=>{
                        const a=mix(v,pin*dy,step/8), b=mix(h,pin*dz,step/8);
                        const d=inside ? width*(1-abs(a/length)**6)**(1/6) : sqrt(r*r-a*a-b*b);
                        return vertex(x+side*d,y+side*a,z+b);
                    });
                    if (inside) join(ring,last);
                    else join(last,ring);
                    last=ring;
                }
                return last;
            });
            return {bottom:rings[0],top:rings[rows],holes};
        }
        const outer=wall(false), inner=wall(true);
        for (let i=0;i<2;i++) join(outer.holes[i],inner.holes[i]);
        let last=outer.top;
        for (let j=1;j<=15;j++) {
            const ring=angles.map(a=>{
                const end=acos(slotRadius(a,width,length,length)/r);
                const phi=mix(.355,end,j/15);
                return vertex(x+r*cos(phi)*cos(a),y+r*cos(phi)*sin(a),z+r*sin(phi));
            });
            join(last,ring);
            last=ring;
        }
        join(last,inner.top);
        last=inner.bottom;
        for (let j=1;j<=4;j++) {
            const t=PI*j/8;
            const ring=angles.map(a=>{
                const d=slotRadius(a,width,length,length);
                return vertex(x+d*cos(a)*(.79+.21*cos(t)),y+d*sin(a)*(.79+.21*cos(t)),
                    z-r*(sin(.355)+.146*sin(t)));
            });
            join(last,ring);
            last=ring;
        }
        const center=vertex(x,y,z-r*(sin(.355)+.146));
        for (let i=0;i<n;i++) faces.push(last[i],last[(i+1)%n],center);
        last=outer.bottom;
        for (let i=1;i<=6;i++) {
            const t=mix(-.355,end,i/6);
            const ring=oval(angles,x,y,z+r*sin(t),r*cos(t));
            join(ring,last);
            last=ring;
        }
        return last;
    }
    const terminalAngles=circle(72);
    function foot() {
        const [x,y,z,r]=ankle, size=.51+.49*w;
        const root=terminalBall(ankle,-.391);
        const first=verts.length/3;
        const place=(u,v,h)=>vertex(x+size*u,y+size*v,size*h);
        const local=i=>[(verts[3*i]-x)/size,(verts[3*i+1]-y)/size,verts[3*i+2]/size];
        // Each section runs from the outside edge, across the sole, over
        // the medial arch and back over the instep. The ball stays round.
        // Front Y, back Y, half width, centre X, twelve heights.
        const heel=r/size, top=z/size+sin(-.391)*heel, shift=top-22.56;
        const profile=[
            [-35.6,-35.6,15.02,-1.20, 2.87,1.74,.76,.29,.27,2.37,6.3,10.14,13.91,12.12,9.1,4.73],
            [-31.8,-31.8,14.8,-1.31, 3.69,.96,.26,-.29,-.19,2.39,6.5,10.68,15.84,14.35,11.86,6.38],
            [-26,-26,13.97,-.59, 4.55,1.04,.15,-.02,1.31,3.71,7.39,12.41,18.58,18.23,14.59,8.58],
            [-20,-20.4,12.58,.02, 5.28,1.51,.45,1.05,2.61,5.4,10.08,17.1,21.67,21.62,17.21,11.15],
            [-15.1,-14.8,11.87,.2, 7.4,1.56,.86,1.82,3.9,6.8,12.69,20.6,23.63,24,20.63,15.22],
            [-13.36,-8.62,11.5,.46, 8.86,1.72,.98,1.83,3.74,6.82,13.65,20.32,24.15,25.36,22.68,16.6],
            [-12.15,-1.13,11.25,.56, 8.62,1.56,.8,1.06,2.26,5.6,12.62,19.77,24.27,25.86,23.29,16.52],
            [-11.51,5.89,11.21,.16, 8.57,1.22,.14,-.15,.46,3.24,10.45,18.56,24.61,25.92,23.74,16.51],
            [-11.39,11.21,11.26,-.35, 9.72,1.83,.01,-.18,.5,2.84,10.72,18.07,24.17,25.28,23.25,16.9],
            [-11.38,14.54,11.31,-.38, 11.74,4.62,1.95,1.12,2.13,4.95,11.89,18.57,23.67,24.71,23.01,17.82],
            [-11.31,16.45,11.34,-.32, 14.54,8.21,6.88,5.15,6.52,8.56,14.81,19.65,23.22,24.19,22.93,19.15],
            [-11.22,16.04,11.42,-.18, 17.72,12.34,11.03,10.72,11.16,12.84,17.99,20.81,22.99,23.67,22.72,20.65],
            [-11.16,14.18,11.68,-.04, 20.8,17.87,17.06,16.37,17.19,17.93,20.71,22.42,22.87,23.16,22.79,22.3],
            [-11.09,11.96,11.47,0, 22.35,21.98,20.74,20.51,20.76,21.86,22.36,22.7,22.73,22.87,22.71,22.59]
        ];
        const roll=terminalAngles.map((a,i)=>({c:cos(a),s:sin(a),k:Math.floor(i/6),weights:basis((i%6)/6)}));
        const rows=[];
        const steps=draft ? 3 : 5;
        sections(profile,steps,([front,back,half,dx,...heights])=>{
            const toe=.23*smooth((-front-28)/10);
            const station=rows.length/steps+1;
            const joint=smooth((station-4)/8);
            const ring=roll.map(({c,s,k,weights})=>{
                let h=0;
                for (let j=0;j<4;j++) h+=weights[j]*heights[(k+j+11)%12];
                const depth=mix(front,back,.5+.5*s)+(2.04*c+1.03*c*c)*toe;
                const u=dx+half*c*(1+.185*s*s*(1-joint));
                const adapt=smooth((h-4)/12)*smooth((front+36)/23);
                const scale=1+smooth((station-2)/3)*smooth((h-3)/11)*(heel/11.65-1);
                h+=shift*adapt;
                if (h<.9) h=max(0,h)**2*(1.8-h)/.81;
                // Lay the outer surface alongside the spherical ankle before
                // rolling it into the cut edge, leaving the pin cheeks clear.
                const weight=smooth((station-4)/3)*smooth((-s+.075)/.96);
                const t=(station-7)/8;
                const reach=12.15-1.67*t+.36*t*t;
                const peak=22.56+shift+1.36*(1-smooth(t))-.75*c*c*(1-t);
                return [mix(u,c*reach,weight)*scale,mix(depth,s*reach,weight)*scale,mix(h,peak,weight)];
            }).map((point,i,loop)=>{
                const t=smooth((station-3)/5)*smooth((point[2]-3)/9);
                const smoothPoint=point.map((v,j)=>{
                    const pair=(d)=>loop[(i+d)%72][j]+loop[(i+72-d)%72][j];
                    const h=(6*v+4*pair(3)+pair(6))/16;
                    return mix(v,j===2 ? h : h/cos(PI/24)**4,t);
                });
                // Blend the instep into the sides of the heel in horizontal
                // sections. The pin and the spherical ankle stay untouched.
                let [l,d,h]=smoothPoint;
                const a=heel/11.65;
                const z=h-shift;
                const height=smooth((z-8.5)/11);
                const v=d/a;
                const blend=smooth((v+19)/8)*smooth((3-v)/7)*smooth((abs(l)/a-4.8)/3.6);
                const distance=max(0,-v);
                const side=l>0 ? 1 : -1;
                const span=side>0 ? 11.19-.022*distance*distance : 11.1-.092*distance;
                const taper=max(0,z-20)**2;
                l=mix(l,a*side*(span-.045*taper),.94*height*blend);
                const back=smooth((v-1)/10)*height;
                l-=back*(.134*l+.57*a);
                d+=1.6*a*back;
                return place(l,d,h);
            });
            if (rows.length) join(rows[rows.length-1],ring);
            rows.push(ring);
        });
        join(rows[rows.length-1],root);
        // The toes share a web all the way to the sculpted notches.
        // Each guide lists X and then depth, dorsal height and sole height
        // at the base, pad and end of each digit and the valleys between.
        const paths=[
            [-15.87,40.3,5.23,5.23,45.32,5.21,5.21,46.71,4.85,4.85,47.44,4.85],
            [-11.47,39.34,11.68,2.16,44.31,8.29,1.68,50.5,7.23,.82,52.19,5.39],
            [-7.24,39.53,10.19,1.77,42.05,4.26,3.29,44.65,4.29,3.42,43.77,3.87],
            [-4.25,39.74,8.56,.91,44.13,5.51,1.46,51.34,8.34,.99,53.17,6.12],
            [-.85,39.75,8.31,1.34,44.13,4.56,1.48,48.88,5.78,2.94,50.03,4.56],
            [1.92,39.61,6.89,1.38,44.05,5.42,1.31,49.81,7.73,.6,51.7,5.82],
            [4.98,39.3,5.77,1.73,42.78,4.25,1.58,45.81,5.06,2.21,46.62,3.58],
            [7.39,39.29,5.71,1.03,42.22,5,.77,46.41,5.85,.74,48.08,4.4],
            [9.97,38.38,4.22,1.22,40.29,3.29,1.19,41.88,3.51,1.81,42.54,2.7],
            [11.53,37.88,4.11,.79,39.83,3.86,.68,41.52,4.31,.91,43.66,2.91],
            [13.69,37.44,2.26,2.26,39.32,2.17,2.17,40.31,2.54,2.54,40.88,2.54]
        ];
        const cuts=[0,13,18,22,26,36];
        const density=draft ? 2 : 4;
        const span=36*density;
        const base=rows[0].slice(36).concat(rows[0].slice(0,36));
        const next=rows[1].slice(36).concat(rows[1].slice(0,36));
        const section=(row,i)=>{
            const j=Math.floor(i), t=i-j;
            const a=local(row[j%72]), b=local(row[(j+1)%72]);
            return a.map((v,k)=>mix(v,b[k],t));
        };
        const profiles=Array.from({length:2*span},(_,j)=>{
            const u=min(j,2*span-j)/density;
            let k=0;
            while (cuts[k+1]<u) k++;
            const a=PI*(u-cuts[k])/(cuts[k+1]-cuts[k]);
            const c=cos(a), s=max(0,sin(a));
            const center=paths[2*k+1], edge=paths[2*k+(c>0?0:2)];
            const side=j<=span ? 1 : 2;
            const pos=section(base,j/density);
            const prev=section(next,j/density);
            const guides=[prev,pos];
            const outer=k===0 && c>0 || k===4 && c<0;
            const x=mix(center[0],edge[0],abs(c)*(1+(outer ? 0 : .14*(1-abs(c)))));
            for (let i=0;i<3;i++) {
                const p=1+3*i;
                const w=1-s**(1.14-.026*i);
                const u=mix(pos[0],x,[.46,.88,1][i]);
                guides.push([u,-mix(center[p],edge[p],w),mix(center[p+side],edge[p+side],w)]);
            }
            const contact=s*s*(1.95-.95*s*s);
            const tip=[x,-mix(center[10],edge[10],1-contact),mix(center[11],edge[11],1-s*s)];
            const other=3-side;
            const back=guides[4].slice();
            back[2]=mix(center[7+other],edge[7+other],1-s**1.11);
            tip[1]+=(tip[1]-back[1])*.58;
            tip[2]+=(2*tip[2]-back[2]-guides[4][2])*.23;
            guides.push(tip,back);
            return guides;
        });
        const stride=draft ? 4 : 6;
        for (const path of profiles) {
            // Match the metatarsal tangent at the first toe section.
            const step=(path[2][1]-path[1][1])/(path[1][1]-path[0][1]);
            const slope=path[1].map((v,i)=>(v-path[0][i])*step);
            path[0]=path[2].map((v,i)=>v-2*slope[i]);
            path[1]=path[1].map((v,i)=>(6*v-path[0][i]-path[2][i])/4);
        }
        const surface=[];
        let last=base;
        for (let j=1;j<=4*stride;j++) {
            const i=min(3,Math.floor(j/stride)), w=basis(j/stride-i);
            const end=j===4*stride;
            const ring=[];
            for (let n=0;n<profiles.length;n++) {
                if (end && n>span) {
                    ring.push(ring[2*span-n]);
                    continue;
                }
                const rail=profiles[n];
                const v=[0,0,0];
                for (let l=0;l<4;l++) for (let k=0;k<3;k++) v[k]+=w[l]*rail[i+l][k];
                ring.push(place(...v));
            }
            if (j===1) {
                for (let a=0;a<last.length;a++) {
                    const b=(a+1)%last.length;
                    for (let k=0;k<density;k++) {
                        const r=a*density+k;
                        faces.push(ring[r],ring[(r+1)%ring.length],last[k<density/2?a:b]);
                    }
                    faces.push(ring[a*density+density/2],last[b],last[a]);
                }
            } else join(ring,last);
            surface.push(ring);
            last=ring;
        }
        fair([surface.reverse()],draft?3:6);
        // A shallow nail on the big toe follows the roll of its pad.
        // Adjust shoe fit forward of the ankle only.
        for (let i=first;i<verts.length/3;i++) {
            const [u,v,h]=local(i);
            const t=smooth((-v-16)/15);
            if (!t) continue;
            const curve=smooth((-v-43.5)/7.9);
            const sweep=.53-1.12*smooth((u+10.57)/5.2)+.37*smooth((u-4)/4);
            const q=(u+11.47)/2.77, d=-v-48.73-.68*q*q;
            const nail=smooth((1-abs(q))/.27)*(.185*smooth(d/1.07)-.071*bell(d/.76));
            verts[3*i]+=size*(u*(p.footWidth/100-1)*t+sweep*curve);
            verts[3*i+1]+=size*1.88*(v+16)*(p.footLength/100-1)*t;
            verts[3*i+2]+=size*nail*smooth((h-5.5)/1.65);
        }
        finish('脚',shin);
    }
    // Local coordinates are (across the palm towards the little finger,
    // towards the palm pad, away from the wrist). The wrist is the origin.
    // The five guides run from index to little finger, then thumb.
    // All measurements here use a 6.04 mm wrist radius. The arch moves
    // with the pose, blending out before the wrist at t=0.
    const gestures=[
        {shift:0, lift:0, fold:0, guides:[ // Relaxed
            [[-6.73,-2.1,30.68],[-7.54,.13,37.39],[-8.3,2.66,41.47]],
            [[-1.21,-2.34,32.28],[-1.31,.38,39.71],[-1.64,5.61,43.78]],
            [[3.97,-1.01,28.44],[4.22,1.43,35.51],[4.02,5.48,39.69]],
            [[8.99,.12,25.39],[9.69,3.57,31.52],[9.19,6.87,34.17]],
            [[-11.34,7.42,12.77],[-13.69,6.71,21.26],[-12.47,8.13,27.14]]
        ]},
        {shift:1.61, lift:-.12, fold:.3, guides:[ // Grasp
            [[-4.41,-2.91,29.46],[-2.57,2.71,34.72],[-2.49,9.47,31.72]],
            [[1.61,-3.76,31.6],[1.45,9.43,28.77],[-.09,5.68,18.52]],
            [[6.13,-1.98,28.71],[5.99,8.89,27.6],[3.82,5.39,17.68]],
            [[10.05,.25,26.21],[10.13,8.41,24.53],[7.69,5.72,16.23]],
            [[-9.45,7.89,12.95],[-7.37,5.77,24.42],[-6.51,8,30.67]]
        ]},
        {shift:.65, lift:-1.06, fold:1.18, guides:[ // Snap
            [[-5.22,-4.34,31.15],[-3.87,.84,34.12],[-3.08,6.35,37.53]],
            [[.68,-4.42,32.87],[.66,5.81,30.27],[-2.71,11.69,28.37]],
            [[4.91,-3,26.77],[5.88,6.1,26.15],[1.06,5.03,16.18]],
            [[9.21,-1.03,24.47],[9.37,7.12,23.63],[5.53,4.88,17.11]],
            [[-9.03,7.38,13.74],[-5.16,7.16,22.95],[-4.44,9.21,24.92]]
        ]},
        {shift:-.22, lift:1.72, fold:0, guides:[ // Half heart
            [[-6.23,1.96,35.45],[-6.28,10.58,33.18],[-6.14,11.87,28.31]],
            [[-.44,-1.72,33.2],[.39,-1.93,39.17],[.55,1.98,43.99]],
            [[4.46,-.78,30.78],[5.56,-2.51,36.91],[6.09,-3.78,40.18]],
            [[10.06,.33,25.66],[11.87,-2.75,30.02],[13.82,-4.09,33.56]],
            [[-9.02,7.71,14.66],[-9.52,13.23,15.89],[-11.73,17.59,14.51]]
        ]},
        {shift:.26, lift:.18, fold:1.6, guides:[ // V sign
            [[-4.95,-2.52,30.88],[-5.81,-2.28,37.65],[-6.17,-3.39,41.94]],
            [[1.98,-1.73,32.41],[4.62,-1.42,37.47],[5.92,-2.42,40.87]],
            [[5.55,-.79,25.41],[5.53,9.49,24.16],[3.79,7.34,18.71]],
            [[9.73,1.27,23.81],[9.36,8.76,22.17],[7.51,6.13,17.33]],
            [[-8.59,7.76,13.41],[-3.95,9.79,21.48],[.94,9.69,15.82]]
        ]}
    ];
    function hand(style,handSide) {
        const [x,y,z,r]=wrist, size=r/6.04;
        const root=terminalBall(wrist);
        const place=([u,v,h])=>vertex(x-size*v,y+size*u,z-size*h);
        const local=i=>[(verts[3*i+1]-y)/size,(x-verts[3*i])/size,(z-verts[3*i+2])/size];
        const {guides,shift,lift,fold}=gestures[style];
        const normal=a=>{
            const length=hypot(...a);
            return a.map(v=>v/length);
        };
        const cross=(a,b)=>[a[1]*b[2]-a[2]*b[1],a[2]*b[0]-a[0]*b[2],a[0]*b[1]-a[1]*b[0]];
        const diff=(a,b)=>a.map((v,i)=>v-b[i]);
        const palm=[root], thumbStart=39, thumbEnd=57;
        const first=draft?3:8, last=draft?8:22, rows=draft?13:36;
        for (let j=1;j<=rows;j++) {
            const t=j/rows;
            const ring=terminalAngles.map((a,i)=>{
                if (i>thumbStart && i<thumbEnd && j>first && j<last) return null;
                const s=sin(a), c=cos(a);
                const h=3.785+t*(19.48-1.27*s-2.65*s*s-fold*smooth((s+.1)/.56));
                const q=1-(1-t)**6;
                const u0=(9.69-1.1*(1-t)**2)*s+.38+.46*(1-s*s)+shift*t*t-.54*bell((t-.35)/.31);
                const u=mix(4.705*s,u0,1-(1-t)**8);
                const width=5.75-1.88*t+.69*bell((t-.29)/.27);
                const pad=3.34*bell((s+.68)/.45)*bell((t-.54)/.38)
                    +1.66*bell((s-.65)/.41)*bell((t-.49)/.37);
                const hollow=.86*bell((s+.03)/.47)*bell((t-.59)/.36);
                const crease=.38*bell((h-17.13+.19*u+.028*u*u)/.54)*bell((u-.33)/7.78)
                    +.23*bell((u+2.55+.26*(h-10.3)+.061*(h-10.3)**2)/.73)*bell((h-9.8)/5.4);
                const dorsal=.37*cos(PI*(4.12*s+1.09))*bell((t-.74)/.39)
                    +.21*bell((h-18.2)/1.97);
                const v0=2.36*s*s*t-.12-1.78*t+.2*s+lift*t
                    -c*(width+(c<0?pad-hollow-crease:dorsal));
                return place([u,mix(-4.705*c,v0,q),h]);
            });
            join(ring,palm[j-1]);
            palm.push(ring);
        }
        const webs=[palm.slice(-first-1).reverse()];
        // Transport a section along each curved centre line. The nail
        // stays on the back even when the fingertip curls into the palm.
        function finger(loop,k) {
            const thumb=k===4, points=loop.map(local);
            const start=[0,1,2].map(i=>points.reduce((s,p)=>s+p[i],0)/points.length);
            const [a,b,c]=guides[k];
            const reflect=(p,q)=>p.map((x,i)=>2*x-q[i]);
            const rail=[reflect(start,a),start,a,b,c,reflect(c,b)];
            function sample(t) {
                const i=min(2,max(0,Math.floor(t))), w=basis(t-i);
                return [0,1,2].map(l=>w[0]*rail[i][l]+w[1]*rail[i+1][l]+w[2]*rail[i+2][l]+w[3]*rail[i+3][l]);
            }
            const radius=[2.31,2.41,2.19,1.95,2.58][k];
            let axis=thumb ? [-.46,-.89,0] : [1,0,0];
            const startTangent=normal(diff(sample(.49),sample(-.49)));
            axis=cross(normal(cross(startTangent,axis)),startTangent);
            const arc=points.map((p,i)=>{
                if (thumb) {
                    const x=thumbEnd-thumbStart, y=last-first;
                    const n=i%(x+y), d=i>=x+y?-1:1;
                    return Math.atan2(d*(2*max(0,n-x)/y-1),d*(2*min(x,n)/x-1));
                }
                const v=diff(p,start);
                return Math.atan2(v[1]*.77,v[0]);
            });
            // Redistribute samples after the webs so that the nail has
            // the same resolution on a wide or narrow knuckle.
            const step=2*PI/loop.length;
            const offset=f=>arc.reduce((s,a,i)=>s+f(a-i*step),0);
            const phase=Math.atan2(offset(sin),offset(cos));
            const patches=[loop], steps=draft?7:16;
            let prev=loop;
            const cap=draft?5:11;
            const tip=.87*radius, nail=thumb ? -.99 : -PI/2;
            for (let i=1;i<3*steps+cap;i++) {
                const t=min(3,i/steps), phi=max(0,i-3*steps)*PI/(2*cap);
                const center=sample(t);
                const tangent=normal(diff(sample(t+.49),sample(t-.49)));
                const pad=normal(cross(tangent,axis));
                axis=cross(pad,tangent);
                const knuckle=.083*bell((t-1)/.169)+.078*bell((t-2)/.152);
                const width=radius*(1+knuckle+.039*bell((t-.44)/.375)-.107*t
                    +.078*bell((t-2.74)/.44))*cos(phi);
                const ring=arc.map((startAngle,j)=>{
                    const delta=phase+j*step-startAngle;
                    const a=startAngle+Math.atan2(sin(delta),cos(delta))*smooth(t/1.34);
                    const d=Math.atan2(sin(a-nail),cos(a-nail)), side=abs(d);
                    const across=smooth((.88-side)/.23);
                    const base=t-2.39-.221*side*side;
                    const plate=smooth(base/.13)*across*(1-smooth((phi-.51)/.33));
                    const groove=.12*bell((base-.011)/.064)*across
                        +.11*bell((side-.85)/.091)*smooth(base/.17)*(1-smooth(phi/.95));
                    const ridge=(.189+.249*side*side)*plate-groove;
                    const joint=.163*bell((t-1)/.086)+.118*bell((t-2)/.082);
                    const creases=joint*(.97*bell((side-PI)/.97)+.36*bell(d/.82));
                    const flare=thumb ? .7*bell((t-.85)/.52) : 0;
                    const r=width+flare-creases;
                    const u=r*cos(a)+ridge*cos(nail);
                    const v=.974*r*sin(a)+ridge*sin(nail);
                    const tipPad=.178*radius*plate*smooth((phi-.18)/.47);
                    const xyz=center.map((v0,l)=>v0+u*axis[l]+v*pad[l]+(tip*sin(phi)+tipPad)*tangent[l]);
                    const blend=thumb ? min(1,t*1.14) : smooth(t/.84);
                    return place(xyz.map((v,l)=>mix(points[j][l],v,blend)));
                });
                join(ring,prev);
                if (i<=steps) patches.push(ring);
                prev=ring;
            }
            const direction=normal(diff(c,b));
            const pole=place(c.map((v,i)=>v+tip*direction[i]));
            for (let i=0;i<prev.length;i++) faces.push(prev[(i+1)%prev.length],prev[i],pole);
            if (thumb) fair([patches],draft?17:54,palm);
            else webs.push(patches);
        }
        const rim=palm[rows], n=rim.length;
        const at=i=>rim[(3*n/4+i+n)%n];
        const cuts=[0,12,18,24,36];
        const bridges=cuts.map(i=>{
            if (!i || i===n/2) return [];
            const [u,v,h]=local(at(i)), other=local(at(-i))[1];
            return Array.from({length:9},(_,j)=>{
                const t=(j+1)/10;
                return place([u,mix(v,other,t),h-.63*sin(PI*t)]);
            });
        });
        for (let k=0;k<4;k++) {
            const a=cuts[k], b=cuts[k+1], loop=[];
            for (let i=a;i<=b;i++) loop.push(at(i));
            loop.push(...bridges[k+1]);
            for (let i=min(n/2-1,b);i>=max(1,a);i--) loop.push(at(-i));
            loop.push(...bridges[k].slice().reverse());
            finger(loop,k);
        }
        fair(webs,draft?6:18);
        const edge=[];
        for (let i=thumbStart;i<thumbEnd;i++) edge.push(palm[first][i]);
        for (let j=first;j<last;j++) edge.push(palm[j][thumbEnd]);
        for (let i=thumbEnd;i>thumbStart;i--) edge.push(palm[last][i]);
        for (let j=last;j>first;j--) edge.push(palm[j][thumbStart]);
        finger(edge,4);
        finish('手',forearm,handSide);
    }
    function legs() {
        shaft('大腿',kneeHigh,hip,thigh,[
            [.108,15.72,16.85,.18,1.42],[.26,16.33,18.14,1.1,.92],[.52,20.14,22,1.68,-1.33],
            [.72,22.43,24.29,1.46,-.83],[.87,21.92,22.7,.39,.12]
        ],p.thighWidth);
        link('膝关节',kneeLow,kneeHigh,1,knee);
        shaft('小腿',ankle,kneeLow,shin,[
            [.1,11.13,11.75,.1,.64],[.25,10.73,12.26,-.34,1.94],[.48,13.91,15.8,.46,3.61],
            [.66,17.26,18.78,1.25,4.45],[.81,16.42,17.06,1.03,2.55]
        ],p.calfWidth);
    }
    // While scrubbing the four leg controls, feet stay fixed and the
    // pelvis only translates. Reuse their full-resolution geometry from
    // the last committed body. Never accumulate edits on a previous frame.
    if (legPreviewBase) {
        const previous=legPreviewBase.find(m=>m.name==='左大腿');
        const dz=thigh[0].center[2]-previous.joints[0].center[2];
        const lowerBody=legPreviewBase.find(m=>m.name==='下身');
        const positions=lowerBody.positions.slice();
        for (let i=2;i<positions.length;i+=3) positions[i]+=dz;
        meshes.push({...lowerBody,positions});
        legs();
        meshes.push(...legPreviewBase.filter(m=>m.name.endsWith('脚')));
        return meshes;
    }
    trunk();
    pelvis();
    shaft('上臂',elbowHigh,shoulder,arm,[
        [.12,11.12,11.47,-.2,.6],[.29,11.61,12.04,.85,-.62],[.51,12.31,13.64,2.87,-1.53],
        [.73,12.56,13.31,5.63,-.86],[.88,12.5,12.85,7.65,-.14]
    ]);
    link('肘关节',elbowLow,elbowHigh,-1,elbow);
    shaft('前臂',wrist,elbowLow,forearm,[
        [.113,8.61,9.11,.17,.3],[.28,8.21,9.16,-.42,-1.05],[.49,10.29,11.03,0,-1.57],
        [.68,11.79,12.7,.82,-1.07],[.84,11.41,12.22,.85,0]
    ]);
    legs();
    if (p.leftHand===p.rightHand) hand(p.leftHand,0);
    else {
        hand(p.leftHand,1);
        hand(p.rightHand,-1);
    }
    foot();
    if (p.neckType) neckPlate();
    return meshes;
}
</script>
<script id="bjd-assembly">
// Keep the printable geometry independent of pose, view and
// selection. Each end of a double joint contributes half of its bend.
function makeAssembly({head,body,fit}) {
    const scale=fit.scale;
    const skull=makeHead({...head,scale,neckType:body.neckType});
    const limbs=makeBody({...body,scale});
    const center=limbs[0].neckCenter;
    const offset=center.map((v,k)=>v-skull[0].neckCenter[k]);
    for (const part of skull) {
        for (let i=0;i<part.positions.length;i++) part.positions[i]+=offset[i%3];
        part.joints=[{center,axis:2,key:'turn',ratio:1}];
        part.side=1;
    }
    if (body.neckType) {
        // For a mounted head the same plate moves from the neck into
        // the skull. It turns with the head and remains one printed part.
        const plate=limbs[limbs.length-1], r=neckRadius(scale);
        const shift=neckPoint(0,0,skullShoulder(r,head.clearance)-r*plateSeat.shoulder);
        for (let i=0;i<plate.positions.length;i++) plate.positions[i]+=shift[i%3];
        plate.joints=skull[0].joints;
    }
    skull[0].neckCenter=center;
    return limbs.concat(skull);
}
function pose(parts,settings) {
    return parts.map(part=>{
        if (!part.joints) return part;
        const p=part.positions.slice(), side=part.side;
        for (const {center,axis,key,ratio} of part.joints) {
            const angle=ratio*settings[key]*Math.PI/180*(axis===1?side:1);
            if (!angle) continue;
            const c=Math.cos(angle), s=Math.sin(angle);
            const a=(axis+1)%3, b=(axis+2)%3;
            const x0=center[a]*(a===0?side:1), y0=center[b]*(b===0?side:1);
            for (let i=0;i<p.length;i+=3) {
                const x=p[i+a]-x0, y=p[i+b]-y0;
                p[i+a]=x0+c*x-s*y;
                p[i+b]=y0+s*x+c*y;
            }
        }
        return {...part,positions:p};
    });
}

// Align the ear socket, oblique face rim or built-in foot with the bed.
// The two mirrored ear frames are both right-handed.
function printPositions(part,flat=true) {
    const normal=part.bedNormal || (flat && part.printNormal);
    const frame=part.earFrame;
    if (!normal && !frame) return part.positions;
    const v=part.positions.slice();
    let floor=Infinity;
    for (let i=0;i<v.length;i+=3) {
        const x=v[i], y=v[i+1], z=v[i+2];
        if (frame) {
            for (let j=0;j<3;j++) {
                const axis=frame[j];
                v[i+j]=x*axis[0]+y*axis[1]+z*axis[2];
            }
        } else {
            const [ny,nz]=normal;
            v[i+1]=ny*z-nz*y;
            v[i+2]=-ny*y-nz*z;
        }
        floor=Math.min(floor,v[i+2]);
    }
    for (let i=2;i<v.length;i+=3) if (v[i]-floor<.0001) v[i]=floor;
    return v;
}

// Inspection gauge only. Sweep a round wire around two opposing bends,
// joined by a straight shank. The metal gauge never enters the export list.
function hookGauge(spec,radius,phase) {
    const {sin,cos,sqrt,max,PI}=Math;
    const r=spec.wire/2, arm=(spec.width-spec.wire)/2, bend=arm/2;
    const half=spec.opening/2, step=PI/24;
    const top=plateSeat.thickness*radius, groove=.37*spec.wire;
    const rise=bend-sqrt((bend-r)**2-max(0,bend-half)**2);
    const seat=top-groove+rise+.04;
    const turn=top+bend+r+.3;
    const yaw=phase==='feed' ? 0 : PI/2;
    const h=phase==='feed' ? .08*radius-1.12*arm : phase==='turn' ? turn : seat;
    const path=[];
    function add(x,z,a,section=r) { path.push([x,z,a,section]); }
    function arc(x,z,rad,from,by,count) {
        for (let i=0;i<=count;i++) {
            const t=from+i*by;
            add(x+rad*cos(t),z+rad*sin(t),t+(by>0 ? PI/2 : -PI/2));
        }
    }
    const tip=.63*arm;
    for (let i=5;i>=0;i--) add(arm,tip-r*sin(2*i*step),PI/2,r*cos(2*i*step));
    arc(0,1.12*arm,arm,0,step,24);
    arc(-bend,bend,bend,PI,step,12);
    path.pop();
    arc(-bend,-bend,bend,PI/2,-step,12);
    const rail=path.concat(path.slice().reverse().map(([x,z,a,d])=>[-x,-radius-z,a,d]));
    const verts=[],faces=[];
    const n=20;
    function vertex(x,y,z) {
        verts.push(x*cos(yaw)-y*sin(yaw),x*sin(yaw)+y*cos(yaw),z+h);
        return verts.length/3-1;
    }
    const start=vertex(arm,0,tip-r);
    let last;
    for (const [x,z,a,d] of rail) {
        const ring=Array.from({length:n},(_,i)=>{
            const t=2*PI*i/n;
            return vertex(x+d*cos(t)*sin(a),d*sin(t),z-d*cos(t)*cos(a));
        });
        for (let i=0;i<n;i++) {
            const j=(i+1)%n;
            if (last) faces.push(last[i],last[j],ring[j],last[i],ring[j],ring[i]);
            else faces.push(start,ring[j],ring[i]);
        }
        last=ring;
    }
    const end=vertex(-arm,0,-radius-tip+r);
    for (let i=0;i<n;i++) faces.push(last[i],last[(i+1)%n],end);
    return {name:'挂钩示意',positions:new Float32Array(verts),indices:new Uint32Array(faces),skinCount:verts.length/3};
}
</script>
<script id="bjd-viewer">
// Orthographic preview only. Camera transforms and exploded offsets never change the print meshes.
function createViewer(canvas) {
    let meshes = [], selected = -1, spread = 0;
    let headColor, bodyColor, surfaceChanged = true;
    let yaw = 0, pitch = 0, panX = 0, panY = 0, magnification = 1;
    let span, fitted, focus, drag, frame, geometryChanged, refine;
    const gl = canvas.getContext('webgl2', {antialias: false});
    let draw = gl ? webGLRenderer() : softwareRenderer();
    const clamp = (x, min, max) => Math.max(min, Math.min(max, x));

    function mesh({name, positions: p, indices, isHead, earFrame, skinCount=0, exposedCount=skinCount}) {
        const lo = [Infinity, Infinity, Infinity], hi = [-Infinity, -Infinity, -Infinity];
        for (let i = 0; i < p.length; ++i) {
            const k = i % 3;
            lo[k] = Math.min(lo[k], p[i]);
            hi[k] = Math.max(hi[k], p[i]);
        }
        // Cupped ears, toes and fingers can face the centre without being interior walls.
        const exposed=['左手','右手','左脚','右脚'].includes(name) ? p.length/3 : exposedCount;
        return {p, indices, lo, hi, isHead, ear:!!earFrame, exposed, skinCount, center: lo.map((v, k) => (v + hi[k]) / 2)};
    }

    function materialFor(index) {
        const part=meshes[index];
        if (selected===index || (selected===earPair && part.ear)) return 2;
        return part.isHead ? 1 : 0;
    }

    function normals({p, indices, center, hi, exposed, skinCount}) {
        // On the face, weight each cross product by the inverse squared
        // lengths of the two incident edges (Max, 1999). This keeps the
        // denser lid and lip samples from leaving lines in the preview.
        const length2=new Float64Array(3);
        const n = new Float32Array(p.length / 3 * 4);
        for (let i = 0; i < indices.length; i += 3) {
            const a = indices[i] * 3, b = indices[i+1] * 3, c = indices[i+2] * 3;
            const x = p[b]-p[a], y = p[b+1]-p[a+1], z = p[b+2]-p[a+2];
            const u = p[c]-p[a], v = p[c+1]-p[a+1], w = p[c+2]-p[a+2];
            const nx = y*w-z*v, ny = z*u-x*w, nz = x*v-y*u;
            if (skinCount) {
                length2[0]=x*x+y*y+z*z;
                length2[1]=(x-u)**2+(y-v)**2+(z-w)**2;
                length2[2]=u*u+v*v+w*w;
            }
            for (let j=0; j<3; ++j) {
                const id=indices[i+j], k=4*id;
                const scale=id<skinCount ? 1/(length2[j]*length2[(j+2)%3]) : 1;
                n[k]+=scale*nx; n[k+1]+=scale*ny; n[k+2]+=scale*nz;
            }
        }
        const radius = hi.map((v, k) => v - center[k]);
        for (let i = 0, j = 0; i < p.length; i += 3, j += 4) {
            const length = Math.hypot(n[j], n[j+1], n[j+2]);
            let facing = 0;
            for (let k = 0; k < 3; ++k) {
                n[j+k] /= length;
                facing += n[j+k] * (p[i+k] - center[k]) / radius[k];
            }
            n[j+3] = 1 - (i<3*exposed ? 0.13 : 0.83)*clamp(-1.5*facing, 0, 1);
        }
        return n;
    }

    function rotation() {
        const c = Math.cos(yaw), s = Math.sin(yaw), u = Math.cos(pitch), v = Math.sin(pitch);
        return [c, -s*v, s*u, s, c*v, -c*u, 0, u, v];
    }

    function layout() {
        const lo = [0,1,2].map(k => Math.min(...meshes.map(m => m.lo[k])));
        const hi = [0,1,2].map(k => Math.max(...meshes.map(m => m.hi[k])));
        const mid = lo.map((v,k) => (v+hi[k])/2);
        const size = hi.map((v,k) => v-lo[k]);
        meshes.forEach((m,i) => {
            const delta = m.center.map((v,k) => v-mid[k]);
            if (meshes.length === 4 && meshes[2].ear) {
                // Keep both ears above the cap in the four-part head view.
                delta[0] = m.ear ? .65*m.center[0] : (i ? .57 : -.57)*size[0];
                delta[2] = m.ear ? .18*size[2] : -.12*size[2];
            } else if (meshes.length === 2) {
                // Separate the cap and face horizontally so both are visible in front view.
                delta[0] = (i ? 0.59 : -0.59) * size[0];
            } else {
                delta[0] *= 1.35;
                delta[2] *= 0.70;
            }
            m.shift = delta.map(x => x*spread);
        });
        const a = lo.map((_,k) => Math.min(...meshes.map(m => m.lo[k] + m.shift[k])));
        const b = hi.map((_,k) => Math.max(...meshes.map(m => m.hi[k] + m.shift[k])));
        const origin = focus ? focus.origin : a.map((v,k) => (v+b[k])/2);
        span = b.map((v,k) => v-a[k]);
        for (const m of meshes) m.offset = m.shift.map((v,k) => v-origin[k]);
    }

    function fit() {
        if (focus) {
            fitted = focus.span;
            return;
        }
        const r = rotation();
        let halfWidth = 0, halfHeight = 0;
        for (const {p, offset} of meshes) {
            for (let i = 0; i < p.length; i += 3) {
                const x = p[i]+offset[0], y = p[i+1]+offset[1], z = p[i+2]+offset[2];
                halfWidth = Math.max(halfWidth,Math.abs(r[0]*x + r[3]*y + r[6]*z));
                halfHeight = Math.max(halfHeight,Math.abs(r[1]*x + r[4]*y + r[7]*z));
            }
        }
        fitted = [2*halfWidth,2*halfHeight];
    }

    // Colour-only edits can reuse the previous depth, normals and light.
    function schedule() {
        if (!frame) frame = requestAnimationFrame(render);
    }
    function requestDraw() {
        surfaceChanged = true;
        schedule();
    }

    // Defer screen-space shadows during drags and slider changes.
    function preview() {
        clearTimeout(refine);
        refine = setTimeout(() => { refine = null; requestDraw(); }, 170);
        requestDraw();
    }

    function render() {
        frame = 0;
        const w = canvas.clientWidth, h = canvas.clientHeight;
        if (!meshes.length || !w || !h) return;
        const density = refine ? 1 : Math.max(1.5, window.devicePixelRatio);
        const limit = refine ? 640000 : gl ? 2200000 : 1000000;
        const dpr = Math.min(density, Math.sqrt(limit/(w*h)));
        const width = Math.round(w*dpr), height = Math.round(h*dpr);
        if (canvas.width !== width || canvas.height !== height) {
            canvas.width = width;
            canvas.height = height;
            surfaceChanged = true;
        }
        canvas.classList.toggle('cropped',!!focus || magnification>1 || !!panX || !!panY);
        if (geometryChanged) for (const m of meshes) m.normal = normals(m);
        // Leave space for the overlaid toolbar and dimensions on short windows.
        const available = Math.max(height*0.6, Math.min(height*0.84, height-122*dpr));
        const scale = magnification * Math.min(width*0.84/fitted[0], available/fitted[1]);
        draw(width, height, rotation(), scale, panX*dpr, panY*dpr);
        surfaceChanged = geometryChanged = false;
    }

    function view(direction) {
        const views = {
            front:[0,0], side:[Math.PI/2,0], back:[Math.PI,0], iso:[.68,.25],
            hips:[2.59,.065], feet:[.36,.84], plate:[.48,.84], hook:[.91,.39],
            capSeat:[1.28,.91], earSeat:[1.28-Math.PI,-.91], sole:[.26,-1.14]
        };
        [yaw,pitch] = views[direction];
        magnification = 1;
        panX = panY = 0;
        if (meshes.length) fit();
        requestDraw();
    }

    function zoom(factor, x = 0, y = 0) {
        const next = clamp(magnification * factor, 0.25, 8);
        panX = x + (panX-x)*next/magnification;
        panY = y + (panY-y)*next/magnification;
        magnification = next;
        preview();
    }

    canvas.style.touchAction = 'none';
    canvas.addEventListener('contextmenu', e => e.preventDefault());
    canvas.addEventListener('pointerdown', e => {
        canvas.setPointerCapture(e.pointerId);
        drag = {x: e.clientX, y: e.clientY, pan: e.button !== 0 || e.shiftKey, id: e.pointerId};
    });
    canvas.addEventListener('pointermove', e => {
        if (!drag || e.pointerId !== drag.id) return;
        const dx = e.clientX-drag.x, dy = e.clientY-drag.y;
        if (drag.pan) {
            panX += dx; panY += dy;
        } else {
            yaw -= dx*0.009;
            pitch = clamp(pitch+dy*0.009, -Math.PI/2, Math.PI/2);
        }
        drag.x = e.clientX; drag.y = e.clientY;
        preview();
    });
    canvas.addEventListener('lostpointercapture', () => { drag = null; });
    canvas.addEventListener('wheel', e => {
        e.preventDefault();
        zoom(Math.exp(-e.deltaY * (e.deltaMode ? 0.05 : 0.0015)),
             e.offsetX-canvas.clientWidth/2, e.offsetY-canvas.clientHeight/2);
    }, {passive: false});
    new ResizeObserver(requestDraw).observe(canvas);

    function webGLRenderer() {
        function program(vs, fs) {
            const p = gl.createProgram();
            for (const [type, source] of [[gl.VERTEX_SHADER, vs], [gl.FRAGMENT_SHADER, fs]]) {
                const s = gl.createShader(type);
                gl.shaderSource(s, '#version 300 es\nprecision highp float;\n' + source);
                gl.compileShader(s);
                if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s));
                gl.attachShader(p, s);
                gl.deleteShader(s);
            }
            gl.linkProgram(p);
            if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(p));
            return p;
        }
        const geometry = program(`
            layout(location=0) in vec3 position;
            layout(location=1) in vec4 normal;
            uniform vec3 offset, projection;
            uniform vec2 pan;
            uniform mat3 rotation;
            out vec4 surface;
            void main(){
                vec3 p = rotation * (position+offset);
                gl_Position = vec4(p*projection + vec3(pan,0.),1.);
                surface = vec4(rotation * normal.xyz, normal.w);
            }`, `
            in vec4 surface;
            uniform float material;
            out vec4 info;
            void main(){
                // Pack body, head and selection into non-overlapping alpha bands.
                info = vec4(normalize(surface.xyz)*0.5+0.5, surface.w*.30+material*.34);
            }`);
        const screen = `
            void main(){
                gl_Position = vec4(gl_VertexID == 1 ? 3. : -1., gl_VertexID == 2 ? 3. : -1., 0., 1.);
            }`;
        const occlusion = program(screen, `
            uniform highp sampler2D depth, info;
            uniform float depthRange, radius;
            out float shadow;
            void main(){
                ivec2 p = ivec2(gl_FragCoord.xy);
                float z = texelFetch(depth,p,0).r;
                if(z == 1.) discard;
                vec3 n = normalize(texelFetch(info,p,0).rgb*2.-1.);

                // Estimate occlusion from nearby surfaces in orthographic screen coordinates.
                float ao = 0.;
                float angle = fract(52.982 * fract(dot(gl_FragCoord.xy, vec2(.06711,.005837)))) * 6.283;
                vec2 ray = vec2(cos(angle),sin(angle));
                for(int i=0; i<14; ++i){
                    float t = (float(i)+0.5)/14.;
                    vec2 stepPx = round(ray * (1.5+radius*t*t));
                    ray = mat2(-.73737,.67549,-.67549,-.73737)*ray;
                    ivec2 q = p + ivec2(stepPx);
                    if(any(lessThan(q,ivec2(0))) || any(greaterThanEqual(q,textureSize(depth,0)))) continue;
                    float dz = (z-texelFetch(depth,q,0).r)*depthRange;
                    vec3 delta = vec3(stepPx,dz);
                    float d2 = dot(delta,delta);
                    ao += max(0., dot(n,delta)*inversesqrt(d2)-.047) / (1.+d2/(radius*radius));
                }

                shadow = 1. - 1./(1.+.27*ao);
            }`);
        const light = program(screen, `
            uniform highp sampler2D info, shade;
            uniform vec3 headColor, bodyColor;
            out vec4 color;
            void main(){
                vec4 g = texelFetch(info,ivec2(gl_FragCoord.xy),0);
                if(g.a == 0.) discard;
                vec3 n = normalize(g.rgb*2.-1.);
                float material = floor(g.a/.34);
                float ambient = (g.a-material*.34)/.30;
                vec3 tint = material == 1. ? headColor : bodyColor;
                // Bilinear taps smooth the shadow estimate without filtering the original normals.
                vec2 pixel = 1./vec2(textureSize(shade,0));
                vec2 uv = gl_FragCoord.xy*pixel;
                for(int i=0;i<4;++i){
                    vec2 tap = vec2(i<2 ? -.8 : .8, i%2==0 ? -.8 : .8);
                    ambient -= .25*texture(shade,uv+tap*pixel).r;
                }
                vec3 key = normalize(vec3(-.55,.74,.58));
                float diffuse = clamp(.15+.68*max(0.,dot(n,key)*.74+.26)+.22*n.z+.10*n.y,0.,1.);
                vec3 bright = material == 2. ? vec3(.36,.90,.83) : tint;
                vec3 dark = material == 2. ? vec3(.06,.22,.26) : tint*vec3(.43,.37,.40);
                vec3 body = mix(dark,bright,diffuse);
                float rim = max(0.,dot(n,normalize(vec3(.9,.25,-.42))));
                body += vec3(.15,.205,.24)*rim*rim + vec3(.095,.11,.13)*pow(max(0.,1.-n.z),3.);
                float gloss = max(0.,dot(n,normalize(key+vec3(0.,0.,1.))));
                body += .068*pow(gloss,23.);
                color = vec4(mix(bright*.065,body,clamp(ambient,0.,1.)),1.);
            }`);
        const loc = (p, name) => gl.getUniformLocation(p, name);
        const fb = gl.createFramebuffer(), ao = gl.createFramebuffer();
        const textures = [gl.createTexture(), gl.createTexture(), gl.createTexture()];
        let lastW, lastH, buffers = [];
        function upload(target, data) {
            const b = gl.createBuffer();
            gl.bindBuffer(target,b);
            gl.bufferData(target,data,gl.STATIC_DRAW);
            buffers.push(b);
            return b;
        }
        function paint() {
            gl.bindFramebuffer(gl.FRAMEBUFFER,null);
            gl.clear(gl.COLOR_BUFFER_BIT);
            gl.useProgram(light);
            gl.uniform3fv(loc(light,'headColor'),headColor.map(c=>c/255));
            gl.uniform3fv(loc(light,'bodyColor'),bodyColor.map(c=>c/255));
            gl.uniform1i(loc(light,'info'),1);
            gl.uniform1i(loc(light,'shade'),2);
            gl.drawArrays(gl.TRIANGLES,0,3);
        }
        return (width,height,r,scale,x,y) => {
            if (gl.isContextLost()) return;
            if (!surfaceChanged) return paint();
            gl.viewport(0,0,width,height);
            if (width !== lastW || height !== lastH) {
                function target(unit, buffer, storage, format, type, filter, attachment) {
                    gl.bindFramebuffer(gl.FRAMEBUFFER,buffer);
                    gl.activeTexture(gl.TEXTURE0+unit);
                    gl.bindTexture(gl.TEXTURE_2D,textures[unit]);
                    gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_MIN_FILTER,filter);
                    gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_MAG_FILTER,filter);
                    gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_WRAP_S,gl.CLAMP_TO_EDGE);
                    gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_WRAP_T,gl.CLAMP_TO_EDGE);
                    gl.texImage2D(gl.TEXTURE_2D,0,storage,width,height,0,format,type,null);
                    gl.framebufferTexture2D(gl.FRAMEBUFFER,attachment,gl.TEXTURE_2D,textures[unit],0);
                }
                target(0,fb,gl.DEPTH_COMPONENT24,gl.DEPTH_COMPONENT,gl.UNSIGNED_INT,gl.NEAREST,gl.DEPTH_ATTACHMENT);
                target(1,fb,gl.RGBA8,gl.RGBA,gl.UNSIGNED_BYTE,gl.NEAREST,gl.COLOR_ATTACHMENT0);
                target(2,ao,gl.R8,gl.RED,gl.UNSIGNED_BYTE,gl.LINEAR,gl.COLOR_ATTACHMENT0);
                lastW = width; lastH = height;
            }
            if (geometryChanged) {
                for (const b of buffers) gl.deleteBuffer(b);
                buffers = [];
                for (const m of meshes) {
                    m.positionBuffer = upload(gl.ARRAY_BUFFER,m.p);
                    m.normalBuffer = upload(gl.ARRAY_BUFFER,m.normal);
                    m.indexBuffer = upload(gl.ELEMENT_ARRAY_BUFFER,m.indices);
                }
            }
            const diameter = Math.hypot(...span);
            gl.bindFramebuffer(gl.FRAMEBUFFER,fb);
            gl.enable(gl.DEPTH_TEST);
            gl.enable(gl.CULL_FACE);
            gl.clear(gl.DEPTH_BUFFER_BIT | gl.COLOR_BUFFER_BIT);
            gl.useProgram(geometry);
            gl.uniformMatrix3fv(loc(geometry,'rotation'),false,r);
            gl.uniform3f(loc(geometry,'projection'),2*scale/width,2*scale/height,-1/diameter);
            gl.uniform2f(loc(geometry,'pan'),2*x/width,-2*y/height);
            gl.enableVertexAttribArray(0);
            gl.enableVertexAttribArray(1);
            meshes.forEach((m,i) => {
                gl.uniform1f(loc(geometry,'material'),materialFor(i));
                gl.uniform3fv(loc(geometry,'offset'),m.offset);
                gl.bindBuffer(gl.ARRAY_BUFFER,m.positionBuffer);
                gl.vertexAttribPointer(0,3,gl.FLOAT,false,0,0);
                gl.bindBuffer(gl.ARRAY_BUFFER,m.normalBuffer);
                gl.vertexAttribPointer(1,4,gl.FLOAT,false,0,0);
                gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER,m.indexBuffer);
                gl.drawElements(gl.TRIANGLES,m.indices.length,gl.UNSIGNED_INT,0);
            });
            gl.disable(gl.DEPTH_TEST);
            gl.disable(gl.CULL_FACE);
            gl.bindFramebuffer(gl.FRAMEBUFFER,ao);
            gl.clear(gl.COLOR_BUFFER_BIT);
            if (!refine) {
                gl.useProgram(occlusion);
                gl.uniform1i(loc(occlusion,'depth'),0);
                gl.uniform1i(loc(occlusion,'info'),1);
                gl.uniform1f(loc(occlusion,'depthRange'),2*diameter*scale);
                gl.uniform1f(loc(occlusion,'radius'),Math.min(.13*diameter*scale,.23*Math.min(width,height)));
                gl.drawArrays(gl.TRIANGLES,0,3);
            }
            paint();
        };
    }

    // Embedded WebViews can disable GPU contexts. Use the same triangles and camera with a CPU depth buffer.
    function softwareRenderer() {
        const ctx = canvas.getContext('2d');
        let pixels, lighting;
        function paint() {
            const shades=[bodyColor,headColor,[94,225,210]], data=pixels.data;
            for (let i=0,j=0;i<data.length;i+=4,j+=3) {
                if (!data[i+3]) continue;
                const color=shades[lighting[j]], lum=lighting[j+1]/255, shine=lighting[j+2];
                for (let k=0;k<3;k++) data[i+k]=color[k]*lum+shine;
            }
            ctx.putImageData(pixels,0,0);
        }
        return (w,h,r,scale,x,y) => {
            if (!surfaceChanged) return paint();
            pixels = ctx.createImageData(w,h);
            lighting = new Uint8ClampedArray(w*h*3);
            const depth = new Float32Array(w*h).fill(-Infinity);
            meshes.forEach(({p, offset, normal, indices}, index) => {
                const v = new Float32Array(normal.length);
                const material = materialFor(index);
                const highlight = new Float32Array(p.length/3);
                for (let i = 0, j = 0; i < p.length; i += 3, j += 4) {
                    const a = p[i]+offset[0], b = p[i+1]+offset[1], c = p[i+2]+offset[2];
                    v[j]   = w/2+x + (r[0]*a + r[3]*b + r[6]*c)*scale;
                    v[j+1] = h/2+y - (r[1]*a + r[4]*b + r[7]*c)*scale;
                    v[j+2] = r[2]*a + r[5]*b + r[8]*c;
                    const nx = normal[j], ny = normal[j+1], nz = normal[j+2];
                    const right = r[0]*nx+r[3]*ny+r[6]*nz;
                    const up = r[1]*nx+r[4]*ny+r[7]*nz;
                    const front = r[2]*nx+r[5]*ny+r[8]*nz;
                    const diffuse = Math.max(0, -.36*right+.50*up+.39*front+.26);
                    v[j+3] = normal[j+3]*clamp(.45+.46*diffuse+.13*front+.06*up, .32, 1);
                    const rim = Math.max(0,.88*right+.24*up-.41*front);
                    const gloss = Math.max(0,-.286*right+.385*up+.878*front);
                    highlight[j/4] = normal[j+3]*(36*rim*rim+17*Math.pow(gloss,23));
                }
                for (let i = 0; i < indices.length; i += 3) {
                    const a = indices[i]*4, b = indices[i+1]*4, c = indices[i+2]*4;
                    const ux = v[b]-v[a], uy = v[b+1]-v[a+1], vx = v[c]-v[a], vy = v[c+1]-v[a+1];
                    const det = ux*vy-uy*vx;
                    if (det >= 0) continue;
                    const left = Math.max(0,Math.ceil(Math.min(v[a],v[b],v[c])));
                    const right = Math.min(w-1,Math.max(v[a],v[b],v[c]));
                    const top = Math.max(0,Math.ceil(Math.min(v[a+1],v[b+1],v[c+1])));
                    const bottom = Math.min(h-1,Math.max(v[a+1],v[b+1],v[c+1]));
                    for (let py = top; py <= bottom; ++py) {
                        for (let px = left; px <= right; ++px) {
                            const dx = px-v[a], dy = py-v[a+1];
                            const t = (dx*vy-dy*vx)/det, u = (dy*ux-dx*uy)/det, s = 1-t-u;
                            if (s < 0 || t < 0 || u < 0) continue;
                            const z = s*v[a+2]+t*v[b+2]+u*v[c+2], k = py*w+px;
                            if (z <= depth[k]) continue;
                            depth[k] = z;
                            const lum = s*v[a+3]+t*v[b+3]+u*v[c+3];
                            const specular = s*highlight[a/4]+t*highlight[b/4]+u*highlight[c/4];
                            lighting[k*3] = material;
                            lighting[k*3+1] = 255*lum;
                            lighting[k*3+2] = specular;
                            pixels.data[k*4+3] = 255;
                        }
                    }
                }
            });
            paint();
        };
    }

    canvas.addEventListener('webglcontextlost', event => event.preventDefault());
    canvas.addEventListener('webglcontextrestored', () => {
        draw = webGLRenderer();
        geometryChanged = true;
        requestDraw();
    });
    return {
        setColors(head,body) {
            headColor = head;
            bodyColor = body;
            schedule();
        },
        setModel(parts,resetView,region) {
            focus = region;
            meshes = parts.map(mesh);
            geometryChanged = true;
            if (resetView) { spread = 0; selected = -1; }
            layout();
            if (resetView || !fitted) view('front');
            else { if (magnification===1) fit(); preview(); }
        },
        view, zoom,
        explode(amount) { spread = amount; layout(); fit(); preview(); },
        highlight(index) {
            if (selected===index) return;
            selected = index;
            requestDraw();
        }
    };
}
</script>
<script id="bjd-page">
const el=id=>document.getElementById(id);
const viewer=createViewer(el('preview'));
const settings={head:defaults('head'),body:defaults('body'),fit:defaults('fit')};
const selectedGroup={head:0,body:0,fit:0};
const partNames={head:'头部',body:'身体',fit:'整套'};
let detail='', hookPhase='bare', isolated=false, display, draft=false;
let mode='head', parts, pending=0, busy=false, receiptTimer;

function mark(container,attr,value) {
    for (const button of el(container).children)
        button.setAttribute('aria-pressed',button.dataset[attr]===String(value));
}

const colors={head:baseColor,body:baseColor};
let zone='head', lastCustom;
function partColor(part) {
    return part.isHead ? colors.head : colors.body;
}
function showColors() {
    const linked=el('syncColors').checked, pickTarget=mode==='fit' && !linked && !isolated;
    const current=colors[zone], values=rgb(current);
    el('scopeText').hidden=pickTarget;
    el('scopeText').textContent=linked ? '同步应用到头部和身体' : '仅调整'+partNames[zone];
    el('targets').hidden=!pickTarget;
    for (const b of el('targets').children)
        b.firstElementChild.style.background=colors[b.dataset.zone];
    mark('targets','zone',zone);
    mark('swatches','color',current);
    el('tint').style.background=mode==='fit' && !linked ?
        'linear-gradient(125deg,'+colors.head+' 50%,'+colors.body+' 50%)' : current;
    el('paletteToggle').title=mode==='fit' && !linked ? '头部 '+colors.head+' · 身体 '+colors.body : current;
    el('picker').value=current;
    el('hex').value=current;
    el('hex').removeAttribute('aria-invalid');
    el('hexError').hidden=true;
    el('recall').hidden=!lastCustom || lastCustom===current;
    if (lastCustom) el('recall').firstElementChild.style.background=lastCustom;
    channels.forEach(({slider,number},i)=>{
        slider.value=number.value=values[i];
        const stops=values.slice();
        stops[i]=0;
        const low=hexColor(stops);
        stops[i]=255;
        slider.style.background='linear-gradient(90deg,'+low+','+hexColor(stops)+')';
    });
    viewer.setColors(rgb(colors.head),rgb(colors.body));
}
function applyColor(hex,custom=false) {
    colors[zone]=hex;
    if (el('syncColors').checked) colors.head=colors.body=hex;
    if (custom) lastCustom=hex;
    showColors();
}
for (const [label,hex] of palette) {
    const button=document.createElement('button');
    const chip=document.createElement('span');
    chip.className='chip';
    chip.style.background=hex;
    button.append(chip,label);
    button.dataset.color=hex;
    button.title=label+'  '+hex;
    button.onclick=()=>applyColor(hex);
    el('swatches').append(button);
}
for (const b of el('targets').children) b.onclick=()=>{ zone=b.dataset.zone; showColors(); };
el('syncColors').onchange=()=>applyColor(colors[zone]);
el('picker').oninput=()=>applyColor(el('picker').value.toUpperCase(),true);
el('recall').onclick=()=>applyColor(lastCustom);
el('hex').oninput=()=>{
    const hex=parseColor(el('hex').value);
    if (hex) applyColor(hex,true);
    else {
        el('hex').setAttribute('aria-invalid','true');
        el('hexError').hidden=false;
    }
};
el('hex').onkeydown=e=>{
    if (e.key==='Escape') showColors();
    if (e.key==='Enter' && parseColor(el('hex').value)) el('hex').blur();
};
function rangeRow(key,label,min,max,step,unit='') {
    const row=document.createElement('div');
    row.className='param';
    row.innerHTML='<label></label><input type="range"><span class="amount"><input type="number"></span>';
    const [slider,number]=row.querySelectorAll('input');
    slider.id=key;
    const title=row.querySelector('label');
    title.textContent=label;
    title.htmlFor=slider.id;
    number.setAttribute('aria-label',label+'数值');
    number.parentElement.append(unit);
    for (const input of [slider,number]) Object.assign(input,{min,max,step});
    number.onkeydown=e=>{ if (e.key==='Enter') number.blur(); };
    return {row,slider,number};
}
const channels=['红 R','绿 G','蓝 B'].map((label,i)=>{
    const {row,slider,number}=rangeRow('rgb'+i,label,0,255,1);
    for (const input of [slider,number]) {
        input.oninput=()=>{
            if (input.value==='' || !input.validity.valid) return;
            const values=rgb(colors[zone]);
            values[i]=input.valueAsNumber;
            applyColor(hexColor(values),true);
        };
    }
    number.onchange=()=>{ number.value=slider.value; };
    el('channels').append(row);
    return {slider,number};
});

// Inspect the actual tint while editing it. The metal hook stays highlighted.
function highlightPart() {
    const index=Number(el('output').value);
    const gauge=detail==='脖卡' && hookPhase!=='bare';
    viewer.highlight(gauge ? 1 : isolated || detail || !el('palette').hidden ? -1 : index);
}
function showPanel(paletteOpen) {
    el('palette').hidden=!paletteOpen;
    el('shapePanel').hidden=paletteOpen;
    el('paletteToggle').setAttribute('aria-expanded',String(paletteOpen));
    el('toggleText').textContent=paletteOpen ? '返回参数' : '调色盘';
    el('partTitle').textContent=paletteOpen ? '调色盘' : mode==='fit' ? '关节试装' : partNames[mode]+'参数';
    el('resetText').textContent=paletteOpen ? '重置颜色' : '恢复默认';
    el('shapePanel').parentElement.scrollTop=0;
    showColors();
}
el('paletteToggle').onclick=()=>{
    showPanel(el('palette').hidden);
    highlightPart();
};


function dimensions(meshes) {
    const lo=[Infinity,Infinity,Infinity], hi=[-Infinity,-Infinity,-Infinity];
    for (const {positions:v} of meshes) {
        for (let i=0;i<v.length;i++) {
            const j=i%3;
            lo[j]=Math.min(lo[j],v[i]);
            hi[j]=Math.max(hi[j],v[i]);
        }
    }
    return hi.map((val,i)=>(val-lo[i]).toFixed(1)).join(' × ');
}

// Only the preview gets a metal hook. Show the plate level, as printed,
// so its slot, the two saddles and the wire share a common frame.
function closeUp() {
    if (!detail) return null;
    if (detail==='头盖孔') return [display[1]];
    if (detail==='耳根孔') return [display[2]];
    if (mode==='head') return [display[0]];
    if (detail==='双腿') return display.filter(m=>/下身|大腿|膝关节|小腿|脚/.test(m.name));
    if (detail==='臀胯') return display.filter(m=>/上身|下身|大腿/.test(m.name));
    if (detail==='双脚') return display.filter(m=>m.name==='左脚' || m.name==='右脚');
    if (detail!=='脖卡') return [palmUp(display.find(part=>part.name===detail))];
    const plate=display.find(m=>m.hook);
    const positions=printPositions(plate);
    const r=neckRadius(settings.body.scale);
    const origin=neckPoint(...display[0].neckCenter,-plateSeat.tilt);
    origin[2]+=plateSeat.shoulder*r;
    for (let i=0;i<positions.length;i++) positions[i]-=origin[i%3];
    const view=[{...plate,positions}];
    if (hookPhase!=='bare') view.push(hookGauge(plate.hook,r,hookPhase));
    return view;
}

// For a loose plate show its footprint on the bed. A posed limb
// keeps its pose in the viewer and its upright dimensions in the label.
function singlePart(index,posed=false) {
    const part=parts[index];
    if (part.hook || part.earFrame) return {...part,positions:printPositions(part)};
    return posed ? display[index] : part;
}

function chosenParts() {
    const index=Number(el('output').value);
    if (index===earPair) return parts.filter(part=>part.earFrame);
    return index===-1 ? parts : [parts[index]];
}

function renderParts(reset) {
    const index=Number(el('output').value);
    if (reset && mode==='fit') {
        if (isolated) zone=parts[index].isHead ? 'head' : 'body';
        showColors();
    }
    display=mode==='fit' ? pose(parts,settings.fit) : parts;
    const closeup=closeUp();
    if (reset) {
        focusLabels();
        el('explode').setAttribute('aria-pressed','false');
        el('explode').hidden=isolated || !!closeup;
        el('inspect').hidden=index<0 || !!closeup;
        el('inspect').textContent=isolated ? '返回全貌' : '单件查看';
        el('inspect').setAttribute('aria-pressed',String(isolated));
    }
    const model=isolated ? [singlePart(index,true)] : display;
    let focus;
    if (detail==='头盖孔' || detail==='耳根孔') {
        focus=display[2].earSeat;
    } else if (detail==='臀胯') {
        const hip=display.find(m=>m.name==='左大腿').joints[0].center;
        const unit=3*settings.body.scale*settings.body.height/100;
        focus={origin:[0,0,hip[2]+20*unit],span:[132*unit,138*unit]};
    } else if (closeup && mode==='head') {
        const s=neckRadius(settings.head.scale)/9;
        focus=detail==='眼眶' ? {origin:[0,-10*s,-3.55*s],span:[30*s,15*s]} :
            {origin:[0,-14.6*s,-13.3*s],span:[19*s,18*s]};
    }
    viewer.setModel(closeup || model,reset,focus);
    if (reset) {
        const hasHook=detail==='脖卡' && hookPhase!=='bare';
        highlightPart();
        if (detail==='臀胯') setView('hips');
        else if (detail==='双脚') setView('feet');
        else if (detail==='头盖孔') setView('capSeat');
        else if (detail==='耳根孔') setView('earSeat');
        else if (isolated && parts[index].earFrame) setView('sole');
        else if (detail==='脖卡' || (isolated && parts[index].hook)) setView(hasHook ? 'hook' : 'plate');
        else setView(mode==='fit' && !isolated ? 'iso' : 'front');
    }
    updateDimensions(closeup);
}

function rebuild(reset=false,quick=false,resetView=reset) {
    cancelAnimationFrame(pending);
    pending=0;
    draft=quick && mode!=='fit';
    if (draft && detail==='双腿') {
        // Keep the export list intact while only the close-up is changing.
        const preview=makeBody(settings.body,false,parts);
        viewer.setModel(preview,false);
        updateDimensions(preview);
        return;
    }
    if (mode==='head') parts=makeHead({...settings.head,neckType:settings.body.neckType},draft);
    else if (mode==='body') parts=makeBody(settings.body,draft);
    else if (reset) parts=makeAssembly(settings);
    const menu=el('output'), pair=parts.some(part=>part.earFrame);
    const count=parts.length+(pair ? 2 : 1);
    if (reset || menu.length!==count || menu.options[count-1].text!==parts[parts.length-1].name) {
        const index=reset || menu.length!==count ? -1 : Number(menu.value);
        isolated=false;
        menu.replaceChildren(new Option('全部零件（'+parts.length+' 件）','-1'));
        if (pair) menu.add(new Option('仅双耳（2 件）',String(earPair)));
        parts.forEach((part,i)=>menu.add(new Option(part.name,String(i))));
        menu.value=String(index);
    }
    renderParts(resetView);
}

function updateDimensions(closeup) {
    const p=settings[mode];
    const index=Number(el('output').value);
    let name=index===-1 ? partNames[mode]+' · '+parts.length+' 件' : index===earPair ? '双耳 · 2 件' : parts[index].name;
    if (closeup) name=detail+' · 放大预览';
    if (detail==='脖卡' && hookPhase!=='bare') name='脖卡 · 挂钩仅作示意';
    el('title').textContent='1/'+Math.round(1/p.scale)+'  '+name;
    el('layHead').hidden=!chosenParts().some(part=>part.printNormal);
    updateReading();
    let measure=display;
    if (detail==='双腿') measure=closeup;
    else if (detail==='臀胯') measure=[display[1]];
    else if (detail==='耳根孔') measure=[singlePart(2)];
    else if (closeup) measure=[closeup[0]];
    else if (index===earPair) measure=[singlePart(parts.findIndex(part=>part.earFrame))];
    else if (index>=0) measure=[singlePart(index)];
    const label=detail==='头盖孔' ? '头盖宽 × 深 × 高' : measure[0].earFrame ? '单耳宽 × 深 × 高' :
        mode==='head' && detail ? '头壳宽 × 深 × 高' : detail==='双脚' ? '单脚宽 × 长 × 高' :
        detail==='臀胯' ? '下身件宽 × 深 × 高' : '宽 × 深 × 高';
    el('measure').textContent=(mode==='fit' && index===-1 ? '试装　' : '')+label+'　'+dimensions(measure)+' mm';
    const {head,body,fit}=settings;
    const socket=neckRadius(mode==='fit' ? fit.scale : head.scale)+head.clearance;
    const ball=neckRadius(mode==='fit' ? fit.scale : body.scale);
    const match=mode==='fit' || head.scale===body.scale;
    el('compat').classList.toggle('warning',!match);
    const joint=body.neckType ? 'S 钩脖卡' : '颈窝 Ø'+(2*socket).toFixed(1)+' / 颈球 Ø'+(2*ball).toFixed(1)+' mm';
    el('compat').textContent=joint+'　'+(match ? '头身同分' : '试装可按同一分数预览');
}

function updateReading() {
    const group=groups[mode][selectedGroup[mode]];
    const p=settings[mode];
    const head=settings.head;
    if ((group.ears || mode==='fit') && head.earType>=2 && head.earMount) {
        const spec=earMagnetSpec({...head,scale:p.scale});
        const limited=spec.diameter<head.magnetDiameter || spec.thickness<head.magnetThickness;
        const discs='4 枚 Ø'+spec.diameter+' × '+spec.thickness+' mm';
        const bore='孔 Ø'+spec.bore.toFixed(2)+' × 深 '+spec.depth.toFixed(2)+' mm';
        el('reading').textContent=(limited ? '已按当前分数缩小磁铁规格。' : '')+discs+'　'+bore;
    } else if (group.connectors && p.neckType) {
        const spec=hookSpec(p);
        el('reading').textContent='长孔　'+spec.length.toFixed(2)+' × '+spec.opening.toFixed(2)+' mm';
    } else if (group.detail==='双脚') {
        const foot=parts.find(m=>m.name==='左脚');
        el('reading').textContent='单脚宽 × 长 × 高　'+dimensions([foot])+' mm';
    } else el('reading').textContent=group.measure ? group.measure(p,parts[0]) : '';
}

// The close-up is a display copy. Leave the wrist, pin and export
// selection in the coordinates used for assembly and printing.
function palmUp(part) {
    const p=part.positions.slice();
    for (let i=0;i<p.length;i+=3) {
        const x=p[i];
        p[i]=part.side*p[i+1];
        p[i+1]=part.side*x;
        p[i+2]=-p[i+2];
    }
    return {name:part.name,positions:p,indices:part.indices};
}

function handControls(group,fields) {
    const icons=[
        'M10 35C8 30 6 29 5 25L2 16Q2 12 5 14L10 21 8 8Q9 4 12 7L14 17 14 4Q16 1 18 4L18 17 20 7Q22 4 24 7L22 20 24 14Q26 11 28 14L27 25Q27 28 23 35ZM10 21Q13 19 16 25',
        'M9 35Q4 29 4 23L3 14Q4 10 7 12L10 19M10 35H23Q28 29 28 21L27 16Q26 13 23 15M9 20Q7 12 11 6Q14 2 18 6L20 9Q21 13 17 12L15 10 14 17M14 13Q12 16 13 21Q15 25 18 21L18 15Q16 11 14 13ZM18 16Q21 11 23 15V22Q21 26 18 22M23 22Q26 26 28 21',
        'M9 35L5 28Q3 24 4 18L5 14Q7 11 9 15L10 20M10 35H23Q28 28 27 21Q27 17 23 18M12 16L11 14 7 6Q8 2 11 4L17 13M17 20L18 13Q17 10 14 10L5 9Q2 12 5 13L13 15 13 21Q15 25 18 21M18 17Q21 13 23 17V22Q20 26 18 22M23 22Q26 26 27 22',
        'M10 35C8 29 5 27 2 26Q0 23 4 22L11 23 12 17Q11 14 8 16Q5 14 7 11C12 7 16 10 16 14V5Q18 2 20 5L20 14 23 7Q26 5 27 8L25 18 29 14Q32 13 31 17L27 26 23 35ZM11 23Q14 24 15 27',
        'M9 35Q4 29 4 22Q5 17 10 18L6 6Q7 2 10 4L15 15 18 4Q21 1 22 5L20 17M9 35H23Q28 30 28 22L27 19Q26 17 23 19M10 18L17 22Q19 26 15 26L10 24M17 21L18 17Q21 14 23 17L22 23Q21 26 18 24M22 23Q25 27 28 23'
    ];
    for (const [key,label] of group.fields) {
        const header=document.createElement('div'), choices=document.createElement('div');
        header.className='row handLabel';
        header.textContent=label;
        header.append(focusButton(label));
        choices.id=key;
        choices.className='handChoices';
        choices.setAttribute('role','group');
        choices.setAttribute('aria-label',label+'手型');
        group.choices.forEach((name,i)=>{
            const button=document.createElement('button');
            button.innerHTML='<svg aria-hidden="true" viewBox="0 0 33 39"><path d="'+icons[i]+'"/></svg>';
            button.append(name);
            button.dataset.gesture=i;
            button.setAttribute('aria-label',label+' · '+name);
            button.onclick=()=>{
                const reset=detail!==label;
                detail=label;
                isolated=false;
                settings.body[key]=i;
                mark(key,'gesture',i);
                rebuild(false,false,reset);
            };
            choices.append(button);
        });
        fields.append(header,choices);
        mark(key,'gesture',settings.body[key]);
    }
    focusLabels();
}

function focusButton(label) {
    const button=document.createElement('button');
    button.className='text';
    button.dataset.detail=label;
    button.onclick=()=>{
        detail=detail===label ? '' : label;
        isolated=false;
        renderParts(true);
    };
    return button;
}

function focusLabels() {
    for (const b of el('fields').querySelectorAll('[data-detail]')) {
        b.textContent=detail===b.dataset.detail ? '结束放大' : '放大'+b.dataset.detail;
        b.setAttribute('aria-pressed',String(detail===b.dataset.detail));
    }
    if (el('phases')) mark('phases','phase',detail==='脖卡' ? hookPhase : '');
}

function neckControls(group,fields,p) {
    const choices=document.createElement('div');
    choices.id='connectors';
    choices.className='bar';
    choices.setAttribute('role','group');
    choices.setAttribute('aria-label','颈部连接方式');
    group.connectors.forEach((name,i)=>{
        const button=document.createElement('button');
        button.dataset.connector=i;
        button.textContent=name;
        button.onclick=()=>{
            if (p.neckType===i) return;
            p.neckType=i;
            detail=i ? '脖卡' : '';
            hookPhase='bare';
            edit(group);
            rebuild(false,false,true);
        };
        choices.append(button);
    });
    fields.append(choices);
    mark('connectors','connector',p.neckType);
    if (!p.neckType) return;
    el('instructions').textContent='外宽量挂钩最宽处，线径量金属丝。装头时将脖卡移入同分头壳，浅槽朝上。青色挂钩需另配。';
    const phases=document.createElement('div');
    phases.id='phases';
    phases.className='bar';
    phases.setAttribute('role','group');
    phases.setAttribute('aria-label','挂钩安装示意');
    for (const [phase,name] of [['bare','仅脖卡'],['feed','穿入'],['turn','转 90°'],['seat','落槽']]) {
        const button=document.createElement('button');
        button.textContent=name;
        button.dataset.phase=phase;
        button.onclick=()=>{
            hookPhase=phase;
            detail='脖卡';
            isolated=false;
            renderParts(true);
        };
        phases.append(button);
    }
    fields.append(phases);
}

function earIcon(type) {
    const [outline,fold]=[
        ['M10 19C7 8 14 3 21 3C30 3 34 11 30 20C27 26 24 27 23 32C22 37 12 37 12 30C12 26 15 25 13 22', 'M14 15C14 5 28 5 27 15C26 21 19 22 18 29M16 16C21 14 23 21 18 22'],
        ['M5 23C5 16 9 12 15 11C23 9 28 6 35 3C35 10 31 20 24 23C19 26 20 33 15 35C11 37 7 35 7 30', 'M10 20C12 14 21 15 29 10C23 20 15 19 14 29M11 22Q16 21 15 25'],
        ['M3 25Q9 15 28 4Q32 2 33 7Q36 21 32 33Q18 25 3 25Z', 'M11 22Q17 15 28 9Q30 17 29 27Q24 20 17 20'],
        ['M8 32C10 20 18 2 26 2C36 2 33 21 19 36Q15 32 8 32Z', 'M13 29C16 16 24 6 26 7C30 9 25 21 19 29']
    ][type];
    return '<svg aria-hidden="true" viewBox="0 0 40 39"><path d="'+outline+'"/><path d="'+fold+'"/></svg>';
}

function earControls(group,fields,p) {
    const choices=document.createElement('div');
    choices.id='mounts';
    choices.className='bar';
    choices.setAttribute('role','group');
    choices.setAttribute('aria-label','耳朵安装方式');
    ['一体成型','磁吸可拆'].forEach((name,i)=>{
        const button=document.createElement('button');
        button.dataset.mount=i;
        button.textContent=name;
        button.onclick=()=>{
            if (p.earMount===i) return;
            p.earMount=i;
            detail='';
            edit(group);
            rebuild(true);
        };
        choices.append(button);
    });
    fields.append(choices);
    mark('mounts','mount',p.earMount);
    if (!p.earMount) return;
    const row=document.createElement('div');
    row.className='row handLabel';
    row.textContent='查看细节';
    row.append(focusButton('头盖孔'),focusButton('耳根孔'));
    fields.append(row);
    focusLabels();
    el('instructions').textContent='猫耳和兔耳共用磁吸头盖。换款时保留原分数、磁铁尺寸和余量，导出「仅双耳」。粘接前先试配磁极。';
}

function edit(group) {
    const p=settings[mode], presets=el('presets'), fields=el('fields');
    const magnetic=group.ears && p.earType>=2 && p.earMount;
    function showShape() {
        for (const button of presets.children) {
            const same=group.shapes[button.textContent].every((value,i)=>p[group.fields[i][0]]===value);
            button.setAttribute('aria-pressed',String(same));
        }
    }
    presets.replaceChildren();
    presets.hidden=!group.shapes;
    presets.classList.toggle('ears',!!group.ears);
    el('shapePanel').classList.toggle('faceEdit',!!(group.focus || magnetic) && mode==='head');
    if (group.shapes) {
        for (const [name,values] of Object.entries(group.shapes)) {
            const button=document.createElement('button');
            button.textContent=name;
            if (group.ears) button.insertAdjacentHTML('afterbegin',earIcon(values[0]));
            button.onclick=()=>{
                values.forEach((value,i)=>p[group.fields[i][0]]=value);
                if (group.ears) {
                    isolated=false;
                    if (p.earType<2) detail='';
                }
                edit(group);
                rebuild(false,false,!!group.ears);
            };
            presets.append(button);
        }
    }
    fields.replaceChildren();
    el('instructions').textContent=group.hint;
    if (group.choices) return handControls(group,fields);
    if (group.ears && p.earType>=2) earControls(group,fields,p);
    if (group.connectors) {
        neckControls(group,fields,p);
        if (!p.neckType) return;
    }
    if (group.detail || group.focus || group.connectors) {
        const row=document.createElement('div');
        row.className='row handLabel';
        const label=group.focus || group.detail || '脖卡';
        row.textContent=mode==='head' ? '查看细节' : {臀胯:'腰胯轮廓', 双腿:'分段比例', 双脚:'双脚尺寸', 脖卡:'挂钩尺寸'}[label];
        row.append(focusButton(label));
        fields.append(row);
        focusLabels();
    }
    const spec=magnetic && earMagnetSpec(p);
    for (const [key,label,low,high,initial,unit='%',step=1] of group.fields) {
        if (key==='neckType' || key==='earType' || key==='earMount' || (group.ears && !p.earType)) continue;
        if (!magnetic && key.startsWith('magnet')) continue;
        const hardware=key==='hookWidth' || key==='hookWire';
        const mm=value=>hardware ? hookSize(value,p.scale) : value;
        const min=mm(low), max=key==='magnetDiameter' ? spec.maxDiameter :
            key==='magnetThickness' ? spec.maxThickness : mm(high);
        const {row,slider,number}=rangeRow(key,label,min,max,step,unit);
        function fill() {
            number.value=slider.value;
            slider.style.setProperty('--value',(slider.valueAsNumber-min)/(max-min)*100+'%');
        }
        function change(quick=false) {
            // Keep the reference size within range when a rounded
            // millimetre endpoint is converted back to the 1/3 scale.
            const value=slider.valueAsNumber;
            p[key]=hardware ? Math.max(low,Math.min(high,value*13.2/neckRadius(p.scale))) : value;
            fill();
            showShape();
            if (quick) {
                if (!pending) pending=requestAnimationFrame(()=>rebuild(false,true));
            } else rebuild();
        }
        slider.value=mm(p[key]);
        fill();
        // Lower the sampling density only while scrubbing a slider.
        slider.oninput=()=>change(true);
        slider.onchange=()=>change();
        slider.ondblclick=()=>{ slider.value=mm(initial); change(); };
        number.onchange=()=>{
            if (!number.value) return fill();
            slider.value=number.value;
            change();
        };
        fields.append(row);
    }
    showShape();
}

function openGroup(index) {
    selectedGroup[mode]=index;
    mark('groups','group',index);
    const group=groups[mode][index];
    detail=group.detail || (group.connectors && settings.body.neckType ? '脖卡' : '');
    edit(group);
}

function loadMode(next) {
    mode=next;
    if (mode==='fit' && settings.body.scale===settings.head.scale) settings.fit.scale=settings.body.scale;
    mark('modes','mode',mode);
    mark('sizes','size',Math.round(1/settings[mode].scale));
    isolated=false;
    if (mode!=='fit') zone=mode;
    showPanel(!el('palette').hidden);
    el('groups').hidden=mode==='fit';
    el('exportHint').textContent=mode==='head' && settings.body.neckType ?
        '头壳已配 S 钩座。脖卡随身体导出，请选同一分数。' : mode==='fit' ?
        '按同一分数导出分件，姿势仅供预览。请选择空盘并检查朝向与支撑。' :
        '请选空盘并检查朝向与支撑。盘面不足时，可选择单件导入。';
    el('groups').replaceChildren();
    groups[mode].forEach((group,i)=>{
        const button=document.createElement('button');
        button.textContent=group.name;
        button.dataset.group=i;
        button.onclick=()=>{
            if (selectedGroup[mode]===i) return;
            const previous=detail;
            openGroup(i);
            if (previous && previous===group.focus) {
                detail=previous;
                focusLabels();
                updateReading();
            } else if (previous || detail) {
                isolated=false;
                renderParts(true);
            } else updateReading();
        };
        el('groups').append(button);
    });
    openGroup(selectedGroup[mode]);
    rebuild(true);
}
for (const button of el('modes').children) button.onclick=()=>loadMode(button.dataset.mode);
for (const button of el('sizes').children) button.onclick=()=>{
    const size=button.dataset.size;
    settings[mode].scale=1/Number(size);
    mark('sizes','size',size);
    const group=groups[mode][selectedGroup[mode]];
    if (group.connectors || group.ears) edit(group);
    rebuild(true);
};
el('reset').onclick=()=>{
    if (!el('palette').hidden) return applyColor(baseColor);
    settings[mode]=defaults(mode);
    loadMode(mode);
};
function setView(direction) {
    mark('views','view',direction);
    viewer.view(direction);
}
el('preview').addEventListener('pointermove',event=>{
    if (event.buttons===1 && !event.shiftKey) mark('views','view','');
});
for (const button of el('views').children) button.onclick=()=>setView(button.dataset.view);
el('more').onclick=()=>viewer.zoom(1.25);
el('less').onclick=()=>viewer.zoom(0.8);
el('fit').onclick=()=>setView('front');
el('explode').onclick=()=>{
    const on=el('explode').getAttribute('aria-pressed')!=='true';
    el('explode').setAttribute('aria-pressed',String(on));
    viewer.explode(on ? 1 : 0);
};
el('output').onchange=()=>{
    const index=Number(el('output').value);
    if (detail) {
        detail='';
        isolated=false;
        renderParts(true);
    } else if (isolated) {
        isolated=index>=0;
        renderParts(true);
    } else {
        el('inspect').hidden=index<0;
        highlightPart();
        updateDimensions();
    }
};
el('inspect').onclick=()=>{
    isolated=!isolated;
    renderParts(true);
};

// The native bridge accepts JSON. Send 32-bit triples without expanding each
// coordinate into an individual JSON number and Python object.
function encode(array) {
    const bytes=new Uint8Array(array.buffer,array.byteOffset,array.byteLength);
    const chunks=[];
    for (let i=0;i<bytes.length;i+=16384)
        chunks.push(String.fromCharCode(...bytes.subarray(i,i+16384)));
    return btoa(chunks.join(''));
}
function notify(title,detail='',failed=false) {
    el('notice').hidden=false;
    el('notice').classList.toggle('bad',failed);
    el('result').textContent=title;
    el('path').textContent=detail;
}
function setBusy(value) {
    clearTimeout(receiptTimer);
    busy=value;
    el('import').disabled=el('save').disabled=value;
}
function send(cmd) {
    if (busy) return;
    if (pending || draft) rebuild();
    const chosen=chosenParts();
    setBusy(true);
    notify(cmd==='save' ? '正在保存分件…' : '正在保存并导入当前盘…');
    try {
        const flat=el('flat').checked;
        const payload=chosen.map(part=>({
            name:part.name, color:partColor(part),
            positions:encode(printPositions(part,flat)),
            indices:encode(part.indices)
        }));
        // Large sets take time to encode. Only time out the bridge delivery.
        // The host acknowledges receipt before starting the export thread.
        receiptTimer=setTimeout(()=>{
            setBusy(false);
            notify('未收到 Orca 的确认','请先检查文件和盘面，再重新打开插件。',true);
        },30000);
        window.orca.postMessage({cmd,parts:payload});
    } catch (error) {
        setBusy(false);
        notify('发送模型失败',error.message,true);
    }
}
el('close').onclick=()=>{ el('notice').hidden=true; };
el('save').onclick=()=>send('save');
el('import').onclick=()=>send('import');
window.orca.onMessage(reply=>{
    if (reply.accepted) {
        clearTimeout(receiptTimer);
        return;
    }
    setBusy(false);
    if (!reply.ok) {
        notify(reply.folder ? '文件已保存，导入失败' : '导出失败',
            [reply.error,reply.folder].filter(Boolean).join('　'),true);
        return;
    }
    const saved='已保存 '+reply.files.length+' 份 STL 和 1 份 3MF';
    const size='排盘 '+reply.footprint.map(mm=>mm.toFixed(1)).join(' × ')+' mm';
    notify(reply.cmd==='import' ? '已导入 '+reply.imported+' 件，'+saved : saved,size+'　'+reply.folder);
});
loadMode('head');
</script>
</body>
</html>"""
