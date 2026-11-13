const fs = require('node:fs');
const vm = require('node:vm');
const assert = require('node:assert/strict');
const test = require('node:test');
const path = require('node:path');
const source = fs.readFileSync(path.join(__dirname, '../../resources/plugins/pipeline_watch/pipeline_watch.py'), 'utf8');
const code = source.split('// GCODE_CORE_BEGIN')[1].split('// GCODE_CORE_END')[0];
const context = {module: {exports: {}}};
vm.runInNewContext(code, context);
const parse = context.module.exports.parseGcode;

test('complete streaming delivers every segment without retaining sampled objects', () => {
  const received = [];
  const parser = context.module.exports.createGcodeParser(2, {onSegment: s => received.push({index:s.source_index, a:[...s.a], b:[...s.b]})});
  parser.feed('M83\nG1 X100 E1\n;LAYER_CHANGE\n;Z:.2\n');
  for (let i=1;i<=20;i++) parser.feed(`G1 X${i} Z.2 E1\n`);
  parser.feed(';LAYER_CHANGE\n;Z:.4\nG1 X21 Z.4 E1\n');
  const result = parser.finish();
  assert.equal(received.length, 22);
  assert.equal(result.total_segments, 22);
  assert.equal(result.segments.length, 0);
  assert.equal(result.layers[0].start, 1);
  assert.equal(result.layers[1].start, 21);
  assert.equal(received[20].b[0], 20);
  assert.equal(result.layers[1].bounds.min[0], 20);
  assert.equal(result.layers[1].bounds.max[0], 21);
});

test('all and single modes use original layer bounds and local playback', () => {
  const data = {total_segments:30,layers:[{start:2,z:.2},{start:12,z:.4},{start:12,z:.6}]};
  const select = context.module.exports.selectGcodeRange;
  assert.deepEqual({...select(data,'all',0,1000)},{begin:0,end:30,fullEnd:30});
  assert.deepEqual({...select(data,'single',0,1000)},{begin:2,end:12,fullEnd:12});
  assert.deepEqual({...select(data,'single',0,500)},{begin:2,end:7,fullEnd:12});
  assert.deepEqual({...select(data,'single',1,1000)},{begin:12,end:12,fullEnd:12});
  assert.deepEqual({...select(data,'single',2,1000)},{begin:12,end:30,fullEnd:30});
});

test('streamed chunks preserve modes, partial lines, layers and coordinates', () => {
  const text = ';LAYER_CHANGE\n;Z:.2\nG90\nM82\nG1X10Y5Z.2E1\nG92 X0\nG1X5E2\n;LAYER_CHANGE\n;Z:.4\nG1X8Z.4E3';
  const parser = context.module.exports.createGcodeParser();
  for (let i = 0; i < text.length; i += 7) parser.feed(text.slice(i, i + 7));
  const actual = parser.finish(), expected = parse(text);
  assert.equal(JSON.stringify(actual), JSON.stringify(expected));
});

test('bounded large preview keeps exact disconnected segments across the whole file', () => {
  const parser = context.module.exports.createGcodeParser(8, {sample: true});
  parser.feed(';LAYER_CHANGE\n;Z:.2\nM83\n');
  for (let i = 1; i <= 40; i++) parser.feed(`G1 X${i} E1\n`);
  parser.feed(';LAYER_CHANGE\n;Z:.4\n');
  for (let i = 41; i <= 80; i++) parser.feed(`G1 X${i} Z.4 E1\n`);
  const result = parser.finish();
  assert.equal(result.total_segments, 80);
  assert.ok(result.segments.length <= 8);
  assert.ok(result.sample_stride > 1);
  assert.equal(result.min[0], 0);
  assert.equal(result.max[0], 80);
  assert.equal(result.layers.length, 2);
  assert.ok(result.layers[1].start > 0);
  assert.ok(result.segments.at(-1).b[0] >= 70);
  for (const segment of result.segments) assert.equal(segment.b[0] - segment.a[0], 1);
});

test('every embedded production script is syntactically valid', () => {
  const scripts = [...source.matchAll(/<script\b[^>]*>([\s\S]*?)<\/script>/g)];
  assert.equal(scripts.length, 2);
  for (const script of scripts) assert.doesNotThrow(() => new vm.Script(script[1]));
});

test('absolute and relative motion with extrusion modes and G92', () => {
  const result = parse('G90\nM82\nG1 X10 E1\nG92 E0\nG91\nM83\nG1 X2 Y3 E1\nG1 X-1 E-1');
  assert.equal(result.segments.length, 3);
  assert.equal(result.segments[1].b[0], 12);
  assert.equal(result.segments[1].b[1], 3);
  assert.equal(result.segments[2].extrude, false);
});
test('compact commands keep E as the extrusion axis', () => {
  const result = parse('G90\nM82\nG1X10Y5E1\nG1X20Y5E2');
  assert.equal(result.segments.length, 2);
  assert.equal(result.segments[1].b[0], 20);
  assert.equal(result.segments[1].extrude, true);
});
test('each tool keeps its own absolute extrusion position', () => {
  const result = parse('G1 X10 E5\nT1\nG1 X20 E1\nT0\nG1 X30 E6');
  assert.equal(result.segments.filter(s => s.extrude).length, 3);
  assert.equal(result.segments[1].tool, 1);
});
test('G92 XYZ resets the coordinate origin without teleporting the tool', () => {
  const result = parse('G90\nG1 X10 E1\nG92 X0\nG1 X5 E2');
  assert.equal(result.segments[1].a[0], 10);
  assert.equal(result.segments[1].b[0], 15);
});
test('layer metadata and physical positions remain distinct', () => {
  const result = parse(';LAYER_CHANGE\n;Z:0.2\nG1 X10 Z.2 E1\n;LAYER_CHANGE\n;Z:0.4\nG1 X20 Z.4 E2');
  assert.equal(result.layers.length, 2);
  assert.equal(result.layers[1].z, .4);
  assert.equal(result.segments[1].layer, 1);
});
test('preheat extrusion before explicit layer markers is not a printed layer', () => {
  const result = parse('G1 X100 E1\nG0 X10 Y10\n;LAYER_CHANGE\n;Z:0.2\nG1 X20 Y10 Z.2 E2');
  assert.equal(result.layers.length, 1);
  assert.equal(result.segments[0].layer, -1);
  assert.equal(result.min[0], 10);
  assert.equal(result.max[0], 20);
});
test('XY IJ and R arcs end at exact coordinates including helical Z', () => {
  const result = parse('G1 X10 E1\nG3 X0 Y10 Z1 I-10 J0 E2\nG2 X10 Y0 R10 E3');
  assert.ok(result.segments.length > 20);
  const last = result.segments.at(-1);
  assert.equal(last.b[0], 10);
  assert.equal(last.b[1], 0);
  assert.equal(last.b[2], 1);
});
test('unsupported planes, invalid arcs and segment limits fail explicitly', () => {
  assert.throws(() => parse('G18\nG2 X10 Z10 I5 K5 E1'), /XY/);
  assert.throws(() => parse('G2 X10 E1'), /I\/J/);
  assert.throws(() => parse('G1 X10 E1\nG1 X20 E2', 1), /截断/);
  assert.throws(() => parse('G1 X10'), /挤出/);
});
