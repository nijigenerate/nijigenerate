"""Propose an issue-specific corneal or lash repair on an existing two-eye blink rig."""
import copy
import json
import math
import os
import re
import shutil
import statistics
import tempfile
from pathlib import Path

from common_checks import LASH, destinations, varying
from comparison import model_header, walk
from repair_reflection import TextureTable, iris_meshes, repair_reflections

WHITE = re.compile(r'sclera|white|白目', re.I)
EXCLUDE = re.compile(r'lower|bottom|shadow|mask|reflection|tear|下ま|下瞼|下睫|下.*毛|影|マスク|反射', re.I)


def eye_receiver(side, parameters, nodes, require_lashes=True):
    """Require the blink motor and the separate aperture input to converge on the same gate."""
    blink = parameters[f'Eye::{side}::Blink']
    bindings = blink['bindings']
    motors = [nodes[b['node']] for b in bindings if b['node'] in nodes and b['param_name'] == 'transform.t.x'
              and nodes[b['node']]['type'] == 'SimplePhysics' and nodes[b['node']].get('enabled', True)
              and nodes[b['node']].get('output_scale', [0])[0] and varying(b, 0)]
    if len(motors) != 1:
        raise ValueError('A unique horizontal blink motor is required')
    driver = parameters[motors[0]['param']]
    gated_by_blink = {b['node'] for b in bindings if b['param_name'] == 'Y' and varying(b, 0)
                      and all(abs(v-1) < .001 for v in b['values'][0]) and all(abs(v) < .001 for v in b['values'][-1])}
    gates = [parameters[b['node']] for b in driver['bindings'] if b['param_name'] == 'X'
             and b['node'] in gated_by_blink and varying(b, 0)]
    if len(gates) != 1:
        raise ValueError('No independently opened lash receiver')
    gate = gates[0]
    if gate['min'] != [-1, 0] or gate['max'] != [1, 1] or gate['defaults'] != [0, 1]:
        raise ValueError('Unsupported response gate axes')
    parts = {b['node']: nodes[b['node']] for b in bindings if b['node'] in nodes and b['param_name'] == 'deform'
             and nodes[b['node']]['type'] == 'Part' and nodes[b['node']].get('enabled', True)}
    whites = [n for n in parts.values() if WHITE.search(n['name']) and not EXCLUDE.search(n['name'])]
    lashes = {i: n for i, n in parts.items() if LASH.search(n['name']) and not EXCLUDE.search(n['name'])}
    existing = [b for b in gate['bindings'] if b['node'] in lashes and b['param_name'] == 'deform']
    if len(whites) != 1 or (require_lashes and not existing):
        raise ValueError('Missing eye white or existing lash artwork on the physics output')
    return gate, whites[0], lashes, existing


