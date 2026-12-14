"""Local, synchronized A/B playback for the native review host."""
import json
import math
import hashlib
import os
from pathlib import Path
import tempfile
import subprocess


PARAMETERS = ["Face::Yaw-Pitch", "Face::Roll", "Body::Yaw-Pitch", "Body::Roll",
              "Eye::L::X-Y", "Eye::R::X-Y", "Eye::L::Blink", "Eye::R::Blink",
              "Eyebrow::L", "Eyebrow::R", "Mouth::Open"]
CHAPTERS = ["Expression and blinks", "Head and upper body", "Full body"]
SECONDS = 6


def lerp_keys(keys, phase):
    t = min(1, max(0, phase)) * (len(keys) - 1)
    i = min(int(t), len(keys) - 2)
    u = t - i
    u *= u * (3 - 2 * u)
    return [a + (b - a) * u for a, b in zip(keys[i], keys[i + 1])]


def timeline(fps):
    neutral = (0,) * 6
    upper = [neutral, (1, 1, .8, 0, 0, 0), (-1, 1, -.9, 0, 0, 0),
             (1, -1, 1, -.7, .8, -.7), (-1, -1, -1, .8, .6, .7), neutral]
    full = [neutral, (0, 0, 0, 1, 1, 1), (0, 0, 0, -1, -1, -1),
            (1, -1, .9, 1, -1, 1), (-1, 1, -1, 1, -1, 1), neutral, neutral]
    frames = []
    for chapter in range(3):
        for i in range(SECONDS * fps):
            t = i / (SECONDS * fps - 1)
            wave = math.sin(t * 4 * math.pi)
            # Fixed head and gaze for the first two seconds isolate the blink impulse.
            expressive = max(0, (t - 1/3) * 1.5)
            small = math.sin(2 * math.pi * expressive)
            gaze = [small, math.sin(4 * math.pi * expressive)]
            blink = max((max(0, 1 - abs(t - at) / .035)
                         for at in (.085, .20, .29, .45, .63, .82)), default=0)
            # Give each closure a full-closed sample at any supported frame rate.
            if i in {round(at * (SECONDS * fps - 1)) for at in (.085, .20, .29, .45, .63, .82)}:
                blink = 1
            if chapter == 0:
                fy, fp, fr, by, bp, br = .32*small, -.24*gaze[1], .22*small, 0, 0, 0
            else:
                fy, fp, fr, by, bp, br = lerp_keys(upper if chapter == 1 else full, t)
            expression = small if chapter == 0 else wave
            channels = [fy, fp, fr, 0, by, bp, br, 0, *gaze, *gaze, blink, expression,
                        blink, expression, expression, -expression, expression, -expression,
                        math.sin(4*math.pi*expressive), expression]
            frames.append([chapter, *(round(x, 6) for x in channels)])
    return frames


def pose_trace(keys, fps):
    """Seconds refer to playback time; omitted controls retain the preceding key's value."""
    poses = []
    controls = {p: [0.0, 0.0] for p in PARAMETERS}
    for key in keys:
        frame = round(key["seconds"] * fps)
        if (poses and frame <= poses[-1][0]) or (not poses and frame != 0):
            raise ValueError("Pose keys must begin at zero and advance by at least one frame")
        for name, vector in key.get("values", {}).items():
            if name not in controls or len(vector) != 2 or not all(map(math.isfinite, vector)):
                raise ValueError(f"Invalid pose control {name}")
            controls[name] = vector
        camera = key.get("camera", poses[-1][1] if poses else 0)
        if camera not in range(3):
            raise ValueError("Camera index must be 0, 1 or 2")
        poses.append((frame, camera, [value for pair in controls.values() for value in pair]))
    if not poses:
        raise ValueError("Empty pose trace")
    frames = []
    for (start, camera, a), (end, _, b) in zip(poses, poses[1:]):
        for frame in range(start, end):
            frames.append([camera, *lerp_keys([a, b], (frame-start)/(end-start))])
    frames.append([poses[-1][1], *poses[-1][2]])
    return frames


def model_header(path):
    with path.open("rb") as stream:
        if stream.read(8) != b"TRNSRTS\0":
            raise ValueError(f"Invalid INX header: {path}")
        length = int.from_bytes(stream.read(4), "big")
        if not 0 < length <= path.stat().st_size - 12:
            raise ValueError(f"Invalid INX metadata length: {path}")
        return json.loads(stream.read(length))


