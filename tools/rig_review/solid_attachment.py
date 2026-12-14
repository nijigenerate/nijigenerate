"""Compare a rigged accessory's native vertices with fixed 3D points in head space."""
import base64
import csv
import io
import hashlib
import math
from pathlib import Path

from PIL import Image, ImageChops

from comparison import invoke, model_header, walk


ITEM = "accessory/near-far-3d-mount"


def projection_coverage(profile):
    """A solid head mount needs depth-separated anchors and both near/far yaw directions."""
    xyz = [p.get("xyz", []) for p in profile["anchors"].values()]
    if (len(xyz) < 2 or any(len(v)!=3 or not all(map(math.isfinite,v)) for v in xyz)
            or math.isclose(max(v[2] for v in xyz), min(v[2] for v in xyz), abs_tol=1e-5)):
        return "Head mount lacks depth-separated frontal attachment and outer-surface points"
    if "Face::Yaw-Pitch" not in profile["parameters"]:
        return "Mount projection does not exercise Face::Yaw-Pitch"
    offset = profile["parameters"].index("Face::Yaw-Pitch")*2
    angles = [p["parameters"][offset:offset+2] for p in profile["poses"]]
    if not angles or any(len(a)!=2 for a in angles):
        return "Missing head angles in projection profile"
    if not any(abs(y)<1e-6 and abs(p)<1e-6 for y,p in angles):
        return "Missing frontal registration for the head mount"
    for sign in (-1,1):
        if not all(any(sign*y>0 and match(p) for y,p in angles)
                   for match in (lambda p:p>=.99, lambda p:0<p<.99, lambda p:p<0)):
            return "Check both far-side mounts at an upward diagonal, intermediate pitch and downward turn"
    return None


def attachment_workload(root):
    """Count authored geometry and masks, including separately drawn shadows and highlights."""
    parts = [n for n in walk(root) if n["type"] == "Part"]
    return {
        "drawable_parts": len(parts),
        "triangles": sum(len(n["mesh"]["indices"]) // 3 for n in parts),
        "mask_references": sum(len(n.get("masks", [])) for n in parts),
    }


def check_solid_attachment(model, renderer, profile, directory):
    model = Path(model)
    with model.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    result = {"source_sha256": digest, "issues": {}, "anchors": {}}
    invalid = projection_coverage(profile)
    if invalid:
        result["issues"][ITEM] = invalid
        return result
    nodes = {n["uuid"]: n for n in walk(model_header(model)["nodes"])}
    workload = profile.get("render_workload")
    if workload:
        root = nodes.get(workload["root"])
        if root is None:
            result["issues"][ITEM] = "Missing measured accessory subtree"
            return result
        counts = attachment_workload(root)
        result["render_workload"] = counts
        excess = [f"{key} {counts[key]} > {limit}" for key, limit in workload["limits"].items()
                  if counts[key] > limit]
        if excess:
            result["issues"][ITEM] = "Accessory render workload increased: " + ", ".join(excess)
            return result
    points = profile["anchors"]
    poses = profile["poses"]
    targets = {(node, index) for point in points.values() for node, index in point["vertices"]}
    if not points or not poses:
        raise ValueError("Empty 3D attachment measurement profile")
    missing = [(node, index) for node, index in targets if node not in nodes
               or not nodes[node].get("enabled", True) or index < 0
               or index >= len(nodes[node].get("mesh", {}).get("verts", [])) // 2]
    if missing:
        result["issues"][ITEM] = f"Missing or disabled attachment geometry at {missing[0]}"
        return result

    visibility = profile.get('visible_shape', {})
    plan = dict(parameters=profile["parameters"], cameras=[profile["camera"]], size=visibility.get("size", 128),
                fps=24, frames=[[0, *p["parameters"]] for p in poses], hide=visibility.get("hide_hardware", []), wires=[], seams=[],
                trace_meshes=sorted({node for node, _ in targets}))
    invoke(renderer, model, plan, directory)
    observations = {}
    with (Path(directory) / "meshes.csv").open() as stream:
        for row in csv.DictReader(stream):
            vertex = int(row["node"]), int(row["vertex"])
            if vertex in targets:
                observations[(int(row["frame"]), *vertex)] = float(row["x"]), float(row["y"])
    failures = []
    for name, point in points.items():
        weights, vertices = point["weights"], point["vertices"]
        if len(weights) != len(vertices) or not math.isclose(sum(weights), 1.0, abs_tol=1e-5):
            raise ValueError(f"Invalid surface weights for {name}")
        errors = []
        for i, pose in enumerate(poses):
            expected = [sum(a*b for a, b in zip(axis, [*point["xyz"], 1], strict=True))
                        for axis in pose["projection"]]
            vertices_xy = [observations.get((i, node, index)) for node, index in vertices]
            if None in vertices_xy:
                result["issues"][ITEM] = f"Missing native trace for {name}, frame {i}"
                return result
            actual = [sum(w * xy[k] for w, xy in zip(weights, vertices_xy)) for k in (0, 1)]
            error = math.dist(expected, actual)
            if not math.isfinite(error):
                result["issues"][ITEM] = f"Non-finite projection for {name}, frame {i}"
                return result
            errors.append(error)
            if error > pose["tolerance_world"]:
                failures.append((error, name, pose["parameters"]))
        result["anchors"][name] = {"max_world": max(errors),
                                   "rms_world": math.sqrt(sum(e*e for e in errors) / len(errors))}
    if failures:
        error, name, pose = max(failures)
        result["issues"][ITEM] = f"{name} differs from its 3D projection by {error:.2f} at {pose}"
    if visibility and not result["issues"]:
        observed = {}
        samples = visibility["poses"]
        off = dict(plan, hide=visibility["hide_all"], trace_meshes=[])
        without = Path(directory) / "without"
        invoke(renderer, model, off, without)
        for item in samples:
            frame = item["frame"]
            with Image.open(Path(directory) / f"{frame}.png") as on, Image.open(without / f"{frame}.png") as hidden:
                channels = ImageChops.difference(on.convert("RGB"), hidden.convert("RGB")).split()
            delta = ImageChops.lighter(ImageChops.lighter(*channels[:2]), channels[2])
            actual = delta.point(lambda v: 255 if v > visibility["color_threshold"] else 0)
            with Image.open(io.BytesIO(base64.b64decode(item["projected_mask_png"]))) as im:
                expected = im.convert("L")
            union = ImageChops.lighter(actual, expected).histogram()[255]
            intersection = ImageChops.darker(actual, expected).histogram()[255]
            score = intersection / max(1, union)
            observed[frame] = score
            if score < item["minimum_iou"]:
                result["issues"][ITEM] = (f"Visible ink disagrees with head-occluded 3D silhouette "
                                          f"at {poses[frame]['parameters']} (IoU {score:.3f})")
        result["visible_iou"] = observed
    return result