def geometry(doc, require_lashes=True):
    """Map drawable vertices and vectors from their local pivots into one frontal plane."""
    nodes = {n['uuid']: n for n in walk(doc['nodes'])}
    parameters = {key: p for p in doc['param'] for key in (p['name'], p['uuid'])}
    parents = {c['uuid']: n['uuid'] for n in nodes.values() for c in n.get('children', [])}
    matrices = {}

    def frame(node):
        key = node['uuid']
        if key in matrices:
            return matrices[key]
        t = node['transform']
        if node.get('lockToRoot') or any(abs(x) > 1e-6 for x in t['rot'][:2]):
            raise ValueError('Nonplanar or independently rooted eye attachment')
        x, y = t['trans'][:2]
        sx, sy = t['scale']
        angle = t['rot'][2]
        a, b = math.cos(angle)*sx, -math.sin(angle)*sy
        c, d = math.sin(angle)*sx, math.cos(angle)*sy
        if key in parents:
            A, B, C, D, X, Y = frame(nodes[parents[key]])
            a, b, c, d, x, y = A*a+B*c, A*b+B*d, C*a+D*c, C*b+D*d, A*x+B*y+X, C*x+D*y+Y
        if not all(map(math.isfinite, (a,b,c,d,x,y))) or abs(a*d-b*c) < 1e-6:
            raise ValueError('Invalid lash pivot')
        matrices[key] = a, b, c, d, x, y
        return matrices[key]

    def points(n):
        a,b,c,d,x,y = frame(n)
        v = n['mesh']['verts']
        if len(v) < 6 or len(v) % 2 or n['mesh'].get('origin', [0,0]) != [0,0]:
            raise ValueError('Unsupported lash mesh coordinates')
        return [(a*u+b*w+x, c*u+d*w+y) for u,w in zip(v[::2],v[1::2])]

    eyes = [eye_receiver(side, parameters, nodes, require_lashes) for side in ('L','R')]
    if eyes[0][0] is eyes[1][0] or eyes[0][2].keys() & eyes[1][2].keys():
        raise ValueError('Shared eye receiver')
    whites = [points(white) for _,white,_,_ in eyes]
    centers = [tuple((min(k)+max(k))/2 for k in zip(*vertices)) for vertices in whites]
    dx,dy = (centers[0][i]-centers[1][i] for i in range(2))
    span = math.hypot(dx,dy)
    if span < 1 or abs(dx) < .7*span:
        raise ValueError('Ambiguous frontal eye orientation')
    across = (dx/span, dy/span)
    down = (-across[1], across[0]) if across[0]>0 else (across[1], -across[0])
    for side,(gate,_,lashes,existing) in enumerate(eyes):
        outward = tuple(k*(1 if side == 0 else -1) for k in across)
        def project(pt):
            return (sum(u*v for u,v in zip(pt,outward)), sum(u*v for u,v in zip(pt,down)))
        xs,ys = zip(*(project(pt) for pt in whites[side]))
        width,height = max(xs)-min(xs), max(ys)-min(ys)
        if not 1 < width < span or not 1 < height < width*1.5:
            raise ValueError('Ambiguous eye extent')
        yield gate,lashes,existing,frame,points,project,outward,down,width,height,(min(xs)+max(xs))/2,max(ys)


def reference_strength(path):
    strengths = []
    for _,lashes,bindings,frame,_,_,_,_,width,_,_,_ in geometry(model_header(path)):
        amplitudes = []
        for b in bindings:
            a,bx,c,d,_,_ = frame(lashes[b['node']])
            for x,y in b['values'][-1][-1]:
                amplitudes.append(math.hypot(a*x+bx*y,c*x+d*y)/width)
        strengths.append(max(amplitudes))
    if not all(math.isfinite(v) and 0 < v < .5 for v in strengths):
        raise ValueError('Unusable reference lash excursion')
    return statistics.median(strengths)


def smooth(x):
    x = min(1, max(0, x))
    return x*x*(3-2*x)


def repair_lashes(doc, references, sides=('L','R')):
    # The visible outer-tip excursion in the reviewed repair was about four times the
    # weak rest-to-peak response; bound it to a fraction of the target's own eye width.
    strength = min(.18, max(.13, 4*statistics.median(reference_strength(r) for r in references)))
    changed = False
    for side, eye in zip(('L','R'), geometry(doc, require_lashes=False), strict=True):
        if side not in sides:
            continue
        gate,lashes,bindings,frame,points,project,outward,down,width,height,center,bottom = eye
        ax,ay = gate['axis_points']
        if not all(x in ax for x in (0,.5,1)) or not all(y in ay for y in (0,1)):
            raise ValueError('Lash tip outside the measurable eye extent')
        peak_weight = 0.0
        for node in lashes.values():
            a,b,c,d,_,_ = frame(node)
            det = a*d-b*c
            offsets = []
            for pos in points(node):
                x,y = project(pos)
                t = (x-center-.03*width)/(.46*width)
                w = (smooth(t)+.58*min(.42,max(0,t-1)))*smooth((bottom-y)/(.50*height))
                peak_weight = max(peak_weight, w)
                dx,dy = [strength*width*w*(.15*u-v) for u,v in zip(outward,down)]
                offsets.append(((d*dx-b*dy)/det, (a*dy-c*dx)/det))
            values = []
            for key in ax:
                response = (2*key-1)*(.48 if key < .5 else 1)
                values.append([[[round(u*response*opened, 5), round(v*response*opened, 5)]
                                for u,v in offsets] for opened in ay])
            target = next((binding for binding in bindings if binding['node']==node['uuid']), None)
            if target is None:
                target = {'node':node['uuid'], 'param_name':'deform'}
                gate['bindings'].append(target)
            changed |= target.get('values') != values
            target.update(values=values, isSet=[[True]*len(ay) for _ in ax], interpolate_mode='Linear')
        if peak_weight < .45:
            raise ValueError('Lash tip outside the measurable eye extent')
    return changed


