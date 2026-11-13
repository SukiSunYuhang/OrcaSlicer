# -*- coding: utf-8 -*-
# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "切片观察台"
# description = "真实 13 阶段检查点与可交互 G-code 轨迹。"
# author = "Snapmaker"
# version = "2.2.0"
# ///

import base64
import json
from pathlib import Path
import shutil
import threading
import tempfile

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
_lock = threading.RLock()
_state = {"run_id": 0, "status": "idle", "records": [], "gcode_bytes": 0, "gcode_revision": 0, "error": "", "preview_error": ""}
_gcode = None


def _name(value):
    return str(getattr(value, "name", value))


def _begin():
    global _gcode
    with _lock:
        if _gcode is not None:
            _gcode.unlink(missing_ok=True)
        _gcode = None
        _state.update(run_id=_state["run_id"] + 1, status="running", records=[], gcode_bytes=0, gcode_revision=0, error="", preview_error="")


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
            record = {"key": key, "object_id": object_id, "previous": previous, "snapshot": measured}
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
            _begin()
    elif code == "Error" and key in ("SliceGeometryFinished", "GCodeExportFinished", "SlicingJobComplete"):
        with _lock:
            _state.update(status="error", error=ctx.msg or "宿主切片失败，请查看宿主错误提示", gcode_bytes=0)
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
            _record(ctx)
        except Exception as exc:
            with _lock:
                message = "仅插件预览不可用，原生切片继续：" + str(exc)
                _state.update(preview_error=message, gcode_bytes=0)
                if len(_state["records"]) < 4096:
                    _state["records"].append({"key": _name(ctx.step), "object_id": None,
                                              "previous": None, "snapshot": None, "preview_error": message})
            return orca.ExecutionResult.success(message)
        return orca.ExecutionResult.success("")

    def on_lifecycle_event(self, event, ctx):
        _lifecycle(event, ctx)


class WatchPage(orca.pages.PagesPluginCapabilityBase):
    def get_name(self):
        return "流水线"

    def get_ui(self):
        return HTML

    def on_lifecycle_event(self, event, ctx):
        _lifecycle(event, ctx)

    def on_message(self, data):
        cmd = data.get("cmd") if isinstance(data, dict) else None
        try:
            if cmd in ("status", "ready"):
                objects = int(orca.host.model().object_count())
                with _lock:
                    reply = {**_state, "records": list(_state["records"]), "stages": STEPS, "objects": objects,
                             "import_state": getattr(orca.host, "import_status", lambda: {"id": 0, "status": "idle"})()}
                self.post_message({"ok": True, "cmd": "status", **reply})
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
                if cmd == "import":
                    operation = orca.host.import_model()
                    self.post_message({"ok": True, "cmd": cmd, "operation": operation})
                    return
                elif cmd == "cube":
                    orca.host.add_cube(20)
                else:
                    if not orca.host.model().object_count():
                        raise ValueError("请先导入模型或加入方块")
                    orca.host.reslice()
                self.post_message({"ok": True, "cmd": cmd})
            else:
                raise ValueError("未知的页面命令")
        except Exception as exc:
            self.post_message({"ok": False, "cmd": cmd, "error": str(exc),
                               **({key: data.get(key) for key in ("run_id", "revision", "offset")}
                                  if cmd == "gcode_chunk" else {})})


@orca.plugin
class Pack(orca.base):
    def register_capabilities(self):
        orca.register_capability(WatchPipeline)
        orca.register_capability(WatchPage)


