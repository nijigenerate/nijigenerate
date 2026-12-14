"""Measure painted finger-root attachments on the native deformed mesh over a pose path."""
import hashlib
import json
import math
import subprocess
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw

from comparison import invoke, model_header, walk
from face_attachment import attachment, barycentric, read_meshes, surface_point
from repair_reflection import TextureTable

ITEM = "body/hand-fingers"


def check_hand_contacts(model: Path, renderer, profile: dict, output: Path):
    model, output = Path(model), Path(output)
    output.mkdir(parents=True, exist_ok=True)
    with model.open("rb") as stream:
        sha = hashlib.file_digest(stream, "sha256").hexdigest()
    result = {"source_sha256": sha, "joints": {}, "issues": {}}
    reasons = []
    try:
        measure(model, renderer, profile, output, result, reasons)
    except (ValueError, KeyError, IndexError, OSError, ZeroDivisionError, subprocess.CalledProcessError) as exc:
        reasons.append(f"Hand attachment could not be measured: {exc}")
    with model.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != sha:
            reasons.append("Model changed during the native captures")
    if reasons:
        result["issues"][ITEM] = "; ".join(reasons)
    result["status"] = "retake" if reasons else "pass"
    (output/"hand-contacts.json").write_text(json.dumps(result, indent=2, ensure_ascii=False))
    return result


