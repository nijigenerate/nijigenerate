"""Isolate the visible optical and eyelash response to the same blink impulse."""
import math
import os
import subprocess

from PIL import Image, ImageChops, ImageFilter, ImageMath
from comparison import invoke
from face_attachment import read_meshes


BLINK_FRAMES = 55


def add_issue(issues, key, reason):
    issues[key] = " ".join(filter(None, (issues.get(key), reason)))


def fixed_gaze(on, off, irises, frames):
    """Compare the same iris vertices, removing the stationary ON/OFF offset."""
    measurements, failures = {}, []
    for side, ids in irises.items():
        if not ids:
            failures.append(f"{side}: no identifiable gaze-bound iris mesh")
        for node in ids:
            rest = on.get((4, node), {})
            reference = off.get((4, node), {})
            if not rest or rest.keys() != reference.keys():
                failures.append(f"{side}: missing neutral trace for iris {node}")
                continue
            xs = [p[0] for p in rest.values()]
            tolerance = max(.05, .005*(max(xs)-min(xs)))
            worst, at = 0., 4
            for i in frames:
                a, b = on.get((i, node), {}), off.get((i, node), {})
                if a.keys() != rest.keys() or b.keys() != rest.keys():
                    failures.append(f"{side}: incomplete trace for iris {node} at {i}")
                    break
                for v, (x, y) in a.items():
                    drift = math.hypot((x-b[v][0])-(rest[v][0]-reference[v][0]),
                                       (y-b[v][1])-(rest[v][1]-reference[v][1]))
                    if not math.isfinite(drift):
                        failures.append(f"{side}: non-finite trace for iris {node} at {i}")
                        break
                    if drift > worst:
                        worst, at = drift, i
            measurements[str(node)] = dict(side=side, max_drift=worst, tolerance=tolerance, frame=at)
            if worst > tolerance:
                failures.append(f"{side}: blink moves iris {node} by {worst:.3f} at frame {at}, tolerance {tolerance:.3f}")
    return measurements, failures


def trace_gaze(root, irises, metrics, count):
    traces = [read_meshes(root / label / "meshes.csv") for label in ("on", "off")]
    measurements, failures = fixed_gaze(*traces, irises, [*range(9,21), *range(25,count)])
    metrics["fixed_gaze"] = measurements
    if failures:
        key = "eye-motion/reopening-moisture"
        metrics["issues"][key] = " ".join([metrics["issues"].get(key, ""), *failures]).strip()


def signed_difference(on, muted, without, without_muted):
    # Keep signed differences in 32-bit space. uint8 subtraction wraps a bright glint.
    return [ImageMath.lambda_eval(lambda p: (p["on"]-p["muted"])-(p["without"]-p["base"]),
                                  on=a.convert("I"), muted=b.convert("I"),
                                  without=c.convert("I"), base=d.convert("I"))
            for a, b, c, d in zip(on.split(), muted.split(), without.split(), without_muted.split())]


def visible_signal(values, resting, eye_width):
    channels = [ImageMath.lambda_eval(lambda p: abs(p["a"]-p["b"]), a=a, b=b).convert("L")
                for a, b in zip(values, resting)]
    peak = ImageChops.lighter(ImageChops.lighter(channels[0], channels[1]), channels[2])
    # Require a neighbourhood, excluding disjoint antialias specks. This is a rejection
    # floor. An independent viewer still has to recognise the effect at normal speed.
    mask = peak.point(lambda v: 255 if v >= 24 else 0).filter(ImageFilter.MedianFilter(3))
    count = mask.histogram()[255]
    tail = peak.point(lambda v: 255 if v >= 8 else 0).filter(ImageFilter.MedianFilter(3))
    return {"pixels": count, "fraction": round(count/(eye_width*eye_width), 6),
            "tail_pixels": tail.histogram()[255], "bounds": mask.getbbox()}


def reflection_decay(series, width):
    """Look for a visible tail on both impulses and recovery on the long second hold."""
    amplitudes = [s["tail_pixels"] for s in series]
    floor = max(3, math.ceil(.0005*width**2))
    pulses = []
    for start, end in ((9, 21), (25, len(series))):
        peak = max(amplitudes[start:start+7])
        threshold = max(floor, math.ceil(.05*peak))
        tail = amplitudes[start+4:end]
        pulses.append({"peak": peak, "tail": any(min(a,b) >= threshold for a,b in zip(tail,tail[1:])),
                       "last_visible_frame": max((i for i in range(start,end) if amplitudes[i]>=threshold), default=None)})
    settled = max(amplitudes[-3:]) <= max(floor, .15*pulses[-1]["peak"])
    return {"pulses": pulses, "settled": settled}