def walk(node):
    yield node
    for child in node.get("children", []):
        yield from walk(child)


def eye_refs(doc):
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    params = {p["name"]: p for p in doc["param"]}
    result = []
    for side in ("L", "R"):
        gaze = params.get(f"Eye::{side}::X-Y", {})
        for binding in gaze.get("bindings", []):
            node = nodes[binding["node"]]
            if node["type"] == "Part" and node["mesh"]["verts"]:
                result.append(node["uuid"])
                break
        else:
            raise ValueError("Cannot frame the eyes. Provide eyes or cameras in the view profile.")
    return result


def framing(left, right, size):
    eye1, eye2 = left["eyes"]
    x, y = [(a+b)/2 for a, b in zip(eye1, eye2)]
    separation = math.dist(eye1, eye2)
    xmin, ymin = map(min, zip(left["bounds"][:2], right["bounds"][:2]))
    xmax, ymax = map(max, zip(left["bounds"][2:], right["bounds"][2:]))
    if min(separation, xmax-xmin, ymax-ymin) <= 0:
        raise ValueError("Degenerate camera references. Provide explicit cameras.")
    top = max(ymin, y-3.7*separation)
    bottom = min(ymax, y+5.25*separation)
    return [[x, y+.20*separation, .23*size/separation],
            [.82*x+.18*(xmax+xmin)/2, (top+bottom)/2, .93*size/(bottom-top)],
            [(xmin+xmax)/2, (ymin+ymax)/2, .89*size/max(xmax-xmin, ymax-ymin)]]


def invoke(renderer, model, plan, directory):
    directory.mkdir(parents=True, exist_ok=True)
    config = directory / "capture.json"
    config.write_text(json.dumps(plan, allow_nan=False), encoding="utf-8")
    subprocess.run([renderer, model, config, directory], cwd=directory, check=True)


def reference_seams(model, selectors):
    nodes = {n["uuid"]: n for n in walk(model_header(model)["nodes"])}
    pairs = []
    for source, target in selectors:
        links = nodes[source].get("weldedLinks", [])
        link = next((w for w in links if w["targetUUID"] == target), None)
        if not link or not any(j >= 0 for j in link["indices"]):
            raise ValueError(f"No reference welds from {source} to {target}")
        pairs.extend([source, i, target, j] for i, j in enumerate(link["indices"]) if j >= 0)
    return pairs


