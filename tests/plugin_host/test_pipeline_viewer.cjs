const fs=require('node:fs');
const vm=require('node:vm');
const path=require('node:path');
const assert=require('node:assert/strict');
const test=require('node:test');
const source=fs.readFileSync(path.join(__dirname,'../../resources/plugins/pipeline_watch/pipeline_watch.py'),'utf8');
const core=source.split('// VIEWER_CORE_BEGIN')[1]?.split('// VIEWER_CORE_END')[0];
function setup(options={}){
  assert.ok(core,'production renderer must expose its actual core for verification');
  const uploads=[],draws=[],live=new Set();let bound=null,next=0,allocationError=0;
  const gl={VERTEX_SHADER:1,FRAGMENT_SHADER:2,COMPILE_STATUS:3,LINK_STATUS:4,DEPTH_TEST:5,ARRAY_BUFFER:6,STATIC_DRAW:7,FLOAT:8,LINES:9,COLOR_BUFFER_BIT:16,DEPTH_BUFFER_BIT:32,NO_ERROR:0,OUT_OF_MEMORY:1285,
    createShader:()=>({}),shaderSource(){},compileShader(){},getShaderParameter:()=>true,getShaderInfoLog:()=>'',createProgram:()=>({}),attachShader(){},linkProgram(){},getProgramParameter:()=>true,useProgram(){},getAttribLocation:()=>0,getUniformLocation:(_p,name)=>name,enableVertexAttribArray(){},enable(){},createBuffer(){const b={id:++next};live.add(b);return b;},bindBuffer(_target,b){bound=b;},bufferData(_target,data){uploads.push({buffer:bound,data:[...data]});},getError(){const e=allocationError;allocationError=0;return e;},deleteBuffer(b){live.delete(b);},viewport(){},clearColor(){},clear(){},uniformMatrix4fv(){},uniform3fv(){},vertexAttribPointer(){},drawArrays(_kind,start,count){draws.push({buffer:bound,start,count});}};
  const canvas={clientWidth:800,clientHeight:400,addEventListener(){},setPointerCapture(){},getContext:()=>gl};
  const context={module:{exports:{}},devicePixelRatio:1,ResizeObserver:class{observe(){}}};vm.runInNewContext(core,context);
  const viewer=new context.module.exports.PipelineViewer(canvas,options);
  return{viewer,uploads,draws,live,gl,canvas,failAllocation(){allocationError=1285;},core:context.module.exports};
}
function segment(index,tool=0,extrude=true){return{a:[index,0,.2],b:[index+1,0,.2],source_index:index,tool,extrude};}
function metadata(count){return{total_segments:count,min:[0,0,.2],max:[count,2,.4],layers:[{start:0,z:.2},{start:4,z:.4}],tools:[0,1]};}

