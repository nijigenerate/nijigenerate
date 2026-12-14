"""Propose a reference-guided repair for a measured, isolated rear-skull deformation."""
import csv
import hashlib
import json
import math
import os
import shutil
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from comparison import invoke, model_header, walk
from skull_checks import ITEM, faults, resolve_parts


def skull_rig(document):
    faces, caps, kind, _ = resolve_parts(document)
    if kind != "skull" or len(faces) != 1 or len(caps) != 1:
        return None
    nodes = {n["uuid"]: n for n in walk(document["nodes"])}
    parents = {c["uuid"]: n for n in nodes.values() for c in n.get("children", [])}
    grid = parents.get(caps[0], {})
    param = next((p for p in document["param"] if p["name"] == "Face::Yaw-Pitch"), None)
    if not param or grid.get("type") != "GridDeformer":
        return None
    return nodes[faces[0]], nodes[caps[0]], grid, param


def artwork(path, parts):
    """Texture indices can change on native save. Compare the actual embedded images."""
    indices = [p["textures"][0] for p in parts]
    found = {}
    with path.open("rb") as f:
        f.seek(8)
        f.seek(int.from_bytes(f.read(4), "big"), 1)
        if f.read(8) != b"TEX_SECT":
            return None
        for index in range(int.from_bytes(f.read(4), "big")):
            size = int.from_bytes(f.read(4), "big")
            encoding = f.read(1)
            if index in indices:
                data = f.read(size)
                if not size or len(data) != size:
                    return None
                found[index] = (encoding, hashlib.sha256(data).digest())
                if all(i in found for i in indices):
                    return [found[i] for i in indices]
            else:
                f.seek(size, 1)
    return None


