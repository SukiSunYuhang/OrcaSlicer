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
const {groups, defaults, makeHead, makeBody, makeAssembly, pose, printPositions, earMagnetSpec, neckRadius, neckPoint, plateSeat, hookGauge, palette, rgb, hexColor, parseColor} =
    vm.runInThisContext(code + '\n;({groups, defaults, makeHead, makeBody, makeAssembly, pose, printPositions, earMagnetSpec, neckRadius, neckPoint, plateSeat, hookGauge, palette, rgb, hexColor, parseColor})');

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
    ['head', makeHead, 2, [73.3, 49.9, 33.3], 4],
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
        for (const group of groups[mode]) {
            const settings = group.connectors ? {...base,neckType:1} : group.ears ? {...base,earType:2,earMount:1} : base;
            const original = make(settings);
            for (const [key,,min,max] of group.fields) {
                const tweaked = make({...settings, [key]:settings[key]===max ? min : max});
                const changed = tweaked.some((part,i) => part.positions.some((v,j) => v !== original[i].positions[j]));
                assert.ok(changed, key);
            }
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

test('upper and lower lip thickness and contours act on opposite sides of the mouth line', () => {
    const change = edits => makeHead({...defaults('head'), ...edits})[0];
    const base = change({});
    const upper = m => crossings(m,1,-13.82,1.18)[0];
    const lower = m => crossings(m,1,-17.66,.27)[0];
    const fullTop = change({upperLip:140});
    const fullBottom = change({lowerLip:140});
    assert.ok(upper(fullTop)<upper(base)-.25 && lower(fullBottom)<lower(base)-.25);
    assert.equal(lower(fullTop),lower(base));
    assert.equal(upper(fullBottom),upper(base));

    const peaks = change({lipBow:160});
    const round = change({lowerCurve:160});
    assert.ok(upper(peaks)<upper(base)-.1);
    assert.equal(lower(peaks),lower(base));
    assert.equal(upper(round),upper(base));
    // A round lower lip extends at the centre and recedes at both sides.
    const delta = (x,z) => crossings(round,1,z,x)[0]-crossings(base,1,z,x)[0];
    assert.ok(delta(.21,-18.9)<-.25 && delta(2.33,-18.4)>.06 && delta(-2.33,-18.4)>.06);
});

test('natural nose and lips keep the 1.4 sections and can approach the reference separately', () => {
    const sample = edits => {
        const [face] = makeHead({...defaults('head'),...edits});
        return [[.53,-9.10],[1.61,-10.64],[2.62,-9.51],[1.19,-14.83],[.23,-15.92],[.31,-17.67],[.23,-18.81]]
            .map(([x,z])=>crossings(face,1,z,x)[0]);
    };
    const classic=sample({});
    const previous=[-17.43991,-14.76709,-14.92616,-15.19853,-14.85425,-13.91883,-12.11981];
    previous.forEach((y,i)=>assert.ok(Math.abs(classic[i]-y)<.001));
    const nose=sample({noseBlend:100}), lips=sample({lipBlend:100});
    const both=sample({noseBlend:100,lipBlend:100}), mid=sample({noseBlend:50,lipBlend:50});
    assert.ok(nose[2]<classic[2]-.7 && lips[6]<classic[6]-.7);
    assert.deepEqual(nose.slice(3),classic.slice(3));
    assert.deepEqual(lips.slice(0,3),classic.slice(0,3));
    for (const i of [2,4,6]) {
        assert.ok(Math.min(both[i],classic[i])<mid[i] && mid[i]<Math.max(both[i],classic[i]));
    }
});

test('both nose profiles retain two recessed nostrils and their inner lining', () => {
    for (const [noseBlend,x,z] of [[0,1.61,-10.64],[100,1.41,-10.14]]) {
        const face=edits=>makeHead({...defaults('head'),noseBlend,...edits})[0];
        const shallow=face({nostrilDepth:50}), deep=face({nostrilDepth:150});
        const narrow=face({alarWidth:85}), wide=face({alarWidth:115});
        for (const sign of [-1,1]) {
            const a=crossings(shallow,1,z,sign*x), b=crossings(deep,1,z,sign*x);
            assert.ok(b[0]-a[0]>.7 && b[1]-b[0]>5);
            assert.equal(a[1],b[1]);
            const wing = m => crossings(m,1,-9.51,sign*2.62)[0];
            assert.ok(wing(narrow)-wing(wide)>.7);
            assert.ok(crossings(deep,1,-9.1,sign*.53)[0]<b[0]-2);
        }
    }
});

test('the squint preset bends both through-openings while keeping a measurable centre gap', () => {
    const group=groups.head.find(g=>g.shapes?.眯眯眼);
    const preset=Object.fromEntries(group.shapes.眯眯眼.map((v,i)=>[group.fields[i][0],v]));
    for (const scale of [1/3,1/4,1/6]) {
        const p={...defaults('head'),...preset,scale}, unit=neckRadius(scale)/9;
        for (const draft of [false,true]) {
            const [face]=makeHead(p,draft);
            assert.equal(inspect(face),-4);
            assert.ok(Math.abs(face.eye.gap/unit-1.13)<.04);
            assert.ok(face.eye.gap<face.eye.height && face.eye.width>6*unit);
            for (const side of [-1,1]) {
                const open=(x,z)=>crossings(face,1,z*unit,side*x*unit).every(y=>y>0);
                assert.ok(open(8.12,-2.68) && !open(8.12,-3.52));
                assert.ok(open(5.51,-3.4) && !open(5.51,-2.79));
                assert.ok(open(10.91,-3.4) && !open(10.91,-2.74));
            }
        }
    }
});

test('side ears attach to the shell, while cat and rabbit ears share a smooth bare shell', () => {
    const p=defaults('head');
    const [human,elf,cat,rabbit]=[0,1,2,3].map(earType=>makeHead({...p,earType}));
    for (const pair of [elf,cat,rabbit]) {
        assert.deepEqual(pair.map(inspect),[-4,2]);
        assert.deepEqual(pair[0].pocket,human[0].pocket);
        assert.deepEqual(pair[0].eye,human[0].eye);
    }
    assert.deepEqual(elf[1].positions,human[1].positions);
    assert.deepEqual(cat[0].positions,rabbit[0].positions);
    assert.deepEqual(cat[0].indices,rabbit[0].indices);
    assert.ok(extent([elf[0]],0)>60 && extent([cat[0]],0)<38);
    assert.ok(extent(cat,2)>59 && extent(rabbit,2)>80);
    // With the face lying flat, even the extended ear tips clear the rim.
    const flat = m => printPositions(m).filter((_,i)=>i%3===2);
    const floor = m => flat(m).reduce((a,b)=>Math.min(a,b),Infinity);
    assert.equal(floor(elf[0]),floor(human[0]));
    for (const side of [-1,1]) {
        for (const [cap,z,left,mid,right] of [[cat[1],29.88,10.7,14,17.3],[rabbit[1],40.47,8.5,12.9,17.3]]) {
            const front=x=>{
                const y=crossings(cap,1,z,side*x);
                assert.equal(y.length,2);
                assert.ok(y[1]-y[0]>1.2);
                return y[0];
            };
            assert.ok(front(mid)>Math.max(front(left),front(right))+.7);
        }
    }
});

test('printable ear lengths and splay angles work on each attachment and fit the bridge', () => {
    const body=makeBody({...defaults('body'),neckType:1});
    const bytes=parts=>parts.reduce((sum,m)=>sum+m.positions.byteLength+m.indices.byteLength,0);
    for (const earType of [1,2,3]) {
        const p={...defaults('head'),earType,neckType:1,scale:1/3};
        const short=makeHead({...p,earAngle:-12,earLength:80});
        const long=makeHead({...p,earAngle:-12,earLength:125});
        const spread=makeHead({...p,earAngle:18,earLength:125});
        const axis=earType===1 ? 0 : 2;
        assert.ok(extent(long,axis)>extent(short,axis)+3);
        assert.ok(extent(spread,0)>extent(long,0)+3);
        assert.ok(bytes(body)+bytes(spread)<=12*1024*1024);
        assert.deepEqual(spread.map(inspect),[-4,2]);
    }
});

test('magnetic cats and rabbits share a cap, even when length and splay change', () => {
    for (const scale of [1/6,1/4,1/3]) {
        const p={...defaults('head'),scale,earMount:1};
        const cat=makeHead({...p,earType:2,earAngle:18,earLength:80});
        const rabbit=makeHead({...p,earType:3,earAngle:-12,earLength:125});
        assert.deepEqual(cat.map(m=>m.name),['头壳','头盖','左猫耳','右猫耳']);
        assert.deepEqual(rabbit.map(m=>m.name),['头壳','头盖','左兔耳','右兔耳']);
        for (const i of [0,1]) {
            assert.deepEqual(cat[i].positions,rabbit[i].positions);
            assert.deepEqual(cat[i].indices,rabbit[i].indices);
        }
        for (const i of [2,3]) {
            assert.deepEqual(cat[i].earFrame,rabbit[i].earFrame);
            assert.deepEqual(cat[i].earSeat,rabbit[i].earSeat);
            assert.ok(extent([rabbit[i]],2)>extent([cat[i]],2)+10);
        }
        assert.deepEqual(cat.map(inspect),[-4,2,2,2]);
        assert.deepEqual(rabbit.slice(2).map(inspect),[2,2]);
    }
    for (const earType of [0,1]) {
        const p={...defaults('head'),earType};
        assert.deepEqual(makeHead({...p,earMount:1}),makeHead(p));
    }
});

test('ear seats have coaxial blind bores, a keyed flat and a level print surface', () => {
    for (const [scale,diameter,thickness,gap,d,t] of [
        [1/4,3,1,.1,3,1], [1/6,2,.5,.05,2,.5], [1/6,8,3,.2,4,2], [1/4,8,3,.2,6,2.5], [1/3,8,3,.2,8,3]
    ]) {
        const p={...defaults('head'),earType:3,earMount:1,scale,magnetDiameter:diameter,magnetThickness:thickness,magnetGap:gap};
        const spec=earMagnetSpec(p);
        const r=d/2+gap, depth=t+.05;
        assert.equal(spec.bore,2*r);
        assert.equal(spec.depth,depth);
        const [,cap,...ears]=makeHead(p);
        const equal=(a,b)=>assert.ok(Math.abs(a-b)<.0001,a+' ≠ '+b);
        for (const ear of ears) {
            const frame=ear.earFrame;
            const foot={...ear,positions:printPositions(ear)};
            const crown={...cap,positions:printPositions({...cap,earFrame:frame})};
            assert.equal(inspect(foot),2);
            const z=foot.positions.filter((_,i)=>i%3===2);
            const floor=Math.min(...z);
            assert.ok(z.filter(v=>v===floor).length>80);
            // Project the nominal seating centre, independently of both hole meshes.
            const [x,y,top]=frame.map(axis=>axis.reduce((a,v,i)=>a+v*ear.earSeat.origin[i],0));
            const at=(m,r,a)=>crossings(m,2,x+r*Math.cos(a),y+r*Math.sin(a));
            for (const a of [.13,1.48,2.62,3.29,4.67,5.91]) {
                const bottom=at(crown,r-.02,a), roof=at(foot,r-.02,a);
                equal(bottom.at(-1),top-depth);
                equal(roof[0],top+.08+depth);
                assert.ok(bottom.at(-1)-bottom.at(-2)>.85 && roof[1]-roof[0]>.85);
                equal(at(crown,r+.28,a).at(-1),top);
                equal(at(foot,r+.28,a)[0],top+.08);
            }
            // A horizontal section through the D-key: the rear flat
            // stops short of the circular arc and has room to slide on.
            const mid=top-.55*neckRadius(scale)/9;
            const key=crossings(crown,1,mid,x+.012);
            const hole=crossings(foot,1,mid,x+.012);
            assert.ok((y-key[0])-(key.at(-1)-y)>.4);
            assert.ok(Math.abs(key[0]-hole[1]-.20)<.012);
            assert.ok(Math.abs(hole.at(-2)-key.at(-1)-.20)<.012);
        }
    }
});

test('loose ears follow the assembled head without changing the stored print meshes', () => {
    const head={...defaults('head'),earType:3,earMount:1};
    const fit={...defaults('fit'),turn:42};
    for (const neckType of [0,1]) {
        const parts=makeAssembly({head,body:{...defaults('body'),neckType},fit});
        assert.equal(parts.length,22+neckType);
        assert.ok(parts.reduce((n,m)=>n+m.positions.byteLength+m.indices.byteLength,0)<=12*1024*1024);
        const saved=parts.slice(-2).map(m=>printPositions(m)), turned=pose(parts,fit);
        for (let i=0;i<2;i++) {
            const ear=parts.at(i-2);
            assert.deepEqual(ear.joints,parts.at(-3).joints);
            assert.notEqual(ear.positions[0],turned.at(i-2).positions[0]);
            assert.deepEqual(printPositions(ear,false),saved[i]);
        }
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

test('the jaw and cheek stay smooth while dragging and on export', () => {
    const variants = [
        {}, {faceWidth:97,faceLength:107,jaw:84}, {faceWidth:106,faceLength:93,jaw:111},
        {faceWidth:90,faceLength:110,jaw:82}, {faceWidth:110,faceLength:92,jaw:118},
        {faceWidth:90,faceLength:92,jaw:118}, {faceWidth:110,faceLength:110,jaw:82},
        {noseSize:118,mouthWidth:120,lipHeight:125,smile:100}, {noseSize:82,mouthWidth:80,lipHeight:75,smile:-100}
    ];
    for (const variant of variants) {
        const settings = {...defaults('head'), ...variant};
        const [face] = makeHead(settings);
        const [draft] = makeHead(settings,true);
        // Sample vertical profiles just in front of the ear. A sudden reversal
        // in tangent angle here creates a shelf above the neck bearing.
        for (const y of [2.89,4.13]) {
            const profile = mesh => Array.from({length:14}, (_,i) => crossings(mesh,0,y,-15.65+.37*i).at(-1));
            const curve = profile(face), preview = profile(draft);
            for (let i=0;i<curve.length;i++)
                assert.ok(Math.abs(curve[i]-preview[i]) < .01, 'preview drift at y='+y);
            for (const x of [curve,preview]) {
                const angles = x.slice(1).map((v,i) => Math.atan((v-x[i])/.37));
                for (let i=1;i<angles.length;i++) {
                    const turn = angles[i]-angles[i-1];
                    assert.ok(turn>-.08 && turn<.016,'jaw crease at y='+y);
                }
            }
        }
        // Track the same cheek region on narrow and broad faces.
        for (const column of [5.1,6.31,8.13,9.92,11.41]) {
            const x=column*settings.faceWidth/100;
            for (let i=0;i<26;i++) {
                const z=-16.03+.285*i;
                const depth=mesh=>crossings(mesh,1,z,x)[0];
                assert.ok(Math.abs(depth(draft)-depth(face)) < .015, 'cheek drift at x='+x+', z='+z);
            }
        }
    }
});

test('toe pads, raised inner arch and shoe fit preserve both ankle bearings', () => {
    const p=defaults('body'), body=makeBody(p);
    const foot=body[16];
    checkSize(foot,[30.12,69.62,38.18],.06);
    const at=(x,y) => crossings(foot,2,31.6+x,y);
    // The heel and the ball of the foot touch down. The medial arch is
    // higher than the lateral edge, and the instep rises towards the leg.
    for (const y of [-32.03,8.17]) assert.ok(Math.abs(at(.05,y)[0])<.01);
    assert.ok(at(-8.9,-15.2)[0] - at(6.1,-15.2)[0] > 3);
    assert.ok(at(.05,-15.2).at(-1) - at(.05,-32.1).at(-1) > 7);
    const reach=(x,z) => -crossings(foot,1,z,31.6+x)[0];
    const tips=[[-11.6,5.3],[-4,5.9],[2,5.4],[7.12,4.18],[11.57,2.88]].map(([x,z])=>reach(x,z));
    assert.ok(tips[1]>tips[0] && tips[0]>tips[2] && tips[2]>tips[3] && tips[3]>tips[4]);
    for (const [i,x,z] of [[0,-7.25,3.8],[1,-1.36,4.3],[2,4.87,3.81],[3,10,2.86]])
        assert.ok(reach(x,z)<Math.min(tips[i],tips[i+1])-.75);
    const resized=makeBody({...p,footLength:110,footWidth:90});
    for (const i of [16,17]) {
        const part=resized[i];
        assert.ok(extent([part],1)>76 && extent([part],0)<27.3);
        for (let j=0;j<part.positions.length;j+=3) {
            if (body[i].positions[j+1]<-15) continue;
            for (let k=j;k<j+3;k++) assert.equal(part.positions[k],body[i].positions[k]);
        }
    }
});

test('an adjustable S-hook slot clears the specified wire and seats it across the opening', () => {
    const body=defaults('body');
    assert.equal(body.neckType,0);
    for (const [scale,width,wire,options] of [
        [1/3,11,2.2,{}], [1/4,7.5,1.5,{}], [1/6,5,1,{}],
        [1/3,12.1,1.3,{hookWidth:12.1,hookWire:1.3,slotGap:.45}],
        [1/4,6,1.8,{hookWidth:8.8,hookWire:2.6,slotGap:.15}],
        [1/6,5.5,1.2,{hookWidth:12.1,hookWire:2.6,slotGap:.45}]
    ]) {
        const r=neckRadius(scale);
        const settings={...body,scale,neckType:1,...options};
        const parts=makeBody(settings);
        assert.equal(parts.length,19);
        const plate=parts[18];
        assert.equal(plate.name,'S钩脖卡');
        assert.equal(inspect(plate),0);
        assert.equal(plate.hook.width,width);
        assert.equal(plate.hook.wire,wire);
        const flat={...plate,positions:printPositions(plate)};
        assert.deepEqual(flat.positions,printPositions(plate,false));
        checkSize(flat,[1.666*r,1.21*r,.48*r],.001);
        const heights=flat.positions.filter((_,i)=>i%3===2);
        const lowest=Math.min(...heights);
        assert.ok(heights.filter(z=>z===lowest).length>=192);
        // Probe either side of both edges, independent of the metadata in the preview.
        const mid=neckPoint(...parts[0].neckCenter,-plateSeat.tilt)[1];
        const hits=(x,y)=>crossings(flat,2,x,y+mid);
        const halfLength=width/2+settings.slotGap, halfWidth=wire/2+settings.slotGap;
        for (const side of [-1,1]) {
            assert.equal(hits(side*(halfLength-.03),.01).length,0);
            assert.equal(hits(side*(halfLength+.03),.01).length,2);
            assert.equal(hits(.01,side*(halfWidth-.03)).length,0);
            assert.equal(hits(.01,side*(halfWidth+.03)).length,2);
            const groove=hits(.01,side*.36*r).at(-1);
            const rim=hits(.22*r,side*.36*r).at(-1);
            assert.ok(Math.abs(rim-groove-.37*wire)<.01);
        }
        const feed=hookGauge(plate.hook,r,'feed'), turn=hookGauge(plate.hook,r,'turn'), seat=hookGauge(plate.hook,r,'seat');
        for (const gauge of [feed,turn,seat]) assert.equal(inspect(gauge),2);
        checkSize(feed,[width,wire],.001);
        checkSize(turn,[wire,width],.001);
        assert.ok(turn.positions[2]>seat.positions[2]);
        assert.ok(parts.every(p=>p.name!==feed.name));
    }
});

function neckFrame(part,center) {
    const p=part.positions, positions=p.slice();
    for (let i=0;i<p.length;i+=3)
        positions.set(neckPoint(p[i]-center[0],p[i+1]-center[1],p[i+2]-center[2],-plateSeat.tilt),i);
    return {...part,positions};
}

test('the lower bend clears the back of the neck before the upper bend enters the plate', () => {
    // The widest hook with the thinnest wire has the greatest reach.
    // Bring the top to 0.08 neck radii below the underside of the pilot.
    for (const scale of [1/3,1/4,1/6]) {
        for (const height of [90,110]) {
            const p={...defaults('body'),scale,height,neckType:1,hookWidth:12.1,hookWire:1.3};
            const parts=makeBody(p), r=neckRadius(scale);
            const upper=neckFrame(parts[0],parts[0].neckCenter);
            const hook=hookGauge(parts[18].hook,r,'feed');
            const top=Math.max(...hook.positions.filter((_,i)=>i%3===2));
            const dz=(plateSeat.shoulder-plateSeat.depth-.08)*r-top;
            // Probe the tip and flanks of the lower arc on both sides.
            for (const fraction of [-.39,-.2,.001,.2,.39]) {
                const x=fraction*r;
                const z=crossings(hook,2,x,.001*r)[0]+.5*parts[18].hook.wire;
                const wire=crossings(hook,1,z,x), bore=crossings(upper,1,z+dz,x);
                assert.equal(wire.length,2);
                assert.equal(bore.length,4);
                assert.ok(bore[1]<wire[0]-.15 && wire[1]+.15<bore[2]);
            }
        }
    }
});

test('one plate moves from the open neck to the skull ledge and turns with the head', () => {
    for (const [scale,clearance] of [[1/3,.3],[1/4,.15],[1/6,.6]]) {
        const r=neckRadius(scale);
        const head={...defaults('head'),scale,clearance};
        const body={...defaults('body'),scale,clearance,neckType:1};
        const parts=makeAssembly({head,body,fit:{scale}});
        const loose=makeBody(body);
        const center=parts[0].neckCenter;
        assert.equal(parts.length,21);
        assert.deepEqual(parts[19].neckCenter,center);
        assert.equal(inspect(parts[0]),-4);
        assert.equal(inspect(parts[19]),-4);
        assert.deepEqual(parts[19].indices,makeHead({...head,neckType:1})[0].indices);
        assert.equal(parts.filter(m=>m.hook).length,1);
        assert.ok(parts.reduce((sum,m)=>sum+m.positions.byteLength+m.indices.byteLength,0)<=12*1024*1024);
        // Sample the actual mating planes in a frame aligned with the cord.
        for (const [receiver,plate,h] of [
            [neckFrame(loose[0],center),neckFrame(loose[18],center),.44*r],
            [neckFrame(parts[19],center),neckFrame(parts[18],center),1.16*r+clearance]
        ]) {
            for (const x of [-.79,.79]) {
                const bearing=crossings(receiver,2,x*r,.017*r);
                assert.ok(bearing.some(z=>Math.abs(z-h)<.001));
                assert.ok(Math.abs(crossings(plate,2,x*r,.017*r)[0]-h)<.001);
            }
            assert.ok(crossings(receiver,2,.01,.012).every(z=>z<-.4*r || z>2*r));
        }
        const moved=pose(parts,{...defaults('fit'),turn:45});
        assert.deepEqual(moved[0].positions,parts[0].positions);
        for (const i of [18,19,20]) assert.notEqual(moved[i].positions[0],parts[i].positions[0]);
    }
});

test('palette colours round trip through RGB and pasted hex values', () => {
    assert.deepEqual(palette.map(([name])=>name),['纯白','MIA 白','MIA 粉','粉白','黄白','普肌','浅烧','咖啡','烧肌']);
    assert.equal(new Set(palette.map(([,hex])=>hex)).size,palette.length);
    for (const [,hex] of palette) {
        assert.equal(parseColor(hex),hex);
        assert.equal(hexColor(rgb(hex)),hex);
    }
    assert.equal(parseColor(' 0a0Bff '),'#0A0BFF');
    assert.equal(hexColor([0,1,255]),'#0001FF');
    for (const bad of ['','aaa','#ABCDEF00','0xFF00ff','#GG0000','#ab cde'])
        assert.equal(parseColor(bad),null);
    const parts=makeAssembly({head:defaults('head'),body:{...defaults('body'),neckType:1},fit:defaults('fit')});
    const posed=pose(parts,{...defaults('fit'),turn:18,sit:90});
    assert.deepEqual(posed.filter(m=>m.isHead).map(m=>m.name),['头壳','头盖']);
    assert.equal(posed.filter(m=>!m.isHead).length,19);
});

test('leg lengths move the knee and hip independently of the ankle and the opposite segment', () => {
    for (const scale of [1/3,1/4,1/6]) {
        const p={...defaults('body'),scale,height:95,legLength:109};
        const unit=3*scale*.95, body=makeBody(p);
        for (const [thighLength,calfLength] of [[115,100],[100,85],[85,115]]) {
            const edited=makeBody({...p,thighLength,calfLength});
            const [lower,upper,hip]=edited[12].joints.map(j=>j.center[2]);
            const knee=(lower+upper)/2, ankle=27*unit, factor=unit*1.09/100;
            assert.ok(Math.abs(hip-knee-146*thighLength*factor)<1e-5);
            assert.ok(Math.abs(knee-ankle-142*calfLength*factor)<1e-5);
            assert.deepEqual(edited[16].positions,body[16].positions);
            assert.deepEqual(edited[17].positions,body[17].positions);
            assert.ok(pointsOnSphere(edited[8],edited[8].joints[0].center,21.2*unit)>1000);
            for (const [index,length] of [[8,thighLength],[12,calfLength]]) {
                const delta=extent([edited[index]],2)-extent([body[index]],2);
                const expected=(index===8 ? 146 : 142)*(length-100)*factor;
                assert.ok(Math.abs(delta-expected)<.001);
            }
        }
    }
});

test('leg slider previews match the printable parts without moving the saved body', () => {
    const p={...defaults('body'),neckType:1,hips:107,legLength:110,footLength:94};
    const body=makeBody(p);
    const lower=body[1].positions.slice();
    for (const [thighLength,calfLength] of [[85,90],[112,115],[100,100]]) {
        const edit={...p,thighLength,calfLength,thighWidth:115,calfWidth:85};
        const preview=makeBody(edit,false,body);
        const output=makeBody(edit);
        const expected=[1,8,9,10,11,12,13,16,17].map(i=>output[i]);
        assert.deepEqual(preview.map(m=>m.name),expected.map(m=>m.name));
        for (const [i,part] of preview.entries()) {
            assert.deepEqual(part.indices,expected[i].indices);
            assert.equal(part.positions.length,expected[i].positions.length);
            // Translating the pelvis after the Float32 conversion can
            // round its height differently by one unit in the last place.
            assert.ok(part.positions.every((v,j)=>Math.abs(v-expected[i].positions[j])<.00005),part.name);
        }
        assert.deepEqual(body[1].positions,lower);
    }
});

test('local girth edits preserve the ball, sockets, joint passages and the rest of the doll', () => {
    const p=defaults('body'), base=makeBody(p);
    for (const [key,index] of [['thighWidth',8],['calfWidth',12]]) {
        for (const value of [85,115]) {
            const edited=makeBody({...p,[key]:value});
            for (const [i,m] of edited.entries()) {
                if (i!==index && i!==index+1) {
                    assert.deepEqual(m.positions,base[i].positions,m.name);
                    continue;
                }
                const v=m.positions, original=base[i].positions;
                assert.deepEqual(m.indices,base[i].indices);
                assert.deepEqual(m.joints,base[i].joints);
                const mid=index===8 ? 255.16 : 98.34;
                const width=part=>{
                    const hits=crossings(part,0,.04,mid);
                    assert.equal(hits.length,4);
                    return hits.at(-1)-hits[0];
                };
                assert.ok((width(m)-width(base[i]))*Math.sign(value-100)>3);
                const limits=index===8 ? [187,300] : [36,150];
                for (let j=0;j<v.length;j+=3) {
                    assert.equal(v[j+2],original[j+2]);
                    if (v[j+2]<limits[0] || v[j+2]>limits[1]) {
                        assert.equal(v[j],original[j]);
                        assert.equal(v[j+1],original[j+1]);
                    }
                }
            }
        }
    }
});

test('pelvis has a rounded rear rim and a smooth transition into the waist', () => {
    const lower=makeBody(defaults('body'))[1];
    const preview=makeBody(defaults('body'),true)[1];
    assert.deepEqual(preview.positions,lower.positions);
    assert.deepEqual(preview.indices,lower.indices);
    checkSize(lower,[98.87,67.98,103.32],.02);

    const center=[25.6,0,315];
    assert.ok(pointsOnSphere(lower,center,21.5)>700);
    // Follow the outer lip at a fixed radius from the joint axis.
    const rim=t=>crossings(lower,2,center[0]+22.76*Math.sin(t),22.76*Math.cos(t))[0]-center[2];
    const bottom=rim(.004);
    assert.ok(bottom>1.6 && bottom<2.2);
    for (const side of [-1,1]) {
        let previous=bottom;
        for (const a of [.24,.48,.72]) {
            const h=rim(a*side);
            assert.ok(h>previous+.08 && h-previous<2.5);
            previous=h;
        }
    }
    // Check one-millimetre sections on each lobe, across the patch join.
    for (const x of [13.1,16.4,19.1,23.1]) {
        const y=Array.from({length:24},(_,i)=>crossings(lower,1,329.21+i,x).at(-1));
        assert.ok(Math.max(...y)>32 && y[6]-y.at(-1)>2);
        for (let i=0;i<y.length;i++) {
            const opposite=crossings(lower,1,329.21+i,-x).at(-1);
            assert.ok(Math.abs(opposite-y[i])<.0001);
        }
        for (let i=3;i<y.length;i++) {
            const change=y[i]-3*y[i-1]+3*y[i-2]-y[i-3];
            assert.ok(Math.abs(change)<.05);
        }
    }
});

test('the folded thumb clears a wide thigh even when both girth controls are at maximum', () => {
    const body=makeBody({...defaults('body'),hips:110,shoulders:90,armLength:85,limbWidth:115,thighWidth:115,leftHand:3});
    // A plane parallel to Z separates every triangle, including the thumb tip.
    function boundary(part,side) {
        const v=part.positions;
        let far=-Infinity;
        for (let i=0;i<v.length;i+=3)
            far=Math.max(far,side*(v[i]*Math.cos(.67)-v[i+1]*Math.sin(.67)));
        return side*far;
    }
    assert.ok(boundary(body[14],-1)-boundary(body[8],1)>1);
});
