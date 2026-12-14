"""Measure visible eye/mouth motion against the projected, deforming face skin."""
import csv
import hashlib
import json
import math
import re
import subprocess
import tempfile
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw

from comparison import eye_refs, invoke, model_header, walk

FEATURE_KEYS = {"left-eye": "eyelid/iris-placement", "right-eye": "eyelid/iris-placement",
                "mouth": "mouth/interior-clipping"}
SKIN = re.compile(r"^(?:face(?:[\s_-]*base|[0-9]+)?|顔(?:面|ベース)?|フェイス(?:ベース)?)$", re.I)
DECORATION = re.compile(r"shadow|mask|line|contour|design|影|輪郭|マスク", re.I)

# Keep the gaze, blink, and aperture constant throughout the surface test.
# These are authored motion controls, normalized to -1..1 as in comparison.timeline.
KEYS = [(0, 0, 0, 0, 0, 0), (-1, 0, 0, 0, 0, 0), (1, 0, 0, 0, 0, 0),
        (0, -1, 0, 0, 0, 0), (0, 1, 0, 0, 0, 0), (-1, -1, 0, 0, 0, 0),
        (-1, 1, 0, 0, 0, 0), (1, 1, 0, 0, 0, 0), (1, -1, 0, 0, 0, 0),
        (1, 1, .7, .4, -.6, .5), (-1, -1, -.7, -.5, .5, -.6),
        (0, 0, 0, .8, 1, .8), (0, 0, 0, -.8, -1, -.8), (0, 0, 0, 0, 0, 0),
        (0, 0, 0, 0, 1, 0), (0, 0, 0, 0, -1, 0),
        (0, 0, 0, -1, 0, 0), (0, 0, 0, 1, 0, 0), (0, 0, 0, 0, 0, 0)]


def parameter_parts(name, parameters, parts):
    """Follow parameter-to-parameter bindings, preserving the authored model's IDs."""
    pending = [name]
    seen = set()
    result = set()
    while pending:
        key = pending.pop()
        if key in seen or key not in parameters:
            continue
        seen.add(key)
        for b in parameters[key]["bindings"]:
            target = b["node"]
            if target in parts:
                result.add(target)
            elif target in parameters and b["param_name"] in ("X", "Y"):
                pending.append(target)
    return sorted(result)


def roles(doc):
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    parts = {i for i, n in nodes.items() if n["type"] == "Part" and n.get("enabled", True)}
    params = {k: p for p in doc["param"] for k in (p["uuid"], p["name"])}
    features = {label: parameter_parts(key, params, parts) for label, key in
                (("left-eye", "Eye::L::X-Y"), ("right-eye", "Eye::R::X-Y"), ("mouth", "Mouth::Open"))}
    if not all(features.values()):
        raise ValueError("Could not identify a drawable for each gaze and mouth control")
    parents = {c["uuid"]: n["uuid"] for n in nodes.values() for c in n.get("children", [])}
    def ancestors(ids):
        result = set()
        for node_id in ids:
            while node_id in parents:
                node_id = parents[node_id]
                result.add(node_id)
        return result
    ancestry = [ancestors(ids) for ids in features.values()]
    face_bound = set(parameter_parts("Face::Yaw-Pitch", params, parts))
    candidates = []
    for i in parts:
        n = nodes[i]
        name = n["name"].strip()
        if not n.get("mesh", {}).get("indices") or name.startswith("#") or DECORATION.search(name):
            continue
        common = sum(i in row for row in ancestry)
        if SKIN.fullmatch(name) or (common >= 2 and i in face_bound):
            candidates.append((common, int(i in face_bound), int(bool(SKIN.fullmatch(name))), i))
    if not candidates:
        raise ValueError("No face-skin drawable identified by role or shared ancestry")
    return nodes, features, sorted(candidates, reverse=True)


def barycentric(point, a, b, c):
    x, y = point
    det = (b[1]-c[1])*(a[0]-c[0]) + (c[0]-b[0])*(a[1]-c[1])
    if abs(det) < 1e-8:
        return None
    u = ((b[1]-c[1])*(x-c[0]) + (c[0]-b[0])*(y-c[1]))/det
    v = ((c[1]-a[1])*(x-c[0]) + (a[0]-c[0])*(y-c[1]))/det
    return (u, v, 1-u-v)