test('actual GPU batches retain every original endpoint with no sparse gaps',()=>{
 const s=setup({batchSize:4});s.viewer.begin();for(let i=0;i<11;i++)s.viewer.append(segment(i));s.viewer.finish(metadata(11));
 assert.equal(s.viewer.getStats().segments,11);assert.equal(s.uploads.reduce((n,u)=>n+u.data.length/6,0),11);
 const starts=s.uploads.flatMap(u=>u.data.filter((_,i)=>i%6===0));assert.deepEqual(starts,[0,1,2,3,4,5,6,7,8,9,10]);
 assert.ok(s.viewer.groups.every(g=>ArrayBuffer.isView(g.indices)));assert.ok(s.viewer.getStats().batches>=3);
});
test('single layer and travel/tool filters use source indexes across batches',()=>{
 const s=setup({batchSize:3});s.viewer.begin();for(let i=0;i<10;i++)s.viewer.append(segment(i,i%2,i%3!==0));s.viewer.finish(metadata(10));
 s.draws.length=0;s.viewer.setRange({begin:4,end:10,showTravel:false});
 assert.equal(s.draws.reduce((n,d)=>n+d.count/2,0),4);
 s.draws.length=0;s.viewer.setRange({begin:4,end:10,showTravel:true});assert.equal(s.draws.reduce((n,d)=>n+d.count/2,0),6);
 s.draws.length=0;s.viewer.setRange({begin:0,end:10,showTravel:true});assert.equal(s.draws.reduce((n,d)=>n+d.count/2,0),10);
});
test('preview budget failure and explicit clear release every GPU buffer',()=>{
 const s=setup({batchSize:2,maxBytes:3*28});s.viewer.begin();s.viewer.append(segment(0));s.viewer.append(segment(1));s.viewer.append(segment(2));
 assert.throws(()=>s.viewer.append(segment(3)),/内存|上限/);assert.equal(s.live.size,0);assert.equal(s.viewer.getStats().segments,0);
 s.viewer.begin();s.viewer.append(segment(0));s.viewer.finish(metadata(1));s.viewer.clear();assert.equal(s.live.size,0);
});
test('GPU allocation error cleans the failed and already uploaded batches',()=>{
 const s=setup({batchSize:2});s.viewer.begin();s.viewer.append(segment(0));s.viewer.append(segment(1));s.failAllocation();s.viewer.append(segment(2));
 assert.throws(()=>s.viewer.append(segment(3)),/显存|GPU/);assert.equal(s.live.size,0);
});
test('fit contains a tall model in wide and narrow viewports and top view stays finite',()=>{
 const s=setup();s.viewer.begin();s.viewer.append(segment(0));s.viewer.finish({total_segments:1,min:[-5,-10,0],max:[5,10,150],layers:[{start:0,z:.2}],tools:[0]});
 for(const aspect of [.25,4]){
  s.canvas.clientWidth=400*aspect;s.canvas.clientHeight=400;s.viewer.fit();const m=s.viewer.viewProjection(400*aspect,400);
  for(const x of [-5,5])for(const y of [-10,10])for(const z of [0,150]){const v=[x,y,z,1],clip=[0,1,2,3].map(i=>v.reduce((n,p,j)=>n+m[j*4+i]*p,0));assert.ok(Math.abs(clip[0]/clip[3])<=1.001);assert.ok(Math.abs(clip[1]/clip[3])<=1.001);}
 }
 s.viewer.fit({top:true,z:.2});const top=s.viewer.viewProjection(800,400);assert.ok([...top].every(Number.isFinite));
 for(const z of [0,75,150]){const clipZ=top[10]*z+top[14],clipW=top[11]*z+top[15];assert.ok(Math.abs(clipZ/clipW)<=1.001,'top view must retain the full model depth');}
 const fullDistance=s.viewer.distance;s.viewer.fit({top:true,z:75,bounds:{min:[-2,-3,75],max:[2,3,75]}});
 assert.ok(s.viewer.distance<fullDistance,'fit current layer must frame its own bounds');
});