def restore_blink_input(doc, side, reference):
    """Reconstruct an absent receiver using only the reference control topology, never its drawable IDs."""
    def index(d):
        nodes = {n['uuid']: n for n in walk(d['nodes'])}
        return nodes, {k:p for p in d['param'] for k in (p['uuid'],p['name'])}

    nodes, params = index(doc)
    blink = params[f'Eye::{side}::Blink']
    if any(n['type'] == 'SimplePhysics' for n, *_ in destinations(blink, params, nodes)):
        return False
    if any(nodes.get(b['node'], {}).get('type') == 'SimplePhysics' for b in blink['bindings']):
        raise ValueError('Partially connected blink receiver requires mapping existing controls')
    rnodes, rparams = index(reference)
    gate, white, _, _ = eye_receiver(side, rparams, rnodes)
    rblink = rparams[blink['name']]
    motor, = [rnodes[b['node']] for b in rblink['bindings'] if b['param_name']=='transform.t.x'
              and rnodes.get(b['node'], {}).get('type')=='SimplePhysics' and varying(b,0)]
    driver = rparams[motor['param']]
    if (motor not in reference['nodes'].get('children', []) or motor.get('children') or
            motor['transform']['trans'] != [0,0,0] or blink['min'] != rblink['min'] or blink['max'] != rblink['max']):
        raise ValueError('Unsupported motor frame or blink aperture')
    target_white, = [nodes[i] for i in {b['node'] for b in blink['bindings'] if b['param_name']=='deform'}
                     if i in nodes and nodes[i]['type']=='Part' and WHITE.search(nodes[i]['name'])
                     and not EXCLUDE.search(nodes[i]['name']) and nodes[i].get('enabled', True)]
    def width(n, d):
        parents = {c['uuid']: p for p in walk(d['nodes']) for c in p.get('children', [])}
        verts = n['mesh']['verts'][::2]
        span = max(verts)-min(verts)
        while n['uuid'] in parents:
            t = n['transform']
            if n.get('lockToRoot') or any(abs(v)>1e-5 for v in t['rot']):
                raise ValueError('Ambiguous ocular scale')
            span *= abs(t['scale'][0])
            n = parents[n['uuid']]
        if not math.isfinite(span) or span <= 0:
            raise ValueError('Degenerate ocular frame')
        return span
    scale = width(target_white, doc)/width(white, reference)
    used = set(nodes) | {p['uuid'] for p in doc['param']}
    ids = (i for i in range(1, 2**32-1) if i not in used)
    new_motor, new_driver, new_gate = copy.deepcopy((motor,driver,gate))
    new_motor['uuid'], new_driver['uuid'], new_gate['uuid'] = next(ids), next(ids), next(ids)
    new_motor['name'] = new_driver['name'] = f'Blink physics::{side}'
    new_gate['name'] = f'Blink response::{side}'
    if any(name in params for name in (new_driver['name'], new_gate['name'])):
        raise ValueError('Existing named blink control needs reconnection')
    new_motor['param'] = new_driver['uuid']
    new_motor['length'] *= scale
    route, = [b for b in new_driver['bindings'] if b['node']==gate['uuid'] and b['param_name']=='X']
    route['node'] = new_gate['uuid']
    new_driver['bindings'], new_gate['bindings'] = [route], []
    ax, ay = blink['axis_points']
    def attach(original_id, prop, new_id, multiplier):
        source, = [b for b in rblink['bindings'] if b['node']==original_id and b['param_name']==prop]
        start, end = source['values'][0][0], source['values'][-1][0]
        if any(abs(v-(start+(end-start)*x)) > 1.e-4 for x,col in zip(rblink['axis_points'][0],source['values'],strict=True)
               for v in col):
            raise ValueError('Reference blink input depends on a separate expression axis')
        blink['bindings'].append(dict(node=new_id,param_name=prop,interpolate_mode='Linear',
            values=[[(start+(end-start)*x)*multiplier for _ in ay] for x in ax], isSet=[[True]*len(ay) for _ in ax]))
    attach(motor['uuid'], 'transform.t.x', new_motor['uuid'], scale)
    attach(gate['uuid'], 'Y', new_gate['uuid'], 1.)
    doc['nodes'].setdefault('children', []).append(new_motor)
    doc['param'].extend([new_driver, new_gate])
    return True


