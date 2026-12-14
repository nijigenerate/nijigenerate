"""Fit a blink-driven corneal reflection to the character's own iris artwork."""
import copy
import io
import math
import re
import statistics

from PIL import Image

from common_checks import LIGHT, destinations
from comparison import model_header, walk

IRIS_ART = re.compile(r'iris|irides|eye.?ball|虹彩|アイリス|瞳|黒目', re.I)
SEPARATE_ART = re.compile(r'pupil|shadow|tear|white|sclera|瞳孔|影|白目|涙|ライト|光', re.I)
CORNEAL = re.compile(r'cornea|角膜', re.I)


def iris_meshes(doc):
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    params = {p["uuid"]: p for p in doc["param"]}
    by_name = {p["name"]: p for p in params.values()}
    result = {}
    for side in ("L", "R"):
        gaze = by_name.get(f"Eye::{side}::X-Y")
        found = set()
        for axis in (0, 1):
            for target, prop, _, _ in destinations(gaze, params, nodes, axis):
                if prop.startswith("transform.") or prop == "deform":
                    found.update(n["uuid"] for n in walk(target) if n["type"] == "Part" and
                                 IRIS_ART.search(n["name"]) and n.get("enabled", True) and
                                 not any(p.search(n["name"]) for p in (LIGHT, SEPARATE_ART, CORNEAL)))
        result[side] = sorted(found)
    return result


class TextureTable:
    """Index existing bytes without decoding or rewriting unrelated textures."""
    def __init__(self, path):
        self.path = path
        self.slots = []
        self.added = []
        with path.open('rb') as f:
            f.seek(8)
            f.seek(int.from_bytes(f.read(4), 'big'), 1)
            self.start = f.tell()
            if f.read(8) != b'TEX_SECT':
                raise ValueError('Missing embedded texture table')
            count = int.from_bytes(f.read(4), 'big')
            size = path.stat().st_size
            for _ in range(count):
                length = int.from_bytes(f.read(4), 'big')
                if not f.read(1) or length > size - f.tell():
                    raise ValueError('Incomplete texture table')
                self.slots.append((f.tell(), length))
                f.seek(length, 1)
            self.end = f.tell()

    def image(self, index):
        if not 0 <= index < len(self.slots):
            raise ValueError('Missing artwork texture')
        start, length = self.slots[index]
        with self.path.open('rb') as f:
            f.seek(start)
            with Image.open(io.BytesIO(f.read(length))) as im:
                return im.convert('RGBA')

    def append(self, art):
        memory = io.BytesIO()
        art.save(memory, format='TGA', compression='tga_rle')
        self.added.append(memory.getvalue())
        return len(self.slots)+len(self.added)-1

    def write(self, original, out):
        import shutil
        original.seek(self.start+12)
        out.write(b'TEX_SECT'+(len(self.slots)+len(self.added)).to_bytes(4, 'big'))
        left = self.end-original.tell()
        while left:
            data = original.read(min(left, 1024*1024))
            if not data:
                raise ValueError('Incomplete texture payload')
            out.write(data)
            left -= len(data)
        for blob in self.added:
            out.write(len(blob).to_bytes(4, 'big')+b'\x01'+blob)
        shutil.copyfileobj(original, out)


def corneal_art(iris, side):
    alpha = iris.getchannel('A')
    scale = min(5, 230/max(1, alpha.width), 512/max(alpha.size))
    alpha = alpha.resize(tuple(max(1, round(scale*n)) for n in alpha.size), Image.Resampling.LANCZOS)
    box = alpha.point(lambda a: 255 if a>122 else 0).getbbox()
    if not box or min(box[2]-box[0], box[3]-box[1]) < 4:
        raise ValueError('No readable iris silhouette')
    left, top, right, bottom = box
    w, h = right-left-1, bottom-top-1
    mid = .48 if side=='L' else .52
    source = alpha.load()
    layer = Image.new('L', alpha.size)
    pixels = layer.load()
    # A curved streak follows the lower cornea. Clip the streak and the small glint
    # to the actual painted iris alpha, including its asymmetry and transparent cutouts.
    for iy in range(top, bottom):
        y = (iy-top)/h
        for ix in range(left, right):
            x = (ix-left)/w
            arc = .57+.13*(1-((x-mid)/.31)**2)+.04*(x-mid)
            streak = math.exp(-.5*((x-mid)/.19)**4-.5*((y-arc)/.041)**2)
            glint = math.exp(-.5*((x-mid-.27)/.047)**2-.5*((y-.55)/.048)**2)
            rim = math.exp(-.5*((x-mid)/.22)**2-.5*((y-arc)/.087)**2)
            coverage = min(1, max(0, (source[ix,iy]/255-.12)/.7))
            pixels[ix,iy] = round(255*coverage*min(1,.93*streak+.69*glint+.17*rim))
    colors = [layer.point(lambda a, color=color: round(color*a/255)) for color in (242,251,255)]
    return Image.merge('RGBA', (*colors, layer))


