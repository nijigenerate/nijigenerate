"""Functional checks of the common mouth and blink behaviour on the native renderer."""
import json
import math
import re
import tempfile
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFilter
from blink_checks import BLINK_FRAMES, add_issue, isolated_blink, trace_gaze
from comparison import PARAMETERS, eye_refs, framing, invoke, model_header, timeline, walk

LASH = re.compile(r"lash|eyelid|まつ[毛げ]|睫|まぶた|瞼", re.I)
IRIS = re.compile(r"iris|eye.?ball|eye.*light|highlight|reflection|pupil|虹彩|瞳|ハイライト|黒目", re.I)
LIGHT = re.compile(r"light|reflection|glint|ハイライト|光沢|反射", re.I)
LIP = re.compile(r"lip|contour|outline|唇|口線|口元|口の線", re.I)


def varying(binding, axis):
    values = binding.get("values", [])
    mask = binding.get("isSet")
    lanes = {}
    for x, column in enumerate(values):
        for y, value in enumerate(column):
            if mask and not mask[x][y]:
                continue
            lane = y if axis == 0 else x
            if lane in lanes and value != lanes[lane]:
                return True
            lanes[lane] = value
    return False


def destinations(parameter, params, nodes, axis=0, path=()):
    if parameter is None or (parameter["uuid"], axis) in path:
        return
    path = (*path, (parameter["uuid"], axis))
    for b in parameter["bindings"]:
        if not varying(b, axis):
            continue
        target, prop = b["node"], b["param_name"]
        if target in params and prop in ("X", "Y"):
            yield from destinations(params[target], params, nodes, int(prop == "Y"), path)
        elif target in nodes and nodes[target].get("enabled", True):
            yield nodes[target], prop, b, axis


def reshapes(binding, axis):
    # Translation of a separate highlight can leave its area and shape intact.
    # Check for a change in relative vertex positions along the driven axis.
    lanes = {}
    for x, column in enumerate(binding["values"]):
        for y, offsets in enumerate(column):
            if not offsets or (binding.get("isSet") and not binding["isSet"][x][y]):
                continue
            ox, oy = offsets[0][:2]
            shape = [(round(dx-ox, 3), round(dy-oy, 3)) for dx, dy, *_ in offsets]
            lane = y if axis == 0 else x
            if lane in lanes and lanes[lane] != shape:
                return True
            lanes[lane] = shape
    return False


def structure(doc):
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    params = {p["uuid"]: p for p in doc["param"]}
    by_name = {p["name"]: p for p in params.values()}
    eyes, issues = {}, {}
    for side in ("L", "R"):
        drivers = [n for n, prop, _, _ in destinations(by_name.get(f"Eye::{side}::Blink"), params, nodes)
                   if n["type"] == "SimplePhysics" and prop == "transform.t.x"
                   and n.get("output_scale", [1, 1])[0] != 0]
        ends = [part for driver in drivers for part, prop, binding, axis in
                destinations(params.get(driver.get("param")), params, nodes)
                if part["type"] == "Part" and prop in ("deform", "opacity", "transform.t.x")]
        gaze = {n["uuid"] for n, _, _, _ in destinations(by_name.get(f"Eye::{side}::X-Y"), params, nodes)}
        if not any(n["uuid"] in gaze or IRIS.search(n["name"]) for n in ends):
            add_issue(issues, "eye-motion/reopening-moisture", f"{side}: blink X → horizontal physics → iris/reflection path missing")
        # All four previously adjusted rigs modulate a local reflection independently
        # of moving the whole iris. A translating highlight alone supplies no such evidence.
        optical = [part for driver in drivers for part, prop, binding, axis in
                   destinations(params.get(driver.get("param")), params, nodes)
                   if part["type"] == "Part" and LIGHT.search(part["name"])
                   and (prop in ("opacity", "transform.s.x", "transform.s.y")
                        or (prop == "deform" and reshapes(binding, axis)))]
        if not optical:
            add_issue(issues, "eye-motion/local-reflection", f"{side}: no independently modulated reflection brightness or area on the blink physics path")
        if not any(LASH.search(n["name"]) for n in ends):
            add_issue(issues, "eye-motion/lash-lag", f"{side}: no lash/lid driven by the blink physics output")
        eyes[side] = [n["uuid"] for n in drivers]
    mouth = [(n, prop) for n, prop, _, _ in destinations(by_name.get("Mouth::Open"), params, nodes)
             if n["type"] == "Part"]
    clipped = {n["uuid"] for n, _ in mouth if n.get("blend_mode") == "ClipToLower"}
    # A normal lip outline is a visible drawing. An alpha aperture alone cannot certify a closed mouth.
    lips = {n["uuid"] for n, prop in mouth if prop == "deform" and n.get("blend_mode", "Normal") == "Normal"
            and (LIP.search(n["name"]) or n["name"].strip("# ") in ("口", "Mouth"))}
    if not clipped:
        issues["mouth/interior-clipping"] = "Mouth opening does not drive a ClipToLower interior Part"
    if not lips:
        issues["mouth/closed-line"] = "No visible mouth contour driven by change of shape"
    return eyes, sorted(lips), issues


