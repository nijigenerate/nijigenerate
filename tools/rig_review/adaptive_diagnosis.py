"""Discover model-specific problems and test them on one immutable puppet."""
import json
import math
from pathlib import Path
from statistics import median
import tempfile

from PIL import Image, ImageChops, ImageDraw

from common_checks import destinations
from comparison import invoke, lerp_keys, walk
from structure_review import VIEWS
from visual_review import WINDOWS


DEFAULT_PROBE = {
    "anatomy": "contact", "style": "outline", "drive": "motion",
    "visibility": "visibility", "material": "motion",
}
KINDS = {"contact", "outline", "motion", "visibility"}


def has_text(value):
    return isinstance(value, str) and bool(value.strip())


def validate_discovery(answer, nodes, frames):
    coverage, observations = answer.get("coverage"), answer.get("observations")
    if not isinstance(coverage, dict) or coverage.keys() != VIEWS.keys():
        raise ValueError("Describe what was inspected under each of the five viewpoints")
    if not all(has_text(value) for value in coverage.values()):
        raise ValueError("Coverage requires observations of the actual model")
    if not isinstance(observations, list):
        raise ValueError("List the suspected defects in observations, or return an empty list")
    for row in observations:
        if not isinstance(row, dict) or row.get("view") not in VIEWS:
            raise ValueError("Each observation needs one of the five viewpoints")
        if not all(has_text(row.get(k)) for k in ("expected", "observed", "basis")):
            raise ValueError("Describe the expected behaviour, actual symptom and evidence separately")
        parts, frame, roi = (row.get(key) for key in ("parts", "frame", "roi"))
        if (not isinstance(parts, list) or not parts
                or any(type(uid) is not int or uid not in nodes for uid in parts)):
            raise ValueError("Identify the real part or deformer UUIDs involved in the observation")
        if type(frame) is not int or not 0 <= frame < frames:
            raise ValueError("Cite a frame of the single-model video")
        if (not isinstance(roi, list) or len(roi) != 4
                or any(type(v) not in (int, float) or not math.isfinite(v) for v in roi)):
            raise ValueError("Cite a finite normalized x, y, width, height")
        x, y, w, h = roi
        if min(x, y) < 0 or min(w, h) <= 0 or max(x+w, y+h) > 1.000001:
            raise ValueError("The observation must fit within the rendered panel")
        if row.get("item") is not None and row["item"] not in WINDOWS:
            raise ValueError("Use a known routing item or omit item")
        if "probe" in row and not isinstance(row["probe"], dict):
            raise ValueError("probe must be a JSON object")
        if not has_text(row.get("observable")):
            raise ValueError("Specify the visible or measurable difference that would test the expectation")
    return coverage, observations


def related_drivers(parts, doc, nodes, graph):
    """Trace a driver's output to the observed parts or to an ancestor carrying them."""
    targets = set(parts)
    for uid in parts:
        parent = graph["nodes"][uid]["parent"]
        while parent is not None and parent not in targets:
            targets.add(parent)
            parent = graph["nodes"][parent]["parent"]
    params = {p["uuid"]: p for p in doc["param"]}
    return sorted(uid for uid, node in nodes.items()
                  if node.get("type") == "SimplePhysics" and node.get("enabled", True)
                  and any(n["uuid"] in targets for axis in (0, 1)
                          for n, *_ in destinations(params.get(node.get("param")), params, nodes, axis)))


def mesh_size(node):
    return len(node.get("mesh", {}).get("verts", ())) // 2