function setupStageInspector() {
  const listeners = new Map(), trace = [];
  const canvasContext = {
    setTransform() {}, fillRect() {}, fill() {}, lineTo() {}, stroke() {}, closePath() {},
    beginPath() {}, moveTo(x, y) { trace.push([x, y]); },
  };
  class Element {
    constructor() {
      this.dataset = {};
      this.style = {};
      this.children = [];
      this.value = '';
      this.clientWidth = 600;
    }
    append(...items) { this.children.push(...items); }
    replaceChildren(...items) { this.children = items; }
    setAttribute() {}
    addEventListener(event, listener) { listeners.set(event, listener); }
    setPointerCapture() {}
    getBoundingClientRect() { return {width: 600, height: 400}; }
    createTHead() { return {insertRow: () => { const row = new Element(); this.append(row); return row; }}; }
    createTBody() { return this.createTHead(); }
    getContext() { return canvasContext; }
  }
  const nodes = new Map(), posts = [];
  const field = id => {
    if (!nodes.has(id)) nodes.set(id, new Element());
    return nodes.get(id);
  };
  field('initialLayer').value = '1';
  field('stageReference').checked = true;
  const window = {addEventListener() {}};
  const script = source.match(/<script id="stage-inspector">([\s\S]*?)<\/script>/)[1];
  vm.runInNewContext(script, {
    window, TextDecoder, atob, setTimeout, clearTimeout,
    Option: class { constructor(text, value) { this.text = text; this.value = value; } },
    document: {getElementById: field, createElement: () => new Element(), createTextNode: text => text}
  });
  const step = 'posPrepareInfill';
  const state = {
    run_id: 4, debug_revision: 2, action: null,
    pause: {checkpoint: 7, page_id: 'test', step, edit_target: 'fill_surfaces'},
    stages: [[step, '准备填充']],
    records: [{key: step, checkpoint: 7, object_id: 11, objects: [{id: 11, layers: 2, support_layers: 0}]}],
    captures: [{checkpoint: 7, object_id: 11, layer: 0, revision: 1}, {checkpoint: 7, object_id: 11, layer: 1, revision: 2}]
  };
  const inspector = window.createStageInspector(command => posts.push(command), 'test');
  inspector.update(state, step);
  function selectLayer(layer) {
    field('stageLayer').value = String(layer + 1);
    field('stageLayer').onchange();
  }
  function reply(request, ok = true, extra = {}) {
    const path = {points: [[1, 1], [2, 2]], region: 0};
    const snapshot = {
      layer_id: request.layer, height: 0.2, print_z: (request.layer + 1) / 5, slice_z: 0.1,
      region_count: 1, kind: 'model', reference: [{z: 0.2, rings: [[[0, 0], [2, 0], [2, 2]]]},
        {z: 6.8, rings: [[[0, 0], [2, 0], [2, 2]]]}], products: ['fill_surfaces'], features: {outer_wall: [path], fill_surfaces: [path]},
      ...extra,
    };
    inspector.message({...request, ok, error: '快照过期', eof: true, next_offset: 0,
                       data: Buffer.from(JSON.stringify(snapshot)).toString('base64')});
  }
  return {field, posts, inspector, selectLayer, reply, listeners, trace, state, step};
}

test('a delayed layer reply cannot replace the selected layer after a failed fetch', () => {
  const s = setupStageInspector();
  s.reply(s.posts.at(-1), false);
  s.selectLayer(1);
  const delayed = s.posts.at(-1);
  s.selectLayer(0);
  s.reply(delayed);
  assert.equal(s.field('stageEdit').hidden, true);
  assert.equal(s.field('stageFit').disabled, true);
  assert.equal(s.field('stageOrbit').disabled, true);
  assert.equal(s.field('layerData').children.length, 0);
});

test('a disabled edit switch keeps a live checkpoint inspectable and refuses edit clicks', () => {
  const s = setupStageInspector();
  s.state.pause.edit_target = null;
  s.reply(s.posts.at(-1));
  assert.equal(s.field('stageEdit').hidden, true);
  assert.match(s.field('stageEditNotice').textContent, /工艺/);
  assert.ok(s.field('layerData').children.length);
  const sent = s.posts.length;
  s.field('applyInset').onclick();
  s.field('clearFill').onclick();
  assert.equal(s.posts.length, sent);
});

test('clearing a region requires confirmation for the same snapshot', () => {
  const s = setupStageInspector();
  s.reply(s.posts.at(-1));
  const sent = s.posts.length;
  s.field('clearFill').onclick();
  assert.equal(s.posts.length, sent);
  assert.equal(s.field('confirmClear').hidden, false);
  s.field('confirmClear').onclick();
  assert.equal(s.posts.at(-1).operation, 'clear');
  assert.equal(s.posts.at(-1).revision, 1);
});

test('stage preview toggles walls and an edit error permits retry with the same snapshot', () => {
  const s = setupStageInspector();
  s.reply(s.posts.at(-1));
  assert.equal(s.field('stageFit').disabled, false);
  const filter = label => s.field('stageCategories').children.find(item => item.children[2].startsWith(label)).children[0];
  assert.equal(filter('外墙').checked, false);
  assert.equal(filter('待填充区域').checked, true);
  s.field('cumulative').onclick();
  assert.equal(filter('外墙').checked, true);
  s.field('applyInset').onclick();
  assert.equal(s.posts.at(-1).revision, 1);
  assert.equal(s.field('applyInset').disabled, true);
  s.inspector.message({cmd: 'edit_layer', ok: false});
  assert.equal(s.field('applyInset').disabled, false);
  assert.equal(s.field('resume').disabled, false);
});