def contrast(a, b):
    channels = ImageChops.difference(a, b).split()
    return ImageChops.lighter(ImageChops.lighter(*channels[:2]), channels[2])


def pixels(path, frame, box):
    with Image.open(path / f"{frame}.png") as im:
        return im.convert("RGB").crop(box)


def inspect_capture_start(model, renderer, plan, images, output, centers=None):
    """Use the actual lossless comparison frames as the visible side of the test."""
    doc = model_header(model)
    params = {p["name"]: p for p in doc["param"]}
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    parents = {c["uuid"]: n for n in nodes.values() for c in n.get("children", [])}
    parts = {key for key, n in nodes.items() if n["type"] == "Part"}
    def targets(names):
        return sorted({b["node"] for name in names for b in params.get(name, {}).get("bindings", [])} & parts)
    size = plan["size"]
    result = {"size": size, "fps": plan["fps"], "samples": {}, "issues": {}}
    initial = dict(plan, frames=plan["frames"][:2], seams=[])
    with tempfile.TemporaryDirectory(dir=output) as temp:
        root = Path(temp)
        if centers is None:
            invoke(renderer, model, {"eyes": eye_refs(doc)}, root/"measure")
            centers = json.loads((root/"measure/framing.json").read_text())["eyes"]
        cx, cy, zoom = plan["cameras"][initial["frames"][0][0]]
        boxes = {"mouth": tuple(round(v*size) for v in (.23, .43, .77, .86))}
        for side, (ex, ey) in zip(("L", "R"), centers):
            x, y = size/2+(ex-cx)*zoom, size/2+(ey-cy)*zoom
            boxes[side] = tuple(round(v) for v in (x-.105*size, y-.08*size, x+.105*size, y+.08*size))
        # Use the gaze layers specifically. Visible lashes can conceal a missing iris.
        gaze = targets(["Eye::L::X-Y", "Eye::R::X-Y"])
        orbit = set(targets(["Eye::L::Blink", "Eye::R::Blink"])) | set(gaze)
        for eye_id in gaze:
            ancestor = parents.get(eye_id)
            while ancestor and re.search(r"eye|iris|瞳|まぶた|目", ancestor["name"], re.I):
                orbit.update(n["uuid"] for n in walk(ancestor) if n["type"] == "Part")
                ancestor = parents.get(ancestor["uuid"])
        for name, hidden in (("mouth", targets(["Mouth::Open"])), ("eyes", gaze), ("orbit", sorted(orbit))):
            invoke(renderer, model, dict(initial, disable_parts=hidden), root/name)
        sheet = Image.new("RGB", (3*188, len(initial["frames"])*2*112))
        draw = ImageDraw.Draw(sheet)
        for col, (name, box) in enumerate(boxes.items()):
            directory = root/("mouth" if name == "mouth" else "eyes")
            result["samples"][name] = []
            for i in range(len(initial["frames"])):
                on, off = pixels(images, i, box), pixels(directory, i, box)
                delta = contrast(on, off).point(lambda v: 255 if v >= 12 else 0)
                count, bounds = delta.histogram()[255], delta.getbbox()
                missing = not bounds or count < max(4, .02*size) or bounds[2]-bounds[0] < max(3, .01*size)
                sample = {"frame": i, "pixels": count, "bounds": bounds}
                if not missing and name != "mouth":
                    # A broken composite can reveal the white when its iris is hidden.
                    # Reject an otherwise uniform, skin-coloured hole in the visible image.
                    core = delta.filter(ImageFilter.MinFilter(5))
                    without_eye = pixels(root/"orbit", i, box)
                    visible = sum(contrast(on, without_eye).histogram(mask=core)[12:])
                    sample["visible_iris_pixels"] = visible
                    missing = visible < max(4, .01*size, .03*core.histogram()[255])
                result["samples"][name].append(sample)
                if missing:
                    key = "mouth/interior-clipping" if name == "mouth" else "eyelid/iris-placement"
                    message = f"{name} missing from comparison frame {i} ({sample})"
                    result["issues"][key] = (result["issues"].get(key, "")+" "+message).strip()
                for j, crop in enumerate((on, off)):
                    crop.thumbnail((188, 91), Image.Resampling.LANCZOS)
                    x, y = col*188, (2*i+j)*112
                    sheet.paste(crop, (x, y))
                    draw.text((x+2, y+92), f"{name} frame {i}: {'on' if j == 0 else 'off'}")
        sheet.save(output/"playback-start.png")
    return result


