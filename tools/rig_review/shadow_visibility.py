"""Measure how many screen pixels each selected group of shadows actually changes."""
from copy import deepcopy
import math
from pathlib import Path

from PIL import Image, ImageChops, ImageFilter

from comparison import invoke, model_header, walk
from shadow_surfaces import GARMENT, HAIR


def change_mask(first, second):
    with Image.open(first) as a, Image.open(second) as b:
        d = ImageChops.difference(a.convert("RGB"), b.convert("RGB"))
    red, green, blue = d.split()
    largest = ImageChops.lighter(red, ImageChops.lighter(green,blue))
    return largest.point(lambda value: 255 if value >= 10 else 0)


def changed_pixels(first, second):
    return change_mask(first, second).histogram()[255]


def forbidden_pixels(change, surface, relation):
    # Ignore antialiasing on the silhouette. Test the empty exterior or the
    # opaque interior of the foreground cloth, independently of its color.
    with Image.open(surface) as frame:
        alpha = frame.getchannel("A")
        if relation == "visible_foreground":
            alpha = ImageChops.darker(alpha, frame.convert("L"))
    if relation == "receivers":
        forbidden = alpha.point(lambda a: 255 if a < 4 else 0)
    else:
        forbidden = alpha.point(lambda a: 255 if a > 251 else 0)
    interior = forbidden.filter(ImageFilter.MinFilter(3))
    return ImageChops.multiply(change, interior).histogram()[255]


def measure(model, renderer, spec, directory):
    """Use the same pose sequence and camera for each on/off comparison."""
    groups, poses = spec["groups"], spec["poses"]
    if not groups or not poses or len(set(g["name"] for g in groups)) != len(groups):
        raise ValueError("Shadow visibility requires poses and uniquely named groups")
    parts = {n["uuid"] for n in walk(model_header(model)["nodes"]) if n["type"] == "Part"}
    plan = {"size":spec["size"], "fps":24, "parameters":spec["parameters"],
            "frames":[[0,*pose] for pose in poses], "wires":[], "seams":[]}
    directory = Path(directory).resolve()
    cameras = {}
    silhouettes = {}
    counts = {}
    for idx, group in enumerate(groups):
        if group["criterion"] not in (HAIR,GARMENT) or not group["ids"]:
            raise ValueError(f"Invalid shadow visibility group {group['name']}")
        subset = sorted(parts.intersection(group["ids"]))
        if not subset:
            counts[group["name"]] = [0] * len(poses)
            for relation in ("receivers", "occluders"):
                if relation in group:
                    counts[f"{group['name']}/{relation}"] = [0] * len(poses)
            continue
        camera = tuple(group["camera"])
        plan["cameras"] = [list(camera)]
        if camera not in cameras:
            cameras[camera] = directory / f"on-{idx}"
            invoke(renderer,model.resolve(),{**plan,"hide":[]},cameras[camera])
        hidden = directory / f"off-{idx}"
        invoke(renderer,model.resolve(),{**plan,"hide":subset},hidden)
        changes = [change_mask(cameras[camera]/f"{i}.png", hidden/f"{i}.png") for i in range(len(poses))]
        counts[group["name"]] = [m.histogram()[255] for m in changes]
        for relation in ("receivers", "occluders"):
            if relation not in group:
                continue
            surfaces = tuple(sorted(set(group[relation])))
            if not surfaces or not parts.issuperset(surfaces):
                raise ValueError(f"Missing {relation} for {group['name']}")
            behind = tuple(sorted(set(group.get("receivers", [])))) if relation == "occluders" else ()
            key = camera, surfaces, behind
            if key not in silhouettes:
                folder = directory / f"surface-{len(silhouettes)}"
                matte = {**plan,"hide":sorted(parts.difference(surfaces,behind)),
                         "transparent_background":True}
                if behind:
                    if set(surfaces).intersection(behind):
                        raise ValueError("A painted receiver cannot also be a foreground occluder")
                    matte["surface_matte"] = {"white":list(surfaces),"black":list(behind)}
                invoke(renderer,model.resolve(),matte,folder)
                silhouettes[key] = folder
            counts[f"{group['name']}/{relation}"] = [
                forbidden_pixels(m,silhouettes[key]/f"{i}.png","visible_foreground" if behind else relation)
                for i,m in enumerate(changes)]
    return counts


def calibrate(model, renderer, spec, directory):
    """Return the profile's visibility field, using the approved native model."""
    spec = deepcopy(spec)
    counts = measure(model,renderer,spec,directory)
    for group in spec["groups"]:
        group["pixels"] = counts[group["name"]]
        hidden = set(group.get("hidden_poses", []))
        measured = group["pixels"]
        if (not hidden.issubset(range(len(measured))) or len(hidden) == len(measured)
                or any((n != 0 if i in hidden else n < 20) for i,n in enumerate(measured))):
            raise ValueError(f"Insufficient visible shadow pixels to calibrate {group['name']}: {group['pixels']}")
    return spec


def assess(spec, counts):
    issues = {}
    for group in spec["groups"]:
        observed, expected = counts[group["name"]], group["pixels"]
        if len(observed) != len(spec["poses"]) or len(expected) != len(observed):
            raise ValueError("Shadow visibility pose counts do not match calibration")
        for i,(actual,baseline) in enumerate(zip(observed, expected)):
            if i in group.get("hidden_poses", []) and actual:
                issues.setdefault(group["criterion"],[]).append(
                    f"{group['name']} pose {i+1}: {actual} visible pixels where the cloth covers this layer")
            elif actual < math.ceil(.1 * baseline):
                key = group["criterion"]
                issues.setdefault(key,[]).append(f"{group['name']} pose {i+1}: {actual}/{baseline} visible pixels")
        for relation in ("receivers", "occluders"):
            if relation not in group:
                continue
            samples = counts.get(f"{group['name']}/{relation}", [])
            if len(samples) != len(observed):
                raise ValueError(f"Missing {relation} evidence for {group['name']}")
            for i,leaked in enumerate(samples):
                if leaked:
                    detail = "outside its receivers" if relation == "receivers" else "on foreground fabric"
                    issues.setdefault(group["criterion"],[]).append(
                        f"{group['name']} pose {i+1}: {leaked} pixels {detail}")
    return {"status":"retake" if issues else "pass", "counts":counts,
            "issues":{key:"; ".join(messages) for key,messages in issues.items()}}