def attachment(point, triangles, vertices):
    best = None
    for i in range(0, len(triangles), 3):
        tri = triangles[i:i+3]
        weights = barycentric(point, *(vertices[j] for j in tri))
        if weights is not None and min(weights) >= -.002:
            if best is None or min(weights) > min(best[1]):
                best = (tri, weights)
    return best


def surface_point(anchor, vertices):
    tri, weights = anchor
    return [sum(w*vertices[i][axis] for w, i in zip(weights, tri)) for axis in (0, 1)]


def read_meshes(path):
    meshes = {}
    with path.open() as file:
        for row in csv.DictReader(file):
            points = meshes.setdefault((int(row["frame"]), int(row["node"])), {})
            points[int(row["vertex"])] = (float(row["x"]), float(row["y"]))
    return meshes


def visible_feature(on, off, box):
    # A contribution is measured after the renderer's composite, masks and z-sort.
    # The same pose is drawn both times. Weighting by contrast favours painted ink.
    box = tuple(map(round, box))
    rgb = ImageChops.difference(on.crop(box), off.crop(box).convert("RGB"))
    r, g, b = rgb.split()
    delta = ImageChops.lighter(ImageChops.lighter(r, g), b)
    mass = sx = sy = count = 0
    for i, value in enumerate(delta.tobytes()):
        if value < 20:
            continue
        weight = min(value, 120)
        mass += weight
        sx += weight*(i % delta.width + .5)
        sy += weight*(i // delta.width + .5)
        count += 1
    if count < 5:
        return None, count
    return [sx/mass + box[0], sy/mass + box[1]], count


def frame_poses():
    values = []
    for a, b in zip(KEYS, KEYS[1:]):
        values.extend([a, tuple((x+y)/2 for x, y in zip(a, b))])
    values.append(KEYS[-1])
    return values


def body_face_offsets(poses, meshes, face, anchors, separation):
    """Remove only translation, preserving evidence of rotation, scale and shear."""
    neutral = [surface_point(a, meshes[0, face]) for a in anchors]
    result = {}
    for i, (h, p, roll, by, bp, br) in enumerate(poses):
        if h or p or roll or br or not (by or bp):
            continue
        moved = [surface_point(a, meshes[i, face]) for a in anchors]
        result[i] = max(math.dist([b[k]-a[k] for k in (0,1)], [v[k]-u[k] for k in (0,1)])
                        for a,b in zip(neutral,moved) for u,v in zip(neutral,moved))/separation
    return result


def measure(model, renderer, output, size, root):
    doc = model_header(model)
    nodes, features, candidates = roles(doc)
    invoke(renderer, model, {"eyes": eye_refs(doc)}, root/"framing")
    eyes = json.loads((root/"framing/framing.json").read_text())["eyes"]
    sep = math.dist(*eyes)
    if sep <= 0:
        raise ValueError("Degenerate neutral eye separation")
    center = [(l+r)/2 for l, r in zip(*eyes)]
    poses = frame_poses()
    controls = ["Face::Yaw-Pitch", "Face::Roll", "Body::Yaw-Pitch", "Body::Roll",
                "Eye::L::X-Y", "Eye::R::X-Y", "Eye::L::Blink", "Eye::R::Blink", "Mouth::Open"]
    frames = [[0, h, p, r, 0, by, bp, br, 0, 0, 0, 0, 0, 0, 0, 0, 0, .4, 0]
              for h, p, r, by, bp, br in poses]
    plan = dict(parameters=controls, frames=frames, cameras=[[*center, .16*size/sep]],
                fps=24, size=size, hide=[], wires=[], seams=[])
    # The surface pass outputs world-space coordinates; the subsequent camera
    # keeps the whole face in the portrait even when the torso leans.
    invoke(renderer, model, dict(plan, size=128, trace_meshes=[row[-1] for row in candidates]), root/"surface")
    meshes = read_meshes(root/"surface/meshes.csv")
    for rank, row in enumerate(candidates):
        face = row[-1]
        triangles = nodes[face]["mesh"]["indices"]
        vertices = meshes[0, face]
        locators = [attachment(p, triangles, vertices) for p in [center, *eyes]]
        if all(locators):
            if rank+1 < len(candidates) and candidates[rank+1][:-1] == row[:-1]:
                other = candidates[rank+1][-1]
                if all(attachment(p, nodes[other]["mesh"]["indices"], meshes[0, other]) for p in [center, *eyes]):
                    raise ValueError("Two face-skin meshes cover the same landmarks with equal role evidence")
            break
    else:
        raise ValueError("The candidate face skin does not contain the neutral eye positions")
    zoom = .23*size/sep
    cameras = []
    for i in range(len(poses)):
        cx, cy = surface_point(locators[0], meshes[i, face])
        cameras.append([cx, cy+.26*sep, zoom])
    plan.update(cameras=cameras, frames=[[i, *f[1:]] for i, f in enumerate(frames)])
    invoke(renderer, model, plan, root/"on")
    for label, ids in features.items():
        invoke(renderer, model, dict(plan, disable_parts=ids), root/label)
    anchors = {}
    ref = {k: None for k in features}
    limits = {}
    gaps = {k: [] for k in features}
    rows = []
    issues = {}
    unverified = []
    face_travel = {}
    for label, key in (("yaw-left", 1), ("yaw-right", 2), ("pitch-down", 3), ("pitch-up", 4)):
        neutral, posed = meshes[0, face], meshes[2*key, face]
        distances = sorted(math.dist(v, posed[j])/sep for j, v in neutral.items())
        # A fixed model can otherwise score a perfect attachment with no exercised motion.
        travel = distances[int(.75*(len(distances)-1))]
        face_travel[label] = round(travel, 5)
        if travel < .02:
            unverified.append(f"The skin barely moves on {label} ({travel:.3f} eye separations)")
    pose_sheet = Image.new("RGB", (5*180, math.ceil(len(poses)/5)*198), "#36363a")
    for i, cam in enumerate(cameras):
        zoom = cam[2]
        separation_px = zoom*sep
        def to_screen(p):
            return [(p[k]-cam[k])*zoom+size/2 for k in (0, 1)]
        def to_world(p):
            return [(p[k]-size/2)/zoom+cam[k] for k in (0, 1)]
        with Image.open(root/"on"/f"{i}.png") as input_image:
            image = input_image.convert("RGB")
        thumb = image.copy()
        ink = ImageDraw.Draw(thumb)
        tick = max(2, round(size/125))
        measurements = {}
        for index, label in enumerate(features):
            if i == 0:
                estimate = eyes[index] if index < 2 else [center[0], center[1]+.65*sep]
                expected = to_screen(estimate)
            elif label in anchors:
                expected = to_screen(surface_point(anchors[label], meshes[i, face]))
            else:
                continue
            # Broad enough to catch displaced artwork; isolated layer counterfactuals
            # avoid mistaking a strand of hair or an opposite-side eye for the feature.
            dx, dy = ((.84, .68) if i else (.55, .42)) if index<2 else (.88, .86)
            bounds = (max(0,expected[0]-dx*separation_px), max(0,expected[1]-dy*separation_px),
                      min(size,expected[0]+dx*separation_px), min(size,expected[1]+dy*separation_px))
            if bounds[0] >= bounds[2] or bounds[1] >= bounds[3]:
                unverified.append(f"{label} leaves the inspection camera at frame {i}")
                continue
            with Image.open(root/label/f"{i}.png") as hidden:
                actual, area = visible_feature(image, hidden, bounds)
            row = {"visible_pixels":area, "expected_px": expected, "visible_center_px":actual}
            measurements[label] = row
            if actual is None:
                issues.setdefault(FEATURE_KEYS[label], f"{label} has no measurable visible paint at frame {i}")
                continue
            if i == 0:
                anchor = attachment(to_world(actual), triangles, meshes[i, face])
                if not anchor:
                    unverified.append(f"The visible {label} neutral center lies outside the selected skin")
                    continue
                anchors[label] = anchor
                ref[label] = area
                expected = actual
                row["expected_px"] = actual
            elif area < max(5, .07*ref[label]):
                unverified.append(f"{label} has only {area} measurable pixels at frame {i}")
            ratio = math.dist(actual, expected)/separation_px
            row["offset_eye_separations"] = round(ratio, 4)
            gaps[label].append((i, ratio))
            x, y = expected
            ink.line((x-tick,y,x+tick,y),fill=(68,255,244),width=2)
            ink.line((x,y-tick,x,y+tick),fill=(68,255,244),width=2)
            x, y = actual
            ink.ellipse((x-tick,y-tick,x+tick,y+tick),outline=(255,174,45),width=2)
        rows.append({"frame":i, "pose":poses[i], "features":measurements})
        x, y = (i%5)*180, (i//5)*198
        pose_sheet.paste(thumb.resize((180,180), Image.Resampling.LANCZOS), (x,y))
        ImageDraw.Draw(pose_sheet).text((x+2,y+181),f"{i:02d}  H {poses[i][0]:+.1f} V {poses[i][1]:+.1f} R {poses[i][2]:+.1f}")
    pose_sheet.save(output/"face-attachment.jpg", quality=92)
    body_offsets = {}
    if len(anchors) == len(features):
        body_offsets = body_face_offsets(poses, meshes, face, list(anchors.values()), sep)
        frame = max(body_offsets, key=body_offsets.get)
        if body_offsets[frame] > .02:
            issues["body/head-translation"] = (f"Body::Yaw-Pitch alone changes the relative positions of facial "
                f"surface anchors by {body_offsets[frame]:.3f} eye separations at {poses[frame]}")
    for label, samples in gaps.items():
        if not samples:
            unverified.append(f"No matched skin anchors for {label}")
            continue
        worst_frame, peak = max(samples, key=lambda sample: sample[1])
        # Allow natural relief/parallax and shape changes in iris and aperture.
        # Require either a large excursion or a sustained lesser displacement.
        sustained = any(b[0] == a[0]+1 and min(a[1],b[1])>.16 for a,b in zip(samples,samples[1:]))
        limits[label] = {"peak_eye_separations":round(peak,4),"frame":worst_frame}
        if peak>.24 or sustained:
            issues.setdefault(FEATURE_KEYS[label], f"Visible {label} moves {peak:.2f} neutral eye separations from its own face-skin anchor (frame {worst_frame})")
    status = "retake" if issues else ("unverified" if unverified else "pass")
    if unverified:
        issues.setdefault("eyelid/iris-placement", "; ".join(dict.fromkeys(unverified))[:550])
    return dict(status=status, issues=issues, face={"name":nodes[face]["name"],"id":face},
                neutral_eye_separation_px=zoom*sep, skin_travel_eye_separations=face_travel,
                parts=features, maxima=limits, frames=rows, body_face_offsets=body_offsets,
                overlays={"cyan_cross":"projected neutral position on face skin","orange_circle":"visible layer centroid"})


def check_face_attachment(model: Path, renderer: Path, output: Path, size=448):
    """Render and measure the current model. Both retake and unverified must block publication."""
    model, renderer, output = Path(model).resolve(), Path(renderer).resolve(), Path(output)
    output.mkdir(parents=True, exist_ok=True)
    fingerprint = None
    def sha256():
        value = hashlib.sha256()
        with model.open("rb") as file:
            for chunk in iter(lambda: file.read(1024*1024), b""):
                value.update(chunk)
        return value.hexdigest()
    try:
        fingerprint = sha256()
        with tempfile.TemporaryDirectory(dir=output) as temp:
            result = measure(model, renderer, output, size, Path(temp).resolve())
        if sha256() != fingerprint:
            raise ValueError("The model file changed during the face attachment capture")
    except (OSError, KeyError, ValueError, subprocess.CalledProcessError) as error:
        result = {"status":"unverified", "issues":{"eyelid/iris-placement":f"Face attachment could not be measured: {error}"}}
    result["model_sha256"] = fingerprint
    (output/"face-attachment.json").write_text(json.dumps(result, ensure_ascii=False, indent=2))
    return result