HTML = r'''<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<style>
*{box-sizing:border-box}body{margin:0;background:#f4f7fa;color:#253346;font:14px/1.7 -apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif}header{background:#fff;border-bottom:1px solid #dbe3ec;padding:16px 24px;display:flex;align-items:center;gap:20px;flex-wrap:wrap}h1{font-size:20px;margin:0}small,.muted{color:#64758b}button{background:#fff;border:1px solid #cbd6e2;color:#253346;border-radius:7px;padding:7px 13px;font:inherit;cursor:pointer}button.primary{background:#087f8c;color:white;border-color:#087f8c}button:disabled{opacity:.5;cursor:default}button[aria-pressed="true"]{background:#e7f7f5;border-color:#087f8c;color:#087f8c}main{display:grid;grid-template-columns:290px minmax(0,1fr);gap:18px;padding:20px;max-width:1800px;margin:auto}.panel{background:white;border:1px solid #dbe3ec;border-radius:12px;overflow:hidden}.panel-title{padding:12px 16px;border-bottom:1px solid #e8edf3;font-weight:600}#stages{padding:10px}button.stage{font-size:13px;line-height:1.25;width:100%;display:flex;gap:9px;align-items:center;padding:3px 8px;border-color:transparent;margin:1px 0;text-align:left}button.stage.active{background:#ecf8f7;border-color:#acd8d5}.dot{width:23px;height:23px;flex:none;border-radius:50%;background:#eaf0f6;color:#64758b;text-align:center;font-size:12px}.done .dot{background:#087f8c;color:#fff}.stage .key{font-size:9px;line-height:1.2;color:#6a7a8c;display:block;overflow-wrap:anywhere}.stage .times{margin-left:auto;color:#087f8c;font-size:11px}.right{min-width:0}#viewer{height:360px;min-height:260px;background:#111d2c;position:relative;border-radius:12px 12px 0 0;overflow:hidden}canvas{display:block;width:100%;height:100%;touch-action:none}#placeholder{position:absolute;inset:0;display:flex;justify-content:center;align-items:center;text-align:center;color:#a7b9ce;pointer-events:none;padding:20px}#status{color:#42637d;margin-left:auto}#error{color:#b42318;background:#fff0ed;padding:10px 20px;display:none;white-space:pre-wrap}.controls{padding:12px 16px;display:flex;gap:10px;align-items:center;flex-wrap:wrap}input[type=range]{min-width:100px;flex:1;accent-color:#087f8c}#details{padding:15px 18px;min-height:150px}#details h2{font-size:17px;margin:0 0 8px}.stats{display:grid;grid-template-columns:1fr 1fr;gap:12px}.stats table{width:100%;border-collapse:collapse;font-size:13px}.stats td{border-bottom:1px solid #edf1f5;padding:4px}code{font-family:ui-monospace,SFMono-Regular,monospace;overflow-wrap:anywhere}.badge{color:#087f8c;background:#e7f7f5;padding:3px 9px;border-radius:20px}.hint{padding:10px 16px;color:#64758b;border-top:1px solid #e8edf3;font-size:12px}#metrics{color:#b6c7da;position:absolute;left:15px;top:10px;font-size:12px;pointer-events:none}.label{font-size:12px;color:#64758b}#tools{font-size:12px;color:#597089}@media(max-width:850px){main{grid-template-columns:1fr;padding:10px}#stages{display:grid;grid-template-columns:repeat(3,1fr)}#viewer{height:360px}button.stage{font-size:12px}.stage .key{display:none}header{padding:12px}#status{margin-left:0}}@media(max-width:500px){#stages{grid-template-columns:repeat(2,1fr)}.stats{grid-template-columns:1fr}}
</style></head><body>
<header><div><h1>切片观察台 <small>Pipeline · 2.2.0</small></h1><small>原生切片 · 13 个检查点 · 真实 G-code</small></div><button id="import">导入模型</button><button id="cube">加入 20 mm 方块</button><button id="slice" class="primary">切片当前盘</button><span class="badge" id="objects">— 个对象</span><span id="status">正在连接宿主…</span></header>
<div id="error" role="alert"></div><main>
<aside class="panel"><div class="panel-title">切片流程 <span id="arrived" class="muted">0 / 13</span></div><div id="stages"></div><div class="hint">对象阶段：每对象一次；整盘阶段：每盘一次。这里不是逐层回调。</div></aside>
<div class="right"><section class="panel"><div id="viewer"><canvas id="canvas" aria-label="G-code 三维轨迹"></canvas><div id="placeholder">导入或加入一个模型，再点击“切片当前盘”<br>完成后在这里交互查看真实轨迹</div><div id="metrics"></div></div>
<div class="controls"><button id="play" disabled>播放</button><input id="seek" type="range" min="0" max="1000" value="1000" aria-label="播放进度"><span id="progress" class="label">—</span><button id="fit">适应视图</button><label><input id="travel" type="checkbox">空驶</label></div>
<div class="controls"><span>显示模式</span><button id="allLayers" aria-pressed="true">所有层</button><button id="singleLayer" aria-pressed="false">单层</button><span>选择层</span><input id="layer" type="range" min="0" max="0" value="0" aria-label="选择层" disabled><span id="layerText">—</span><button id="top" disabled>俯视</button><span id="tools"></span></div>
<div class="hint">左键拖动旋转 · 右键 / Shift 拖动平移 · 滚轮缩放。完整 G-code 路径中心线，不抽样；播放按轨迹段推进，不代表真实打印时间。</div></section>
<section class="panel" style="margin-top:16px"><div id="details">选择左侧检查点，查看阶段完成时的统计快照。</div></section></div></main>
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
const Viewer=window.PipelineViewer;
let viewer=null;try{viewer=new Viewer($('canvas'));}catch(e){$('placeholder').textContent=e.message;}
let viewMode='all';
let state=null,selected='posSlice',loaded='',loading=null,pendingRun=null,playing=false,lastFrame=0,responded=Date.now(),lastImport='',importMessage='',pendingLabel='';
function error(text){$('error').textContent=text||'';$('error').style.display=text?'block':'none';}
function post(data){if(!window.orca){error('页面尚未连接宿主');return false;}window.orca.postMessage(data);return true;}
function stop(){playing=false;$('play').textContent='播放';}
function clearResult(){stop();$('play').disabled=true;$('top').disabled=true;$('layer').disabled=true;loaded='';loading=null;if(viewer)viewer.clear();$('metrics').textContent='';$('tools').textContent='';$('progress').textContent='—';$('layerText').textContent='—';$('placeholder').style.display='flex';$('placeholder').textContent='等待本次切片生成 G-code…';}
const notes={posContouring:'插件扩展检查点；本分支没有原生 Z 轮廓算法。',psWipeTower:'整盘阶段；当前绑定没有提供擦料塔的独立统计。',psSkirtBrim:'整盘阶段；当前绑定没有提供裙边和 Brim 的独立统计。',posDetectOverhangsForLift:'检查点已到达；当前绑定没有提供悬空抬升数据。',posEstimateCurledExtrusions:'检查点已到达；当前绑定没有提供卷曲估计的独立统计。',posSimplifyPath:'墙、填充、支撑的原生简化全部完成后通知。'};
function textNode(tag,text){const node=document.createElement(tag);node.textContent=text;return node;}
function details(){let node=$('details');node.replaceChildren();if(!state)return;let records=state.records.filter(r=>r.key===selected),stage=state.stages.find(s=>s[0]===selected);node.append(textNode('h2',stage?stage[1]:selected),textNode('code',selected));if(!records.length){node.append(textNode('p','本次尚未收到这个检查点。'));return;}let r=records.at(-1);node.append(textNode('p','本次 '+records.length+' 次'+(selected.startsWith('pos')?'对象阶段':'整盘阶段')+'回调 · '+(r.object_id===null?'整盘 / G-code':'对象 '+r.object_id)));node.append(textNode('small','这是整个阶段完成后的检查点，不是逐层调用。'));
 let columns=document.createElement('div');columns.className='stats';for(const [label,data] of [['上一个对象检查点',r.previous],['当前检查点',r.snapshot]]){let box=document.createElement('div');box.append(textNode('strong',label));if(data){let table=document.createElement('table');for(const [k,v] of Object.entries(data)){let tr=document.createElement('tr');tr.append(textNode('td',k),textNode('td',v));table.append(tr);}box.append(table);}else box.append(textNode('p','未提供'));columns.append(box);}node.append(columns);node.append(textNode('small',notes[selected]||'统计为阶段完成时快照，非函数逐项入参。'));if(r.gcode_bytes)node.append(textNode('p','已捕获 '+r.gcode_bytes.toLocaleString()+' 字节真实 G-code · '+r.host));
}
function renderStatus(data){let oldRun=state?.run_id,oldRevision=state?.gcode_revision;state=data;responded=Date.now();$('objects').textContent=data.objects+' 个对象';
 if(oldRun!==undefined&&oldRun!==data.run_id){clearResult();pendingRun=null;importMessage='';error('');}else if(oldRevision!==undefined&&oldRevision!==data.gcode_revision){clearResult();}
 let labels={idle:'等待切片',running:'正在原生切片',captured:'G-code 已捕获，等待宿主完成',complete:'本次切片完成',error:'本次切片失败',cancelled:'本次切片已取消'};$('status').textContent='任务 '+data.run_id+' · '+(labels[data.status]||data.status);
 const imp=data.import_state||{id:0,status:'idle'}, importKey=imp.id+':'+imp.status;
 if(importKey!==lastImport){lastImport=importKey;if(imp.status==='complete'){pendingRun=data.run_id;pendingLabel='模型已导入，请点击切片当前盘';clearResult();importMessage='';error('');}else if(imp.status==='cancelled'){importMessage='已取消导入，现有模型不变';}else if(imp.status==='error'){importMessage='模型导入失败';error(imp.error||importMessage);}else if(['open','queued'].includes(imp.status)){importMessage='正在选择或导入模型…';}}
 let busy=['running','captured'].includes(data.status)||['open','queued'].includes(imp.status);for(const id of ['slice','cube','import'])$(id).disabled=busy;
 if(data.status==='error'||data.status==='cancelled'){if(loaded||loading)clearResult();error(data.error||labels[data.status]);pendingRun=null;}
 if(data.status==='complete'&&data.preview_error){if(loaded||loading)clearResult();error(data.preview_error);$('placeholder').textContent='原生切片完成，插件预览不可用';}
 if(pendingRun===data.run_id){state={...data,records:[]};$('status').textContent=pendingLabel||'等待新的切片任务，请检查宿主提示';}const visible=state.records;const seen=new Set(visible.map(r=>r.key));$('arrived').textContent=seen.size+' / 13';$('stages').replaceChildren();
 data.stages.forEach(([key,label],i)=>{let count=visible.filter(r=>r.key===key).length,b=document.createElement('button');b.className='stage'+(count?' done':'')+(selected===key?' active':'');let dotNode=textNode('span',count?'✓':String(i+1));dotNode.className='dot';let name=document.createElement('span');name.append(textNode('span',label));let code=textNode('span',key);code.className='key';name.append(code);let times=textNode('span',count?count+' 次':'');times.className='times';b.append(dotNode,name,times);b.onclick=()=>{selected=key;renderStatus(state)};$('stages').append(b);});details();if(importMessage&&!['running','captured'].includes(data.status))$('status').textContent=importMessage;
 let identity=data.run_id+':'+data.gcode_revision+':'+data.gcode_bytes;
 if(data.status==='complete'&&data.gcode_bytes&&loaded!==identity&&!loading&&pendingRun!==data.run_id){if(!viewer){loaded=identity;error('当前 WebView 不支持 WebGL，仍可查看阶段记录');return;}viewer.begin();loading={run:data.run_id,revision:data.gcode_revision,identity,offset:0,decoder:new TextDecoder(),parser:createGcodeParser(1000000,{onSegment:segment=>viewer.append(segment)})};post({cmd:'gcode_chunk',run_id:data.run_id,revision:data.gcode_revision,offset:0});}
}
function chunk(data){if(!loading||data.run_id!==loading.run||data.revision!==loading.revision||data.offset!==loading.offset)return;let raw=atob(data.data),bytes=Uint8Array.from(raw,c=>c.charCodeAt(0));try{loading.parser.feed(loading.decoder.decode(bytes,{stream:!data.eof}));}catch(e){loaded=loading.identity;loading=null;viewer?.clear();$('placeholder').textContent='原生切片完成，插件预览不可用';error('原生切片完成，插件预览不可用：'+e.message);return;}loading.offset=data.next_offset;$('status').textContent='读取真实 G-code · '+Math.round(loading.offset/state.gcode_bytes*100)+'%';if(!data.eof){post({cmd:'gcode_chunk',run_id:loading.run,revision:loading.revision,offset:loading.offset});return;}
 const current=loading;loading=null;try{const data=current.parser.finish();if(state.run_id!==current.run||state.gcode_revision!==current.revision)return;if(!viewer)throw Error('当前 WebView 不支持 WebGL');$('layer').max=String(data.layers.length-1);$('layer').value='0';$('seek').value='1000';viewer.finish(data);loaded=current.identity;$('placeholder').style.display='none';$('play').disabled=false;$('top').disabled=false;renderViewer(true);$('tools').textContent=data.tools.map(t=>'T'+t).join(' / ');$('status').textContent='任务 '+state.run_id+' · 真实轨迹已就绪';}catch(e){viewer?.clear();error('原生切片完成，插件预览不可用：'+e.message);$('placeholder').textContent='原生切片完成，插件预览不可用';loaded=current.identity;}}
for(const id of ['import','cube','slice'])$(id).onclick=()=>{error('');importMessage='';if(['slice','cube'].includes(id)){pendingRun=state?.run_id;pendingLabel=id==='slice'?'已请求切片，等待宿主启动…':'方块已加入，请点击切片当前盘';clearResult();$('status').textContent='已请求切片，等待宿主启动…';}post({cmd:id});};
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
function connect(attempt){if(window.orca){window.orca.onMessage(data=>{if(!data)return;if(data.ok===false){if(data.cmd==='gcode_chunk'){if(!loading||data.run_id!==loading.run||data.revision!==loading.revision||data.offset!==loading.offset)return;loaded=loading.identity;loading=null;viewer?.clear();$('placeholder').textContent='原生切片完成，插件预览不可用';}else pendingRun=null;error(data.error||'宿主调用失败');return;}if(data.cmd==='status')renderStatus(data);if(data.cmd==='gcode_chunk')chunk(data);});post({cmd:'status'});setInterval(()=>{post({cmd:'status'});if(Date.now()-responded>10000)$('status').textContent='宿主尚未回复，请检查插件是否启用';},750);return;}if(attempt>0)setTimeout(()=>connect(attempt-1),50);else error('页面消息桥未就绪，请检查 Pages 能力是否启用');}connect(100);
})();
</script></body></html>'''