def judge_pulses(series, pulses, eye_width, fraction=.0025):
    floor = max(5, math.ceil((fraction-0.0000005)*eye_width**2))
    for pulse in pulses:
        visible = [series[i]["pixels"] >= floor for i in pulse]
        if not any(a and b and c for a,b,c in zip(visible,visible[1:],visible[2:])):
            return False
    return True


def isolated_blink(model, renderer, plan, root, output, boxes, motors, groups, metrics):
    import itertools
    fps = plan["fps"]
    frames = plan["frames"]
    pulses = (range(9,16), range(25,32))
    ffmpeg = os.environ.get("FFMPEG", "ffmpeg")
    video = output/"blink-physics.mp4"
    # Pixel-for-pixel face framing and native time, simultaneously visible in two eyes.
    subprocess.run([ffmpeg, "-nostdin", "-loglevel", "error", "-y",
                    "-framerate", str(fps), "-i", str(root/"on/%d.png"),
                    "-framerate", str(fps), "-i", str(root/"off/%d.png"),
                    "-filter_complex", "hstack,pad=iw:ih+26:0:26:color=0x333338,drawtext=text='Physics ON':x=12:y=4:fontsize=16:fontcolor=white,drawtext=text='Physics OFF':x=w/2+12:y=4:fontsize=16:fontcolor=white",
                    "-c:v","libx264","-pix_fmt","yuv420p","-crf","15","-preset","veryfast",video],check=True)
    metrics["blink_layers"] = {}
    for label, key in (("reflection", "eye-motion/local-reflection"), ("lash", "eye-motion/lash-lag")):
        ids = sorted(set(itertools.chain.from_iterable(groups[side][label] for side in boxes)))
        stats = metrics["blink_layers"][label] = {}
        if not ids:
            metrics["issues"][key] = f"No {label} artwork driven by either blink motor"
            continue
        no_layer, no_layer_muted = root/(label+"-removed"), root/(label+"-removed-muted")
        invoke(renderer, model, dict(plan, disable_parts=ids), no_layer)
        invoke(renderer, model, dict(plan, disable_parts=ids, mute_physics=motors), no_layer_muted)
        for side, box in boxes.items():
            def values(frame):
                crops=[]
                for directory in (root/"on", root/"off", no_layer, no_layer_muted):
                    with Image.open(directory/f"{frame}.png") as image:
                        crops.append(image.convert("RGB").crop(box))
                return signed_difference(*crops)
            rest=values(4)
            width=box[2]-box[0]
            sequence = root/(label+"-"+side+"-isolated")
            sequence.mkdir()
            series=[]
            for i in range(len(frames)):
                layers = values(i)
                series.append(visible_signal(layers,rest,width))
                with Image.open(root/"off"/f"{i}.png") as im:
                    base = im.convert("RGB").crop(box)
                # Restore just this layer's physics-dependent contribution onto the
                # muted artwork. Use the signed native RGB difference at gain 1.
                bands = [ImageMath.lambda_eval(lambda v:v["b"]+v["s"]-v["r"],
                         b=b.convert("I"),s=a,r=r).convert("L")
                         for b,a,r in zip(base.split(),layers,rest)]
                motion=Image.merge("RGB",bands)
                pair=Image.new("RGB",(2*width,base.height))
                pair.paste(motion);pair.paste(base,(width,0))
                pair.save(sequence/f"{i}.png")
            subprocess.run([ffmpeg,"-nostdin","-loglevel","error","-y","-framerate",str(fps),
                            "-i",str(sequence/"%d.png"),"-vf","pad=ceil(iw/2)*2:ceil(ih/2)*2",
                            "-c:v","libx264","-crf","13","-pix_fmt","yuv420p",
                            output/f"blink-{label}-{side}.mp4"],check=True)
            stats[side] = {"parts": groups[side][label], "frames":series}
            if label == "reflection":
                decay = stats[side]["decay"] = reflection_decay(series, width)
                if not decay["settled"] or not all(p["tail"] for p in decay["pulses"]):
                    add_issue(metrics["issues"], key, f"{side}: reflection flashes or fails to settle after reopening: {decay}")
            if not groups[side][label] or not judge_pulses(series,pulses,width,metrics.get("reference_floors",{}).get(label,.0025)):
                add_issue(metrics["issues"], key, f"{side}: {label} lacks a visible response for three successive open frames after both blinks")


