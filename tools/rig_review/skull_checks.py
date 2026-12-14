"""Render the rear head separately and measure its exposed contour throughout head turns."""
import hashlib
import io
import json
import math
import os
import re
import subprocess
import tempfile
import zipfile
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw

from comparison import eye_refs, invoke, model_header, walk

ITEM = "contour/back-of-head"
SIZE = 336
# Adjacent targets are interpolated; snapshots and errors use the same frame sequence.
POSES = (
    (0, 0, 0), (-1, 0, 0), (1, 0, 0), (0, -1, 0), (0, 1, 0),
    (-1, -1, 0), (1, -1, 0), (-1, 1, 0), (1, 1, 0),
    (.75, .65, .6), (-.75, -.65, -.6), (0, 0, 0),
)
STEPS = 3


def resolve_parts(doc):
    nodes = list(walk(doc["nodes"]))
    parts = [n for n in nodes if n["type"] == "Part"]
    parents = {c["uuid"]: p for p in nodes for c in p.get("children", [])}

    def folded(n):
        return re.sub(r"[\s_:#\-]+", "", n["name"]).casefold()

    def in_rear(n):
        while n["uuid"] in parents:
            n = parents[n["uuid"]]
            if "head/hair:back" in n["name"].casefold():
                return True
        return False

    face = [n for n in parts if folded(n) in {"face", "facebase", "faceskin", "顔面", "顔", "顔ベース"}]
    cap_names = {"backhead", "backofhead", "headback", "rearskull", "scalp", "hairscalp", "後頭部", "頭皮"}
    rear = [n for n in parts if folded(n) in cap_names or (folded(n) == "head" and in_rear(n))]
    kind = "skull"
    if not rear:
        kind = "rear hair"
        rear = [n for n in parts if re.search(r"back.*hair|hair.*back|後ろ?髪", folded(n))
                and not re.search(r"shadow|highlight|ear|ribbon|影|ハイライト", folded(n))]
        if not rear:
            rear = [n for n in parts if in_rear(n)
                    and not re.search(r"tail|ear|bow|ribbon|shadow|highlight|耳|影|リボン", folded(n))]
    return [n["uuid"] for n in face], [n["uuid"] for n in rear], kind, [n["uuid"] for n in parts]


def mask_delta(a, b):
    r, g, bl = ImageChops.difference(a, b).split()
    return ImageChops.lighter(ImageChops.lighter(r, g), bl).point(lambda v: 255 if v > 12 else 0)


def envelope(points):
    def chain(vertices):
        out = []
        for x, y in vertices:
            while len(out) > 1:
                (ax, ay), (bx, by) = out[-2:]
                if (bx-ax)*(y-ay) > (by-ay)*(x-ax):
                    break
                out.pop()
            out.append((x, y))
        return out

    points = sorted(set(points))
    return chain(points)[:-1] + chain(reversed(points))[:-1]


def contour(layer):
    box = layer.getbbox()
    if not box:
        return None
    matte = layer.crop(box)
    width, height = matte.size
    if min(width, height) < 8:
        return None
    rows, verts = [], []
    for y in range(height):
        b = matte.crop((0, y, width, y+1)).getbbox()
        if b:
            rows.append((b[0], y, b[2]-1))
            verts.extend(((b[0], y), (b[2]-1, y)))
    hull = Image.new("L", matte.size)
    ImageDraw.Draw(hull).polygon(envelope(verts), fill=255)
    dents = []
    for left, y, right in rows:
        if height*.12 < y < height*.73:
            hb = hull.crop((0, y, width, y+1)).getbbox()
            dents.append(max(left-hb[0], hb[2]-1-right))
    if not dents:
        return None
    # The upper eleven per mille of the head is a narrow cap on a curved crown.
    top_strip = matte.crop((0, 0, width, max(2, round(height*.011)+1)))
    crown = sum(1 for x in range(round(.15*width), round(.85*width))
                if top_strip.crop((x, 0, x+1, top_strip.height)).getbbox())
    return dict(bounds=box, aspect=width/height, dent=sorted(dents)[round(.95*(len(dents)-1))]/width,
                crown_flat=crown/width, area=layer.histogram()[255],
                clipped=box[0]==0 or box[1]==0 or box[2]==layer.width or box[3]==layer.height)


def poses():
    controls = [POSES[0]]
    for a, b in zip(POSES, POSES[1:]):
        for j in range(1, STEPS+1):
            controls.append(tuple(x+(y-x)*j/STEPS for x,y in zip(a,b)))
    return controls