def make_request(row, options, nodes, controls, total):
    if not isinstance(options, dict) or set(options) - {
        "kind", "parts", "interval", "hide", "drivers", "pairs", "values", "sweep", "wires"
    }:
        raise ValueError("Unknown additional capture options")
    kind = options.get("kind", DEFAULT_PROBE[row["view"]])
    if kind not in KINDS:
        raise ValueError("Use a contact, outline, motion or visibility capture")
    parts = options.get("parts", row["parts"])
    if (not isinstance(parts, list) or not parts
            or any(type(uid) is not int or uid not in nodes for uid in parts)):
        raise ValueError("Capture parts must be real model UUIDs")
    interval = options.get("interval")
    if interval is not None and (not isinstance(interval, list) or len(interval) != 2
                                 or any(type(f) is not int for f in interval)
                                 or not 0 <= interval[0] < interval[1] < total):
        raise ValueError("Specify a valid interval in the original video")
    result = {"kind": kind, "parts": list(dict.fromkeys(parts))}
    if interval is not None:
        result["interval"] = interval
    for key, node_type in (("hide", "Part"), ("drivers", "SimplePhysics")):
        ids = options.get(key, [])
        if (not isinstance(ids, list)
                or any(type(uid) is not int or uid not in nodes or nodes[uid].get("type") != node_type
                       for uid in ids)):
            raise ValueError(f"{key} expects {node_type} UUIDs")
        if ids:
            result[key] = sorted(set(ids))
    pairs = options.get("pairs", [])
    if not isinstance(pairs, list):
        raise ValueError("pairs must be a list of matched mesh points")
    for pair in pairs:
        if (not isinstance(pair, list) or len(pair) != 4 or any(type(v) is not int for v in pair)
                or any(uid not in nodes or not 0 <= i < mesh_size(nodes[uid])
                       for uid, i in ((pair[0], pair[1]), (pair[2], pair[3])))):
            raise ValueError("pairs must be [node, vertex, node, vertex] with valid indices")
    if pairs:
        result["pairs"] = sorted(set(map(tuple, pairs)))
    def control_values(values):
        return isinstance(values, dict) and all(
            name in controls and isinstance(value, list) and len(value) == 2
            and all(type(v) in (int, float) and math.isfinite(v) and lo <= v <= hi
                    for v, lo, hi in zip(value, controls[name].get("min", [-1, -1]),
                                         controls[name].get("max", [1, 1])))
            for name, value in values.items()
        )

    values = options.get("values", {})
    if not control_values(values):
        raise ValueError("values must use the model's existing controls and parameter ranges")
    if values:
        result["values"] = values
    sweep = options.get("sweep")
    if sweep is not None:
        if not isinstance(sweep, list) or len(sweep) < 2 or not all(control_values(key) for key in sweep):
            raise ValueError("sweep needs at least two control states using the model's parameter ranges")
        if not any(sweep) or all(key == sweep[0] for key in sweep[1:]):
            raise ValueError("Change at least one control in the sweep")
        result["sweep"] = sweep
    wires = options.get("wires", [])
    if not isinstance(wires, list):
        raise ValueError("wires must be a list of model-local projected lines")
    for wire in wires:
        if (not isinstance(wire, dict) or set(wire) != {"node", "points"}
                or type(wire["node"]) is not int or wire["node"] not in nodes
                or not isinstance(wire["points"], list) or not wire["points"] or len(wire["points"]) % 2
                or any(not isinstance(p, list) or len(p) != 3
                       or any(type(v) not in (int, float) or not math.isfinite(v) for v in p)
                       for p in wire["points"])):
            raise ValueError("Each wire needs a node UUID and pairs of model-local [x,y,z] endpoints")
    if wires:
        result["wires"] = wires
    return result