def oblique_mouth(renderer, model, root, plan, lips, output, metrics):
    # Mouth closure at combined face/body poses, including interpolation on either side of closure.
    poses = []
    for yaw, pitch, roll, body_yaw in ((-.8, .6, -.65, .55), (.8, -.6, .65, -.55),
                                      (.45, .85, .35, .6), (-.45, -.85, -.35, -.6)):
        for opening in (-.65, -.90, -1, -.90, -.65):
            poses.append([0, yaw, pitch, roll, 0, body_yaw, -.45*pitch, opening, .35*yaw])
    probe = dict(plan, parameters=["Face::Yaw-Pitch", "Face::Roll", "Body::Yaw-Pitch", "Mouth::Open"], frames=poses)
    invoke(renderer, model, probe, root / "posed")
    invoke(renderer, model, dict(probe, disable_parts=lips), root / "posed-off")
    sheet = Image.new("RGB", (5*142, 4*156))
    size = plan["size"]
    results = []
    for i, pose in enumerate(poses):
        box = (0, 0, size, size)
        a, b = (pixels(root/d, i, box) for d in ("posed", "posed-off"))
        mask = contrast(a, b).point(lambda v: 255 if v >= 12 else 0)
        bounds = mask.getbbox()
        span = bounds[2]-bounds[0] if bounds else 0
        area = mask.histogram()[255]
        results.append([i, pose[1], pose[2], pose[-2], span, area])
        if span < .022*size or area < .032*size:
            metrics["issues"]["mouth/oblique-closure"] = f"Weak or missing lip at face yaw={pose[1]}, pitch={pose[2]}, opening={pose[-2]}"
        sheet.paste(a.resize((142, 142)), (142*(i%5), 156*(i//5)))
        ImageDraw.Draw(sheet).text((142*(i%5)+2, 156*(i//5)+142), f"frame {i}  {pose[-2]:g}")
    metrics["oblique_line"] = results
    sheet.save(output / "mouth-oblique.png")


def playback_mouth(model, renderer, doc, measured, root, output, metrics, size):
    """Check facial drawings with all channels set as in normal playback."""
    fps = 30
    sequence = timeline(fps)
    times = (0, .3, .5, 1.1, 1.38, 2.5, 3.65)
    available = {p["name"] for p in doc["param"]}
    channels = [i for i, name in enumerate(PARAMETERS) if name in available]
    samples = [sequence[round(t*fps)] for t in times]
    frames = [[f[0], *(v for i in channels for v in f[1+2*i:3+2*i])] for f in samples]
    plan = dict(cameras=framing(measured, measured, size), parameters=[PARAMETERS[i] for i in channels],
                fps=fps, size=size, frames=frames, hide=[], wires=[], seams=[])
    parts = {n["uuid"] for n in walk(doc["nodes"]) if n["type"] == "Part"}
    mouth = next(p for p in doc["param"] if p["name"] == "Mouth::Open")
    targets = sorted({b["node"] for b in mouth["bindings"]} & parts)
    on, off = root/"chapter-mouth", root/"chapter-without-mouth"
    invoke(renderer, model, plan, on)
    invoke(renderer, model, dict(plan, disable_parts=targets), off)
    box = tuple(round(v*size) for v in (.23, .43, .77, .86))
    sheet = Image.new("RGB", (150*len(times), 274))
    draw = ImageDraw.Draw(sheet)
    metrics["playback_mouth"] = []
    for i, t in enumerate(times):
        a, b = pixels(on, i, box), pixels(off, i, box)
        mask = contrast(a, b).point(lambda value: 255 if value >= 12 else 0)
        bounds = mask.getbbox()
        count = mask.histogram()[255]
        metrics["playback_mouth"].append({"seconds": t, "contrast_pixels": count, "bounds": bounds})
        for j, im in enumerate((a, b)):
            crop = im.resize((150, 114), Image.Resampling.LANCZOS)
            sheet.paste(crop, (150*i, j*137))
            draw.text((150*i+2, j*137+115), f"{t:g}s {'on' if j == 0 else 'off'}")
        if not bounds or bounds[2]-bounds[0] < max(3, size*.012) or count < max(4, size*.015):
            key = "mouth/closed-line" if t == times[-1] else "mouth/interior-clipping"
            metrics["issues"].setdefault(key, f"Mouth disappears in normal face playback at {t:g}s ({count} pixels)")
    sheet.save(output/"mouth-playback.png")
    by_name = {p["name"]: p for p in doc["param"]}
    eye_parts = {b["node"] for side in ("L", "R")
                 for parameter in (f"Eye::{side}::Blink", f"Eye::{side}::X-Y")
                 for b in by_name.get(parameter, {}).get("bindings", [])} & parts
    no_eyes = root/"chapter-without-eyes"
    invoke(renderer, model, dict(plan, disable_parts=sorted(eye_parts)), no_eyes)
    cx, cy, zoom = plan["cameras"][0]
    metrics["playback_eyes"] = {}
    for side, (ex, ey) in zip(("L", "R"), measured["eyes"]):
        x, y = size/2+(ex-cx)*zoom, size/2+(ey-cy)*zoom
        eye_box = tuple(round(v) for v in (x-.105*size, y-.08*size, x+.105*size, y+.08*size))
        samples = []
        for i, t in enumerate(times):
            if t >= 2:
                break
            delta = contrast(pixels(on, i, eye_box), pixels(no_eyes, i, eye_box))
            count = sum(delta.histogram()[12:])
            samples.append({"seconds": t, "contrast_pixels": count})
            if count < max(4, size*.02):
                key = "eyelid/closed-outline-lashes" if t == .5 else "eyelid/iris-placement"
                metrics["issues"].setdefault(key, f"{side} eye disappears in normal face playback at {t:g}s")
        metrics["playback_eyes"][side] = samples


def functional_checks(model, renderer, output, size=512, blink_only=False, reference_floors=None, skip_blink=False):
    doc = model_header(model)
    eyes, lips, issues = structure(doc)
    metrics = {"issues": issues, "drivers": eyes, "lip_parts": lips, "reopening": {}, "closed_line": []}
    if reference_floors is not None:
        metrics["reference_floors"] = reference_floors
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        root = Path(tmp)
        invoke(renderer, model, {"eyes": eye_refs(doc)}, root / "measure")
        measured = json.loads((root / "measure/framing.json").read_text())
        centers = measured["eyes"]
        metrics["eye_centers"] = centers
        x, y = (sum(p[i] for p in centers)/2 for i in (0, 1))
        separation = math.dist(*centers)
        if separation <= 0:
            raise ValueError("No eye separation for functional capture")
        zoom = size*.25/separation
        cam = [x, y+.40*separation, zoom]
        plan = {"cameras": [cam], "fps": 30, "size": size, "hide": [], "wires": [], "seams": []}
        frames = []
        if any(eyes.values()) and not skip_blink:
            from repair_reflection import iris_meshes
            irises = iris_meshes(doc)
            for i in range(BLINK_FRAMES):
                blink = (0, .5, 1, .5, 0)[i-5] if 5 <= i <= 9 else (0, .5, 1, .5, 0)[i-21] if 21 <= i <= 25 else 0
                frames.append([0, blink, 0, blink, 0])
            probe = dict(plan, parameters=["Eye::L::Blink", "Eye::R::Blink"], frames=frames)
            traced = dict(probe, trace_meshes=sorted(set(irises["L"] + irises["R"])))
            invoke(renderer, model, traced, root / "on")
            invoke(renderer, model, dict(traced, mute_physics=sorted(set(eyes["L"]+eyes["R"]))), root / "off")
            eye_sheet = Image.new("RGB", (8*128, 4*112))
            boxes = {}
            for side, (cx, cy) in zip(("L", "R"), centers):
                xx, yy = size/2+(cx-cam[0])*zoom, size/2+(cy-cam[1])*zoom
                box = tuple(round(v) for v in (xx-.125*size, yy-.085*size, xx+.125*size, yy+.085*size))
                boxes[side] = box
                def difference(i):
                    return ImageChops.subtract_modulo(pixels(root/"on", i, box), pixels(root/"off", i, box))
                rest = difference(4)
                hits = []
                for interval in (range(9, 16), range(25, 32)):
                    count = 0
                    for i in interval:
                        # Absolute circular signed offset from resting on/off difference.
                        shift = ImageChops.subtract_modulo(difference(i), rest)
                        mag = ImageChops.darker(shift, ImageChops.invert(shift))
                        r, g, b = mag.split()
                        peak = ImageChops.lighter(ImageChops.lighter(r, g), b)
                        count += sum(peak.histogram()[8:]) >= 4
                    hits.append(count)
                for col, i in enumerate((4, 7, 9, 10, 11, 12, 14, 16)):
                    for j, directory in enumerate(("on", "off")):
                        row = int(side == "R")*2+j
                        eye_sheet.paste(pixels(root/directory, i, box).resize((128, 92)), (col*128, row*112))
                        ImageDraw.Draw(eye_sheet).text((col*128+2, row*112+93), f"{side} {directory} {i}/30s")
                metrics["reopening"][side] = hits
                if min(hits) < 2:
                    add_issue(issues, "eye-motion/reopening-moisture", f"{side}: physics on/off shows insufficient visible response after two blinks ({hits})")
            eye_sheet.save(output / "eye-physics.png")
            nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
            params = {p["uuid"]: p for p in doc["param"]}
            groups = {}
            for side, motors in eyes.items():
                targets = {n["uuid"]: n["name"] for motor in motors
                           for n, prop, _, _ in destinations(params.get(nodes[motor].get("param")), params, nodes)
                           if n["type"] == "Part"}
                groups[side] = {"reflection": [i for i,name in targets.items() if LIGHT.search(name) or "tear" in name.lower()],
                                "lash": [i for i,name in targets.items() if LASH.search(name)]}
            metrics["blink_eye_rois"] = boxes
            metrics["blink_probe_size"] = size
            trace_gaze(root, irises, metrics, len(frames))
            isolated_blink(model, renderer, probe, root, output, boxes,
                           sorted(set(eyes["L"]+eyes["R"])), groups, metrics)

        if lips and not blink_only:
            playback_mouth(model, renderer, doc, measured, root, output, metrics, size)
            # Hold gaze/head neutral. Sample closed, almost closed and half-open in three expressions.
            poses = [[0, opening, smile] for smile in (-1, 0, 1) for opening in (-1, -.85, -.5, 0, .5, 1)]
            probe = dict(plan, parameters=["Mouth::Open"], frames=poses)
            invoke(renderer, model, probe, root / "mouth")
            invoke(renderer, model, dict(probe, disable_parts=lips), root / "no-lips")
            box = tuple(round(v*size) for v in (.29, .41, .71, .90))
            contact = Image.new("RGB", (6*150, 3*148))
            for i, (_, opening, expression) in enumerate(poses):
                a, b = (pixels(root/d, i, box) for d in ("mouth", "no-lips"))
                contact.paste(a.resize((150, 130)), (i%6*150, i//6*148))
                ImageDraw.Draw(contact).text((i%6*150+2, i//6*148+131), f"{opening:g}, {expression:g}")
                if opening > -.5:
                    continue
                mask = contrast(a, b).point(lambda v: 255 if v >= 12 else 0)
                bounds = mask.getbbox()
                span = bounds[2]-bounds[0] if bounds else 0
                count = mask.histogram()[255]
                metrics["closed_line"].append([opening, expression, span, count])
                if span < .022*size or count < .032*size:
                    issues["mouth/closed-line"] = f"Lip drawing disappears or collapses at open={opening}, expression={expression}"
            contact.save(output / "mouth-poses.png")
            oblique_mouth(renderer, model, root, plan, lips, output, metrics)
    (output / "functional.json").write_text(json.dumps(metrics, indent=2, ensure_ascii=False))
    return metrics


if __name__ == "__main__":
    import argparse
    import hashlib
    import time
    parser = argparse.ArgumentParser(description="Read-only functional checks on explicitly supplied rigged models")
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("models", type=Path, nargs="+")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}
    for path in args.models:
        key = path.stem
        started = time.monotonic()
        result = functional_checks(path.resolve(), args.renderer.resolve(), args.output / key)
        with path.open("rb") as model_file:
            fingerprint = hashlib.sha256()
            for chunk in iter(lambda: model_file.read(1024*1024), b""):
                fingerprint.update(chunk)
        report[key] = {"issues": result["issues"], "seconds": round(time.monotonic()-started, 2),
                       "model_sha256": fingerprint.hexdigest()}
        (args.output / "audit.json").write_text(json.dumps(report, indent=2, ensure_ascii=False))
        print(key, report[key], flush=True)
    if any(item["issues"] for item in report.values()):
        raise SystemExit(2)