def fix_iris_motion(doc, sides):
    nodes = {n['uuid']: n for n in walk(doc['nodes'])}
    params = {key:p for p in doc['param'] for key in (p['uuid'],p['name'])}
    changed = False
    for side, ids in iris_meshes(doc).items():
        if side not in sides:
            continue
        gate, *_ = eye_receiver(side, params, nodes, require_lashes=False)
        neutral = gate['axis_points'][0].index(.5)
        for b in gate['bindings']:
            if b['node'] in ids and (b['param_name']=='deform' or b['param_name'].startswith('transform.')) and varying(b,0):
                if not all(b['isSet'][neutral]):
                    raise ValueError('Unresolved neutral iris geometry')
                b['values'] = [copy.deepcopy(b['values'][neutral]) for _ in b['values']]
                b['isSet'] = [[True]*len(b['values'][neutral]) for _ in b['values']]
                changed = True
    return changed


def propose_blink(source: Path, destination: Path, issues: dict, references: list[Path], metrics=None) -> bool:
    """Write a candidate only. Missing artwork or unresolved controls require an editor."""
    def affected(key):
        if key not in issues:
            return set()
        reason = issues[key]
        if isinstance(reason,dict):
            reason = reason.get("reason","")
        return set(re.findall(r'\b([LR]):', str(reason))) or {'L','R'}
    drift = {m["side"] for m in (metrics or {}).get("fixed_gaze",{}).values() if m["max_drift"] > m["tolerance"]}
    lash = affected('eye-motion/lash-lag')
    light = affected('eye-motion/local-reflection') | (affected('eye-motion/reopening-moisture') - drift)
    if (not (lash or light or drift) or (not references and not drift)
            or source.resolve() == destination.resolve()):
        return False
    if not source.is_file() or any(not ref.is_file() for ref in references):
        return False
    try:
        doc = model_header(source)
        textures = None
        changed = fix_iris_motion(doc, drift) if drift else False
        if references and (lash or light):
            reference = model_header(references[0])
            rebuilt = {side for side in sorted(lash | light) if restore_blink_input(doc,side,reference)}
            if light or rebuilt:
                textures = TextureTable(source)
                changed = repair_reflections(doc,textures,references,eye_receiver,light | rebuilt) or changed
            if lash or rebuilt:
                changed = repair_lashes(doc,references,lash | rebuilt) or changed
            changed = changed or bool(rebuilt)
        if not changed:
            return False
    except (ValueError, TypeError, KeyError, IndexError, ZeroDivisionError):
        return False
    data = json.dumps(doc,ensure_ascii=False,separators=(',',':'),allow_nan=False).encode()
    destination.parent.mkdir(parents=True,exist_ok=True)
    with source.open('rb') as original, tempfile.NamedTemporaryFile(dir=destination.parent,delete=False) as out:
        staging = Path(out.name)
        try:
            tag = original.read(8)
            original.seek(int.from_bytes(original.read(4),'big'),os.SEEK_CUR)
            out.write(tag+len(data).to_bytes(4,'big')+data)
            if textures is None:
                shutil.copyfileobj(original,out)
            else:
                textures.write(original,out)
            out.flush()
            os.replace(staging,destination)
        finally:
            staging.unlink(missing_ok=True)
    return True
