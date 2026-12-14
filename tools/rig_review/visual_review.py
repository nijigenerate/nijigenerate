"""Per-observation visual review against matching native playback frames."""
import json
import math
import subprocess
from functools import lru_cache

from PIL import Image, ImageChops, ImageDraw, ImageOps

# Each entry has its own verdict and suggested observation interval (seconds).
# A defect can be cited anywhere in the actual playback.
CHECKS = {
    "neck": {"yaw-neck": (6, 9), "chin-neck-length": (6, 12), "shoulders-roll": (9, 18)},
    "body": {"lean-range": (12, 16), "head-translation": (12, 14), "chest-depth": (9, 17),
             "hip-leg": (12, 18), "hand-fingers": (12, 18)},
    "contour": {"cheek-above-E": (6, 12), "jaw-below-E": (6, 12), "nose-shadow": (6, 12),
                "back-of-head": (6, 12)},
    "eyelid": {"closed-outline-lashes": (0, 2), "iris-placement": (2, 6), "shadow-occlusion": (0, 2)},
    "eye-motion": {"reopening-moisture": (0, 2), "local-reflection": (0, 2), "lash-lag": (0, 2)},
    "mouth": {"closed-line": (2, 6), "interior-clipping": (2, 6), "oblique-closure": (6, 12)},
    "ear": {"front-back-depth": (6, 12), "weld-and-reversal": (6, 12)},
    "hair": {"root-and-lower-length": (9, 17), "ties-and-shadows": (6, 12), "side-occlusion": (6, 12)},
    "accessory": {"hair-attachments": (6, 12), "rigid-swing": (9, 18), "near-far-3d-mount": (6, 12)},
    "garment": {"collar-pattern-hem": (12, 18), "side-and-straps": (9, 17),
                "hood-depth-and-seam": (9, 17), "sleeve-waist-leg-mask": (12, 18),
                "multiply-shadow": (9, 17)},
    "dynamics": {"material-response": (9, 17), "reversal-and-welds": (13, 17), "settling": (16, 18)},
    "comparison": {"face-playback": (0, 6), "upper-playback": (6, 12), "whole-playback": (12, 18)},
}
WINDOWS = {f"{group}/{key}": window for group, rows in CHECKS.items() for key, window in rows.items()}


def sheets(bundle, left, right, fps):
    directories = (left, right) if left is not None else (right,)
    width = len(directories) * 224
    for chapter in range(3):
        sheet = Image.new("RGB", (2*width, 3*244))
        draw = ImageDraw.Draw(sheet)
        for cell, t in enumerate((.50, .60, 1.23, 2.48, 3.70, 4.90) if chapter == 0
                                 else (.32, 1.20, 2.40, 3.60, 4.80, 5.70)):
            frame = round((6 * chapter + t) * fps)
            x, y = cell % 2 * width, cell // 2 * 244
            for side, directory in enumerate(directories):
                with Image.open(directory / f"{frame}.png") as im:
                    sheet.paste(im.convert("RGB").resize((224, 224), Image.Resampling.LANCZOS),
                                (x + side * 224, y))
            label = "L auto   R candidate" if left is not None else "Production"
            draw.text((x+3, y+225), f"{frame/fps:.2f}s  frame {frame}   {label}")
        sheet.save(bundle / f"chapter-{chapter+1}.jpg", quality=90)


def visual_delta(before, after, row, size):
    x, y, w, h = row["roi"]
    box = (int(x*size), int(y*size), min(size, math.ceil((x+w)*size)), min(size, math.ceil((y+h)*size)))
    # Use lossless, aligned, pre-encode pixels. Require visible contrast in multiple pixels.
    for frame in range(row["frames"][0], row["frames"][1]+1):
        with Image.open(before / f"{frame}.png") as a, Image.open(after / f"{frame}.png") as b:
            diff = ImageChops.difference(a.crop(box).convert("RGB"), b.crop(box).convert("RGB"))
            channels = diff.split()
            peak = ImageChops.lighter(ImageChops.lighter(*channels[:2]), channels[2])
            if sum(peak.histogram()[8:]) >= 3:
                return frame
    return None