def local_plan(source, row, request, controls):
    """Resample the recorded input and frame the cited area using the original camera."""
    origin = row["frame"]
    source_frames, source_fps = source["frames"], source["fps"]
    first, last = request.get("interval", (
        max(0, origin-round(source_fps*.45)), min(len(source_frames)-1, origin+round(source_fps*.36))
    ))
    fps, size = 30, 448
    camera = source["cameras"][source_frames[origin][0]]
    x, y, w, h = row["roi"]
    width = min(1., max(.12, 1.45*max(w, h)))
    scale = source["size"]/camera[2]
    cameras = [[camera[0]+(x+w/2-.5)*scale, camera[1]+(y+h/2-.5)*scale, size/(scale*width)]]
    sweep = request.get("sweep", [])
    extra = (request.get("values", {}).keys() | {name for key in sweep for name in key}) - set(source["parameters"])
    parameter_names = [*source["parameters"], *sorted(extra)]
    defaults = [v for name in parameter_names[len(source["parameters"]):]
                for v in controls[name].get("defaults", [0, 0])]
    overrides = {parameter_names.index(key): value for key, value in request.get("values", {}).items()}
    samples = []
    for frame in range(round((last-first)*fps/source_fps)+1):
        at = min(last, first+frame*source_fps/fps)
        lo, hi = math.floor(at), min(last, math.ceil(at))
        u = at-lo
        values = [a+(b-a)*u for a, b in zip(source_frames[lo][1:], source_frames[hi][1:])] + defaults
        for i, value in overrides.items():
            values[2*i:2*i+2] = value
        samples.append([0, *values])
    center = min(len(samples)-1, max(0, round((origin-first)*fps/source_fps)))
    if sweep:
        keys = []
        state = samples[center][1:].copy()
        for pose in sweep:
            for name, value in pose.items():
                index = parameter_names.index(name)
                state[2*index:2*index+2] = value
            keys.append(state.copy())
        steps = 8*(len(keys)-1)
        samples = [[0, *lerp_keys(keys, i/steps)] for i in range(steps+1)]
        center = steps//2
    if request["kind"] == "motion":
        samples.extend([samples[-1]] * round(.4*fps))
    return dict(parameters=parameter_names, fps=fps, size=size, cameras=cameras, frames=samples,
                hide=[], wires=request.get("wires", []), seams=request.get("pairs", [])), first, center


def isolated_controls(plan, controls, prefix):
    indices = [i for i, param in enumerate(plan["parameters"]) if param.startswith(prefix)]
    neutral = {i: controls[plan["parameters"][i]].get("defaults", [0, 0]) for i in indices}
    if not any(frame[1+2*i:3+2*i] != neutral[i] for i in indices for frame in plan["frames"]):
        return None
    frames = [frame.copy() for frame in plan["frames"]]
    for frame in frames:
        for i in indices:
            frame[1+2*i:3+2*i] = neutral[i]
    return frames


def variants(plan, request, nodes, doc, graph):
    result = {"original": {}}
    if request["kind"] == "visibility" or "hide" in request:
        hide = request.get("hide", [uid for uid in request["parts"] if nodes[uid].get("type") == "Part"])
        for uid in hide:
            result[f"hidden-{uid}"] = {"disable_parts": [uid]}
    if request["kind"] in ("contact", "motion"):
        for prefix, label in (("Face::", "face-held"), ("Body::", "body-held")):
            frames = isolated_controls(plan, graph["controls"], prefix)
            if frames is not None:
                result[label] = {"frames": frames}
    if request["kind"] == "motion" or "drivers" in request:
        drivers = request.get("drivers") or related_drivers(request["parts"], doc, nodes, graph)
        if drivers:
            result["physics-off"] = {"mute_physics": drivers}
    return result


