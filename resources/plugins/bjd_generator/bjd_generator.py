# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "BJD 生成器"
# description = "分别设计球关节娃娃的头部与身体，预览分件，保存 STL 和 3MF 或加入当前项目。"
# author = "BJD Generator contributors"
# version = "1.0.0"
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
        meshes.append(_Mesh(name, vertices, indices, width, depth))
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
    # Place deeper objects first. Preserve the group's XY offsets when Orca
    # centers the 3MF, without running a global arrange on the user's project.
    gap = 4
    boxes = []
    centers = {}
    width = depth = 0
    for idx, mesh in sorted(enumerate(meshes), key=lambda entry: -entry[1].depth):
        w, d = mesh.width, mesh.depth
        choices = []
        for x in [0] + [right + gap for _, right, _ in boxes]:
            y = max((back + gap for left, right, back in boxes if x < right + gap and x + w + gap > left), default=0)
            new_width, new_depth = max(width, x + w), max(depth, y + d)
            choices.append((max(new_width, new_depth), new_width * new_depth, y, x))
        _, _, y, x = min(choices)
        centers[idx] = (x + w / 2, y + d / 2)
        boxes.append((x, x + w, y + d))
        width, depth = max(width, x + w), max(depth, y + d)
    return centers


_CONTENT_TYPES = """<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
<Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/>
</Types>"""
_RELATIONSHIPS = """<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
<Relationship Target="/3D/3dmodel.model" Id="rel-1" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>
</Relationships>"""


