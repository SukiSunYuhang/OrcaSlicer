// Run the exact generators and slider definitions installed by the Page.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const plugin = fs.readFileSync(path.join(__dirname, '../../resources/plugins/bjd_generator/bjd_generator.py'), 'utf8');
const code = ['options', 'head', 'body', 'assembly'].map(id => {
    const start = '<script id="bjd-' + id + '">';
    return plugin.split(start)[1].split('</script>')[0];
}).join('\n');
const {groups, defaults, makeHead, makeBody, makeAssembly, pose, printPositions} =
    vm.runInThisContext(code + '\n;({groups, defaults, makeHead, makeBody, makeAssembly, pose, printPositions})');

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

function extent(parts, axis) {
    let min=Infinity, max=-Infinity;
    for (const {positions} of parts) {
        for (let i=axis; i<positions.length; i+=3) {
            min=Math.min(min,positions[i]);
            max=Math.max(max,positions[i]);
        }
    }
    return max-min;
}

for (const [mode, make, count, heights, denominator] of [
    ['head', makeHead, 2, [73.3, 50.0, 33.3], 4],
    ['body', makeBody, 18, [519.9, 389.1, 259.4], 3]
]) {
    const base = defaults(mode);
    const fields = groups[mode].flatMap(g => g.fields);
    test(mode + ' has three scales, closed outward shells and through holes', () => {
        assert.equal(base.scale, 1/denominator);
        for (const [index,scale] of [1/3,1/4,1/6].entries()) {
            const parts = make({...base, scale});
            assert.equal(parts.length, count);
            assert.equal(new Set(parts.map(p => p.name)).size, count);
            assert.ok(Math.abs(extent(parts,2) - heights[index]) < 0.1);
            const euler = parts.map(inspect);
            // Head: two eyes and a neck bore enter the open skull. The separate lid has no holes.
            // Body: hollow trunk, pelvis, paired shafts and double hinges.
            // The pin crosses both cheeks of each wrist and ankle, making two through holes.
            const expected = mode === 'head' ? [-4,2] : [-4,-2,...Array(12).fill(0),-2,-2,-2,-2];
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

// Intersect a line parallel to a coordinate axis with the mesh. Sample
// away from triangle edges so each contact hits a single triangle.
function crossings({positions:v,indices:f},axis,u,w) {
    const a=(axis+1)%3, b=(axis+2)%3;
    const hits=[];
    for (let i=0;i<f.length;i+=3) {
        const j=3*f[i], k=3*f[i+1], l=3*f[i+2];
        const x=u-v[j+a], y=w-v[j+b];
        const dx=v[k+a]-v[j+a], dy=v[k+b]-v[j+b];
        const ex=v[l+a]-v[j+a], ey=v[l+b]-v[j+b];
        const det=dx*ey-dy*ex;
        if (!det) continue;
        const p=(x*ey-y*ex)/det, q=(dx*y-dy*x)/det;
        if (p>=0 && q>=0 && p+q<=1)
            hits.push(v[j+axis]*(1-p-q)+v[k+axis]*p+v[l+axis]*q);
    }
    return hits.sort((x,y)=>x-y);
}

function checkSize(mesh, expected, tolerance) {
    expected.forEach((mm, axis) => {
        const actual = extent([mesh],axis);
        assert.ok(Math.abs(actual-mm) <= tolerance, mesh.name + ' axis ' + axis + ' measures ' + actual);
    });
}

test('reference-sized shells match upright dimensions and have two open eye rims', () => {
    const [face,cap] = makeHead(defaults('head'));
    checkSize(face,[44.12,35.26,46.42],0.1);
    checkSize(cap,[37.22,31.59,37.07],0.2);
    for (const side of [-1,1]) {
        // The rear surface may lie behind the opening. Check only the facial wall.
        const open = (x,z) => crossings(face,1,z,side*x).every(y => y > 0);
        assert.ok(open(8.13,-3.53));
        assert.ok(open(5.25,-3.52) && open(11.09,-3.52));
        assert.ok(!open(4.61,-3.52) && !open(11.73,-3.52));
        assert.ok(open(8.13,-2.06) && open(8.13,-4.94));
        assert.ok(!open(8.13,-1.77) && !open(8.13,-5.33));
    }
    const settings = defaults('body');
    const [torso] = makeBody(settings);
    const [deep] = makeBody({...settings,chest:115});
    checkSize(torso,[87.61,70.20,120.86],0.1);
    checkSize(deep,[87.61,77.26,120.90],0.1);
});

test('shoulders, double joints and transverse pin holes have clear passages', () => {
    const body = makeBody(defaults('body'));
    assert.deepEqual(crossings(body[0],0,.031,453.345),[]);
    for (const joint of body.slice(4,6).concat(body.slice(10,12))) {
        const [x,y] = joint.joints[0].center;
        assert.deepEqual(crossings(joint,2,joint.side*x+.015,y+.015),[]);
    }
    for (const part of body.slice(14)) {
        const [y,z] = part.name.endsWith('手') ? [-7,260.35] : [0,27];
        // A 2.4 mm hole goes through both walls, with a slot between them.
        assert.equal(crossings(part,0,y+1.09,z+.021).length,0);
        assert.equal(crossings(part,0,y+1.29,z+.021).length,4);
    }
});

function pointsOnSphere({positions:v},center,radius) {
    let count=0;
    const [x,y,z]=center;
    for (let j=0;j<v.length;j+=3) {
        const distance=Math.hypot(v[j]-x,v[j+1]-y,v[j+2]-z);
        if (Math.abs(distance-radius)<.0001) count++;
    }
    return count;
}

test('assembly aligns the neck, preserves editor settings and keeps poses out of exports', () => {
    const head = Object.freeze(defaults('head')), body = Object.freeze(defaults('body'));
    const seated = {...defaults('fit'),turn:22,lift:10,bendArm:24,sit:90,bendKnee:90};
    for (const [scale,height,neck] of [[1/3,572.2,13.2],[1/4,424.8,9],[1/6,283.2,6]]) {
        const parts = makeAssembly({head,body,fit:{scale}});
        assert.equal(parts.length,20);
        assert.deepEqual(parts[18].neckCenter,parts[0].neckCenter);
        assert.ok(Math.abs(extent(parts,2)-height)<.1);
        // Sample the actual bearing surfaces. The ball scales, but radial
        // clearance in finished millimetres must stay constant at every size.
        const joint = i => parts[i].joints[0].center;
        const bearings = [
            [parts[0].neckCenter,0,18,neck],
            [joint(2),2,0,16*scale*3],
            [joint(8),8,1,21.2*scale*3],
            [joint(4),4,2,10.23*scale*3],
            [joint(10),10,8,14.55*scale*3]
        ];
        for (const [center,ball,cup,radius] of bearings) {
            assert.ok(pointsOnSphere(parts[ball],center,radius)>500,parts[ball].name);
            assert.ok(pointsOnSphere(parts[cup],center,radius+.30)>500,parts[cup].name);
        }
        const bytes = parts.reduce((sum,m) => sum+m.positions.byteLength+m.indices.byteLength,0);
        assert.ok(bytes <= 12*1024*1024);
        const before = parts.map(part => part.positions.slice());
        const moved = pose(parts,seated);
        assert.ok(extent(moved,1) > extent(parts,1)*2);
        for (const i of [2,4,6,8,10,12,14,16,18,19])
            assert.ok(moved[i].positions.some((v,j) => v !== before[i][j]),parts[i].name);
        const printed = printPositions(parts[18]);
        let floor=Infinity, contacts=0;
        for (let i=2;i<printed.length;i+=3) floor=Math.min(floor,printed[i]);
        for (let i=2;i<printed.length;i+=3) if (printed[i]===floor) contacts++;
        assert.ok(contacts > 1000);
        for (let i=0;i<parts.length;i++) {
            assert.deepEqual(parts[i].positions,before[i]);
            if (i!==18) assert.equal(printPositions(parts[i]),parts[i].positions);
        }
    }
});

test('draft meshes are lighter, with the same parts as the export', () => {
    for (const [mode,make] of [['head',makeHead],['body',makeBody]]) {
        const p = defaults(mode), preview = make(p,true), full = make(p);
        assert.deepEqual(preview.map(m=>m.name),full.map(m=>m.name));
        assert.ok(preview.every(m=>m.positions.every(Number.isFinite)));
        const size = meshes => meshes.reduce((sum,m)=>sum+m.indices.length,0);
        assert.ok(size(preview) < size(full));
    }
});

test('a sixth-scale slim wrist still takes a cross pin with the widest cord slot', () => {
    const cfg = {scale:1/6,clearance:.6};
    const body = makeBody({...defaults('body'),...cfg,height:90,limbWidth:85,cord:7,pin:3.2});
    const hand = body[14], foot = body[16];
    for (const [part,y,z] of [[hand,-7,260.35],[foot,0,27]]) {
        assert.equal(inspect(part),-2);
        // At 1/6 the pin has a 0.8 mm radius, independent of body height.
        assert.equal(crossings(part,0,.45*y+.72,.45*z+.013).length,0);
        assert.equal(crossings(part,0,.45*y+.91,.45*z+.013).length,4);
    }
    const [face,lid] = makeHead({...defaults('head'),...cfg,faceWidth:90,eyeWidth:115,eyeSize:115,eyeHeight:130});
    assert.deepEqual([inspect(face),inspect(lid)],[-4,2]);
    assert.ok(Math.abs(face.pocket.depth-.58)<.001);
});

test('vertical sections stay smooth beside the mouth and behind the ear', () => {
    const [face] = makeHead(defaults('head'));
    // Sample the printable surface, independent of the viewer's smoothing.
    // Bound both the bend and its change between consecutive samples.
    const delta = values => values.slice(1).map((x,i) => x-values[i]);
    function check(x, start, count, rear, bend, change) {
        const y = Array.from({length:count}, (_,i) => {
            const hits = crossings(face,1,start+.285*i,x);
            return rear ? hits.at(-1) : hits[0];
        });
        const curvature = delta(delta(y));
        assert.ok(curvature.every(v => Math.abs(v)<bend), 'sharp bend at x='+x);
        assert.ok(delta(curvature).every(v => Math.abs(v)<change), 'ripple at x='+x);
    }
    for (const x of [6.31,8.13,11.41]) check(x,-16.03,26,false,.038,.01);
    check(14.1,-11.77,16,true,.035,.04);
});

test('the raised helix surrounds a recessed bowl above the lower earlobe', () => {
    const [face] = makeHead(defaults('head'));
    for (const side of [-1,1]) {
        const outer = (y,z) => side*crossings(face,0,y,z).at(side>0 ? -1 : 0);
        const rim=outer(10.83,-3.01), bowl=outer(7.22,-4.61), lobe=outer(6.63,-11.71);
        assert.ok(rim>21.7 && rim<22.1);
        assert.ok(rim-bowl>3.6);
        assert.ok(lobe>18.1 && lobe<19);
    }
});

test('the lower torso narrows between the hips and a concentric waist bearing', () => {
    const base = defaults('body');
    for (const scale of [1/3,1/4,1/6]) {
        const [upper,lower]=makeBody({...base,scale});
        const unit=scale*3, center=[0,-6.95*unit,397.4*unit], r=28.86*unit;
        assert.ok(pointsOnSphere(upper,center,r+base.clearance)>1000);
        assert.ok(pointsOnSphere(lower,center,r)>1000);
        const flank = z => crossings(lower,0,-6.92*unit,z*unit).at(-1)/unit;
        const waist=flank(380.1);
        assert.ok(flank(358.1)-waist>10);
        assert.ok(flank(397.03)-waist>2.5);
        assert.ok(flank(392.1)>flank(386.1));
    }
});

test('each gesture fits either wrist, with independent left and right exports', () => {
    const base=defaults('body'), hands=groups.body.find(g=>g.choices);
    assert.deepEqual(hands.choices,['自然','持物','响指','比心','比耶']);
    const heights=[75.86,60.19,66.55,76.13,72.85];
    const pairs=heights.map((height,i)=>{
        const parts=makeBody({...base,leftHand:i,rightHand:i});
        const [left,right]=parts.slice(14,16);
        assert.deepEqual([left.name,right.name],['左手','右手']);
        assert.deepEqual([inspect(left),inspect(right)],[-2,-2]);
        assert.ok(Math.abs(extent([left],2)-height)<.15);
        assert.ok(left.positions.every((v,j)=>v===(j%3 ? 1 : -1)*right.positions[j]));
        assert.ok(pointsOnSphere(left,[75.325,-7,260.35],8.85)>1000);
        assert.deepEqual(crossings(left,0,-5.91,260.37),[]);
        assert.equal(crossings(left,0,-5.71,260.37).length,4);
        return [left,right];
    });
    const body={...base,leftHand:4,rightHand:1};
    const assembled=makeAssembly({head:defaults('head'),body,fit:{scale:1/3}});
    for (const [index,expected] of [[14,pairs[4][0]],[15,pairs[1][1]]]) {
        assert.deepEqual(assembled[index].positions,expected.positions);
        assert.deepEqual(assembled[index].indices,expected.indices);
    }
});
