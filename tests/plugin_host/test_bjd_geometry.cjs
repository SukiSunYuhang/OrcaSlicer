// Run the exact generators and slider definitions installed by the Page.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const plugin = fs.readFileSync(path.join(__dirname, '../../resources/plugins/bjd_generator/bjd_generator.py'), 'utf8');
const code = ['options', 'head', 'body'].map(id => {
    const start = '<script id="bjd-' + id + '">';
    return plugin.split(start)[1].split('</script>')[0];
}).join('\n');
const {groups, defaults, makeHead, makeBody} = vm.runInThisContext(code + '\n;({groups, defaults, makeHead, makeBody})');

function inspect({name, positions: p, indices}) {
    const count = p.length / 3;
    assert.ok(p.every(Number.isFinite), name);
    assert.ok(indices.every(i => i < count), name);
    const edges = new Map();
    let volume6 = 0;
    function edge(a, b) {
        const key = Math.min(a,b)*count + Math.max(a,b);
        const direction = a < b ? 1 : -1;
        if (!edges.has(key)) edges.set(key, direction);
        else {
            assert.equal(edges.get(key), -direction, name + ' has inconsistent winding or a shared edge');
            edges.set(key, 0);
        }
    }
    for (let i=0; i<indices.length; i+=3) {
        const a=indices[i], b=indices[i+1], c=indices[i+2];
        edge(a,b);
        edge(b,c);
        edge(c,a);
        const x = p[3*a], y = p[3*a+1], z = p[3*a+2];
        const u = p[3*b]-x, v = p[3*b+1]-y, w = p[3*b+2]-z;
        const r = p[3*c]-x, s = p[3*c+1]-y, t = p[3*c+2]-z;
        const nx = v*t-w*s, ny = w*r-u*t, nz = u*s-v*r;
        assert.ok(nx*nx + ny*ny + nz*nz > 0, name + ' has a degenerate triangle');
        volume6 += x*nx + y*ny + z*nz;
    }
    for (const value of edges.values()) assert.equal(value, 0, name + ' has a boundary');
    assert.ok(volume6 > 0, name);
    return count - edges.size + indices.length/3;
}

function height(parts) {
    let min=Infinity, max=-Infinity;
    for (const {positions} of parts) {
        for (let i=2; i<positions.length; i+=3) {
            min=Math.min(min,positions[i]);
            max=Math.max(max,positions[i]);
        }
    }
    return max-min;
}

for (const [mode, make, count, baseHeight, denominator] of [
    ['head', makeHead, 2, 73, 4], ['body', makeBody, 14, 519.5, 3]
]) {
    const base = defaults(mode);
    const fields = groups[mode].flatMap(g => g.fields);
    test(mode + ' has three scales, closed outward shells and through holes', () => {
        assert.equal(base.scale, 1/denominator);
        for (const scale of [1/3,1/4,1/6]) {
            const parts = make({...base, scale});
            assert.equal(parts.length, count);
            assert.equal(new Set(parts.map(p => p.name)).size, count);
            assert.ok(Math.abs(height(parts) - scale*denominator*baseHeight) < 0.3);
            const euler = parts.map(inspect);
            // Head: two eyes and a neck bore enter the open skull. The separate lid has no holes.
            // Body: four exits from the torso, three from the pelvis, one bore through each limb.
            const expected = mode === 'head' ? [-4,2] : [-4,-2,...Array(12).fill(0)];
            assert.deepEqual(euler, expected);
        }
    });

    test(mode + ' controls deform the exported mesh individually', () => {
        const original = make(base);
        for (const [key,,,max] of fields) {
            const tweaked = make({...base, [key]:max});
            const changed = tweaked.some((part,i) => part.positions.some((v,j) => v !== original[i].positions[j]));
            assert.ok(changed, key);
        }
    });

    test(mode + ' remains closed at the slider limits', () => {
        for (const side of [2,3]) {
            const settings = {scale:1/6};
            for (const field of fields) settings[field[0]]=field[side];
            make(settings).forEach(inspect);
        }
    });
}