def native_samples(model, renderer, work, camera):
    doc = model_header(model)
    face_ids, rear_ids, kind, parts = resolve_parts(doc)
    if not face_ids or not rear_ids:
        return None
    controls = poses()
    pp = {p["name"] for p in doc["param"]}
    if "Face::Yaw-Pitch" not in pp:
        return None
    roll = "Face::Roll" in pp
    plan = dict(parameters=["Face::Yaw-Pitch"]+(["Face::Roll"] if roll else []), cameras=[camera],
                frames=[[0,x,y]+([r,0] if roll else []) for x,y,r in controls], fps=30, size=SIZE,
                seams=[], hide=[], wires=[])
    for name, hidden in (("full", []), ("without", rear_ids), ("rear", set(parts)-set(rear_ids)),
                         ("face", set(parts)-set(face_ids))):
        invoke(renderer, model, dict(plan, hide=sorted(hidden)), work/name)
    sample_frames = {}
    records = []
    for i, control in enumerate(controls):
        def frame(name):
            with Image.open(work/name/f"{i}.png") as image:
                return image.convert("RGB")
        full, no_rear, rear, face = map(frame, ("full", "without", "rear", "face"))
        # The native capture clears to this exact linear background, including in poses
        # where a long strand or a hat covers a corner of the image.
        bg = Image.new("RGB", rear.size, (102,99,105))
        rear_mask, skin = mask_delta(rear, bg), mask_delta(face, bg)
        met = contour(rear_mask)
        if met is None or not skin.getbbox():
            return None
        overlap = ImageChops.darker(rear_mask, skin).histogram()[255]
        exposed = mask_delta(full, no_rear)
        met.update(frame=i, pose=control, visible=exposed.histogram()[255],
                   skin_overlap=overlap/max(1, min(met["area"], skin.histogram()[255])))
        records.append(met)
        if i % STEPS == 0:
            overlay = Image.new("RGB", rear.size, "#36363a")
            overlay.paste("#c6a754", (0,0), skin)
            overlay.paste("#7499c4", (0,0), rear_mask)
            overlay.paste("#ad9784", (0,0), ImageChops.darker(rear_mask, skin))
            sample_frames[i] = (full, overlay, exposed.convert("RGB"))
    return dict(kind=kind, face_ids=face_ids, rear_ids=rear_ids, frames=records), sample_frames


def faults(current, reference):
    neutral = current["frames"][0]
    notes = {}
    for row in current["frames"][1:]:
        if row["visible"] < max(20, .004*neutral["area"]):
            continue
        def mark(reason, value):
            if reason not in notes or value > notes[reason][0]:
                notes[reason] = (value, row["frame"], row["pose"])
        if neutral["skin_overlap"] > .28 and row["skin_overlap"] < .38*neutral["skin_overlap"]:
            mark("rear head separated from the facial surface", neutral["skin_overlap"]-row["skin_overlap"])
        if (current["kind"] != "skull" or row["clipped"] or neutral["clipped"]
                or abs(row["pose"][2]) > .05):
            continue
        if neutral["dent"] < .035 and row["dent"] > max(.065, neutral["dent"]+.045):
            mark("isolated rear contour develops an inward corner in a visible pose", row["dent"])
        if neutral["crown_flat"] < .39 and row["crown_flat"] > max(.53, neutral["crown_flat"]+.23):
            mark("rounded crown flattens across more than half its width", row["crown_flat"])
        if reference and reference["kind"] == "skull":
            base = reference["frames"][row["frame"]]
            ratio = (row["aspect"]/neutral["aspect"])/(base["aspect"]/reference["frames"][0]["aspect"])
            if not base["clipped"] and (ratio > 1.18 or ratio < 1/1.18):
                mark("cranial aspect departs from the automatic rig", max(ratio, 1/ratio))
    return notes