def measure(model, renderer, profile, output, result, reasons):
    joints, frames = profile["joints"], profile["frames"]
    controls, camera, size = profile["parameters"], profile["camera"], profile["size"]
    tolerance, excursion = profile["max_gap_palm_widths"], profile["min_palm_travel_widths"]
    if (not joints or not 2 <= len(frames) <= 120 or not 0 < tolerance < 1
            or not 0 < excursion or not 128 <= size <= 1024 or not 0 < camera[2]
            or any(len(row) != 2*len(controls) for row in frames)
            or len({j["name"] for j in joints}) != len(joints)
            or len({j["finger"] for j in joints}) != len(joints)):
        raise ValueError("Invalid joint exercise or attachment tolerance")
    nodes = {n["uuid"]: n for n in walk(model_header(model)["nodes"])}
    anchors, uv_points, alpha = {}, {}, {}
    textures = TextureTable(model)
    def painted(node, uv):
        art = alpha[node]
        xy = tuple(min(n-1, max(0, int(v*n))) for n, v in zip(art.size, uv))
        return art.getpixel(xy) >= 96

    for joint in joints:
        for field, node_field in (("finger_uv", "finger"), ("palm_uv", "palm"), ("tip_uv", "finger")):
            node = nodes[joint[node_field]]
            if node["type"] != "Part" or not node.get("enabled", True):
                raise ValueError(f"{joint['name']}: missing or disabled {node_field} drawable")
            mesh = node["mesh"]
            uv = list(zip(mesh["uvs"][::2], mesh["uvs"][1::2]))
            uid = node["uuid"]
            if uid not in alpha:
                alpha[uid] = textures.image(node["textures"][0]).getchannel("A")
                uv_points[uid] = uv
            if not painted(uid, joint[field]):
                raise ValueError(f"{joint['name']}: {field} has no painted surface")
            anchor = attachment(joint[field], mesh["indices"], uv)
            if anchor is None:
                raise ValueError(f"{joint['name']}: {field} outside mesh")
            anchors[joint["name"], field] = anchor
    palms = {j["palm"] for j in joints}
    digits = {j["finger"] for j in joints}
    plan = dict(parameters=controls, cameras=[camera], size=size, fps=profile["fps"],
                frames=[[0, *row] for row in frames], hide=[], wires=[], seams=[])
    invoke(renderer, model, dict(plan, trace_meshes=sorted(palms|digits)), output/"on")
    # A recorded proximal point alone could still belong to an invisible finger.
    # One counterfactual captures actual ink from all fingertips, on the same clock and camera.
    invoke(renderer, model, dict(plan, hide=sorted(digits)), output/"without-fingers")
    world = read_meshes(output/"on"/"meshes.csv")
    deltas = []
    for i in range(len(frames)):
        with Image.open(output/"on"/f"{i}.png") as on, Image.open(output/"without-fingers"/f"{i}.png") as off:
            chans = ImageChops.difference(on.convert("RGB"), off.convert("RGB")).split()
        deltas.append(ImageChops.lighter(ImageChops.lighter(chans[0], chans[1]), chans[2]))
    def screen(p):
        return tuple(round(size/2+(p[k]-camera[k])*camera[2]) for k in (0, 1))
    montage = Image.new("RGB", (2*196, math.ceil(len(joints)/2)*145), "#303036")
    pen = ImageDraw.Draw(montage)
    for index, j in enumerate(joints):
        palm, digit, name = j["palm"], j["finger"], j["name"]
        rest = world[0, palm]
        width = max(v[0] for v in rest.values())-min(v[0] for v in rest.values())
        if width < 1e-6:
            raise ValueError(f"{name}: palm width is zero")
        palm_anchor, finger_anchor = anchors[name, "palm_uv"], anchors[name, "finger_uv"]
        neutral_digit = surface_point(finger_anchor, world[0, digit])
        tri = palm_anchor[0]
        # A root can extend under the palm. Predict its position in the palm triangle's
        # local frame so that this overlap survives rotation without counting as separation.
        neutral_weights = barycentric(neutral_digit, *(rest[v] for v in tri))
        if neutral_weights is None:
            raise ValueError(f"{name}: degenerate palm surface")
        mount = tri, neutral_weights
        gaps, raw_gaps, slips, locations, visible = [], [], [], [], []
        def covered(uid, pt, verts):
            anchor = attachment(pt, nodes[uid]["mesh"]["indices"], verts)
            return anchor is not None and painted(uid, surface_point(anchor, uv_points[uid]))
        for i in range(len(frames)):
            a = surface_point(anchors[name, "palm_uv"], world[i, palm])
            b = surface_point(anchors[name, "finger_uv"], world[i, digit])
            tip = screen(surface_point(anchors[name, "tip_uv"], world[i, digit]))
            raw = math.dist(a,b)/width
            raw_gaps.append(raw)
            slip = math.dist(b, surface_point(mount, world[i, palm]))/width
            slips.append(slip)
            overlap = raw > tolerance and (covered(palm, b, world[i,palm]) or covered(digit, a, world[i,digit]))
            gaps.append(max(slip, 0.0 if overlap else raw))
            locations.append((a,b))
            radius = max(2, round(.055*width*camera[2]))
            box = (tip[0]-radius, tip[1]-radius, tip[0]+radius+1, tip[1]+radius+1)
            visible.append(sum(deltas[i].crop(box).histogram()[13:]) >= 3)
        travel = max(math.dist(locations[0][0], a) for a, b in locations)/width
        worst = max(range(len(frames)), key=gaps.__getitem__)
        result["joints"][name] = dict(finger=digit, palm=palm, peak_frame=worst, pose=frames[worst],
             max_gap_palm_widths=round(gaps[worst], 5), raw_anchor_distance_palm_widths=round(max(raw_gaps),5),
             max_relative_slip=round(max(slips),5), max_gap_model_units=round(gaps[worst]*width, 3),
             palm_width=round(width, 3), travel_palm_widths=round(travel, 4),
             visible_tip_frames=sum(visible), gap_palm_widths=[round(g, 5) for g in gaps])
        if gaps[worst] > tolerance:
            reasons.append(f"{name}: root is {gaps[worst]:.3f} palm widths from its anchor at frame {worst}")
        elif travel < excursion or not any(visible[1:]):
            reasons.append(f"{name}: could not verify visible motion of the attached finger")
        with Image.open(output/"on"/f"{worst}.png") as original:
            image = original.convert("RGB")
        a,b = map(screen, locations[worst])
        ink = ImageDraw.Draw(image)
        ink.line([a,b], fill="#f58c36", width=1)
        for point, color in ((a, "#47d9ea"), (b, "#fc4e61")):
            x,y = point
            ink.ellipse((x-2,y-2,x+2,y+2), outline=color, width=1)
        center = [(a[k]+b[k])//2 for k in (0,1)]
        rad = max(23, math.ceil(max(math.dist(a,b)*.65, width*camera[2]*.78)))
        cx,cy = center
        tile = image.crop((cx-rad,cy-rad,cx+rad,cy+rad)).resize((128,128),Image.Resampling.LANCZOS)
        x,y = index%2*196, index//2*145
        montage.paste(tile,(x,y))
        pen.text((x+2,y+129),f"ID {digit}   f{worst}   {gaps[worst]:.3f}")
    result["frames"] = frames
    result["max_gap_palm_widths"] = tolerance
    montage.save(output/"hand-contacts.jpg",quality=90)