def reference_opacity(references, receiver):
    peaks, rests = [], []
    for path in references:
        d = model_header(path)
        nodes = {n['uuid']:n for n in walk(d['nodes'])}
        params = {key:p for p in d['param'] for key in (p['name'],p['uuid'])}
        for side in ('L','R'):
            gate, *_ = receiver(side, params, nodes, require_lashes=False)
            b = [b for b in gate['bindings'] if b['param_name']=='opacity'
                 and CORNEAL.search(nodes.get(b['node'],{}).get('name',''))]
            if len(b)!=1:
                raise ValueError('No identifiable corneal response in reference')
            weights = b[0]['values']
            peaks.append(weights[-1][-1]); rests.append(weights[gate['axis_points'][0].index(.5)][-1])
    if not all(0 <= v <= 1 for v in peaks+rests):
        raise ValueError('Invalid reference opacity')
    return max(peaks), min(.025,statistics.median(rests))


def repair_reflections(doc, textures, references, receiver, sides=('L','R')):
    peak, rest = reference_opacity(references, receiver)
    nodes = {n['uuid']:n for n in walk(doc['nodes'])}
    parents = {c['uuid']:n for n in nodes.values() for c in n.get('children',[])}
    params = {key:p for p in doc['param'] for key in (p['name'],p['uuid'])}
    used = set(nodes) | {p['uuid'] for p in doc['param']}
    applied = False
    claimed = set()
    for side in ('L','R'):
        if side not in sides:
            continue
        gate,white,_,_ = receiver(side, params, nodes, require_lashes=False)
        gaze = params[f'Eye::{side}::X-Y']
        layers = {b['node']:nodes[b['node']] for b in gaze['bindings'] if b['node'] in nodes
                  and b['param_name']=='deform' and nodes[b['node']]['type']=='Part' and nodes[b['node']].get('enabled',True)}
        irises = [n for n in layers.values() if IRIS_ART.search(n['name']) and not
                  (LIGHT.search(n['name']) or SEPARATE_ART.search(n['name']) or CORNEAL.search(n['name']))]
        if len(irises)!=1 or irises[0]['uuid'] in claimed:
            raise ValueError('Cannot identify distinct gaze-bound iris artwork')
        iris = irises[0]
        claimed.add(iris['uuid'])
        matches = [n for n in parents[iris['uuid']]['children'] if CORNEAL.search(n['name']) and
                   (n['uuid'] in layers or any(b['node']==n['uuid'] for b in gate['bindings']))]
        if len(matches)>1:
            raise ValueError('Ambiguous existing corneal artwork')
        if matches:
            node = matches[0]
            if node['mesh']!=iris['mesh'] or node['transform']!=iris['transform']:
                raise ValueError('Existing reflection has incompatible geometry')
        else:
            node = copy.deepcopy(iris)
            new_id = next(i for i in range(1, 0xffffffff) if i not in used)
            used.add(new_id)
            node.update(uuid=new_id,name=f'Corneal reflection::{side}',children=[],zsort=iris['zsort']-.35,
                        opacity=1,blend_mode='Normal')
            node.pop('weldedLinks',None)
            parents[iris['uuid']]['children'].append(node)
            for p in doc['param']:
                if p is gate:
                    continue
                p['bindings'].extend([dict(copy.deepcopy(b),node=new_id) for b in p['bindings']
                                      if b['node']==iris['uuid'] and b['param_name'] not in ('opacity','zSort','zsort')])
            applied = True
        masks = copy.deepcopy(node.get('masks',[]))
        for mask in iris.get('masks',[]):
            if mask not in masks:
                masks.append(copy.deepcopy(mask))
        white_mask = {'source':white['uuid'],'mode':'Mask'}
        if white_mask not in masks:
            masks.append(white_mask)
        if node.get('masks') != masks:
            node['masks'] = masks
            applied = True
        art = corneal_art(textures.image(iris['textures'][0]), side)
        old = textures.image(node['textures'][0])
        if art.size!=old.size or art.tobytes()!=old.tobytes():
            node['textures'][0] = textures.append(art)
            applied = True
        vertices = node['mesh']['verts']
        xs,ys = vertices[::2],vertices[1::2]
        cx,cy = statistics.mean(xs),statistics.mean(ys)
        sx,sy = max(xs)-min(xs),max(ys)-min(ys)
        ax,ay = gate['axis_points']
        def response(k, opening):
            pulse = 2*k-1
            if pulse < 0:
                return rest*(1+pulse)*opening
            return (rest+(peak-rest)*pulse)*opening*(1+.6*(1-opening))
        values = {'opacity':[[round(response(k,y),5) for y in ay] for k in ax],
                  'deform':[[[[round(((x-cx)*.105+sx*.022)*(2*k-1)*y,5),
                                round((-(v-cy)*.13-sy*.035)*(2*k-1)*y,5)]
                               for x,v in zip(xs,ys)] for y in ay] for k in ax]}
        for channel, samples in values.items():
            b = next((b for b in gate['bindings'] if b['node']==node['uuid'] and b['param_name']==channel), None)
            if b is None:
                b = dict(node=node['uuid'], param_name=channel)
                gate['bindings'].append(b)
            applied |= b.get('values') != samples
            b.update(values=samples,isSet=[[True]*len(ay) for _ in ax],interpolate_mode='Linear')
    return applied