def save_citations(directory, initial, candidate, fps, size, checks, autorig=None):
    directory.mkdir(exist_ok=True)
    for key, row in checks.items():
        x, y, w, h = row["roi"]
        box = (int(x*size), int(y*size), math.ceil((x+w)*size), math.ceil((y+h)*size))
        lo, hi = row["frames"]
        sources = [("initial", initial), ("candidate", candidate)]
        if autorig is not None:
            sources.insert(0, ("autorig", autorig))
        poses = [p["frame"] for p in row.get("poses", [])]
        frames = list(dict.fromkeys([lo, (lo+hi)//2, hi, *poses]))
        relation = row.get("relation")
        frame = relation.get("frame") if isinstance(relation, dict) else None
        if poses and type(frame) is int and min(poses) < frame < max(poses) and frame not in frames:
            frames.append(frame)
        sheet = Image.new("RGB", (len(frames)*180, len(sources)*142))
        draw = ImageDraw.Draw(sheet)
        for col, frame in enumerate(frames):
            for num, (label, source) in enumerate(sources):
                with Image.open(source / f"{frame}.png") as im:
                    crop = ImageOps.contain(im.crop(box).convert("RGB"), (180, 120))
                sheet.paste(crop, (180*col+(180-crop.width)//2, 142*num))
                draw.text((180*col+2, 142*num+122), f"{label} {frame/fps:.2f}s")
        sheet.save(directory / (key.replace("/", "-") + ".png"))


def review(command, prompt, loc):
    result = subprocess.run(command, cwd=loc, input=prompt, text=True, stdout=subprocess.PIPE, check=True)
    try:
        return json.loads(result.stdout)
    except ValueError as exc:
        raise ValueError("Visual reviewer must return one JSON object on stdout") from exc


def inspect_rows(answer, capture, fps, size, initial=None, candidate=None, diagnosed=None):
    if not isinstance(answer, dict) or answer.get("capture") != capture or not isinstance(answer.get("checks"), dict):
        raise ValueError("Missing or stale visual review")
    checks = answer["checks"]
    if checks.keys() != WINDOWS.keys():
        raise ValueError(f"Incomplete evidence: missing {sorted(WINDOWS.keys()-checks.keys())}, "
                         f"unknown {sorted(checks.keys()-WINDOWS.keys())}")
    issues = {}
    allowed = {"sound", "defect", "absent"} if diagnosed is None else {"preserved", "improved", "absent", "retake"}
    for key in WINDOWS:
        row = checks[key]
        if not isinstance(row, dict) or row.get("status") not in allowed:
            raise ValueError(f"{key}: invalid verdict")
        for field in ("before", "after"):
            if not isinstance(row.get(field), str) or not row[field].strip():
                raise ValueError(f"{key}: missing {field} observation")
        frames = row.get("frames")
        if (not isinstance(frames, list) or len(frames) != 2 or any(type(f) is not int for f in frames)
                or not 0 <= frames[0] <= frames[1] < 18*fps):
            raise ValueError(f"{key}: cite a valid frame or interval in the full playback")
        roi = row.get("roi")
        if (not isinstance(roi, list) or len(roi) != 4
                or any(type(v) not in (float, int) or not math.isfinite(v) or v < 0 for v in roi)
                or min(roi[2:]) <= 0 or roi[0]+roi[2] > 1.000001 or roi[1]+roi[3] > 1.000001):
            raise ValueError(f"{key}: expected a normalized x,y,width,height on one side")
        status = row["status"]
        if status == "absent" and key.split("/")[0] in ("mouth", "eye-motion", "eyelid", "comparison", "neck", "body"):
            issues[key] = "Mandatory reference feature cannot be waived"
        if status in {"retake", "defect"}:
            issues[key] = row["after"]
        if diagnosed is None:
            continue
        if diagnosed[key]["status"] == "defect" and status != "improved":
            issues[key] = "Initial defect still needs verified improvement: " + diagnosed[key]["after"]
        if status == "absent" and diagnosed[key]["status"] not in ("absent", "unassessed"):
            issues[key] = "Previously visible feature disappeared"
        row.pop("change_frame", None)
        if status == "improved":
            if key.startswith("comparison/") and diagnosed[key]["status"] != "defect":
                issues[key] = "Playback coverage is not a model improvement"
            else:
                frame = visual_delta(initial, candidate, row, size)
                if frame is None:
                    issues[key] = "No visible change from the initial production in the cited region and interval"
                else:
                    row["change_frame"] = frame
    return issues


@lru_cache(maxsize=8)
def coverage_poses(fps):
    """Two prescribed control states per criterion, independent of the reviewer's ROI."""
    from comparison import timeline
    trace = timeline(fps)
    result = {}
    for key,(start,end) in WINDOWS.items():
        group,item = key.split("/")
        # These sequences intentionally contain two independent impulses or two ends
        # of a reversal. Positions outside a row's declared window are never cited.
        if group == "eye-motion":
            seconds = (.70,1.38)
        elif group == "eyelid" and start==0:
            seconds = (.47,.62)
        elif item=="closed-line":
            seconds=(3.50,5.50)
        elif item=="interior-clipping":
            seconds=(2.50,3.50)
        elif item=="settling":
            seconds=(16.15,17.75)
        else:
            if group in ("ear","contour","hair","accessory","neck"):
                columns=(1,2,3)
            elif group in ("garment","body","dynamics"):
                columns=(5,6,7)
            elif group=="eyelid":
                columns=(9,10)
            elif group=="mouth":
                columns=(1,2,3,21)
            else:
                columns=(1,2,3,5,6,7,13,21)
            indices=list(range(start*fps+1,end*fps-1,max(1,fps//8)))
            def distance(i,j):
                return sum((trace[i][c]-trace[j][c])**2 for c in columns)
            a,b=max(((i,j) for index,i in enumerate(indices) for j in indices[index+1:]
                     if j-i>=fps*.25),key=lambda pair:distance(*pair))
            seconds=(a/fps,b/fps)
        result[key]=[round(t*fps) for t in seconds]
    return result


def inspect_coverage(rows, poses, node_ids, *, single=False):
    issues={}
    fields = ("candidate",) if single else ("autorig", "candidate")
    for key,required in poses.items():
        row=rows[key]
        observations=row.get("poses")
        if not isinstance(observations,list) or len(observations)!=len(required):
            raise ValueError(f"{key}: both prescribed poses must be inspected")
        targets=row.get("parts")
        if row["status"]!="absent" and (not isinstance(targets,list) or not targets or
                                        any(type(i) is not int or i not in node_ids for i in targets)):
            raise ValueError(f"{key}: identify the actual model nodes being reviewed")
        for frame,obs in zip(required,observations):
            if (not isinstance(obs,dict) or obs.get("frame")!=frame or
                obs.get("result") not in ("sound","defect","absent","unclear") or
                not all(isinstance(obs.get(k),str) and obs[k].strip() for k in fields)):
                raise ValueError(f"{key}: invalid reference/candidate observation for frame {frame}")
            if obs["result"] in ("defect","unclear") or (obs["result"]=="absent")!=(row["status"]=="absent"):
                issues[key]=f"Frame {frame}: "+obs["candidate"]
    return issues