test('stage comparison names the previous checkpoint and shows measured values', () => {
  const s = setupStageInspector();
  s.state.stages.unshift(['posPerimeters', '生成墙体']);
  s.reply(s.posts.at(-1), true, {comparison: {status: 'ready', previous_step: 'posPerimeters', rows: {
    fill_surfaces: {before: {items: 1, area_mm2: 20, points: 4}, after: {items: 1, area_mm2: 18, points: 6}, changed: true},
  }}});
  const comparison = s.field('stageComparison');
  assert.equal(comparison.hidden, false);
  assert.match(comparison.children[0].textContent, /生成墙体/);
  assert.deepEqual(comparison.children[1].children[1].children.map(cell => cell.textContent),
                   ['待填充区域', '1 → 1', '20 → 18', '4 → 6', '有变化']);
});

test('slider previews the layer number, then commits the same layer as numeric input', () => {
  const s = setupStageInspector();
  assert.equal(Number(s.field('stageLayer').max), 2);
  s.field('stageLayer').value = '2';
  s.field('stageLayer').oninput();
  assert.equal(s.field('stageLayerNumber').value, '2');
  assert.equal(s.posts.at(-1).layer, 0);
  s.field('stageLayer').onchange();
  assert.equal(s.posts.at(-1).layer, 1);
  s.field('stageLayerNumber').value = '1';
  s.field('stageLayerNumber').onchange();
  assert.equal(s.posts.at(-1).layer, 0);
  assert.equal(s.field('stageLayer').value, '1');
});

test('3D orbit changes the projection, and the XY preset collapses corresponding outline points', () => {
  const s = setupStageInspector();
  s.reply(s.posts.at(-1));
  const before = s.trace.slice();
  assert.ok(before.length >= 4);
  s.trace.length = 0;
  s.listeners.get('pointerdown')({button: 0, clientX: 200, clientY: 120, pointerId: 1});
  s.listeners.get('pointermove')({clientX: 240, clientY: 150});
  assert.notDeepEqual(s.trace, before);
  s.trace.length = 0;
  s.field('stageTop').onclick();
  const a = s.trace[1], b = s.trace[2];
  assert.ok(Math.hypot(a[0] - b[0], a[1] - b[1]) < 1e-6);
});

function setupPage() {
  const controls = new Map(), posts = [];
  const field = id => {
    if (!controls.has(id)) controls.set(id, {
      style: {}, value: '', dataset: {}, children: [], setAttribute() {},
      append(...children) { this.children.push(...children); },
      replaceChildren(...children) { this.children = children; },
      removeAttribute(name) { delete this[name]; },
    });
    return controls.get(id);
  };
  let receive;
  const window = {
    addEventListener() {},
    orca: {onMessage(fn) { receive = fn; }, postMessage(request) { posts.push(request); }},
    createStageInspector: () => ({draw() {}, update() {}}),
    PipelineViewer: class {
      clear() { this.data = null; }
      begin() { this.clear(); }
      finish(data) { this.data = data; }
      setRange() {}
      fit() {}
    },
  };
  const script = [...source.matchAll(/<script\b[^>]*>([\s\S]*?)<\/script>/g)].at(-1)[1];
  vm.runInNewContext(script, {
    window, module: {exports: {}}, TextDecoder, atob, setTimeout, setInterval() {},
    document: {getElementById: field, createElement: () => field(Symbol())},
    createGcodeParser: () => ({
      feed() {},
      finish: () => ({layers: [{z: 0.2}], tools: [0], total_segments: 5}),
    }),
    selectGcodeRange: () => ({begin: 0, end: 5, fullEnd: 5}),
  });
  return {field, posts, receive};
}