def blind_playback(output, metrics):
    """Randomise the two sides for each eye and each repetition of the blink."""
    import secrets
    rois = metrics.get("blink_eye_rois")
    source = output/"blink-physics.mp4"
    if not rois or not source.is_file():
        return {}
    recipes, expected, clip_ids, inputs = [], {}, [], []
    cases = [(side,group) for group in ("reflection","lash") for side in ("L","R")]
    for i,(side,group) in enumerate(cases):
        source = output/f"blink-{group}-{side}.mp4"
        if not source.is_file():
            return {}
        inputs.extend(["-i",str(source)])
        order = secrets.randbelow(2)
        expected[str(i+1)] = "AB"[order]
        recipes.append(f"[{i}:v]split=2[a{i}][b{i}]")
        for col,letter in enumerate("ab"):
            index = i*2+col
            offset = "0" if col==order else "iw/2"
            recipes.append(f"[{letter}{i}]crop=iw/2:ih:{offset}:0[c{index}]")
        name=f"v{i}"
        recipes.append(f"[c{i*2}][c{i*2+1}]hstack,pad=iw:ih+26:0:26,drawtext=text='{i+1} A':x=4:y=5:fontsize=14:fontcolor=white,drawtext=text='B':x=w/2+4:y=5:fontsize=14:fontcolor=white,loop=loop=1:size={BLINK_FRAMES}:start=0,setpts=N/30/TB[{name}]")
        clip_ids.append("["+name+"]")
    recipes.append("".join(clip_ids)+"concat=n=4:v=1:a=0[v]")
    subprocess.run([os.environ.get("FFMPEG","ffmpeg"),"-nostdin","-loglevel","error","-y",
                    *inputs,"-filter_complex",";".join(recipes),"-map","[v]","-c:v","libx264",
                    "-pix_fmt","yuv420p","-crf","13",output/"blink-blind.mp4"], check=True)
    return expected


def check_blind_answer(expected, answer):
    if not expected:
        return {"eye-motion/reopening-moisture":"No native blink trials available"}
    if not isinstance(answer,dict) or answer.keys()!=expected.keys():
        raise ValueError("Supply one blink_trials entry for each of trials 1–4")
    issues = {}
    for trial,key in expected.items():
        response = answer[trial]
        if not isinstance(response,dict) or response.get("side") not in ("A","B","unclear"):
            raise ValueError(f"Trial {trial} requires A, B or unclear")
        if not isinstance(response.get("observation"),str) or not response["observation"].strip():
            raise ValueError(f"Describe the observed location and change in trial {trial}")
        if response["side"]!=key:
            item = "eye-motion/local-reflection" if int(trial) <= 2 else "eye-motion/lash-lag"
            issues[item] = f"Trial {trial}: layer response could not be distinguished at native contrast and speed"
    return issues


def response_levels(metrics):
    """Lowest sustained reopening response across the two pulses, separately for each eye."""
    result = {}
    for group in ("reflection", "lash"):
        result[group] = {}
        for side in ("L", "R"):
            frames = metrics.get("blink_layers", {}).get(group, {}).get(side, {}).get("frames", [])
            if len(frames)<32:
                result[group][side] = 0.
                continue
            peaks = []
            for start,end in ((9,16),(25,32)):
                peaks.append(max(min(frames[i+j]["fraction"] for j in range(3))
                                 for i in range(start,end-2)))
            result[group][side] = min(peaks)
    return result


def compare_reference_response(metrics, references):
    levels = response_levels(metrics)
    issues = {}
    for group,key in (("reflection","eye-motion/local-reflection"),("lash","eye-motion/lash-lag")):
        weakest = min(min(item["levels"][group].values()) for item in references.values())
        if weakest<=0:
            issues[key] = f"Unable to measure {group} in one of the selected references"
            continue
        for side,level in levels[group].items():
            if level<weakest:
                add_issue(issues, key, f"{side}: {group} {level:.4f} of eye crop, below the weakest calibrated reference {weakest:.4f}")
    return {"levels": levels, "issues":issues}