def _write_3mf(path, meshes):
    centers = _layout(meshes)
    with ZipFile(path, "x", ZIP_DEFLATED, compresslevel=2) as archive:
        archive.writestr("[Content_Types].xml", _CONTENT_TYPES)
        archive.writestr("_rels/.rels", _RELATIONSHIPS)
        with archive.open("3D/3dmodel.model", "w") as xml:
            xml.write(b'<model unit="millimeter" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02"><resources>')
            for i, mesh in enumerate(meshes, 1):
                xml.write(f'<object id="{i}" type="model" name="{mesh.name}"><mesh><vertices>'.encode())
                xml.write(b"".join(b'<vertex x="%.9g" y="%.9g" z="%.9g"/>\n' % p for p in mesh.vertices))
                xml.write(b"</vertices><triangles>")
                xml.write(b"".join(b'<triangle v1="%d" v2="%d" v3="%d"/>\n' % t for t in struct.iter_unpack("<3I", mesh.indices)))
                xml.write(b"</triangles></mesh></object>")
            xml.write(b"</resources><build>")
            for i in range(len(meshes)):
                x, y = centers[i]
                xml.write(f'<item objectid="{i + 1}" transform="1 0 0 0 1 0 0 0 1 {x:.6f} {y:.6f} 0"/>'.encode())
            xml.write(b"</build></model>")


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
        _write_3mf(folder / _PROJECT, meshes)
    except Exception:
        for filename in files + [_PROJECT]:
            (folder / filename).unlink(missing_ok=True)
        folder.rmdir()
        raise
    return folder, files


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
            folder, files = _save(parts)
            reply.update(folder=str(folder), files=files, project=_PROJECT)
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
#modes button { min-width:94px }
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
aside { display:flex; flex-direction:column; min-height:0; border-left:1px solid var(--line) }
.settings { flex:1; min-height:0; overflow-y:auto; padding:18px var(--gutter) 12px }
h2 { font-size:16px; font-weight:650; gap:8px }
.text { border:none; color:var(--faint); height:27px; font-size:12px; padding:0 5px; gap:4px; font-weight:450 }
.text svg { width:15px; height:15px }
#sizes { display:flex; gap:8px; margin:13px 0 18px }
#sizes button { flex:1; height:42px; gap:7px; padding:0 5px }
#sizes small { color:var(--faint); font-size:12px; font-weight:400 }
#sizes [aria-pressed=true] { color:var(--accent); border-color:var(--accent); background:var(--active) }
#sizes [aria-pressed=true] small { color:inherit }
#groups { display:flex; gap:16px; border-bottom:1px solid var(--line); margin-bottom:19px }
#groups button { flex:1; position:relative; padding:0; border:0; height:40px; color:var(--faint); border-radius:0; font-weight:500 }
#groups [aria-pressed=true] { font-weight:650; color:var(--accent) }
#groups [aria-pressed=true]::after {
    content:""; position:absolute; bottom:-1px; height:3px; background:var(--accent); width:70%; border-radius:4px;
}
#presets { margin-bottom:17px }
#presets button { padding:0 3px; font-size:13px }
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
.export { padding:16px var(--gutter) 18px; border-top:1px solid var(--line) }
.export label { font-size:13px; font-weight:600 }
select { background:var(--bg); border:1px solid var(--line); border-radius:6px; padding:5px 9px; min-width:51%; font-size:13px }
.export p { margin:9px 0 12px }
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
@media (max-width:1080px) { .controls { display:none } }
@media (max-width:870px) {
    header { gap:16px } #compat { max-width:200px } #modes button { min-width:68px }
    .stage-top,.stage-bottom { left:10px; right:10px } .stage .bar button { padding:0 8px }
}
@media (max-height:710px) {
    body { grid-template-rows:49px 1fr } .settings { padding-top:10px } #sizes { margin:8px 0 }
    .param { min-height:38px } #groups { margin-bottom:10px } #presets { margin-bottom:8px }
    .export { padding-top:10px; padding-bottom:10px } .export p { margin:6px 0 8px }
}
@media (max-height:650px) {
    .settings { padding-top:7px } .param { min-height:35px } #hint { margin-top:6px }
    #sizes button { height:34px } #groups button { height:34px }
    .export { padding-top:8px; padding-bottom:8px } .export .hint { line-height:1.45 }
}
@media (max-width:690px) {
    body { display:block; overflow:auto } header { height:55px; justify-content:space-between }
    #compat { display:none } main { display:block } .stage { height:55vh; min-height:350px }
    aside { border:0 } .settings { overflow:visible } #modes button { padding:0 7px }
    .dims strong { font-size:12px } .dims { font-size:11px }
}
</style>
</head>
<body>
<header>
    <h1><svg viewBox="0 0 24 24"><path d="M12 2 22 7.5v9L12 22 2 16.5v-9L12 2ZM2 7.5l10 5.6 10-5.6M12 13v9M7 5l10 5.6"/><circle cx="12" cy="13" r="2.2" fill="#087b73"/></svg>BJD 生成器</h1>
    <div class="bar" id="modes" aria-label="模型">
        <button data-mode="head"><svg viewBox="0 0 24 24"><path d="M5 11C4 4 8 2 12 2s8 2 7 9c2-1 2 4-.5 4-1 4-5 7-6.5 7s-5.5-3-6.5-7C3 15 3 10 5 11Z M8 12h1m6 0h1m-5 5h2"/></svg>头部</button>
        <button data-mode="body"><svg viewBox="0 0 24 24"><path d="M9 2v3L3 8l1 4 3-1 1 6-1 5h10l-1-5 1-6 3 1 1-4-6-3V2M8 17h8M9 5l3 3 3-3"/></svg>身体</button>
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
                <button id="reset" class="text"><svg viewBox="0 0 24 24"><path d="M3 5v6h6M3 11a9 9 0 1 1 2 7"/></svg>恢复默认</button>
            </div>
            <div id="sizes" aria-label="基础尺寸">
                <button data-size="3">三分 <small>1/3</small></button>
                <button data-size="4">四分 <small>1/4</small></button>
                <button data-size="6">六分 <small>1/6</small></button>
            </div>
            <div id="groups" aria-label="调整部位"></div>
            <div id="presets" class="bar" aria-label="造型预设"></div>
            <div id="fields"></div>
            <p id="hint" class="hint"></p>
        </section>
        <section class="export">
            <div class="row"><label for="output">导出零件</label><select id="output"></select></div>
            <p class="hint">请先选择空盘。导入会将整组零件放在盘面中央，尺寸超出时可分件导入。</p>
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
            hint:'装配间隙按成品毫米计算，用于颈窝和头盖的单侧配合。建议先试打接口。'
        },
        {
            name:'眼眶', fields:[
                ['eyeSize','整体大小',85,115,100], ['eyeWidth','横向长度',85,115,100], ['eyeHeight','纵向宽度',75,130,100],
                ['eyeShape','圆润度',-100,100,0,''], ['eyeTilt','眼尾角度',-12,12,3,'°']
            ],
            shapes:{杏眼:[100,100,100,0,3], 圆眼:[105,91,119,90,0], 上挑:[100,110,90,-55,10], 下垂:[100,102,105,15,-7]},
            hint:'调整左右两个贯通眼眶。圆润度越低，眼角越尖。正角度让眼尾上扬。'
        },
        {
            name:'鼻子', fields:[
                ['noseSize','大小',82,118,100], ['noseHeight','隆起高度',65,130,100], ['noseShape','鼻尖形状',-100,100,0,'']
            ],
            shapes:{自然:[100,100,0], 小翘鼻:[87,92,84], 直鼻:[103,118,-62]},
            hint:'大小影响鼻翼和鼻尖。增大鼻尖形状值会使鼻尖更圆、更翘，侧面最容易看出变化。'
        },
        {
            name:'嘴巴', fields:[
                ['mouthWidth','嘴宽',80,120,100], ['lipHeight','唇厚',75,125,100], ['smile','嘴角弧度',-100,100,12,'']
            ],
            shapes:{自然:[100,100,12], 微笑:[110,93,86], 嘟嘴:[84,122,-40]},
            hint:'弧度为负时嘴角下垂，为正时上扬。唇线保留在头壳表面。'
        }
    ],
    body: [
        {
            name:'躯干', fields:[
                ['height','体型比例',90,110,100], ['shoulders','肩宽',90,110,100], ['chest','胸部',85,115,100],
                ['waist','腰围',82,118,100], ['hips','胯宽',90,110,100]
            ],
            shapes:{标准:[100,100,100,100,100], 纤细:[103,95,90,88,94], 饱满:[98,101,112,108,108]},
            hint:'体型比例整体缩放身体。相同分数下，颈球直径保持不变，方便替换同尺寸的头部。'
        },
        {
            name:'四肢', fields:[
                ['armLength','臂长',85,115,100], ['legLength','腿长',85,115,100], ['limbWidth','四肢粗细',85,115,100]
            ],
            shapes:{标准:[100,100,100], 修长:[106,111,92], 短圆:[90,89,108]},
            hint:'左右同步调节。四肢粗细会同时调整关节球和相配的球窝。'
        },
        {
            name:'关节', fields:[
                ['cord','穿绳孔径',4,7,5,'mm',0.1], ['clearance','关节间隙',0.15,0.6,0.3,'mm',0.05]
            ],
            hint:'孔径按三分体填写，随分数缩放。球窝单侧间隙按成品毫米计算，建议先试打一个关节。'
        }
    ]
};
function defaults(mode) {
    const p={scale:mode==='head' ? 1/4 : 1/3};
    for (const {fields} of groups[mode]) for (const [key,,,,value] of fields) p[key]=value;
    return p;
}
</script>
<script id="bjd-head">
// Dimensions below are in millimetres for 1/4. The socket and the body use
// the same ball diameter. Fit clearance is specified in finished millimetres.
function makeHead(p) {
    const scale = 4 * p.scale, width = p.faceWidth / 100;
    const fit = p.clearance / scale, seat = 9 + fit;
    const {sin, cos, abs, exp, PI} = Math;
    const smooth = t => t < 0 ? 0 : t > 1 ? 1 : t*t*(3-2*t);
    const g = x => exp(-x*x);
    const blend = (a,b,t) => a+(b-a)*t;
    let vertices = [], triangles = [];
    function point(x,y,z) {
        vertices.push(scale*x, scale*y, scale*z);
        return vertices.length/3-1;
    }
    function quad(a,b,c,d,flip) {
        if (flip) triangles.push(a,d,c,a,c,b);
        else triangles.push(a,b,c,a,c,d);
    }
    function finish(name) {
        const mesh = {name, positions:new Float32Array(vertices), indices:new Uint32Array(triangles)};
        vertices = [];
        triangles = [];
        return mesh;
    }
    // Put the extra samples on the lips, eyelids and ear folds.
    function steps(start, segments) {
        const result = [start];
        for (const [end,count] of segments) {
            for (let i=1;i<=count;i++) result.push(blend(start,end,i/count));
            start = end;
        }
        return result;
    }
    const half = steps(0, [[0.055,6],[0.34,26],[0.79,24],[1.25,11],[1.95,44],[PI,24]]);
    const angles = half.concat(half.slice(1,-1).reverse().map(a => 2*PI-a));
    const n = angles.length;
    const levels = steps(-32, [[-22,15],[-14,30],[-9,15],[9,32],[18,12]]);
    const low = levels.indexOf(-9), high = levels.indexOf(9);
    const left = half.indexOf(0.055), right = half.indexOf(0.79);
    function join(a,b,flip=false) {
        for (let i=0;i<n;i++) {
            const j = (i+1)%n;
            quad(a[i],a[j],b[j],b[i],flip);
        }
    }
    function ring(rx,ry,cy,z) {
        return angles.map(a => point(rx*sin(a),cy-ry*cos(a),z));
    }
    // Each sagittal station sets half width, front, back, and back height.
    // Cubic interpolation preserves a smooth transition from jaw to cranium.
    const profile = [
        [-36,  9,-18, 12,-24], [-32,15,-26,16,-21],
        [-29, 19,-30,21,-18], [-24,23,-31,26,-15],
        [-18, 26,-32,30,-12], [-10,30,-33,34,-7],
        [ -4, 32,-32,36,-3],  [0,32.5,-31.4,37,0],
        [  7, 33,-32,37.5,7], [13,33,-32,37,13],
        [ 18, 32.5,-31,36,18], [23,31.5,-29,34,23]
    ];
    function section(v) {
        let k=1;
        while (profile[k+1][0] < v) k++;
        const a=profile[k-1], b=profile[k], c=profile[k+1], d=profile[k+2];
        const h=c[0]-b[0], t=(v-b[0])/h;
        function value(i) {
            const m=h*(c[i]-a[i])/(c[0]-a[0]), q=h*(d[i]-b[i])/(d[0]-b[0]);
            return blend(b[i],c[i],smooth(t)) + t*(1-t)*(m*(1-t)-q*t);
        }
        return [value(1), value(2), value(3), value(4)];
    }
    function features(x,z) {
        const u=abs(x);
        // Brow bone, orbital hollow, cheeks and chin pad.
        let h = 1.4*g((u-12)/9)*g((z-7-0.8*g((u-13)/5))/3.1)
              - 1.95*g((u-13)/10)*g(z/6)
              + 1.75*g((u-15)/8)*g((z+8)/6)
              + 1.05*g(x/6)*g((z+27.8)/3.3);
        const nx=u*100/p.noseSize, nz=(z+10)*100/p.noseSize;
        const tip=p.noseShape/100;
        const base=nz-0.95*tip;
        // Radix, tapered bridge, tip, alae and nostril recesses.
        h += (p.noseHeight/100)*(
            3.3*g(nx/3.5)*g((nz-8.1)/9) +
            2.0*g(nx/2.55)*g((nz-3)/6) +
            4.75*g(nx/(3.25+tip*0.38))*g(base/(2.65+tip*0.3)) +
            2.6*g((nx-3.25)/1.68)*g((nz+1.1)/1.8) +
            0.87*g(nx/0.92)*g((nz+2)/1.5) -
            1.32*g((nx-2.35)/0.84)*g((nz+2.15-0.22*(nx-2.35))/0.44)
        );
        h += 0.36*g((u-1.1)/0.62)*g((z+14.8)/1.6);
        const m = u/(7.25*p.mouthWidth/100);
        const line = -18.7 + 1.75*p.smile/100*m*m - 0.32*g(m/0.2);
        const lip = (z-line)*100/p.lipHeight;
        const bow = 0.7+0.41*g((m-0.29)/0.21);
        const fade = 1-smooth((m-0.35)/0.74);
        h += 0.56*g(m/1.16)*g((z+19)/4.6) +
            fade*(1.88*g((lip-bow)/1.03) + 2.08*g((lip+1.15)/1.16) -
                  0.83*g(lip/0.3) - 0.48*g((lip+3.4)/0.98)) -
            0.52*g((m-0.95)/0.12)*g(lip/0.65);
        return h;
    }
    function skin(a,v,inside,sectionAtV=section(v),rim=0) {
        const [radius,front,back,rearZ]=sectionAtV;
        const c=cos(a), s=sin(a), rear=(1-c)/2;
        const jaw=1+(p.jaw-100)/100*smooth((-v-4)/25);
        const rx=Math.max(14, radius*width*jaw), ry=(back-front)/2;
        const depth=inside ? 3.45-0.65*smooth((v-9)/9) : 0;
        let x=(rx-depth)*s;
        let y=(front+back)/2-(ry-depth)*c;
        let z=blend(v,rearZ,rear);
        // Move the jaw without changing the socket or the lid.
        z += Math.min(0,v+7)*(p.faceLength-100)/100*(1-rear);
        if (inside) z += 2.8*smooth((-v-9)/18);
        if (c>0) {
            const f=smooth(c/0.7)*(1-smooth((v-9)/9));
            y -= f*(3.8*s*s + (inside ? 0 : features(radius*s,v)+rim));
        }
        if (!inside) {
            const du=(Math.atan2(abs(s),c)-1.61)/0.195;
            const dv=(v+5.3)/9;
            const r=Math.hypot(du-0.22*dv,dv);
            const ear = (3.6*g(r/0.88)+2.7*g((r-0.76)/0.23)
                -1.4*g(r/0.34)+1.4*g((du-0.17)/0.18)*g((dv-0.12)/0.48));
            x+=s*ear;
        }
        return point(x,y,z);
    }
    // Map an annulus onto each rectangular opening in the loft. Reuse its
    // perimeter indices and stitch through to the inner shell, leaving a hole.
    function orbit(grid,side,inside) {
        const boundary=[];
        const add=(i,j)=>boundary.push([half[i],levels[j],grid[j][side>0 ? i : n-i]]);
        for (let i=left;i<right;i++) add(i,low);
        for (let j=low;j<high;j++) add(right,j);
        for (let i=right;i>left;i--) add(i,high);
        for (let j=high;j>low;j--) add(left,j);
        const center=0.412, w=0.234*p.eyeWidth*p.eyeSize/10000;
        const h=3.85*p.eyeHeight*p.eyeSize/10000;
        const tilt=Math.tan(p.eyeTilt*PI/180)*w*29;
        let previous=boundary.map(b=>b[2]);
        const layers=inside ? 6 : 15;
        for (let k=layers-1;k>=0;k--) {
            const t=k/layers;
            const row=boundary.map(([a,z])=>{
                const dx=(a-center)/w;
                const angle=Math.atan2((z-tilt*dx)/h,dx);
                const x=cos(angle), y=sin(angle);
                const contour=y*(1-(0.31-p.eyeShape*0.0025)*x*x);
                const da=w*x, dz=h*(contour+0.09*y*y)+tilt*x;
                const spread=inside ? 1.08 : 1;
                const u=blend(center+spread*da,a,t), v=blend(spread*dz,z,t);
                const distance=t*Math.hypot((a-center-da)*29,z-dz);
                const lid=(0.86+0.36*y)*g((distance-0.55)/0.88)
                    - 0.48*Math.max(0,y)*g((distance-1.98)/0.46);
                return skin(side*u,v,inside,section(v),lid*(1-smooth(t)));
            });
            for (let i=0;i<row.length;i++) {
                const j=(i+1)%row.length;
                quad(previous[i],previous[j],row[j],row[i],inside !== (side<0));
            }
            previous=row;
        }
        return previous;
    }
    function shell(inside) {
        const grid=levels.map((v,j)=>{
            // Let the inner wall meet the collar above the tip of the chin.
            if (inside && v < -28) return null;
            const row=section(v);
            return angles.map((a,i)=>{
                const column=Math.min(i,n-i);
                if (j>low && j<high && column>left && column<right) return -1;
                return skin(a,v,inside,row);
            });
        });
        for (let j=1;j<grid.length;j++) {
            const a=grid[j-1], b=grid[j];
            if (!a) continue;
            for (let i=0;i<n;i++) {
                const k=(i+1)%n;
                if (Math.min(a[i],a[k],b[i],b[k])>=0) quad(a[i],a[k],b[k],b[i],inside);
            }
        }
        return {bottom:grid.find(Boolean), top:grid[grid.length-1], eyes:[1,-1].map(s=>orbit(grid,s,inside))};
    }
    const outer=shell(false), inner=shell(true);
    join(outer.top,inner.top);
    outer.eyes.forEach((row,index)=>{
        const other=inner.eyes[index];
        for (let i=0;i<row.length;i++) {
            const j=(i+1)%row.length;
            quad(row[i],row[j],other[j],other[i],index===1);
        }
    });
    // Spherical neck seat with a through hole and a reinforced inner collar.
    const bore=3.3;
    let last=outer.bottom;
    function collar(r,z) {
        const next=ring(r,r,3,z);
        join(next,last);
        last=next;
    }
    collar(11.4,-27.7);
    const end=Math.acos(bore/seat);
    for (let i=0;i<=16;i++) {
        const a=blend(0.08,end,i/16);
        collar(seat*cos(a),-28+seat*sin(a));
    }
    collar(bore,-16.3);
    collar(7.1,-17.6);
    collar(9.4,-20.9);
    join(inner.bottom,last);
    const face=finish('头壳');
    // The tapered registration lip seats inside the open skull.
    const rx=32.5*width, ry=33.5;
    function dome(inset) {
        const base=inset ? 19.4 : 18;
        const start=ring(rx-inset,ry-inset,2.5,base);
        let last=start;
        for (let i=1;i<32;i++) {
            const a=i*PI/64;
            const row=ring((rx-inset)*cos(a),(ry-inset)*cos(a),2.5,base+(41-inset-base)*sin(a));
            join(last,row,!!inset);
            last=row;
        }
        const pole=point(0,2.5,41-inset);
        for (let i=0;i<n;i++) {
            const j=(i+1)%n;
            if (inset) triangles.push(last[j],last[i],pole);
            else triangles.push(last[i],last[j],pole);
        }
        return start;
    }
    last=dome(0);
    for (const [inset,z] of [[2.8+fit,18],[3.5+fit,14.5],[5.2+fit,14.5],[5.2+fit,18]]) {
        const row=ring(rx-inset,ry-inset,2.5,z);
        join(row,last);
        last=row;
    }
    join(dome(2.8),last);
    return [face,finish('头盖')];
}
</script>
<script id="bjd-body">
// The 1/3 pattern uses millimetres. Only the finished radial clearance is
// independent of doll size. The neck matches the head across body proportions.
function makeBody(p) {
    const {sqrt, sin, cos, exp, asin, acos, PI, min, max, abs, hypot} = Math;
    const unit = 3*p.scale*p.height/100, gap = p.clearance/unit;
    const bore = p.cord*50/p.height, neck = 1200/p.height;
    const w = p.limbWidth/100, chest = p.chest/100, waist = p.waist/100, hips = p.hips/100;
    const ankleZ = 27, kneeZ = ankleZ+142*p.legLength/100, hipZ = kneeZ+146*p.legLength/100;
    const waistZ = hipZ+56, shoulderZ = waistZ+84, neckZ = shoulderZ+53;
    const elbowZ = shoulderZ-102*p.armLength/100, wristZ = elbowZ-91*p.armLength/100;
    const hipX = 24.5*hips, shoulderX = 57*p.shoulders/100;
    const waistBall = 19.5*waist, shoulderBall = 14.5*w, hipBall = min(18.5*w,hipX-3.7);
    const mix = (a,b,t) => a+(b-a)*t;
    const bell = t => exp(-t*t);
    const meshes = [];
    let verts = [], faces = [];
    function vertex(x,y,z) {
        verts.push(x,y,z);
        return verts.length/3-1;
    }
    function finish(name, pair=false) {
        const positions = new Float32Array(verts.length);
        for (let i=0;i<verts.length;i++) positions[i]=verts[i]*unit;
        const indices = new Uint32Array(faces);
        meshes.push({name:pair ? '左'+name : name, positions, indices});
        if (pair) {
            const mirrored = positions.slice(), reversed = indices.slice();
            for (let i=0; i<mirrored.length; i+=3) mirrored[i] *= -1;
            for (let i=0; i<reversed.length; i+=3) {
                reversed[i] = indices[i+1];
                reversed[i+1] = indices[i];
            }
            meshes.push({name:'右'+name,positions:mirrored,indices:reversed});
        }
        verts = [];
        faces = [];
    }
    const circle = (n,phase=0) => Array.from({length:n},(_,i) => phase+2*PI*i/n);
    function join(a,b) {
        for (let i=0;i<a.length;i++) {
            const j = (i+1)%a.length;
            if (a[i]!==null && a[j]!==null && b[i]!==null && b[j]!==null)
                faces.push(a[i],a[j],b[j], a[i],b[j],b[i]);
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
    function tube() {
        let first, last;
        return {
            add(ring) {
                if (last) join(last,ring);
                else first=ring;
                last=ring;
            },
            close() { join(last,first); }
        };
    }
    function sphere(angles,loft,x,y,z,r,start,end,count) {
        for (let i=0;i<=count;i++) {
            const a=mix(start,end,i/count);
            loft.add(oval(angles,x,y,z+r*sin(a),r*cos(a)));
        }
    }
    const torsoAngles=circle(96,-PI/2);
    function trunk() {
        const loft=tube();
        const band=(z,x,y,dy=0)=>loft.add(oval(torsoAngles,0,dy,z,x,y));
        const shoulder=shoulderBall, baseX=shoulderX-shoulder*1.05;
        sphere(torsoAngles,loft,0,0,waistZ,waistBall,-acos(1.35*bore/waistBall),0,15);
        const chestX=min(42*chest,baseX+1.7);
        function skin([z,x,y,offset]) {
            const h=z-shoulderZ;
            loft.add(torsoAngles.map(a=>{
                const u=x*cos(a), v=sin(a);
                const bust=9*chest*bell((abs(u)-17)/13)*bell((h+32)/12);
                const collar=1.1*bell((h+2-abs(u)*.16)/3.1);
                const spine=1.8*bell(u/4)*bell((h+27)/44);
                const depth=v<0 ? y+bust+collar : y-spine;
                return vertex(u,offset+depth*v,z);
            }));
        }
        sections([
            [waistZ+.87,30*waist,22.8*waist,0], [waistZ+6,30.7*waist,23.3*waist,0],
            [waistZ+20,31*waist,24*waist,1], [waistZ+35,36*chest,25*chest,0],
            [shoulderZ-39,chestX-.8,26*chest,-1], [shoulderZ-30,chestX,27.9*chest,0],
            [shoulderZ-23,baseX+.25,27.7*chest,0]
        ],4,skin);
        // Cut two patches out of each chest wall. Join each patch perimeter
        // to its spherical cup and continue through to the shared cavity.
        function shoulders(inside) {
            const rows=[];
            const count=20, k=12;
            for (let j=0;j<=count;j++) {
                const h=(inside ? -14 : -20)+j*(inside?28:40)/count;
                const t=max(0,h/20);
                const x=inside?16:mix(baseX,19,t*t*t);
                const y=inside?11:mix(chest*(25-h*.12),16,t*t*t);
                const row=torsoAngles.map((a,i)=>{
                    if (j>0 && j<count && abs(i%48-24)<k) return null;
                    const u=x*cos(a),v=sin(a);
                    const detail=inside?0:v<0 ? 9*chest*bell((abs(u)-17)/13)*bell((h+32)/12)
                        +1.1*bell((h+2-abs(u)*.16)/3.1) : -1.8*bell(u/4)*bell((h+27)/44);
                    return vertex(u,v*(y+detail),shoulderZ+h);
                });
                rows.push(row);
            }
            for (const row of inside ? rows.slice().reverse() : rows) loft.add(row);
            return [24,72].map(i=>{
                const ring=[];
                for (let u=i-k;u<i+k;u++) ring.push(rows[0][u]);
                for (let j=0;j<count;j++) ring.push(rows[j][i+k]);
                for (let u=i+k;u>i-k;u--) ring.push(rows[count][u]);
                for (let j=count;j>0;j--) ring.push(rows[j][i-k]);
                return ring;
            });
        }
        const exterior=shoulders(false);
        sections([
            [shoulderZ+22,16,15,0], [shoulderZ+26,14.6,14.3,0],
            [shoulderZ+34,12.1,12.3,0], [neckZ-.71*neck,.79*neck,.79*neck,0]
        ],4,skin);
        sphere(torsoAngles,loft,0,0,neckZ,neck,-.64,acos(1.35*bore/neck),20);
        band(neckZ+neck*.58,bore,bore);
        band(shoulderZ+25,bore,bore);
        band(shoulderZ+18,9,8);
        const interior=shoulders(true);
        band(shoulderZ-32,17,13);
        band(waistZ+19,12,10);
        band(waistZ+7,bore,bore);
        band(waistZ-waistBall*.67,bore,bore);
        loft.close();
        for (let i=0;i<2;i++) {
            const sign=1-2*i;
            const dirs=exterior[i].map(id=>{
                const y=verts[id*3+1], z=verts[id*3+2]-shoulderZ, l=hypot(y,z);
                return [y/l,z/l];
            });
            const r=shoulder+gap, mouth=acos(.79*shoulder/r);
            let last=exterior[i];
            function add(next) { join(last,next); last=next; }
            const cap=(x,radius)=>dirs.map(([y,z])=>vertex(sign*x,y*radius,shoulderZ+z*radius));
            const lip=r*sin(mouth);
            for (let j=1;j<=6;j++) {
                const t=j/6;
                add(dirs.map(([dy,dz],k)=>{
                    const id=exterior[i][k]*3;
                    const y=mix(verts[id+1],dy*(lip+1.8),t), z=mix(verts[id+2]-shoulderZ,dz*(lip+1.8),t);
                    const f=max(0,z/20);
                    const rx=mix(baseX,19,f*f*f), ry=mix(chest*(25-z*.12),16,f*f*f);
                    const detail=y<0 ? 9*chest*bell((abs(verts[id])-17)/13)*bell((z+32)/12)
                        +1.1*bell((z+2-abs(verts[id])*.16)/3.1) : 0;
                    const base=rx*sqrt(max(.02,1-(y/(ry+detail))**2));
                    const x=mix(base,shoulderX-.83*shoulder,t*t*(3-2*t));
                    return vertex(sign*x,y,shoulderZ+z);
                }));
            }
            for (let j=0;j<=10;j++) {
                const a=mix(mouth,asin(1.35*bore/r),j/10);
                add(cap(shoulderX-r*cos(a),r*sin(a)));
            }
            add(cap(20,bore));
            join(last,interior[i]);
        }
        finish('上身');
    }
    function pelvis() {
        const loft=tube();
        const half=torsoAngles.length/2;
        // Bisect the lower rim with one shared seam. Each resulting loop
        // runs around one hip, both outside and inside the Y-shaped shell.
        function split(inner) {
            const z=hipZ+(inner?24:27);
            const y=inner?15:31*hips, x=inner?hipX+10:45*hips;
            const ring=torsoAngles.map(a=>vertex(x*cos(a),y*sin(a),z));
            loft.add(ring);
            const bridge=[];
            for (let i=1;i<24;i++) {
                const t=i/24;
                bridge.push(vertex(0,y*(1-2*t),z-(inner?0:14)*sin(PI*t)));
            }
            return [ring.slice(0,half+1).concat(bridge),ring.slice(half).concat(ring[0],bridge.reverse())];
        }
        const outer=split(false);
        sections([[hipZ+31,43.9*hips,30*hips,0], [hipZ+39,39*hips,27*hips,-.5],
                  [waistZ-7,31.8*waist,24*waist,0], [waistZ-.87,30*waist,22.8*waist,0]],4,
            ([z,x,y,dy])=>loft.add(torsoAngles.map(t=>{
                const u=x*cos(t), v=sin(t);
                const dimple=1.3*bell(u/2.8)*bell((z-waistZ+10)/2.8);
                return vertex(u,dy+y*v+(v<0?dimple:0),z);
            })));
        const socket=waistBall+gap;
        sphere(torsoAngles,loft,0,0,waistZ,socket,-.03,-acos(1.35*bore/socket),15);
        loft.add(oval(torsoAngles,0,0,hipZ+29,bore));
        const inner=split(true);
        for (let i=0;i<2;i++) {
            const x=hipX*(1-2*i), r=hipBall+gap;
            const angles=outer[i].map(id=>Math.atan2(verts[3*id+1],verts[3*id]-x));
            const leg=tube();
            leg.add(inner[i]);
            const side=1-2*i;
            const rim=angles.map(a=>.2+.38*max(0,side*cos(a))+.11*max(0,-sin(a)));
            for (let j=0;j<=15;j++) {
                leg.add(angles.map((a,k)=>{
                    const phi=mix(acos(1.35*bore/r),rim[k],j/15);
                    return vertex(x+r*cos(phi)*cos(a),r*cos(phi)*sin(a),hipZ+r*sin(phi));
                }));
            }
            for (let j=0;j<8;j++) {
                const t=j/8;
                leg.add(angles.map((a,k)=>{
                    const id=3*outer[i][k], h=sin(t*PI);
                    const lip=min(hipX-.5,r*cos(rim[k])+1.95);
                    const u=mix(x+lip*cos(a),verts[id],t)+side*2.3*h*max(0,side*cos(a));
                    const v=mix(lip*sin(a),verts[id+1],t);
                    return vertex(u,v+sin(a)*h*(sin(a)>0?5:1),mix(hipZ+r*sin(rim[k]),verts[id+2],t));
                }));
            }
            leg.add(outer[i]);
        }
        finish('下身');
    }
    const angles=circle(56);
    const ankle=[hipX+6,0,ankleZ,10*w], knee=[hipX+2,-3,kneeZ,13.5*w], hip=[hipX,0,hipZ,hipBall];
    // Keep long arms outside the hip cups, even at the narrowest shoulders.
    const elbowX=max(shoulderX+12,46.5*hips+9.8*w+5.4);
    const wrist=[shoulderX+21,-6,wristZ,7.8*w], elbow=[elbowX,4,elbowZ,9.8*w];
    const shoulder=[shoulderX,0,shoulderZ,shoulderBall];
    // Tilt the shoulder's polar cap through 90° so the upper arm's channel
    // turns towards the chest. The outer surface stays spherical throughout.
    function shoulderEnd(loft) {
        const [x,y,z,r]=shoulder;
        function tilted(dx,dz,radius,tilt) {
            loft.add(angles.map(a=>vertex(x+dx+radius*cos(a)*cos(tilt),y+radius*sin(a),z+dz+radius*cos(a)*sin(tilt))));
        }
        for (let i=0;i<=28;i++) {
            const angle=mix(-.72,acos(1.22*bore/r),i/28), tilt=PI*.5*i/28;
            tilted(-r*sin(angle)*sin(tilt),r*sin(angle)*cos(tilt),r*cos(angle),tilt);
        }
        for (let i=10;i>=0;i--) {
            const tilt=PI*.5*i/10;
            tilted(.5*r*(cos(tilt)-1),.5*r*(sin(tilt)-1),bore,tilt);
        }
    }
    function shaft(name,lower,upper,profile) {
        const [x,y,z,r]=lower, [u,v,h,R]=upper;
        const loft=tube(), socket=r+gap;
        const bottom=z+.18*socket, top=h-(upper===shoulder ? .78 : .48)*R;
        const edge=socket+1.65;
        const skin=[[0,edge-.7,edge-.7,0,0],[.025,edge,edge,0,0],
            ...profile.map(([t,a,b,dx,dy])=>[t,w*a,w*b,dx,dy]),
            [1,(upper===shoulder ? .74 : .94)*R,(upper===shoulder ? .74 : .94)*R,0,0]];
        sections(skin,4,([t,a,b,dx,dy])=>{
            const center=mix(x,u,t)+dx;
            const width=upper===hip ? min(a,center-1.25) : a;
            loft.add(oval(angles,center,mix(y,v,t)+dy,mix(bottom,top,t),width,b));
        });
        if (upper===shoulder) shoulderEnd(loft);
        else {
            sphere(angles,loft,u,v,h,R,-.37,acos(1.35*bore/R),19);
            loft.add(oval(angles,u,v,h+.45*R,bore));
        }
        loft.add(oval(angles,u,v,h-R,bore));
        loft.add(oval(angles,x,y,z+socket*1.28,bore));
        sphere(angles,loft,x,y,z,socket,acos(1.35*bore/socket),.18,13);
        loft.close();
        finish(name,true);
    }
    function terminal(name,anchor,shape) {
        const [x,y,z,r]=anchor;
        const loft=tube();
        const exitX=anchor===wrist ? x-4 : x;
        let floorAngles;
        const floor=shape({add(ring) {
            if (!floorAngles) floorAngles=ring.map(i => Math.atan2(verts[3*i+1]-y,verts[3*i]-exitX));
            loft.add(ring);
        }},x,y,z,r);
        sphere(angles,loft,x,y,z,r,-.47,acos(1.35*bore/r),17);
        loft.add(oval(angles,x,y,z+.35*r,bore));
        if (anchor===wrist) {
            loft.add(oval(angles,x+1,y,floor+30,bore));
            loft.add(oval(angles,x,y,floor+20,bore));
            loft.add(oval(angles,x-2.8,y,floor+8,bore));
        }
        loft.add(oval(angles,exitX,y,floor+6,bore));
        for (let j=0;j<=5;j++) {
            loft.add(angles.map((a,i)=>{
                const b=floorAngles[i];
                const theta=a+j/5*Math.atan2(sin(b-a),cos(b-a));
                const d=bore*(1.07+.04*j);
                return vertex(exitX+d*cos(theta),y+d*sin(theta),floor+.8*(5-j));
            }));
        }
        loft.close();
        finish(name,true);
    }
    trunk();
    pelvis();
    shaft('上臂',elbow,shoulder,[
        [.115,10.4,11,-.3,.6], [.32,11,11.7,.6,-.6], [.55,12.5,13.8,1.6,-1.5],
        [.76,11.9,12.5,2,0], [.89,12.8,12.7,1,.2], [.97,11.6,11.5,.1,0]
    ]);
    shaft('前臂',wrist,elbow,[
        [.12,8,8.2,0,0], [.28,8.1,8.9,-.4,-1], [.52,10.2,11.2,0,-1.6],
        [.7,11.4,12.1,.8,-1.1], [.87,10.5,11,1,0], [.96,9.1,9.7,.3,0]
    ]);
    terminal('手',wrist,(loft,x,y,z,r)=>{
        const bottom=z-55;
        const tip=max(4.4,1.27*bore+1.1);
        sections([[0,tip,7,-4],[2,tip+.55,8,-3.9],[9,6.4,9.5,-2.35],[22,6.9,11,.3],
            [31,7.1,11.6,1.2],[39,6.9,10.5,.7],[44,6.6,8.9,0],[55-r*.62,r*.85,r*.85,0]],4,
            ([t,a,b,dx])=>loft.add(angles.map(alpha=>{
                const s=sin(alpha), c=cos(alpha);
                const thumb=4.1*bell((t-26)/7)*bell((s+.82)/.27)*max(0,-c);
                const groove=.4*bell((t-10)/11)*cos(PI*4*s);
                const tilt=-.48*bell((t-13)/24), u=(a+groove)*c-thumb, v=b*s-1.55*thumb;
                return vertex(x+dx+u*cos(tilt)-v*sin(tilt),y+v*cos(tilt)+u*sin(tilt),bottom+t);
            })));
        return bottom;
    });
    shaft('大腿',knee,hip,[
        [.105,14.3,15,.1,1.5], [.27,15.3,17,1.1,1], [.52,18.4,21,1.5,-1.2],
        [.74,20.4,22,1.2,-.8], [.89,19.9,21.5,.4,0], [.965,18.3,19.4,.1,0]
    ]);
    shaft('小腿',ankle,knee,[
        [.1,9.7,10.8,0,1], [.25,9.8,11.4,-.3,1.9], [.48,13.4,14.8,.4,3.6],
        [.68,16.4,17.8,1.3,4.5], [.8,15.7,16.1,.8,2.4], [.93,12.8,13,.2,.4]
    ]);
    terminal('脚',ankle,(loft,x,y,z,r)=>{
        sections([[0,10,14,-52],[1.5,11.4,15,-55],[5,12,15.2,-56],[9,12.3,15,-51],
            [13,11.8,14,-34],[16,11.3,12,-22],[z-.66*r,r*.87,r*.89,-r*.89]],4,
            ([h,rx,back,front])=>loft.add(angles.map(a=>{
                const v=mix(front,back,(1+sin(a))*.5);
                const toe=bell((v+40)/14), arch=bell((v+18)/10);
                return vertex(x+rx*cos(a)*(1+.48*toe-.18*arch)-1.8*toe,v,h);
            })));
        return 0;
    });
    return meshes;
}
</script>
<script id="bjd-viewer">
// Orthographic preview only. Camera transforms and exploded offsets never change the print meshes.
function createViewer(canvas) {
    let meshes = [], selected = -1, spread = 0;
    let yaw = 0, pitch = 0, panX = 0, panY = 0, magnification = 1;
    let span, fitted, drag, frame, geometryChanged, refine;
    const gl = canvas.getContext('webgl2', {antialias: false});
    let draw = gl ? webGLRenderer() : softwareRenderer();
    const clamp = (x, min, max) => Math.max(min, Math.min(max, x));

    function mesh({positions: p, indices}) {
        const lo = [Infinity, Infinity, Infinity], hi = [-Infinity, -Infinity, -Infinity];
        for (let i = 0; i < p.length; ++i) {
            const k = i % 3;
            lo[k] = Math.min(lo[k], p[i]);
            hi[k] = Math.max(hi[k], p[i]);
        }
        return {p, indices, lo, hi, center: lo.map((v, k) => (v + hi[k]) / 2)};
    }

    function normals({p, indices, center, hi}) {
        // Area weighted normals. Inner surfaces receive less sky light through the openings.
        const n = new Float32Array(p.length / 3 * 4);
        for (let i = 0; i < indices.length; i += 3) {
            const a = indices[i] * 3, b = indices[i+1] * 3, c = indices[i+2] * 3;
            const x = p[b]-p[a], y = p[b+1]-p[a+1], z = p[b+2]-p[a+2];
            const u = p[c]-p[a], v = p[c+1]-p[a+1], w = p[c+2]-p[a+2];
            const nx = y*w-z*v, ny = z*u-x*w, nz = x*v-y*u;
            for (let j = i; j < i+3; ++j) {
                const k = indices[j] * 4;
                n[k] += nx; n[k+1] += ny; n[k+2] += nz;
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
            n[j+3] = 1 - 0.83 * clamp(-1.5 * facing, 0, 1);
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
            if (meshes.length === 2) {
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
        const origin = a.map((v,k) => (v+b[k])/2);
        span = b.map((v,k) => v-a[k]);
        for (const m of meshes) m.offset = m.shift.map((v,k) => v-origin[k]);
    }

    function fit() {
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

    function requestDraw() {
        if (!frame) frame = requestAnimationFrame(render);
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
        }
        if (geometryChanged) for (const m of meshes) m.normal = normals(m);
        // Leave space for the overlaid toolbar and dimensions on short windows.
        const available = Math.max(height*0.6, Math.min(height*0.84, height-122*dpr));
        const scale = magnification * Math.min(width*0.84/fitted[0], available/fitted[1]);
        draw(width, height, rotation(), scale, panX*dpr, panY*dpr);
        geometryChanged = false;
    }

    function view(direction) {
        yaw = direction === 'side' ? Math.PI/2 : direction === 'back' ? Math.PI : direction === 'iso' ? 0.68 : 0;
        pitch = direction === 'iso' ? 0.25 : 0;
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
            uniform bool selected;
            out vec4 info;
            void main(){
                info = vec4(normalize(surface.xyz)*0.5+0.5, surface.w*0.48 + (selected ? 0.52 : 0.));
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
            out vec4 color;
            void main(){
                vec4 g = texelFetch(info,ivec2(gl_FragCoord.xy),0);
                if(g.a == 0.) discard;
                vec3 n = normalize(g.rgb*2.-1.);
                bool selected = g.a > 0.5;
                float ambient = (g.a-(selected ? 0.52 : 0.))/0.48;
                // Bilinear taps smooth the shadow estimate without filtering the original normals.
                vec2 pixel = 1./vec2(textureSize(shade,0));
                vec2 uv = gl_FragCoord.xy*pixel;
                for(int i=0;i<4;++i){
                    vec2 tap = vec2(i<2 ? -.8 : .8, i%2==0 ? -.8 : .8);
                    ambient -= .25*texture(shade,uv+tap*pixel).r;
                }
                vec3 key = normalize(vec3(-.55,.74,.58));
                float diffuse = clamp(.15+.68*max(0.,dot(n,key)*.74+.26)+.22*n.z+.10*n.y,0.,1.);
                vec3 dark = selected ? vec3(.06,.22,.26) : vec3(.43,.34,.35);
                vec3 bright = selected ? vec3(.36,.90,.83) : vec3(1.,.94,.88);
                vec3 body = mix(dark,bright,diffuse);
                float rim = max(0.,dot(n,normalize(vec3(.9,.25,-.42))));
                body += vec3(.15,.205,.24)*rim*rim + vec3(.095,.11,.13)*pow(max(0.,1.-n.z),3.);
                float gloss = max(0.,dot(n,normalize(key+vec3(0.,0.,1.))));
                body += .068*pow(gloss,23.);
                color = vec4(mix(vec3(.08,.05,.06),body, max(0.,ambient)),1.);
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
        return (width,height,r,scale,x,y) => {
            if (gl.isContextLost()) return;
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
                gl.uniform1i(loc(geometry,'selected'),i === selected ? 1 : 0);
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
            gl.bindFramebuffer(gl.FRAMEBUFFER,null);
            gl.clear(gl.COLOR_BUFFER_BIT);
            gl.useProgram(light);
            gl.uniform1i(loc(light,'info'),1);
            gl.uniform1i(loc(light,'shade'),2);
            gl.drawArrays(gl.TRIANGLES,0,3);
        };
    }

    // Embedded WebViews can disable GPU contexts. Use the same triangles and camera with a CPU depth buffer.
    function softwareRenderer() {
        const ctx = canvas.getContext('2d');
        return (w,h,r,scale,x,y) => {
            const frame = ctx.createImageData(w,h);
            const depth = new Float32Array(w*h).fill(-Infinity);
            meshes.forEach(({p, offset, normal, indices}, index) => {
                const v = new Float32Array(normal.length);
                const accent = index === selected;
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
                            frame.data[k*4] = (accent ? 94 : 255)*lum;
                            frame.data[k*4+1] = (accent ? 225 : 238)*lum;
                            frame.data[k*4+2] = (accent ? 210 : 224)*lum;
                            frame.data[k*4+3] = 255;
                        }
                    }
                }
            });
            ctx.putImageData(frame,0,0);
        };
    }

    canvas.addEventListener('webglcontextlost', event => event.preventDefault());
    canvas.addEventListener('webglcontextrestored', () => {
        draw = webGLRenderer();
        geometryChanged = true;
        requestDraw();
    });
    return {
        setModel(parts,resetView) {
            meshes = parts.map(mesh);
            geometryChanged = true;
            if (resetView) { spread = 0; selected = -1; }
            layout();
            if (resetView || !fitted) view('fit');
            else preview();
        },
        view, zoom,
        explode(amount) { spread = amount; layout(); fit(); preview(); },
        highlight(index) { selected = index; requestDraw(); }
    };
}
</script>
<script id="bjd-page">
const el=id=>document.getElementById(id);
const viewer=createViewer(el('preview'));
const settings={head:defaults('head'),body:defaults('body')};
const selectedGroup={head:0,body:0};
const partNames={head:'头部',body:'身体'};
let mode='head', parts, pending=0, busy=false, receiptTimer;

function mark(container,attr,value) {
    for (const button of el(container).children)
        button.setAttribute('aria-pressed',button.dataset[attr]===String(value));
}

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

function rebuild(reset=false) {
    cancelAnimationFrame(pending);
    pending=0;
    const p=settings[mode];
    parts=mode==='head' ? makeHead(p) : makeBody(p);
    viewer.setModel(parts,reset);
    if (reset) {
        mark('views','view','front');
        el('explode').setAttribute('aria-pressed','false');
        el('output').replaceChildren(new Option('全部零件（'+parts.length+' 件）','-1'));
        parts.forEach((part,i)=>el('output').add(new Option(part.name,String(i))));
    }
    updateDimensions();
}

function updateDimensions() {
    const p=settings[mode];
    const index=Number(el('output').value);
    const name=index===-1 ? partNames[mode]+' · '+parts.length+' 件' : parts[index].name;
    el('title').textContent='1/'+Math.round(1/p.scale)+'  '+name;
    el('measure').textContent='宽 × 深 × 高　'+dimensions(index===-1 ? parts : [parts[index]])+' mm';
    const {head,body}=settings;
    const match=head.scale===body.scale;
    el('compat').classList.toggle('warning',!match);
    el('compat').textContent='颈窝 Ø'+(72*head.scale+2*head.clearance).toFixed(1)
        +' / 颈球 Ø'+(72*body.scale).toFixed(1)+' mm　'+(match ? '头身同分' : '组装时请选择相同分数');
}

function edit(group) {
    const p=settings[mode], presets=el('presets'), fields=el('fields');
    function showShape() {
        for (const button of presets.children) {
            const same=group.shapes[button.textContent].every((value,i)=>p[group.fields[i][0]]===value);
            button.setAttribute('aria-pressed',String(same));
        }
    }
    presets.replaceChildren();
    presets.hidden=!group.shapes;
    if (group.shapes) {
        for (const [name,values] of Object.entries(group.shapes)) {
            const button=document.createElement('button');
            button.textContent=name;
            button.onclick=()=>{
                values.forEach((value,i)=>p[group.fields[i][0]]=value);
                edit(group);
                rebuild();
            };
            presets.append(button);
        }
    }
    fields.replaceChildren();
    for (const [key,label,min,max,initial,unit='%',step=1] of group.fields) {
        const row=document.createElement('div');
        row.className='param';
        row.innerHTML='<label></label><input type="range"><span class="amount"><input type="number"></span>';
        const [slider,number]=row.querySelectorAll('input');
        slider.id=key;
        const title=row.querySelector('label');
        title.textContent=label;
        title.htmlFor=key;
        number.setAttribute('aria-label',label+'数值');
        number.parentElement.append(unit);
        for (const input of [slider,number]) Object.assign(input,{min,max,step});
        function fill() {
            number.value=slider.value;
            slider.style.setProperty('--value',(slider.valueAsNumber-min)/(max-min)*100+'%');
        }
        function change() {
            p[key]=slider.valueAsNumber;
            fill();
            showShape();
            if (!pending) pending=requestAnimationFrame(()=>rebuild());
        }
        slider.value=p[key];
        fill();
        slider.oninput=change;
        slider.ondblclick=()=>{ slider.value=initial; change(); };
        number.onchange=()=>{
            if (!number.value) return fill();
            slider.value=number.value;
            change();
        };
        number.onkeydown=e=>{ if (e.key==='Enter') number.blur(); };
        fields.append(row);
    }
    showShape();
    el('hint').textContent=group.hint;
}

function openGroup(index) {
    selectedGroup[mode]=index;
    mark('groups','group',index);
    edit(groups[mode][index]);
}

function loadMode(next) {
    mode=next;
    mark('modes','mode',mode);
    mark('sizes','size',Math.round(1/settings[mode].scale));
    el('partTitle').textContent=partNames[mode]+'参数';
    el('groups').replaceChildren();
    groups[mode].forEach((group,i)=>{
        const button=document.createElement('button');
        button.textContent=group.name;
        button.dataset.group=i;
        button.onclick=()=>openGroup(i);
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
    rebuild(true);
};
el('reset').onclick=()=>{ settings[mode]=defaults(mode); loadMode(mode); };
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
    viewer.highlight(Number(el('output').value));
    updateDimensions();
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
    if (pending) rebuild();
    const idx=Number(el('output').value);
    const chosen=idx<0 ? parts : [parts[idx]];
    setBusy(true);
    notify(cmd==='save' ? '正在保存分件…' : '正在保存并导入当前盘…');
    // The WebView bridge can silently drop a message if its native handler
    // never connects. Time out delivery only, not a long-running import.
    receiptTimer=setTimeout(()=>{
        setBusy(false);
        notify('未收到 Orca 的确认','请先检查文件和盘面，再重新打开插件。',true);
    },10000);
    try {
        window.orca.postMessage({cmd,parts:chosen.map(({name,positions,indices})=>
            ({name,positions:encode(positions),indices:encode(indices)}))});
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
    notify(reply.cmd==='import' ? '已导入 '+reply.imported+' 件，'+saved : saved,reply.folder);
});
loadMode('head');
</script>
</body>
</html>"""