def render(renderer, ffmpeg, inputs, directory, fps, size, view, reference, cache=None, identities=None):
    sides = ("right",) if len(inputs) == 1 else ("left", "right")
    directories = [directory / side for side in sides]
    profiles = [view.get(side, {}) for side in sides]
    cameras = view.get("cameras")
    if cameras is None:
        readings = []
        for model, output, profile in zip(inputs, directories, profiles):
            eyes = profile.get("eyes")
            measured = directory / "framing" / output.name
            invoke(renderer, model, {"eyes": eyes if eyes is not None else eye_refs(model_header(model))}, measured)
            readings.append(json.loads((measured / "framing.json").read_text()))
        cameras = framing(readings[0], readings[-1], size)
    if len(cameras) != 3 or any(len(c) != 3 or c[2] <= 0 or not all(map(math.isfinite, c)) for c in cameras):
        raise ValueError("Expected three finite cameras [center_x, center_y, zoom].")
    custom = "poses" in view
    frames = pose_trace(view["poses"], fps) if custom else timeline(fps)
    seams = reference_seams(inputs[0], view["welds"]) if view.get("welds") else []
    # Some puppets have baked-in eyebrows with no independent control.
    available = [{p["name"] for p in model_header(model)["param"]} for model in inputs]
    channels = [i for i, name in enumerate(PARAMETERS)
                if not name.startswith("Eyebrow::") or any(name in names for names in available)]
    plan = dict(parameters=[PARAMETERS[i] for i in channels], fps=fps, size=size, cameras=cameras,
                frames=[[frame[0], *(v for i in channels for v in frame[1+2*i:3+2*i])]
                        for frame in frames])
    for index, (model, output, profile) in enumerate(zip(inputs, directories, profiles)):
        side_plan = dict(plan, hide=profile.get("hide", []), wires=profile.get("wires", []),
                         seams=profile.get("seams", seams))
        if cache is None or identities[index] is None:
            invoke(renderer, model, side_plan, output)
            continue
        # Cache immutable inputs only. The owning worker discards the cache on exit.
        key = hashlib.sha256(json.dumps([identities[index], side_plan], sort_keys=True).encode()).hexdigest()
        cached = cache / key
        if not cached.exists():
            with tempfile.TemporaryDirectory(dir=cache) as staging:
                frames_dir = Path(staging) / "frames"
                invoke(renderer, model, side_plan, frames_dir)
                frames_dir.rename(cached)
        output.mkdir(exist_ok=True)
        for item in cached.iterdir():
            if not (output / item.name).exists():
                os.link(item, output / item.name)
    metadata = directory / "chapters.txt"
    chapters = [(0, len(frames), "Pose probe")] if custom else [
        (i*SECONDS*fps, (i+1)*SECONDS*fps, title) for i, title in enumerate(CHAPTERS)]
    metadata.write_text(";FFMETADATA1\n" + "".join(
        f"[CHAPTER]\nTIMEBASE=1/{fps}\nSTART={a}\nEND={b}\ntitle={title}\n"
        for a, b, title in chapters), encoding="utf-8")
    args = [ffmpeg, "-nostdin", "-loglevel", "error", "-y"]
    for output in directories:
        args.extend(["-framerate", str(fps), "-i", str(output / "%d.png")])
    left_label = "Auto-rig" if reference == "autorig" else "Before edit"
    label = ("hstack,pad=iw:ih+32:0:32:color=0x333338,"
             f"drawtext=text='{left_label}':x=12:y=6:fontsize=18:fontcolor=white,"
             "drawtext=text='Adjusted':x=w/2+12:y=6:fontsize=18:fontcolor=white") if len(inputs) == 2 else "null"
    video = directory / "comparison.mp4"
    subprocess.run([*args, "-f", "ffmetadata", "-i", metadata, "-filter_complex", label,
                    "-map_chapters", str(len(inputs)), "-map_metadata", str(len(inputs)), "-frames:v", str(len(frames)),
                    "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "veryfast", "-crf", "17",
                    "-movflags", "+faststart", video], check=True)
    return video


def stable_seams(reference, candidate):
    """Track reference weld landmarks even if the candidate removed a weld constraint."""
    refs = {n["uuid"]: n for n in walk(model_header(reference)["nodes"])}
    nodes = {n["uuid"]: n for n in walk(model_header(candidate)["nodes"])}
    pairs, remeshed, seen = [], [], set()
    for source, node in refs.items():
        for link in node.get("weldedLinks", []):
            target = link["targetUUID"]
            indices = [(i, j) for i, j in enumerate(link["indices"]) if j >= 0]
            if not indices or target not in refs:
                continue
            if any(n not in nodes or nodes[n].get("mesh", {}).get("verts") != refs[n].get("mesh", {}).get("verts")
                   for n in (source, target)):
                remeshed.append([source, target])
                continue
            for k in sorted({0, len(indices)//2, len(indices)-1}):
                i, j = indices[k]
                ident = tuple(sorted(((source, i), (target, j))))
                if ident not in seen:
                    seen.add(ident)
                    pairs.append([source, i, target, j])
    return pairs, remeshed


def seam_observations(directory, pairs, remeshed, size, fps):
    import csv
    issues, previous = {}, {}
    worst = None
    with (directory/"left-seams.csv").open() as a, (directory/"right-seams.csv").open() as b:
        for left, right in zip(csv.DictReader(a), csv.DictReader(b), strict=True):
            frame, idx = int(left["frame"]), int(left["pair"])
            if (left["frame"], left["pair"]) != (right["frame"], right["pair"]):
                raise ValueError("Seam captures are out of sync")
            before, after = float(left["gap_px"]), float(right["gap_px"])
            if not math.isfinite(before) or not math.isfinite(after):
                raise ValueError("Invalid projected weld position")
            if before <= 1.5*size/640 and after-before > 2.5*size/640:
                if previous.get(idx) == frame-1 and (worst is None or after-before > worst["increase_px"]):
                    worst = dict(frame=frame, points=pairs[idx], reference_px=before,
                                 candidate_px=after, increase_px=after-before)
                previous[idx] = frame
    if worst is not None:
        issues["dynamics/reversal-and-welds"] = f"Reference weld visibly separates across consecutive frames: {worst}"
    return {"issues": issues, "sampled_pairs": len(pairs), "remeshed_links": remeshed, "largest_opening": worst}
