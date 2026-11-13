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