test('G-code waiting, byte progress and ready states follow the current run', () => {
  const {field, posts, receive} = setupPage();
  const stage = 'psGCodePostProcess';
  const state = {cmd: 'status', ok: true, run_id: 3, objects: 1, status: 'running', phase: 'export',
                 stages: [['posInfill', '生成填充'], [stage, 'G-code 后处理']],
                 records: [{key: 'posInfill'}], gcode_revision: 0, gcode_bytes: 0};
  receive({...state, status: 'idle', pipeline_notice: '请在工艺预设中选择流水线观察'});
  assert.equal(field('slice').disabled, true);
  assert.match(field('pipelineNotice').textContent, /工艺预设/);
  receive(state);
  field('gcodeView').onclick();
  assert.equal(field('jobProgress').value, 1);
  assert.equal(field('previewStatus').textContent, '正在生成 G-code');
  assert.equal(field('previewProgress').hidden, false);
  assert.equal(field('previewProgress').value, undefined);
  assert.equal(field('fit').disabled, true);

  const captured = {...state, status: 'captured', gcode_revision: 1, gcode_bytes: 100,
                    plate_index: 2, timeline: [{key: 'GCodeExportFinished', code: 'Ok', time: 123, message: '/working/file.gcode'}],
                    pause: {step: stage, checkpoint: 2, page_id: posts[0].page_id},
                    records: [...state.records, {key: stage}]};
  receive(captured);
  assert.equal(field('jobProgress').value, 2);
  assert.equal(field('previewProgress').value, 0);
  assert.equal(field('timelineTitle').textContent, '任务时间线 · 盘 3');
  assert.match(field('timelineEvents').children[0].children[1].textContent, /生成 G-code · 完成/);
  assert.equal(field('timelineEvents').children[0].children.length, 2, 'success does not repeat the working path');
  const chunk = {cmd: 'gcode_chunk', ok: true, run_id: 3, revision: 1, data: ''};
  receive({...chunk, offset: 0, next_offset: 50, eof: false});
  receive(captured);
  assert.equal(field('previewProgress').value, 50);
  assert.match(field('previewStatus').textContent, /50%/);
  receive({...chunk, offset: 50, next_offset: 100, eof: true});
  assert.equal(field('placeholder').style.display, 'none');
  assert.equal(field('fit').disabled, false);
});

test('an unselected process locks the whole workspace until the capability is selected', () => {
  const {field, posts, receive} = setupPage();
  const current = {cmd: 'status', ok: true, run_id: 1, objects: 1, status: 'unobserved',
                   stages: [['posSlice', '切片'], ['psGCodePostProcess', 'G-code 后处理']],
                   records: [], gcode_revision: 0, gcode_bytes: 0};
  const blocked = {...current, pipeline_notice: '请在工艺预设中选择流水线观察'};
  const toggles = () => field('stages').children.map(row => row.children[0]);
  receive(blocked);
  assert.equal(field('workspace').inert, true);
  assert.equal(field('pipelineNotice').hidden, false);
  for (const id of ['slice', 'cube', 'import', 'stageView', 'gcodeView', 'debug', 'initialLayer'])
    assert.equal(field(id).disabled, true, id);
  assert.ok(toggles().every(toggle => toggle.disabled));
  const sent = posts.length;
  field('cube').onclick();
  field('import').onclick();
  field('slice').onclick();
  assert.equal(posts.length, sent);

  receive(current);
  assert.equal(field('workspace').inert, false);
  assert.equal(field('pipelineNotice').hidden, true);
  for (const id of ['slice', 'cube', 'import', 'stageView', 'gcodeView', 'debug', 'initialLayer'])
    assert.equal(field(id).disabled, false, id);
  assert.ok(toggles().every(toggle => !toggle.disabled));
  assert.equal(toggles()[0].checked, true);
  field('cube').onclick();
  assert.equal(posts.at(-1).cmd, 'cube');
  receive({ok: true, cmd: 'cube'});
  receive(blocked);
  assert.equal(field('workspace').inert, true);
  assert.match(field('status').textContent, /观察台未启用/);
  assert.doesNotMatch(field('status').textContent, /可以切片/);
});