def file_sha(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def load_reference(archive, key, directory):
    """Restore native frames and measurements together. ZIP reads verify each member's CRC."""
    if not archive.is_file():
        return None
    try:
        with zipfile.ZipFile(archive) as bundle:
            manifest = json.loads(bundle.read("manifest.json"))
            if manifest["key"] != key:
                return None
            records = manifest["measurements"]
            expected = poses()
            if [r["pose"] for r in records["frames"]] != [list(p) for p in expected]:
                return None
            full = directory/"full"
            full.mkdir(parents=True, exist_ok=True)
            sheets = {}
            for i in range(len(expected)):
                frame = bundle.read(f"full/{i}.png")
                (full/f"{i}.png").write_bytes(frame)
                if i % STEPS == 0:
                    sheets[i] = tuple(Image.open(io.BytesIO(data)).convert("RGB")
                                      for data in (frame, bundle.read(f"layers/{i}.png"),
                                                   bundle.read(f"visible/{i}.png")))
            return records, sheets
    except (OSError, ValueError, KeyError, TypeError, EOFError, zipfile.BadZipFile):
        return None


def store_reference(archive, key, sample, directory):
    # Publish one complete archive so concurrent workers can never read partial evidence.
    with tempfile.TemporaryDirectory(dir=archive.parent) as staging:
        pending = Path(staging)/"reference.zip"
        with zipfile.ZipFile(pending, "w") as bundle:
            records, sheets = sample
            bundle.writestr("manifest.json", json.dumps({"key": key, "measurements": records}, allow_nan=False))
            for i in range(len(records["frames"])):
                bundle.write(directory/"full"/f"{i}.png", f"full/{i}.png")
            for i, (_, layers, visible) in sheets.items():
                for name, image in (("layers", layers), ("visible", visible)):
                    with bundle.open(f"{name}/{i}.png", "w") as stream:
                        image.save(stream, format="PNG")
        os.replace(pending, archive)


def inspect_skull(model, renderer, output, reference=None, initial=None, reference_cache=None):
    """Return blocking evidence keyed by the existing back-of-head checklist item."""
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    inputs = [(label, Path(path)) for label,path in (("auto",reference),("before",initial),("candidate",model))
              if path is not None]
    report = {"issues": {}, "models": {}}
    unresolved = []
    with tempfile.TemporaryDirectory(dir=output) as temp:
        root = Path(temp)
        frame_model = inputs[0][1]
        invoke(renderer, frame_model, {"eyes": eye_refs(model_header(frame_model))}, root/"camera")
        a,b = json.loads((root/"camera/framing.json").read_text())["eyes"]
        sep = math.dist(a,b)
        if not math.isfinite(sep) or sep <= 0:
            raise ValueError("Cannot frame the head")
        camera = [(a[0]+b[0])/2, (a[1]+b[1])/2-.34*sep, SIZE*.21/sep]
        sheets, full_frames = {}, {}
        if reference_cache is not None:
            reference_cache = Path(reference_cache)
            reference_cache.mkdir(parents=True, exist_ok=True)
            renderer_sha = file_sha(renderer)
            conditions = {"renderer": renderer_sha, "measurement": file_sha(__file__),
                          "camera": camera, "poses": poses(), "size": SIZE, "fps": 30}
        for label, path in inputs:
            sha = file_sha(path)
            directory = root/label
            archive = None
            sample = None
            if reference_cache is not None and label in ("auto", "before"):
                key = hashlib.sha256(json.dumps([sha, conditions], sort_keys=True).encode()).hexdigest()
                archive = reference_cache/(key+".zip")
                sample = load_reference(archive, key, directory)
                report.setdefault("reference_cache", {})[label] = {"key": key, "reused": sample is not None}
            reused = sample is not None
            if not reused:
                sample = native_samples(path, renderer, directory, camera)
            if sha != file_sha(path) or (reference_cache is not None and renderer_sha != file_sha(renderer)):
                unresolved.append(f"{label}: input or renderer changed during sampling")
                sample = None
            elif archive is not None and sample is not None and not reused:
                store_reference(archive, key, sample, directory)
            source = directory/"full"
            if sample is None:
                unresolved.append(f"{label}: could not isolate both rear head and facial surface")
                continue
            report["models"][label], sheets[label] = sample
            full_frames[label] = source
            report["models"][label]["sha256"] = sha
        if "candidate" in sheets:
            flags = faults(report["models"]["candidate"], report["models"].get("auto"))
            if flags:
                report["issues"][ITEM] = "; ".join(f"{key} (frame {frame}, pose {p}, value {v:.3f})"
                                                   for key,(v,frame,p) in flags.items())
            elif not any(r["visible"] >= 20 for r in report["models"]["candidate"]["frames"]):
                unresolved.append("No rear-head contribution could be measured in the normal drawing")
        # Compare full art, the overlapping silhouettes, and the rear head's contribution
        # to the normal drawing. The full sequence also includes the intervening samples.
        if sheets:
            tile, text = 108, 16
            sheet = Image.new("RGB", (tile*6, (tile+text)*6*len(sheets)), "#323236")
            draw = ImageDraw.Draw(sheet)
            for group,(label, images) in enumerate(sheets.items()):
                for j,(i, pics) in enumerate(images.items()):
                    for layer,picture in enumerate(pics):
                        x=j%6*tile
                        y=(group*6+(j//6)*3+layer)*(tile+text)
                        sheet.paste(picture.resize((tile,tile), Image.Resampling.LANCZOS),(x,y))
                        draw.text((x+2,y+tile), f"{label} f{i} {('full','layers','visible')[layer]}")
            sheet.save(output/"skull-poses.jpg", quality=90)
            args = [os.environ.get("FFMPEG") or "ffmpeg", "-nostdin", "-v", "error", "-y"]
            labels = []
            for index,(label,directory) in enumerate(full_frames.items()):
                args.extend(["-framerate","30","-i",str(directory/"%d.png")])
                labels.append(f"[{index}:v]pad=iw:ih+22:0:22:color=0x303035,"
                              f"drawtext=text='{label}':x=8:y=2:fontsize=15:fontcolor=white[v{index}]")
            joined = "".join(f"[v{i}]" for i in range(len(labels)))
            join = f"hstack=inputs={len(labels)}" if len(labels)>1 else "null"
            subprocess.run([*args, "-filter_complex", ";".join(labels+[joined+join+"[out]"]),
                            "-map","[out]","-c:v","libx264","-preset","ultrafast","-crf","16",
                            "-pix_fmt","yuv420p",str(output/"skull-motion.mp4")], check=True)
    if unresolved:
        reasons = [report["issues"][ITEM]] if ITEM in report["issues"] else []
        report["issues"][ITEM] = "; ".join(reasons + unresolved)
    report["status"] = "unverified" if unresolved else ("retake" if report["issues"] else "measured")
    (output/"skull-check.json").write_text(json.dumps(report,indent=2,ensure_ascii=False))
    return report