def write_model(source, document, destination):
    with source.open("rb") as original, destination.open("xb") as output:
        output.write(original.read(8))
        original.seek(int.from_bytes(original.read(4), "big"), 1)
        data = json.dumps(document, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode()
        output.write(len(data).to_bytes(4, "big"))
        output.write(data)
        shutil.copyfileobj(original, output)


def sample(renderer, path, frames, parts, directory):
    ids = [p["uuid"] for p in parts]
    invoke(renderer, path, dict(cameras=[[0, 0, 1]], size=32, fps=30,
           parameters=["Face::Yaw-Pitch"], frames=frames, trace_meshes=ids,
           hide=[], wires=[], seams=[]), directory)
    points = {}
    with (directory/"meshes.csv").open() as stream:
        for row in csv.DictReader(stream):
            key = int(row["frame"]), int(row["node"])
            points.setdefault(key, []).append((float(row["x"]), float(row["y"])))
    return [[points[frame, part] for part in ids] for frame in range(len(frames))]


def center(points):
    return tuple(sum(axis)/len(points) for axis in zip(*points))


def centered(points):
    x, y = center(points)
    return [(a-x, b-y) for a, b in points]


def transform(point, matrix):
    x, y = point
    a, b, c, d = matrix
    return x*a+y*c, x*b+y*d


def multiply(a, b):
    return (*transform(a[:2], b), *transform(a[2:], b))


def inverse(matrix):
    a, b, c, d = matrix
    det = a*d-b*c
    if abs(det) < 1e-10:
        raise ValueError("Degenerate skull projection")
    return d/det, -b/det, -c/det, a/det


def linear_fit(source, target):
    """Two-dimensional least squares in the row-vector convention of INX vertices."""
    xx = xy = yy = xu = xv = yu = yv = 0.
    for (x, y), (u, v) in zip(source, target, strict=True):
        xx += x*x
        xy += x*y
        yy += y*y
        xu += x*u
        xv += x*v
        yu += y*u
        yv += y*v
    return multiply(inverse((xx, xy, xy, yy)), (xu, xv, yu, yv))


def project_skull(matrix):
    """Keep rotation and constrain only the stretches (the singular values)."""
    a, b, c, d = matrix
    if a*d-b*c <= 0:
        raise ValueError("Reflected or collapsed skull")
    xx, xy, yy = a*a+c*c, a*b+c*d, b*b+d*d
    theta = .5*math.atan2(2*xy, xx-yy)
    ct, st = math.cos(theta), math.sin(theta)
    hi = math.hypot(a*ct+b*st, c*ct+d*st)
    lo = math.hypot(b*ct-a*st, d*ct-c*st)
    if min(hi, lo) < 1e-8:
        raise ValueError("Degenerate cranial shape")
    high, low = (max(.90, min(1.07, s))/s for s in (hi, lo))
    off = (high-low)*ct*st
    return multiply(matrix, (high*ct*ct+low*st*st, off, off, high*st*st+low*ct*ct))


def propose_skull(source: Path, destination: Path, report: dict, reference: Path) -> bool:
    """Write a separate candidate only for a measured pitch defect with matching artwork."""
    from harness import digest, executable

    source, destination, reference = (Path(p).resolve() for p in (source, destination, reference))
    if destination.exists() or destination in (source, reference) or ITEM not in report.get("issues", {}):
        return False
    models = report.get("models", {})
    current, auto = models.get("candidate", {}), models.get("auto", {})
    if (report.get("status") == "unverified" or current.get("kind") != "skull"
            or auto.get("kind") != "skull" or digest(source) != current.get("sha256")
            or digest(reference) != auto.get("sha256")):
        return False
    defects = faults(current, auto)
    if not any("separated" not in reason and abs(pose[1]) > .05
               for reason, (_, _, pose) in defects.items()):
        return False
    doc, refdoc = model_header(source), model_header(reference)
    rig, ref_rig = skull_rig(doc), skull_rig(refdoc)
    if not rig or not ref_rig:
        return False
    face, cap, grid, param = rig
    ref_face, ref_cap, ref_grid, ref_param = ref_rig
    if (len(grid["children"]) != 1 or cap.get("children")
            or any(grid.get(k) != ref_grid.get(k) for k in ("grid_axis_x", "grid_axis_y", "formation"))
            or face["mesh"] != ref_face["mesh"] or cap["mesh"] != ref_cap["mesh"]
            or param["axis_points"] != ref_param["axis_points"]):
        return False
    art = artwork(source, [face, cap])
    if art is None or art != artwork(reference, [ref_face, ref_cap]):
        return False
    ax, ay = param["axis_points"]
    if .5 not in ax or .5 not in ay:
        return False
    bindings = {}
    saved = {}
    expected = {cap["uuid"]: len(cap["mesh"]["verts"])//2,
                grid["uuid"]: len(grid["grid_axis_x"])*len(grid["grid_axis_y"])}
    for node, count in expected.items():
        matches = [b for b in param["bindings"] if b["node"] == node and b["param_name"] == "deform"]
        if len(matches) != 1:
            return False
        binding = matches[0]
        data = binding["values"]
        if (len(data) != len(ax) or any(len(row) != len(ay) for row in data)
                or any(len(key) != count for row in data for key in row)
                or binding.get("isSet") != [[True]*len(ay) for _ in ax]):
            return False
        bindings[node], saved[node] = binding, data
        binding["values"] = [[[[0., 0.] for _ in key] for key in row] for row in data]

    keys = [(i, j) for i in range(len(ax)) for j in range(len(ay))]
    frames = [[0, 0, 0], *[[0, 2*ax[i]-1, 2*ay[j]-1] for i, j in keys]]
    renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        work = Path(temp)
        carrier = work/"carrier.inx"
        write_model(source, doc, carrier)
        args = [(source, [face, cap], work/"current"), (reference, [ref_face, ref_cap], work/"auto"),
                (carrier, [face, cap], work/"carrier")]
        with ThreadPoolExecutor(3) as pool:
            current_points, ref_points, base_points = pool.map(lambda x: sample(renderer, x[0], frames, *x[1:]), args)
        for node in expected:
            bindings[node]["values"] = [[list(key) for key in row] for row in saved[node]]
        neutral = centered(current_points[0][1])
        neutral_face, neutral_cap = map(center, current_points[0])
        ref_face0, ref_cap0 = map(center, ref_points[0])
        verts = cap["mesh"]["verts"]
        local = centered(list(zip(verts[::2], verts[1::2])))
        try:
            for frame, (i, j) in enumerate(keys, 1):
                pitch = frames[frame][2]
                if not pitch:
                    continue
                face_center, old_center = map(center, current_points[frame])
                r_face, r_cap = map(center, ref_points[frame])
                fit = project_skull(linear_fit(neutral, centered(current_points[frame][1])))
                carrier = base_points[frame][1]
                to_local = inverse(linear_fit(local, centered(carrier)))
                parallax = .35 if pitch < 0 else .70
                position = [face_center[k]+neutral_cap[k]-neutral_face[k]+r_cap[k]-r_face[k]-ref_cap0[k]+ref_face0[k]
                            for k in range(2)]
                center_at_pose = [(1-parallax)*v+parallax*w for v,w in zip(old_center, position)]
                mix = min(1., 1.2*abs(pitch))
                deltas = []
                for q, baseline, existing in zip(neutral, carrier, saved[cap["uuid"]][i][j], strict=True):
                    rotated = transform(q, fit)
                    diff = [rotated[k]+center_at_pose[k]-baseline[k] for k in range(2)]
                    offset = transform(diff, to_local)
                    deltas.append([round((1-mix)*v+mix*w, 6) for v,w in zip(existing, offset)])
                bindings[cap["uuid"]]["values"][i][j] = deltas
                bindings[grid["uuid"]]["values"][i][j] = [[round(v*(1-mix), 6) for v in point]
                                                         for point in saved[grid["uuid"]][i][j]]
        except (ArithmeticError, ValueError):
            return False
        if digest(source) != current["sha256"] or digest(reference) != auto["sha256"]:
            return False
        candidate = work/"candidate.inx"
        write_model(source, doc, candidate)
        try:
            os.link(candidate, destination)
        except FileExistsError:
            return False
    return True