def save_comparison(output, folders, frames, center):
    """Retain a motion strip and machine-readable visible differences without PNG sequences."""
    samples = sorted({0, center//2, center, (center+frames-1)//2, frames-1})
    sheet = Image.new("RGB", (164*len(samples), 182*len(folders)), "#343438")
    draw = ImageDraw.Draw(sheet)
    differences = {}
    for row, (label, directory) in enumerate(folders.items()):
        for j, frame in enumerate(samples):
            with Image.open(directory/f"{frame}.png") as im:
                pic = im.convert("RGB").resize((164, 164), Image.Resampling.LANCZOS)
            sheet.paste(pic, (j*164, row*182))
            draw.text((j*164+3, row*182+165), f"{label}  f{frame}", fill="white")
        if label == "original":
            continue
        findings = []
        for frame in range(frames):
            with Image.open(directory/f"{frame}.png") as a, Image.open(folders["original"]/f"{frame}.png") as b:
                r, g, bl = ImageChops.difference(a.convert("RGB"), b.convert("RGB")).split()
                peak = ImageChops.lighter(ImageChops.lighter(r, g), bl)
                mask = peak.point([0]*12+[255]*244)
                findings.append({"pixels": mask.histogram()[255], "box": mask.getbbox()})
        differences[label] = findings
    sheet.save(output/"frames.jpg", quality=92)
    return differences


def render_probe(model, source, row, request, doc, graph, renderer, encoder, output, check_time):
    import shutil
    import subprocess

    nodes = graph_node_map(doc)
    plan, first, center = local_plan(source, row, request, graph["controls"])
    configurations = variants(plan, request, nodes, doc, graph)
    ids = [uid for uid in request["parts"] if mesh_size(nodes[uid])]
    output.mkdir()
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        folders = {}
        for label, options in configurations.items():
            check_time()
            directory = Path(scratch)/label
            folders[label] = directory
            active = {**plan, **options, "trace_meshes": ids}
            invoke(renderer, model, active, directory)
            check_time()
            for name in ("capture.json", "seams.csv", "meshes.csv"):
                if (directory/name).is_file():
                    shutil.copyfile(directory/name, output/f"{label}-{name}")
            subprocess.run([encoder, "-nostdin", "-loglevel", "error", "-y", "-framerate", str(plan["fps"]),
                            "-i", directory/"%d.png", "-c:v", "libx264", "-pix_fmt", "yuv420p",
                            output/f"{label}.mp4"], check=True)
        differences = save_comparison(output, folders, len(plan["frames"]), center)
    record = dict(kind=request["kind"], directory=str(output),
                  first_source_frame=None if "sweep" in request else first,
                  center=center, frames=len(plan["frames"]), fps=plan["fps"],
                  variants=list(configurations), differences=differences)
    (output/"measurements.json").write_text(json.dumps(record, ensure_ascii=False), encoding="utf-8")
    return record


def graph_node_map(doc):
    return {n["uuid"]: n for n in walk(doc["nodes"])}


def motion_candidates(images, plan, output):
    """Rank local temporal jumps relative to typical motion in the same model and camera."""
    from collections import defaultdict

    pixels = {}
    for frame in range(len(plan["frames"])):
        file = images/f"{frame}.png"
        if file.is_file():
            with Image.open(file) as im:
                pixels[frame] = im.convert("RGB").resize((96, 96), Image.Resampling.BOX)
    series = defaultdict(list)
    for frame in range(1, len(plan["frames"])-1):
        neighborhood = (frame-1, frame, frame+1)
        camera = plan["frames"][frame][0]
        if any(i not in pixels or plan["frames"][i][0] != camera for i in neighborhood):
            continue
        a, current, b = (pixels[i] for i in neighborhood)
        residual = ImageChops.difference(current, Image.blend(a, b, .5)).convert("L")
        # A local jump is a lead for review. The authored interpolation can legitimately make one.
        levels = residual.resize((12, 12), Image.Resampling.BOX)
        for tile, level in enumerate(levels.tobytes()):
            series[camera, tile].append((frame, level))
    candidates = []
    for (_, tile), values in series.items():
        middle = median(level for _, level in values)
        deviation = max(1, median(abs(level-middle) for _, level in values))
        x, y = tile%12, tile//12
        for i, (frame, level) in enumerate(values):
            if level > middle+6*deviation and level >= max(level for _, level in values[max(0,i-2):i+3]):
                candidates.append({"frame": frame, "roi": [x/12, y/12, 1/12, 1/12],
                                   "score": round((level-middle)/deviation, 2)})
    ranked = sorted(candidates, key=lambda v: (-v["score"], v["frame"]))
    (output/"outlier-candidates.json").write_text(json.dumps(ranked), encoding="utf-8")
    # The sheet is an index into the larger JSON/video, never the scope of the review.
    samples = []
    for row in ranked:
        if not any(abs(row["frame"]-other["frame"]) <= 3 for other in samples):
            samples.append(row)
        if len(samples) == 9:
            break
    if not samples:
        return
    sheet = Image.new("RGB", (3*172, 190*len(samples)), "#343438")
    draw = ImageDraw.Draw(sheet)
    for j, row in enumerate(samples):
        for column, frame in enumerate(range(row["frame"]-1, row["frame"]+2)):
            pic = pixels[frame].resize((172, 172), Image.Resampling.LANCZOS)
            x, y, w, h = row["roi"]
            ImageDraw.Draw(pic).rectangle(tuple(round(v*172) for v in (x,y,x+w,y+h)), outline="yellow")
            sheet.paste(pic, (column*172,j*190))
            draw.text((column*172+3,j*190+173), f"f{frame}", fill="white")
    sheet.save(output/"outlier-frames.jpg", quality=90)


GUIDE = """各所見の probe は省略可能。省略時も観点と部品から追加描画を選ぶ。
kind は contact（接点）、outline（連続拡大）、visibility（部品を一つずつ非表示）、
motion（頭・胴を切り分け、関与する物理だけを無効化）。
任意の parts は追跡するUUID、interval は元映像の[開始f,終了f]、hide は非表示にするPartのUUID、
drivers は切り分けたいSimplePhysicsのUUID、pairs は接点の[UUID,頂点番号,UUID,頂点番号]の配列、
values は固定する制御名と[x,y]。sweep に実モデルのパラメータ名と値の辞書を並べると、
元映像の姿勢から、指定した入力だけを変える連続描画を作る。各制御の定義は rig-structure.json の controls。
wires はノードのローカル3D座標で取った端点対を投影する {node: UUID, points:[[x,y,z],[x,y,z]]} の配列。
計測用カメラは所見の roi から求める。同じ条件の描き直しには新しい根拠を期待しない。"""


def discovery_prompt(path, images, fps):
    return f"""審査段階 diagnose、撮影ID {path.name}。読み取り専用の単体診断。
映像 {path/'comparison.mp4'} ({fps} fps)、無圧縮フレーム {images}。章の見本は chapter-1.jpg ～ chapter-3.jpg。
部品の階層・接合・マスク・駆動 {path/'rig-structure.json'}、専用計測 {path/'functional.json'}。
実際に描かれる部品から、そのモデルの造形・接合・駆動・レイヤーを読み取り、期待する挙動を立てる。
その挙動から外れる瞬間と、追加描画で判別したい疑いを自由に列挙する。
動画の動き出し・途中・反転・停止と outlier-candidates.json、あれば outlier-frames.jpg も参照する。
後者は同じモデルの連続画から抽出した時間方向の外れ候補で、普通の開閉や遮蔽も含む。
観点は {json.dumps(VIEWS, ensure_ascii=False)}。観点ごとの確認した範囲を coverage に自由記述する。
既知の指摘や項目ごとの合否は回答しない。無関係な設定差を異常にせず、確認すべき接点や隠れも指摘する。
{GUIDE}
JSONだけを返す。{{"capture":"{path.name}","coverage":{{"anatomy":"...", "style":"...", "drive":"...",
"visibility":"...", "material":"..."}},"observations":[{{"view":"visibility","parts":[UUID],
"frame":123,"roi":[0.2,0.4,0.2,0.17],"expected":"この絵で期待する関係","observed":"外れた挙動",
"basis":"この絵／構造から期待した根拠","observable":"追加描画で判別に使う接点・変位・遮蔽など"}}]}}
任意の item は修正担当への経路。適切なキーが分からなければ省略する。
症状がない場合は observations を空にする。「不明」を架空の不具合にしない。"""


def validate_results(answer, batch, nodes, controls, total):
    results = answer.get("results")
    if not isinstance(results, list) or not all(isinstance(row, dict) for row in results):
        raise ValueError("Return one result for every requested observation")
    ids = [row.get("id") for row in results]
    if any(type(i) is not int for i in ids) or len(ids) != len(batch) or set(ids) != set(batch):
        raise ValueError("Result IDs must match the observations in this capture batch")
    for row in results:
        item, record = batch[row["id"]]
        if row.get("status") not in ("defect", "dismissed", "unresolved") or not has_text(row.get("reason")):
            raise ValueError("Return defect, dismissed or unresolved and describe the result")
        cites = row.get("evidence")
        if not isinstance(cites, list) or (row["status"] != "unresolved" and not cites):
            raise ValueError("Cite at least one rendered frame for a confirmed or dismissed observation")
        for cite in cites:
            if (not isinstance(cite, dict) or cite.get("variant") not in record["variants"]
                    or type(cite.get("frame")) is not int or not 0 <= cite["frame"] < record["frames"]
                    or not has_text(cite.get("observation"))):
                raise ValueError("Evidence must cite a rendered variant, frame and an actual observation")
        if row["status"] != "unresolved" and len(record["variants"]) > 1:
            if "original" not in {c["variant"] for c in cites} or len({c["variant"] for c in cites}) < 2:
                raise ValueError("Cite the original and at least one rendered comparison variant")
        if "next_probe" in row:
            if row["status"] != "unresolved":
                raise ValueError("Only unresolved observations can request another capture")
            row["next_probe"] = make_request(item, row["next_probe"], nodes, controls, total)
    return results


def diagnose(path, images, fps, doc, graph, source, review, capture, checkpoint):
    """Run open-ended discovery, followed by a new capture for every concrete observation."""
    nodes = graph_node_map(doc)
    controls, total = graph["controls"], len(source["frames"])

    def ask(prompt, validate):
        errors = set()
        while True:
            try:
                answer = review(prompt)
                if not isinstance(answer, dict) or answer.get("capture") != path.name:
                    raise ValueError("Missing or stale capture ID")
                return validate(answer)
            except ValueError as error:
                if str(error) in errors:
                    raise
                errors.add(str(error))
                prompt += "\n回答を訂正する。"+str(error)

    def discoveries(answer):
        coverage, rows = validate_discovery(answer, nodes, total)
        return coverage, [(row, make_request(row, row.get("probe", {}), nodes, controls, total)) for row in rows]

    coverage, found = ask(discovery_prompt(path, images, fps), discoveries)
    observations, known, pending = [], set(), {}

    def register(found):
        for row, request in found:
            identity = (row["view"], tuple(sorted(row["parts"])), row["frame"], tuple(row["roi"]), row["expected"])
            if identity in known:
                continue
            known.add(identity)
            item = {**row, "id": len(observations)+1, "probes": [], "status": "unresolved"}
            observations.append(item)
            pending[item["id"]] = (item, request)

    register(found)
    checkpoint(coverage, observations)
    while pending:
        batch = {}
        for ident, (item, request) in pending.items():
            if any(p["request"] == request for p in item["probes"]):
                item["reason"] += " (同じ描画条件が既に調査済み)"
                continue
            record = capture(item, request, len(item["probes"]))
            item["probes"].append({"request": request, "record": record})
            batch[ident] = (item, record)
        checkpoint(coverage, observations)
        if not batch:
            break
        evidence = []
        for ident, (item, record) in batch.items():
            details = {k:v for k,v in item.items() if k != "probes"}
            details["captures"] = [{k:v for k,v in p["record"].items() if k != "differences"} for p in item["probes"]]
            evidence.append(details)
        prompt = f"""審査段階 investigate、撮影ID {path.name}。全て同じINXの追加描画。
各 directory の frames.jpg、各 variant のmp4、measurements.json、頂点と接点のCSVを照合する。
通常描画に期待からの外れが確認できたら defect、期待に沿う形や動きと判明したら dismissed、判別不能は unresolved。
条件の変更で症状が消えた場合は、通常描画での症状と、その条件の関与を記す。
画素の変化や距離を根拠に使い、値の大きさだけから異常と決めない。物理が影響しない場合や、
必要な層が識別できない場合も記す。未判定を確定する別条件が分かれば next_probe で指定する。
複数の variant があるときは通常描画と比較側を一つ以上ずつ引用する。
別の不自然さを発見したら、元映像のフレームと領域を特定し、最初と同じ形式を observations に追加する。
{GUIDE}
{json.dumps(evidence, ensure_ascii=False)}
JSONだけを返す。{{"capture":"{path.name}","results":[{{"id":1,"status":"defect",
"reason":"部品の関係と確認した症状","evidence":[{{"variant":"original","frame":5,"observation":"観察"}}]}}]}}"""

        def follow_up(answer):
            results = validate_results(answer, batch, nodes, controls, total)
            _, new = discoveries({"coverage": coverage, "observations": answer.get("observations", [])})
            return results, new

        results, new = ask(prompt, follow_up)
        pending = {}
        for row in results:
            ident = row["id"]
            item, record = batch[ident]
            item.update(status=row["status"], reason=row["reason"],
                        evidence=[{**cite, "capture": record["directory"]} for cite in row["evidence"]])
            if row["status"] == "unresolved" and "next_probe" in row:
                pending[ident] = (item, row["next_probe"])
        register(new)
        checkpoint(coverage, observations)
    return coverage, observations
