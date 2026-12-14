"""Run a local, evidence-backed model review against an explicitly supplied auto-rig."""
import argparse
import contextlib
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import time
import subprocess
import sys
import tempfile
import uuid

from comparison import model_header, render, seam_observations, stable_seams, walk
from common_checks import functional_checks, inspect_capture_start
from adaptive_diagnosis import diagnose as discover_and_probe, motion_candidates, render_probe
from blink_checks import blind_playback, check_blind_answer, response_levels, compare_reference_response
from regression_review import check_regressions, detected_findings, regression_cases
from structure_review import VIEWS, inspect_model_relationships, structure_graph

from visual_review import CHECKS, WINDOWS, coverage_poses, inspect_coverage, inspect_rows, review, save_citations, sheets
from relations import CASE_NOTES, assess_relations, instructions, repair_context

VERIFICATION_VERSION = 5
DIAGNOSIS_VERSION = 6
HERE = Path(__file__).resolve().parent
DEFAULT_MODELS = ["M30", "M01", "M03", "M12"]


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024*1024), b""):
            h.update(chunk)
    return h.hexdigest()


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write(path, data):
    with tempfile.NamedTemporaryFile(dir=path.parent, mode="w", encoding="utf-8", delete=False) as f:
        json.dump(data, f, indent=2, ensure_ascii=False, allow_nan=False)
        f.write("\n")
    Path(f.name).replace(path)


@contextlib.contextmanager
def lock(key):
    # Advisory locks are released by the OS even when a renderer or reviewer exits abnormally.
    import fcntl
    token = hashlib.sha256(str(key).encode()).hexdigest()
    with (Path(tempfile.gettempdir()) / f"nijigenerate-review-{token}.lock").open("a+b") as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError(f"Another operation is using {key}") from None
        yield


def executable(env, name):
    value = os.environ.get(env, name)
    found = shutil.which(value)
    if not found:
        raise ValueError(f"Cannot find {value}; set {env} or add {name} to PATH")
    return str(Path(found).resolve())


def criteria(run):
    return re.findall(r"^### ([a-z-]+) — ", (run / "criteria.md").read_text(encoding="utf-8"), re.M)


def project(run):
    state = read(run / "session.json")
    if digest(run / "criteria.md") != state["criteria_sha256"]:
        raise ValueError("The session criteria have changed. Initialize a session for the revised criteria.")
    return state


def paths_for(args):
    if args.inputs:
        if args.autorig_dir or args.production_dir or args.models:
            raise ValueError("Use either --inputs or the directory options")
        config = Path(args.inputs).resolve()
        data = read(config)
        return [(row["id"], config.parent / row["autorig"], config.parent / row["production"]) for row in data]
    if not args.autorig_dir or not args.production_dir:
        raise ValueError("Supply --inputs, or both --autorig-dir and --production-dir")
    result = []
    for name in args.models or DEFAULT_MODELS:
        if not re.fullmatch(r"[A-Za-z0-9_-]+", name):
            raise ValueError(f"Invalid model ID: {name}")
        candidates = list(Path(args.production_dir).glob(name + "-*.inx"))
        if len(candidates) != 1:
            raise ValueError(f"{name}: expected one production INX; use --inputs to select explicitly")
        target = candidates[0]
        result.append((name, Path(args.autorig_dir) / target.name, target))
    return result


def initialize(args):
    run = args.session
    if run.exists():
        raise ValueError(f"Session already exists: {run}")
    rows = paths_for(args)
    if not rows:
        raise ValueError("No models specified")
    run.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=run.parent) as tmp:
        root = Path(tmp) / "session"
        root.mkdir()
        shutil.copy2(HERE / "criteria.md", root)
        models, seen = {}, set()
        for name, baseline, production in rows:
            if not re.fullmatch(r"[A-Za-z0-9_-]+", name) or name in models:
                raise ValueError(f"Invalid or duplicate model ID: {name}")
            for src in (baseline, production):
                info = src.stat()
                ident = (info.st_dev, info.st_ino)
                if src.suffix.lower() != ".inx" or ident in seen:
                    raise ValueError(f"Expected distinct auto-rig and production INX inputs: {src}")
                seen.add(ident)
            loc = root / name
            loc.mkdir()
            for src, local in [(baseline, "autorig.inx"), (production, "initial.inx")]:
                shutil.copy2(src, loc / local)
                model_header(loc / local)
            shutil.copy2(loc / "initial.inx", loc / "working.inx")
            models[name] = {"production": str(production.resolve()), "autorig": digest(loc / "autorig.inx"),
                            "initial": digest(loc / "initial.inx")}
        write(root / "session.json", {"version": 2, "criteria_sha256": digest(root / "criteria.md"), "models": models})
        if getattr(args, "reference_session", None):
            previous = args.reference_session.resolve()
            bank = read(previous/"blink-references.json")
            for name,info in bank.items():
                source = Path(info.get("source",previous/name/"initial.inx"))
                if digest(source)!=info["sha256"]:
                    raise ValueError(f"Calibrated reference changed: {name}")
                info["source"] = str(source)
                info["video"] = str(previous/info["video"])
            write(root/"blink-references.json",bank)
            for name in models:
                solid = previous / name / "solid-attachment.json"
                if solid.is_file():
                    shutil.copy2(solid, root / name / solid.name)
                hand_profile = previous / name / "hand-contacts.json"
                if hand_profile.is_file():
                    shutil.copy2(hand_profile, root / name / "hand-contacts.json")
                profile_path = previous / name / "shadow-surfaces.json"
                if not profile_path.is_file():
                    continue
                profile = read(profile_path)
                approved = profile.get("approved_repair")
                if approved:
                    artifact = calibrated_shadow_artifact(previous, approved)
                    local = root / name / "approved-shadows.inx"
                    shutil.copy2(artifact, local)
                    approved["file"] = str(local.relative_to(root))
                write(root / name / "shadow-surfaces.json", profile)
        root.rename(run)
    print(run)


def brief(run, name):
    state = project(run)["models"][name]
    loc = run / name
    cmd = shlex.join([sys.executable, str(HERE / "harness.py")])
    return f"""対象モデル {name}
基準 {loc/'autorig.inx'}
今回の調整前 {loc/'initial.inx'}
作業用 {loc/'working.inx'}
最終保存先 {state['production']}
CLI {cmd}
セッション {run}

モデルの編集入力は作業用INX。比較には全自動版・開始時の本番・登録済みの調整済みリファレンスを使用する。元INXは開かない。
まばたきは開閉から横に駆動する物理、局所反射の明るさ・幅、上まつ毛外端の遅れを別々に解決する。虹彩全体の上下移動で置き換えない。
顔の親を変えた場合は、描画パーツへ顔面の変形が届く親かを確かめ、以前の座標・遮蔽・溶接を保つ。後頭部は結び髪と頭蓋を分け、正面と両対角を保つ。
既に特定した欠陥を最初に直す。未解決の機能と影響部位に絞り、周辺の実験・追加の集計・比較用の別案は行わない。
登録された応答基準 {run/"blink-references.json"}
inventory で部品・パラメータ・物理・接合を調べ、必要な箇所を選ぶ。njc の tools list で命令の引数を調べ、
変更は edit と命令JSONで作業用モデルに適用する。手順の順番や修正方法はモデルに合わせる。
必要なら probe で素体、実測した3D形状、継ぎ目、調整前との比較を確認する。
run が同期撮影、独立した映像レビュー、再調整、本番保存を管理する。編集者は working.inx だけを調整する。
クレジット枯渇時は非ゼロで終了する。

個別修正から得た部品間の関係。出典モデル名は適用対象を制限しない。
{instructions(WINDOWS)}
{CASE_NOTES.get(name, '')}

{(run/'criteria.md').read_text(encoding='utf-8')}"""


def inventory(loc):
    doc = model_header(loc / "working.inx")
    nodes = []
    for n in walk(doc["nodes"]):
        row = {k: n[k] for k in ("uuid", "name", "type", "zsort", "blend_mode", "masks", "param", "frequency",
                                  "angle_damping", "length_damping", "length", "output_scale") if k in n}
        row["children"] = [c["uuid"] for c in n.get("children", [])]
        row["welds"] = [{"target": w["targetUUID"], "pairs": sum(j >= 0 for j in w["indices"])}
                        for w in n.get("weldedLinks", [])]
        nodes.append(row)
    params = [{**{k: p[k] for k in ("uuid", "name", "min", "max", "defaults")},
               "bindings": [[b["node"], b["param_name"]] for b in p["bindings"]]} for p in doc["param"]]
    print(json.dumps({"nodes": nodes, "parameters": params}, ensure_ascii=False, indent=2))


def njc_call(tool, arguments):
    command = [executable("NJC", "njc"), "tools", "call", tool, "--json", json.dumps(arguments)]
    result = json.loads(subprocess.check_output(command))
    if "error" in result:
        raise ValueError(f"{tool}: {result['error']}")
    body = result["result"]
    blocks = body.get("content") or body.get("contents") or []
    if body.get("isError") or not blocks:
        raise ValueError(f"{tool}: {blocks}")
    reply = json.loads(blocks[0]["text"])
    if not reply.get("succeeded"):
        raise ValueError(f"{tool}: {reply.get('message', reply)}")


def edit(loc, recipe):
    ops = read(recipe)
    if not isinstance(ops, list) or not ops:
        raise ValueError("Recipe must be a non-empty list of njc model commands")
    for op in ops:
        # File/session operations belong to the transaction, never to the edit recipe.
        if not re.fullmatch(r"((Model|Node|NodeMask|NodeWelding|NodeSimplePhysics|Param|ParamProp|Paramedit|"
                            r"Binding|Vertex|DepthMap|DepthBone|Group)Command|Node|Inspector_Apply|AutoMesh)"
                            r"_[A-Za-z0-9_]+", op["tool"]):
            raise ValueError(f"Expected a model edit command: {op['tool']}")
        if not isinstance(op.get("arguments"), dict):
            raise ValueError("Expected an arguments object")
        if re.search(r'\.(?:inx|inp)"', json.dumps(op["arguments"]), re.I):
            raise ValueError("Model file arguments are reserved for the session")
    with lock("njc-rig-review-editor"), tempfile.TemporaryDirectory(dir=loc) as tmp:
        work = Path(tmp) / "edit.inx"
        saved = Path(tmp) / "saved.inx"
        shutil.copy2(loc / "working.inx", work)
        njc_call("FileCommand_OpenFile", {"file": str(work)})
        try:
            for op in ops:
                njc_call(op["tool"], op["arguments"])
            njc_call("FileCommand_SaveFile", {"file": str(saved)})
            model_header(saved)
            os.replace(saved, loc / "working.inx")
        finally:
            njc_call("FileCommand_OpenFile", {"file": str(loc / "working.inx")})
    print(loc / "working.inx")


def compare(args, loc, state):
    is_probe = args.command == "probe"
    reference = "initial" if is_probe and args.initial else "autorig"
    left = loc / (reference + ".inx")
    if digest(left) != state[reference]:
        raise ValueError("Review reference has changed")
    view = read(args.view) if getattr(args, "view", None) else {}
    allowed = {"left", "right", "cameras"}
    if is_probe:
        allowed.update(("poses", "welds"))
    side_keys = {"eyes", "hide", "seams", "wires"} if is_probe else {"eyes"}
    if set(view) - allowed or any(set(view.get(side, {})) - side_keys for side in ("left", "right")):
        raise ValueError("Unknown view field; use probe for custom poses, hidden parts, wires and seams")
    if args.fps < 1 or args.size < 2 or args.size % 2:
        raise ValueError("Expected a positive frame rate and a positive even viewport size")
    dest = loc / "captures" / uuid.uuid4().hex
    dest.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=loc) as tmp:
        tmp = Path(tmp)
        video = render(executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture"),
                       executable("FFMPEG", "ffmpeg"), [left, loc / "working.inx"], tmp, args.fps, args.size,
                       view, reference)
        bundle = tmp / "capture"
        bundle.mkdir()
        video.rename(bundle / video.name)
        for side in ("left", "right"):
            for artifact in ("capture.json", "seams.csv"):
                (tmp / side / artifact).rename(bundle / (side + "-" + artifact))
        bundle.rename(dest)
    record = {"model": loc.name, "reference": state[reference], "working": digest(loc / "working.inx"),
              "video": str((dest / video.name).relative_to(loc)), "sha256": digest(dest / video.name)}
    write(dest / "record.json", record)
    if not is_probe:
        write(loc / "latest.json", record)
        write(loc / "review.json", {"capture": dest.name, "decision": "pending", "checks": {
            k: {"status": "pending", "evidence": ""} for k in criteria(args.session)}})
    print(dest / video.name)


def has_post_retake(loc, sha):
    path = loc / "post-review.json"
    if not path.is_file():
        return False
    result = read(path)
    return result.get("status") == "retake" and result.get("working") == sha


def shadow_surface_check(model, profile, directory=None, source_sha=None, profile_sha=None, cached=None):
    from shadow_surfaces import check
    from shadow_visibility import assess, measure
    configuration = read(profile)
    source_sha = source_sha or digest(model)
    profile_sha = profile_sha or digest(profile)
    result = check(model_header(model), configuration, model_path=model)
    spec = configuration.get("visibility")
    if spec:
        if (cached and cached.get("source_sha256") == source_sha
                and cached.get("profile_sha256") == profile_sha and "visibility" in cached):
            counts = cached["visibility"]["counts"]
        else:
            renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
            if directory is None:
                with tempfile.TemporaryDirectory() as tmp:
                    counts = measure(model,renderer,spec,Path(tmp))
            else:
                counts = measure(model,renderer,spec,directory)
        result["visibility"] = assess(spec,counts)
        for key, value in result["visibility"]["issues"].items():
            result["issues"][key] = "; ".join(filter(None,(result["issues"].get(key),value)))
        if result["issues"]:
            result["status"] = "retake"
    return {**result, "source_sha256":source_sha, "profile_sha256":profile_sha}


def approved_shadow_repair(loc):
    profile = loc / "shadow-surfaces.json"
    return read(profile).get("approved_repair", {}) if profile.is_file() else {}


def publish(run, loc, state, deadline=None):
    record, review = read(loc / "latest.json"), read(loc / "review.json")
    video = loc / record["video"]
    sha = digest(loc / "working.inx")
    if has_post_retake(loc, sha):
        raise ValueError("This candidate has an outstanding post-review finding")
    if (review["capture"] != video.parent.name or record != read(video.parent / "record.json")
            or sha != record["working"] or record["reference"] != state["autorig"]
            or digest(loc / "autorig.inx") != state["autorig"] or digest(loc / "initial.inx") != state["initial"]
            or digest(video) != record["sha256"]):
        raise ValueError("The review no longer matches this model or video. Run compare again.")
    checks = review["checks"]
    if set(checks) != set(criteria(run)) or any(
        c["status"] not in ("pass", "improved", "n/a") or not isinstance(c.get("evidence"), str)
        or not c["evidence"].strip()
        for c in checks.values()
    ):
        raise ValueError("Unresolved review items; provide observations or reasons for n/a")
    target = Path(state["production"])
    with lock(target):
        last = read(loc / "published.json") if (loc / "published.json").exists() else {}
        current = digest(target)
        previous = last.get("working", state["initial"])
        shadow_step = approved_shadow_repair(loc)
        shadow_inputs = [shadow_step.get("before"), *shadow_step.get("also_from", [])]
        followed_shadow_edit = previous in shadow_inputs and current == shadow_step.get("after")
        if current not in (previous, sha) and not followed_shadow_edit:
            raise ValueError("Production changed since this session began")
        decision = review["decision"]
        if decision not in ("keep", "accept") or (decision == "keep" and current != sha):
            raise ValueError("Record accept for an improved candidate or keep for unchanged production")
        if decision == "accept" and not any(c["status"] == "improved" for c in checks.values()):
            raise ValueError("An adopted change needs an observed improvement")
        proof_path = loc / "verification.json"
        if not proof_path.exists():
            raise ValueError("Missing independent full-resolution verification. Use run.")
        proof = read(proof_path)
        if (proof.get("method") != VERIFICATION_VERSION or proof.get("record") != record or proof.get("criteria") != project(run)["criteria_sha256"]
                or proof.get("review") != digest(loc / "review.json")
                or proof.get("diagnosis") != digest(loc / "diagnosis.json")
                or proof.get("revisit") != digest(loc / "revisit.json")
                or proof.get("structure") != digest(video.parent / "rig-structure.json")
                or proof.get("geometry") != digest(video.parent / "geometry.json")
                or read(video.parent / "geometry.json")["issues"]
                or proof.get("functional") != digest(video.parent / "functional.json")
                or read(video.parent / "functional.json")["issues"]
                or proof.get("observations") != digest(video.parent / "observations.json")):
            raise ValueError("Stale independent verification. Use run.")
        specific = read(video.parent / "quality-review.json") if (video.parent / "quality-review.json").exists() else {}
        if (not specific or proof.get("quality_review") != digest(video.parent / "quality-review.json")
                or specific.get("issues") or not specific.get("blink_answers")
                or specific.get("capture") != video.parent.name):
            raise ValueError("Missing feature-specific review for this capture")
        if (check_blind_answer(specific["blink_answers"], specific.get("blink_review"))
                or check_regressions(specific["regression_cases"], specific.get("regression_review"))
                or any(not (video.parent/name).is_file() or digest(video.parent/name)!=sha256
                       for name,sha256 in specific["media"].items())):
            raise ValueError("Masked blink or three-way regression evidence no longer matches")
        revisits = read(loc / "revisit.json")
        expected = {(f["item"], min(round(30 * f["seconds"]), 539), tuple(f["box"])) for f in revisits["findings"]}
        inspected = {(c["item"], c["center"], tuple(c["normalized_box"]))
                     for c in specific["regression_cases"].values() if c["kind"] == "revisit"}
        if revisits["diagnosis"] != proof["diagnosis"] or expected != inspected:
            raise ValueError("Native playback is missing a previously observed finding")
        initial_review = read(loc / "diagnosis.json")
        initial_rows = initial_review["checks"]
        evidence = read(video.parent / "observations.json")
        rows = evidence["checks"]
        if (evidence.get("capture") != video.parent.name or set(rows) != WINDOWS.keys()
                or set(initial_rows) != WINDOWS.keys()):
            raise ValueError("Final observation coverage is incomplete")
        poses = coverage_poses(30)
        node_ids = {n["uuid"]:n for n in walk(model_header(loc/"working.inx")["nodes"])}
        metrics = read(video.parent / "functional.json")
        model_issues, _ = inspect_model_relationships(evidence.get("model_relationships"), node_ids, 30,
                                                      initial_review["model_relationships"])
        if model_issues or inspect_coverage(rows, poses, node_ids) or assess_relations(rows, poses, node_ids, metrics):
            raise ValueError("Unresolved multi-pose observations")
        if (run/"blink-references.json").is_file() and read(video.parent/"functional.json").get("blink_reference_digest") != digest(run/"blink-references.json"):
            raise ValueError("The visual reference calibration changed after this review")
        for key, row in rows.items():
            status = row.get("status")
            if (status not in ("preserved", "improved", "absent")
                    or (initial_rows[key]["status"] == "defect" and status != "improved")
                    or (status == "improved" and type(row.get("change_frame")) is not int)):
                raise ValueError(f"Missing verified observation: {key}")
        solid = loc / "solid-attachment.json"
        if metrics.get("solid_attachment", {}).get("profile_sha256") != (digest(solid) if solid.is_file() else None):
            raise ValueError("3D projection profile changed since the reviewed capture")
        if solid.is_file():
            from solid_attachment import check_solid_attachment
            profile_sha = digest(solid)
            renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
            with tempfile.TemporaryDirectory(dir=loc) as temp:
                mounted = check_solid_attachment(loc/"working.inx", renderer, read(solid), Path(temp))
            if mounted["source_sha256"] != sha or digest(solid) != profile_sha or mounted["issues"]:
                raise ValueError("3D attachment regression or changed inputs: " + json.dumps(mounted["issues"]))
        hand_profile = loc / "hand-contacts.json"
        if hand_profile.is_file():
            from hand_contacts import check_hand_contacts
            profile_sha = digest(hand_profile)
            renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
            with tempfile.TemporaryDirectory(dir=loc) as temp:
                hands = check_hand_contacts(loc/"working.inx", renderer, read(hand_profile), Path(temp))
            if hands["source_sha256"] != sha or digest(hand_profile) != profile_sha or hands["issues"]:
                raise ValueError("Hand contact regression or changed inputs: " + json.dumps(hands["issues"],ensure_ascii=False))
        profile = loc / "shadow-surfaces.json"
        if profile.is_file():
            cached = read(video.parent/"functional.json").get("shadow_surfaces")
            profile_sha = digest(profile)
            with tempfile.TemporaryDirectory(dir=loc) as visibility_dir:
                surfaces = shadow_surface_check(loc / "working.inx", profile,Path(visibility_dir),
                                                sha,profile_sha,cached)
            if digest(profile) != profile_sha:
                raise ValueError("Shadow surface profile changed during publication")
            if surfaces["issues"]:
                raise ValueError("Shadow surface regression: " + json.dumps(surfaces["issues"], ensure_ascii=False))
        remaining(loc, deadline)
        if current != sha:
            with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
                staged = Path(tmp) / target.name
                shutil.copy2(loc / "working.inx", staged)
                if digest(staged) != sha or digest(target) != current:
                    raise ValueError("Concurrent model change during publication")
                remaining(loc, deadline)
                staged.replace(target)
        write(loc / "published.json", {**record, "verified": VERIFICATION_VERSION, "decision": review["decision"], "checks": checks})
        (loc / "timeout.json").unlink(missing_ok=True)
    print(f"{target}\n{video}")


class DeadlineExpired(ValueError):
    pass


def remaining(loc, deadline):
    if deadline is None:
        return None
    seconds = deadline - time.monotonic()
    if seconds <= 0:
        raise DeadlineExpired(f"{loc.name}: model review deadline reached")
    return seconds


def deadline_note(loc, deadline):
    seconds = remaining(loc, deadline)
    return f"残り {seconds:.0f} 秒、" if seconds is not None else ""


def supervise(args, loc):
    deadline = time.monotonic() + 60 * args.minutes if args.minutes is not None else None
    cmd = [sys.executable, str(HERE / "harness.py"), "run", str(args.session),
           "--worker", "--model", loc.name]
    if deadline is not None:
        cmd.extend(["--deadline", str(deadline)])
    if args.reviewer:
        cmd.extend(["--reviewer", args.reviewer])
    if getattr(args, "diagnose_only", False):
        cmd.append("--diagnose-only")
    scratch = tempfile.TemporaryDirectory(dir=loc, prefix="loop-")
    cmd.extend(["--scratch", scratch.name])
    if args.agent:
        cmd.extend(["--agent", *args.agent])
    process = subprocess.Popen(cmd, start_new_session=True)
    try:
        try:
            code = process.wait(timeout=remaining(loc, deadline))
        except subprocess.TimeoutExpired:
            raise DeadlineExpired(f"{loc.name}: model review deadline reached") from None
        if code == 124 and deadline is not None:
            raise DeadlineExpired(f"{loc.name}: model review deadline reached")
        if code:
            raise ValueError(f"{loc.name}: worker failed; inspect the last capture and review")
    finally:
        # Includes the editor, native capture, encoder and reviewer even if their parent exited.
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.wait()
        scratch.cleanup()


def capture_pair(loc, state, right, scratch, fps, size, cameras=None, *, single=False):
    before = digest(right)
    valid = (before == state["initial"] if single else
             digest(loc/"initial.inx") == state["initial"] and digest(loc/"autorig.inx") == state["autorig"])
    if not valid:
        raise ValueError("Immutable reference changed")
    path = loc / "captures" / uuid.uuid4().hex
    path.mkdir(parents=True)
    frames = scratch / path.name
    frames.mkdir()
    pairs, remeshed = ([], []) if single else stable_seams(loc / "autorig.inx", right)
    view = {side: {"seams": pairs} for side in ("left", "right")}
    if cameras:
        view["cameras"] = cameras
    inputs = [right] if single else [loc / "autorig.inx", right]
    immutable = {state["initial"]} if single else {state["autorig"], state["initial"]}
    identities = [before if before in immutable else None]
    if not single:
        identities.insert(0, state["autorig"])
    video = render(executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture"),
                   executable("FFMPEG", "ffmpeg"), inputs, frames, fps, size, view,
                   "model" if single else "autorig", scratch, identities)
    if digest(right) != before:
        raise ValueError("Candidate changed during capture")
    video.rename(path / video.name)
    for side in (("right",) if single else ("left", "right")):
        for item in ("capture.json", "seams.csv"):
            shutil.copyfile(frames / side / item, path / f"{side}-{item}")
    geometry = {"issues": {}} if single else seam_observations(path, pairs, remeshed, size, fps)
    write(path / "geometry.json", geometry)
    sheets(path, None if single else frames / "left", frames / "right", fps)
    record = {"model": loc.name, "reference": state["initial" if single else "autorig"], "working": before,
              "video": str((path / video.name).relative_to(loc)), "sha256": digest(path / video.name)}
    write(path / "record.json", record)
    return path, frames / "right", record


def requested_probe(loc, capture, model, request, fps, size, *, single=False):
    view = request.get("view")
    references = ("model",) if single else ("autorig", "initial")
    if request.get("item") not in WINDOWS or request.get("reference") not in references:
        raise ValueError(f"A probe needs a valid observation item and reference ({', '.join(references)})")
    if not isinstance(view, dict) or set(view) - {"cameras", "left", "right", "poses", "welds"}:
        raise ValueError("Invalid pose probe view")
    sides = ("right",) if single else ("left", "right")
    if single and (view.get("left") or view.get("welds")):
        raise ValueError("A single-model probe uses right-side settings and explicit seams")
    for side in sides:
        if not isinstance(view.get(side, {}), dict) or set(view.get(side, {})) - {"eyes", "hide", "seams", "wires"}:
            raise ValueError("Unknown probe side option")
    poses = view.get("poses")
    if poses is not None and (not isinstance(poses, list) or not poses or not 0 <= poses[-1]["seconds"] <= 18):
        raise ValueError("Probe time must be within the standard 18-second playback")
    token = hashlib.sha256(json.dumps(request, sort_keys=True).encode()).hexdigest()[:16]
    dest = capture / ("probe-" + token)
    if not dest.exists():
        reference = request["reference"]
        with tempfile.TemporaryDirectory(dir=loc) as tmp:
            tmp = Path(tmp)
            inputs = [model] if single else [loc / (reference+".inx"), model]
            movie = render(executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture"),
                           executable("FFMPEG", "ffmpeg"), inputs, tmp,
                           fps, size, view, reference)
            collected = tmp / "collected"
            collected.mkdir()
            movie.rename(collected / movie.name)
            for side in sides:
                for artifact in ("capture.json", "seams.csv"):
                    (tmp / side / artifact).rename(collected / f"{side}-{artifact}")
            write(collected / "request.json", request)
            collected.rename(dest)
    return dest


def diagnose_model(loc, reviewer, bundle, model, fps, functional, deadline):
    path, images, record = bundle
    plan = read(path/"right-capture.json")
    if record["working"] != record["reference"] or digest(model) != record["working"]:
        raise ValueError("Diagnosis must use an immutable single-model capture")
    renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
    start = inspect_capture_start(model, renderer, plan, images, path, functional.get("eye_centers"))
    measurements = {**functional["issues"], **start["issues"]}
    unmeasured = {}
    for name in ("face_attachment", "skull"):
        section = functional.get(name, {})
        if section.get("status") == "unverified":
            for key, reason in section.get("issues", {}).items():
                unmeasured[key] = reason
                if measurements.get(key) == reason and key not in start["issues"]:
                    measurements.pop(key)
    write(path/"functional.json", dict(functional, capture_start=start, issues=measurements,
                                       unmeasured=unmeasured))
    doc = model_header(model)
    graph = structure_graph(doc)
    write(path/"rig-structure.json", {"candidate": graph})
    motion_candidates(images, plan, path)

    def check_source():
        remaining(loc, deadline)
        if digest(model) != record["working"]:
            raise ValueError("Model has changed during the single-model diagnosis")

    def checkpoint(coverage, observations):
        write(path/"discovery.json", {"coverage": coverage, "observations": observations})

    def ask(prompt):
        check_source()
        return review(reviewer, deadline_note(loc, deadline)+prompt, path)

    def capture(item, request, index):
        check_source()
        return render_probe(model, plan, item, request, doc, graph, renderer,
                            executable("FFMPEG", "ffmpeg"), path/f"observation-{item['id']}-{index+1}",
                            lambda: remaining(loc, deadline))

    coverage, observed = discover_and_probe(path, images, fps, doc, graph, plan, ask, capture, checkpoint)
    check_source()
    checks = {key: {"status": "unassessed"} for key in WINDOWS}
    issues = dict(measurements)
    findings = []
    relationships = []
    for row in observed:
        key = row.get("item") or ("comparison/face-playback", "comparison/upper-playback",
                                  "comparison/whole-playback")[min(2, row["frame"]//(6*fps))]
        status = {"defect": "defect", "dismissed": "sound", "unresolved": "unclear"}[row["status"]]
        relationships.append({**{k: row[k] for k in ("view", "parts", "frame", "roi", "expected", "observed", "basis")},
                              "item": key, "status": status})
        if status != "defect":
            continue
        issues[key] = " / ".join(filter(None, (issues.get(key), row["reason"])))
        checks[key] = dict(status="defect", parts=row["parts"], frames=[row["frame"]]*2, roi=row["roi"],
                           before=row["expected"])
        x, y, w, h = row["roi"]
        findings.append(dict(item=key, seconds=row["frame"]/fps, parts=row["parts"], box=[x, y, x+w, y+h],
                             reason=row["reason"], capture=str(path)))
    for key, reason in issues.items():
        checks[key].update(status="defect", after=reason)
    result = {"capture": path.name, "coverage": coverage, "checks": checks, "findings": findings,
              "model_relationships": relationships, "measurement_issues": measurements,
              "measurement_unresolved": unmeasured,
              **{status: [row for row in observed if row["status"] == status]
                 for status in ("defect", "dismissed", "unresolved")}}
    write(path/"diagnosis.json", result)
    write(path/"diagnose-issues.json", issues)
    return result


def assess(args, loc, reviewer, bundle, base, fps, size, phase, functional, diagnosis=None, *,
           deadline=None, revisit=(), model_expectations=()):
    path, images, record = bundle
    initial_path, initial_images, _ = base
    initial_plan = read(initial_path / "right-capture.json")
    current_plan = read(path / "right-capture.json")
    initial_plan.pop("seams", None)
    current_plan.pop("seams", None)
    if initial_plan != current_plan:
        raise ValueError("Before/after playback plans differ")
    model = loc / "working.inx"
    if digest(model) != record["working"]:
        raise ValueError("Model has changed since capture")
    start = inspect_capture_start(model, executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture"),
                                  current_plan, images, path, functional.get("eye_centers"))
    functional = dict(functional, capture_start=start, issues={**functional["issues"], **start["issues"]})
    write(path / "functional.json", functional)
    geometry = read(path / "geometry.json")
    early = {**functional["issues"], **geometry["issues"]}
    if early:
        write(path / (phase+"-issues.json"), early)
        return {}, early, []
    prescribed = coverage_poses(fps)
    doc = model_header(model)
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    graph = {"candidate": structure_graph(doc),
             "autorig": structure_graph(model_header(loc / "autorig.inx")),
             "initial": structure_graph(model_header(loc / "initial.inx"))}
    write(path / "rig-structure.json", graph)
    expected = blind_playback(path, functional)
    cases = regression_cases(images.parent / "left", initial_images, images, fps, size, path, revisit=revisit)
    write(path / "regression-cases.json", cases)
    prior = loc / "feedback.json"
    retakes = read(prior) if prior.exists() else {}
    output = path / "observations.json"
    footage = (f"全自動版（左）と今回の候補（右）の動画 {path/'comparison.mp4'}。"
               f"同じ時刻の開始時の比較動画 {initial_path/'comparison.mp4'}。")
    comparison_prompt = f"""
初回診断で立てた関係を同じ expected で再確認する。 {json.dumps(model_expectations, ensure_ascii=False)}
初回の追加描画と未判定の記録は {loc/"diagnosis.json"} にある。保留した関係も候補の描画で確かめる。
全区間から全自動版との差と、編集で変わった局所を抽出した。開始時からある欠陥・新しい破綻・意図した改善を区別する。
各切り出しの regression_review に item、status、part、autorig、candidate、reason を記す。
健全なら sound、意図した差で健全なら intentional、欠陥は retake、判定できなければ unclear。
revisit は以前の不具合が同じ動作・領域で解消したかを元の item で答える。 {json.dumps(cases, ensure_ascii=False)}
"""
    prompt = f"""独立した映像レビュアーとして、次の全項目を今回の映像で判定する。ファイルは読み取り専用。
モデル {loc.name}、{deadline_note(loc, deadline)}審査段階 {phase}、撮影ID {path.name}。
{footage}
各フォルダに chapter-1.jpg ～ chapter-3.jpg がある。動画または連続PNGを開いて中間姿勢・切り返し・静止後も見る。
無圧縮フレーム {images}、0.png から連番。
キャラクターの絵と動作から、部位の役割・つながり・前後関係・期待する変形を特定する。
{path/'rig-structure.json'} の親、マスク、接合、バインディング、物理出力を描画と照合する。顔・胴・開閉の駆動を切り分けたいときは probe で独立に操作する。
チェックリストで想定していない不具合も model_relationships に記録する。観点 {json.dumps(VIEWS, ensure_ascii=False)}
全5観点について view、最も近い審査項目 item、parts（実部品UUID）、出現 frame、roi（正規化した左・上・幅・高さ）、expected（絵と役割から期待する関係）、observed（実描画の結果）、basis（絵・親・駆動・遮蔽の根拠）、status（sound/defect/unclear）を返す。複数の関係を別行で記録できる。既存項目に当てはまらなければその章の comparison 項目に付ける。
判定不能は unclear とする。不可視で判定できない項目は probe で拡大または表示を切り替える。
適用外は部品自体が存在しない場合のみとし、部品構成と映像の双方から理由を記す。
before に開始時、after に候補の動きを記録し、全自動版との関係も照合する。
候補審査では全自動版と開始時の両方を比較し、初期の問題が解消したら improved、健全を維持すれば preserved、
問題が残る・新たに悪化・判断不能なら retake。初期に欠陥がある項目を preserved や absent で閉じない。
追加描画が必要なら checks の代わりに同じ capture と probe を返す。例
{{"capture":"{path.name}", "probe":{{"item":"neck/shoulders-roll","reference":"initial","view":{{"right":{{"hide":[部品ID]}}}}}}}}
probe の poses, hide, welds, wires の形式は {HERE/'README.md'} を参照。部品UUIDは入力モデルの階層から取得する。
各根拠は全区間からフレーム番号 [開始,終了] と、片画面に対する対象部位の正規化矩形 [左,上,幅,高さ] を引用。1フレームだけの破綻も記録する。
{fps} fps、片側 {size}px。部位と動きが最も見える区間を指定する。端数秒をフレームに換算する。
標準出力には以下の構造のJSONだけを返す。クレジット枯渇は非ゼロ終了。
{{"capture":"{path.name}", "checks":{{"neck/yaw-neck":{{"status":"...", "frames":[...,...],"roi":[...,...,...,...],"before":"...","after":"..."}}}}}}
必要な項目名と観察の目安（秒）。目安の外で発生する不具合も同じ項目に記録する。 {json.dumps(WINDOWS)}
開始時の診断 {json.dumps(diagnosis, ensure_ascii=False)}
直前までの要修正 {json.dumps(retakes, ensure_ascii=False)}
前回悪化していた部位は指摘時の区間も見て、候補での結果を after に記す。
溶接点の距離計測 {json.dumps(geometry, ensure_ascii=False)}。頂点番号の対応が変わった接合は追加probeで継ぎ目を確認する。
実機機能検査 {path/'functional.json'}。同じフォルダの mouth-poses.png では上から表情3種、左から閉→開を見る。
mouth-playback.png があれば、通常再生での口の描画を、上段の表示時と下段の非表示時で比較する。
playback-start.png は今回の比較動画の冒頭2フレームから取った口・左右の虹彩と、各部品を非表示にした同じ姿勢。実際に3箇所が同時に見えることを確認する。
この検査で指摘された欠陥は該当する項目に必ず含める。 {json.dumps(functional["issues"], ensure_ascii=False)}
維持も含めた全項目で次の指定2フレームと、その前後の動画を見る。各行に parts (実モデルのUUID配列)、poses (指定順に frame, result=sound/defect/unclear/absent, autorig と candidate の描画観察を持つ配列) を加える。部品が存在しない場合は両姿勢でその根拠を記入する。指定フレーム {json.dumps(prescribed)}
実時間の目視試験 {path/"blink-blind.mp4"} がある場合、4試行ごとにまばたきの物理が見える側を選ぶ。1・2は反射だけ、3・4はまつ毛だけの物理差分を等倍で戻した診断映像。A/Bは試行ごとに変わる。分からない場合は unclear。回答の blink_trials に各試行番号をキーとして side と observation（開眼後に見えた位置・動き）を記す。元の通常速度の実描画は blink-physics.mp4 で確認し、分離映像だけで全体を合格にしない。
次の部品関係が適用される行には relation を加える。roles は各「役割」をキー、parts に含む実部品UUIDを値とする。同一メッシュに複数の役割がある場合は integrated に異なる対応点と位置を記す。frame は指定2姿勢の間で問題が最も見えやすいフレーム、observation はその姿勢の接点・輪郭・変形の観察、preservation は sound/defect/unclear。役割を特定できない場合はその理由を observation に書く。欠陥または不明の行に sound を付けない。
{instructions(prescribed)}
影の受け面が専用のマスク部品を使う場合は relation.mask_part にそのUUIDを書き、映像でのクリップ範囲を observation に記す。
{CASE_NOTES.get(loc.name, '')}
顔面の対応点・後頭部の形状は {path/"face-attachment"} と {path/"skull"} の実測・証拠画像で調べる。
{comparison_prompt}
参照基準全文
{(args.session/'criteria.md').read_text()}"""
    correction = ""
    while True:
        remaining(loc, deadline)
        answer = None
        try:
            answer = review(reviewer, prompt + correction, loc)
            if isinstance(answer, dict) and answer.get("capture") == path.name and "probe" in answer:
                if digest(model) != record["working"]:
                    raise ValueError("Model has changed since capture")
                probe = requested_probe(loc, path, model, answer["probe"], fps, size)
                correction += f"\n追加証拠 {probe} の comparison.mp4、姿勢JSONとseams.csvで確認する。"
                continue
            issues = inspect_rows(answer, path.name, fps, size, initial_images, images, diagnosis)
            crop_issues = check_regressions(cases, answer.get("regression_review"))
            model_issues, model_findings = inspect_model_relationships(answer.get("model_relationships"), nodes, fps,
                                                                      model_expectations)
            specific_issues = check_blind_answer(expected, answer.get("blink_trials"))
            specific_issues.update(inspect_coverage(answer["checks"], prescribed, nodes))
            incomplete = {}
            relation_issues = assess_relations(answer["checks"], prescribed, nodes, functional, incomplete)
            unsupported = {k:v for k,v in incomplete.items()
                           if answer["checks"][k]["status"] in ("sound","improved","preserved")}
            if unsupported:
                raise ValueError("保持を確認した根拠を補うか、映像に実在する不具合を示す。"
                                 + json.dumps(unsupported, ensure_ascii=False))
            specific_issues.update(relation_issues)
            specific_issues.update(crop_issues)
            for key, reason in model_issues.items():
                specific_issues[key] = " / ".join(filter(None, (specific_issues.get(key), reason)))
            issues.update(specific_issues)
        except ValueError as exc:
            correction = f"\n前回の回答形式を修正し、同じ動画を再審査する。理由 {exc}"
            write(path / "invalid-response.json", {"reason": str(exc), "response": answer})
            continue
        break
    media = [path/"blink-blind.mp4", path/"blink-physics.mp4", *(path/c["image"] for c in cases.values())]
    write(path / "quality-review.json", {"capture":path.name, "blink_answers":expected,
                                         "media":{p.name:digest(p) for p in media if p.is_file()},
                                         "blink_review":answer.get("blink_trials"), "regression_cases":cases,
                                         "regression_review":answer.get("regression_review"), "issues":specific_issues})
    findings = detected_findings(answer["checks"], cases, answer.get("regression_review") or {}, fps)
    findings.extend(model_findings)
    for finding in findings:
        finding["capture"] = str(path)
    for key, reason in {**functional["issues"], **geometry["issues"], **specific_issues}.items():
        issues[key] = reason
    if phase == "final":
        save_citations(path / "citations", initial_images, images, fps, size, answer["checks"], images.parent / "left")
    write(output, answer)
    write(path / f"{phase}-issues.json", issues)
    return answer["checks"], issues, findings


def structural_motion_checks(loc, model, renderer, output, groups=("face_attachment","skull"), *, single=False):
    from face_attachment import check_face_attachment
    from skull_checks import inspect_skull
    result = {}
    if "face_attachment" in groups:
        face = check_face_attachment(model, renderer, output/"face-attachment")
        if face.get("status") != "pass" and not face["issues"]:
            face["issues"]["eyelid/iris-placement"] = "Face attachment could not be verified in motion"
        result["face_attachment"] = face
    if "skull" in groups:
        refs = {} if single else {"reference": loc/"autorig.inx", "initial": loc/"initial.inx"}
        result["skull"] = inspect_skull(model, renderer, output/"skull", **refs)
    return result


def calibrated_shadow_artifact(session, approved):
    artifact = (session / approved["file"]).resolve()
    if not artifact.is_relative_to(session.resolve()) or digest(artifact) != approved["after"]:
        raise ValueError("Calibrated shadow repair no longer matches its saved model")
    return artifact


def propose_calibrated_shadows(loc, source, destination):
    """Reapply a visually accepted shadow stack to the exact revision it corrected."""
    profile = read(loc / "shadow-surfaces.json")
    approved = profile.get("approved_repair")
    if not approved or digest(source) not in (approved["before"], *approved.get("also_from", [])):
        return False
    artifact = calibrated_shadow_artifact(loc.parent, approved)
    shutil.copyfile(artifact, destination)
    return True


def propose_repair(loc, issues, measurements, attempted, deadline=None):
    """Stage only a measured repair supported by the model's actual structure."""
    from repair_face import propose_face
    from repair_blink import propose_blink
    from repair_skull import propose_skull
    source = loc/"working.inx"
    sha = digest(source)
    refs = loc.parent/"blink-references.json"
    bank = read(refs) if refs.exists() else {}
    examples = [Path(info.get("source",loc.parent/name/"initial.inx")) for name,info in bank.items()]
    if any(digest(p) != info["sha256"] for p,info in zip(examples,bank.values())):
        raise ValueError("Calibrated reference artwork has changed")
    face, skull = measurements.get("face_attachment",{}), measurements.get("skull",{})
    candidates = []
    if (loc / "shadow-surfaces.json").is_file() and (
        "garment/multiply-shadow" in issues or "hair/ties-and-shadows" in issues
    ):
        candidates.append(("shadows", lambda src, dst: propose_calibrated_shadows(loc, src, dst)))
    if face.get("issues"):
        candidates.append(("face", lambda src,dst: propose_face(src,dst,face)))
    if skull.get("issues") and "contour/back-of-head" in issues:
        candidates.append(("skull", lambda src,dst: propose_skull(src,dst,skull,loc/"autorig.inx")))
    if any(k.startswith("eye-motion/") for k in issues):
        candidates.append(("blink", lambda src,dst: propose_blink(src,dst,issues,examples,measurements)))
    if not candidates:
        return False
    with tempfile.TemporaryDirectory(dir=loc) as tmp:
        work = source
        applied = []
        for name, repair in candidates:
            if (sha,name) in attempted:
                continue
            attempted.add((sha,name))
            candidate = Path(tmp)/(name+".inx")
            if repair(work,candidate):
                model_header(candidate)
                work=candidate
                applied.append(name)
        if not applied:
            return False
        with lock("njc-rig-review-editor"):
            if digest(source)!=sha:
                raise ValueError("Working model changed during the proposed repair")
            saved = Path(tmp)/"native.inx"
            try:
                njc_call("FileCommand_OpenFile",{"file":str(work)})
                njc_call("FileCommand_SaveFile",{"file":str(saved)})
                model_header(saved)
                remaining(loc, deadline)
                os.replace(saved,source)
            finally:
                njc_call("FileCommand_OpenFile",{"file":str(source)})
        attempted.update((digest(source), name) for name in applied)
        write(loc/"repair.json", {"before":sha,"candidate":digest(source),"applied":applied,
                                 "references":[str(p) for p in examples]})
    return True


def run_loop(args, loc, state, scratch, deadline=None, *, diagnose_only=False):
    if set(criteria(args.session)) != CHECKS.keys():
        raise ValueError("Reference headings and review coverage differ")
    reviewer = shlex.split(args.reviewer) if args.reviewer else args.agent
    fast, final = (18, 448), (30, 640)
    bases = {}

    def baseline(profile):
        if profile not in bases:
            cameras = [[x, y, zoom * profile[1] / fast[1]] for x, y, zoom in diagnosis_cameras]
            with lock(loc):
                bases[profile] = capture_pair(loc, state, loc / "initial.inx", scratch, *profile, cameras)
        return bases[profile]

    def candidate(profile):
        base = baseline(profile)
        if digest(loc / "working.inx") == state["initial"]:
            return base
        cams = read(base[0] / "right-capture.json")["cameras"]
        with lock(loc):
            return capture_pair(loc, state, loc / "working.inx", scratch, *profile, cams)

    probes = {}
    surface_profile_path = loc / "shadow-surfaces.json"
    solid_profile_path = loc / "solid-attachment.json"
    hand_profile_path = loc / "hand-contacts.json"
    def probe_key(sha):
        if diagnose_only:
            return sha, None, None, None
        return (sha, digest(surface_profile_path) if surface_profile_path.is_file() else None,
                digest(hand_profile_path) if hand_profile_path.is_file() else None,
                digest(solid_profile_path) if solid_profile_path.is_file() else None)

    def functional(model, sha, pending=None, *, single=False):
        cache_key = (*probe_key(sha), single)
        profile_sha = cache_key[1]
        if cache_key in probes:
            return probes[cache_key]
        output = loc/"functional"/uuid.uuid4().hex
        output.mkdir(parents=True)
        renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
        bank = args.session/"blink-references.json"
        refs = read(bank) if not single and bank.exists() else {}
        floors = {k:min(min(r["levels"][k].values()) for r in refs.values())
                  for k in ("reflection","lash")} if refs else None
        metrics = {"issues":{}}
        surfaces = (shadow_surface_check(model,surface_profile_path,output/"shadow-visibility",sha,profile_sha)
                    if profile_sha else None)

        mounted = None
        if cache_key[3] is not None:
            from solid_attachment import check_solid_attachment
            mounted = check_solid_attachment(model, renderer, read(solid_profile_path), output/"solid-attachment")
            mounted["profile_sha256"] = cache_key[3]

        hands = None
        if cache_key[2] is not None:
            from hand_contacts import check_hand_contacts
            hands = check_hand_contacts(model, renderer, read(hand_profile_path), output/"hand-contacts")
            hands["profile_sha256"] = cache_key[2]

        def store(complete=False):
            if digest(model) != sha or (*probe_key(sha), single) != cache_key:
                raise ValueError("Model or measurement profile changed during the functional checks")
            if mounted is not None:
                metrics["solid_attachment"] = mounted
                metrics["issues"].update(mounted["issues"])
            if hands is not None:
                metrics["hand_contacts"] = hands
                metrics["issues"].update(hands["issues"])
            if surfaces is not None:
                metrics["shadow_surfaces"] = surfaces
                metrics["issues"].update(surfaces["issues"])
            write(output/"functional.json",metrics)
            if complete:
                probes[cache_key] = output,metrics
            return output,metrics

        def motion(groups):
            for key,value in structural_motion_checks(loc, model, renderer, output, groups, single=single).items():
                metrics[key]=value
                metrics["issues"].update(value["issues"])

        def eyes_reference():
            if refs:
                metrics["reference_blinks"] = compare_reference_response(metrics,refs)
                metrics["issues"].update(metrics["reference_blinks"]["issues"])
                metrics["blink_reference_digest"] = digest(bank)

        pending = set(pending or ())
        if ((surfaces is not None and pending.intersection(surfaces["issues"]))
                or (hands is not None and pending.intersection(hands["issues"]))
                or (mounted is not None and pending.intersection(mounted["issues"]))):
            return store()
        targeted = []
        if pending & {"eyelid/iris-placement","mouth/interior-clipping","contour/nose-shadow","body/head-translation"}:
            targeted.append("face_attachment")
        if "contour/back-of-head" in pending:
            targeted.append("skull")
        if targeted:
            motion(targeted)
            if metrics["issues"]:
                return store()
        check_eyes = any(k.startswith("eye-motion/") for k in pending)
        if check_eyes:
            metrics.update(functional_checks(model,renderer,output,reference_floors=floors,blink_only=True))
            eyes_reference()
            if any(k.startswith("eye-motion/") for k in metrics["issues"]):
                return store()
        rest = functional_checks(model,renderer,output,reference_floors=floors,skip_blink=check_eyes)
        if check_eyes:
            for key in ("playback_mouth","playback_eyes","oblique_line","closed_line","lip_parts"):
                if key in rest:
                    metrics[key]=rest[key]
            metrics["issues"].update(rest["issues"])
        else:
            metrics.update(rest)
            eyes_reference()
        complete = not pending or not metrics["issues"]
        if complete:
            motion([g for g in ("face_attachment","skull") if g not in targeted])
        return store(complete=complete)

    def attach(bundle, result):
        directory, metrics = result
        for item in directory.iterdir():
            if item.is_file():
                shutil.copy2(item, bundle[0] / item.name)
            elif item.is_dir():
                shutil.copytree(item, bundle[0] / item.name, dirs_exist_ok=True)
        return metrics

    def edit_findings(issues):
        write(loc/"feedback.json",issues)
        evidence = loc / "diagnosis.json"
        rows = read(evidence)["checks"] if evidence.exists() else {}
        rows.update({k:v["observation"] for k,v in issues.items()
                     if isinstance(v,dict) and isinstance(v.get("observation"),dict)})
        context = repair_context(model_header(loc/"working.inx"), issues, rows)
        findings_file = loc / "revisit.json"
        footage = f"\n再確認するフレーム・領域と証拠画像 {findings_file}。" if findings_file.is_file() else ""
        subprocess.run(args.agent, cwd=loc, input=brief(args.session, loc.name) +
                       f"\n{deadline_note(loc, deadline)}根拠と対象部位 {loc/'feedback.json'}。"
                       f"確認済みの以下の欠陥を作業版で直す。\n{json.dumps(issues, ensure_ascii=False)}"
                       f"\n今回の修正と保持条件\n{instructions(issues)}\n作業版の接続 {json.dumps(context, ensure_ascii=False)}"
                       + footage,
                       text=True, check=True)

    attempted = set()
    checkpoint = scratch/"before-edit.inx"
    source_key = "autorig" if diagnose_only else "initial"
    source = loc / (source_key + ".inx")
    source_sha = state[source_key]
    if digest(source) != source_sha:
        raise ValueError("The registered diagnostic input changed")
    diagnosis_path = loc / ("autorig-diagnosis.json" if diagnose_only else "diagnosis.json")
    criteria_sha = project(args.session)["criteria_sha256"]
    if diagnosis_path.exists() and read(diagnosis_path).get("method") == DIAGNOSIS_VERSION:
        frozen = read(diagnosis_path)
        evidence_dir = loc / "captures" / frozen["capture"]
        observed = read(evidence_dir / "diagnosis.json")
        source_record = read(evidence_dir / "record.json")
        if (frozen.get("source") != source_sha or frozen.get("rules") != criteria_sha
                or any(frozen.get(key) != value for key, value in observed.items())
                or source_record["working"] != source_sha or source_record["reference"] != source_sha):
            raise ValueError("Initial diagnosis no longer matches its evidence")
        diagnosis_cameras = read(evidence_dir / "right-capture.json")["cameras"]
        initial_metrics = read(evidence_dir / "functional.json")
    else:
        initial_evidence = functional(source, source_sha, single=True)
        initial_metrics = initial_evidence[1]
        with lock(loc):
            base = capture_pair(loc, {"initial": source_sha}, source, scratch, *fast, single=True)
        diagnosis_cameras = read(base[0] / "right-capture.json")["cameras"]
        attach(base, initial_evidence)
        observed = diagnose_model(loc, reviewer, base, source, fast[0], initial_metrics, deadline)
        write(diagnosis_path, {**observed, "method": DIAGNOSIS_VERSION, "source": source_sha, "rules": criteria_sha})
    if diagnose_only:
        print(diagnosis_path)
        return
    diagnosis = observed["checks"]
    diagnosis_findings = observed["findings"]
    model_expectations = observed["model_relationships"]
    issues = {key: row["after"] for key, row in diagnosis.items() if row["status"] == "defect"}
    revisit_path = loc / "revisit.json"
    archived = read(revisit_path) if revisit_path.exists() else {}
    diagnosis_hash = digest(diagnosis_path)
    revisit = []
    known = set()

    def remember_findings(findings):
        for finding in findings:
            key = (finding["item"], round(finding["seconds"], 3), tuple(finding["box"]))
            if key not in known:
                known.add(key)
                revisit.append(finding)
        write(revisit_path, {"diagnosis": diagnosis_hash, "findings": revisit})

    remember_findings([*diagnosis_findings, *(archived["findings"] if archived.get("diagnosis") == diagnosis_hash else [])])
    need_edit = bool(issues) and digest(loc / "working.inx") == state["initial"]
    profile = final
    checkpoint_issues = {}
    measurements = initial_metrics
    while True:
        remaining(loc, deadline)
        if need_edit:
            previous = digest(loc / "working.inx")
            write(loc / "feedback.json", issues)
            shutil.copy2(loc/"working.inx", checkpoint)
            checkpoint_issues = dict(issues)
            if not propose_repair(loc, issues, measurements, attempted, deadline):
                edit_findings(issues)
            if digest(loc / "working.inx") == previous:
                issues = {**issues, "editor": "No candidate change. Apply the correction through njc edit."}
                continue
        checked_sha = digest(loc / "working.inx")
        trial = functional(loc / "working.inx", checked_sha, issues)
        measurements = trial[1]
        if trial[1]["issues"]:
            new_defects = trial[1]["issues"].keys()-checkpoint_issues.keys()
            issues = {**issues, **trial[1]["issues"], "functional_evidence": str(trial[0])}
            if checkpoint.exists() and new_defects:
                shutil.copy2(checkpoint, loc/"working.inx")
                issues = {**checkpoint_issues, "rejected_change": {k:trial[1]["issues"][k] for k in new_defects}}
                measurements = probes.get((*probe_key(digest(loc/"working.inx")), False), (None, initial_metrics))[1]
            need_edit = True
            continue
        bundle = candidate(profile)
        if bundle[2]["working"] != checked_sha:
            raise ValueError("Candidate changed between functional checks and playback")
        path, images, record = bundle
        rows, issues, findings = assess(args, loc, reviewer, bundle, baseline(profile), *profile,
                                        "final", attach(bundle, trial), diagnosis, deadline=deadline,
                                        revisit=revisit, model_expectations=model_expectations)
        if rows and record["working"] != state["initial"] and not any(r["status"] == "improved" for r in rows.values()):
            issues["model"] = "No verified improvement over the initial production"
        if issues:
            if findings:
                remember_findings(findings)
            issues = {key: {"reason": reason, "observation": rows.get(key), "capture": str(path)}
                      for key, reason in issues.items()}
            write(path / "retake.json", issues)
            if checkpoint.exists() and (issues.keys()-checkpoint_issues.keys()):
                shutil.copy2(checkpoint,loc/"working.inx")
                issues = {**checkpoint_issues,"rejected_change":issues}
                measurements = probes.get((*probe_key(digest(loc/"working.inx")), False), (None, initial_metrics))[1]
            if images != baseline(profile)[1]:
                shutil.rmtree(images.parent)
            need_edit = True
            continue
        with lock(loc):
            remaining(loc, deadline)
            checks = {}
            for group, keys in CHECKS.items():
                observations = [rows[f"{group}/{key}"] for key in keys]
                statuses = [r["status"] for r in observations]
                status = "improved" if "improved" in statuses else "n/a" if set(statuses) == {"absent"} else "pass"
                checks[group] = {"status": status, "evidence": " / ".join(r["after"] for r in observations)}
            decision = "keep" if record["working"] == state["initial"] else "accept"
            write(loc / "latest.json", record)
            write(loc / "review.json", {"capture": path.name, "decision": decision, "checks": checks})
            write(loc / "verification.json", {"method":VERIFICATION_VERSION, "quality_review":digest(path / "quality-review.json"), "record": record, "criteria": project(args.session)["criteria_sha256"],
                  "diagnosis": digest(loc / "diagnosis.json"), "review": digest(loc / "review.json"),
                  "revisit": digest(revisit_path), "structure": digest(path / "rig-structure.json"),
                  "geometry": digest(path / "geometry.json"),
                  "functional": digest(path / "functional.json"), "observations": digest(path / "observations.json")})
            publish(args.session, loc, state, deadline)
        return


def calibrate_blink(session, names):
    from concurrent.futures import ThreadPoolExecutor
    renderer = executable("RIG_REVIEW_CAPTURE", "nijigenerate_rig_review_capture")
    entries = project(session)["models"]
    def measure(name):
        if name not in entries:
            raise ValueError(f"Unknown adjusted reference: {name}")
        model = session/name/"initial.inx"
        sha = digest(model)
        if sha != entries[name]["initial"]:
            raise ValueError(f"Reference changed: {name}")
        output = session/"blink-calibration"/name/sha
        result = functional_checks(model, renderer, output, blink_only=True)
        if digest(model) != sha:
            raise ValueError(f"Reference changed while rendering: {name}")
        return name, {"sha256":sha, "source":str(model.resolve()), "levels":response_levels(result),
                      "video":str((output/"blink-physics.mp4").relative_to(session))}
    with ThreadPoolExecutor(max_workers=2) as workers:
        values = dict(workers.map(measure, dict.fromkeys(names)))
    write(session/"blink-references.json", values)


def report(run, models):
    lines = ["# モデル別の比較動画", ""]
    for name in models:
        loc = run / name
        if (loc / "timeout.json").exists():
            lines.append(f"- {name}　このセッションでは時間切れ・未検証")
            continue
        if not (loc / "latest.json").exists():
            lines.append(f"- {name}　未採用（最終審査待ち）")
            continue
        capture = read(loc / "latest.json")
        reviewed = read(loc / "published.json") if (loc / "published.json").exists() else {}
        status = "比較済み・未採用"
        working = digest(loc / "working.inx")
        if (working != capture["working"] and working == approved_shadow_repair(loc).get("after")
                and working == digest(Path(models[name]["production"]))):
            status = "影の修正を本番保存済み（リンク先は以前の全項目比較）"
        elif capture["working"] != working:
            status = "変更後の再撮影待ち"
        elif has_post_retake(loc, capture["working"]):
            status = "追加の映像検査で不合格"
        elif reviewed and reviewed.get("verified") != VERIFICATION_VERSION:
            status = "旧判定・全観点の再検証が必要"
        elif (reviewed.get("verified") == VERIFICATION_VERSION and reviewed.get("sha256") == capture["sha256"]
              and reviewed["working"] == digest(Path(models[name]["production"]))):
            status = "本番保存済み"
        lines.append(f"- [{name}](<{loc / capture['video']}>)　{status}")
    print("\n".join(lines))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    cal = sub.add_parser("calibrate-blink")
    cal.add_argument("session", type=Path)
    cal.add_argument("--model", dest="references", action="append", required=True)
    init = sub.add_parser("init")
    init.add_argument("session", type=Path)
    init.add_argument("--inputs", type=Path)
    init.add_argument("--reference-session", type=Path, help="Reuse known adjusted references and measured response; no recapture")
    init.add_argument("--autorig-dir", type=Path)
    init.add_argument("--production-dir", type=Path)
    init.add_argument("--models", nargs="+")
    for command in ("brief", "inventory", "edit", "compare", "probe", "publish", "status", "report", "run"):
        cmd = sub.add_parser(command)
        cmd.add_argument("session", type=Path)
        if command == "run":
            cmd.add_argument("--model", action="append")
            cmd.add_argument("--reviewer", help="Independent visual reviewer command (JSON on stdout)")
            cmd.add_argument("--minutes", type=float, help="Optional time limit in minutes per model")
            cmd.add_argument("--diagnose-only", action="store_true", help="Diagnose only the auto-rig snapshot")
            cmd.add_argument("--deadline", type=float, help=argparse.SUPPRESS)
            cmd.add_argument("--scratch", help=argparse.SUPPRESS)
            cmd.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
            cmd.add_argument("--agent", nargs=argparse.REMAINDER)
        elif command not in ("status", "report"):
            cmd.add_argument("model")
        if command == "edit":
            cmd.add_argument("recipe", type=Path)
        if command in ("compare", "probe"):
            cmd.add_argument("--size", type=int, default=640)
            cmd.add_argument("--fps", type=int, default=30)
            cmd.add_argument("--view", type=Path)
        if command == "probe":
            cmd.add_argument("--initial", action="store_true")
    args = parser.parse_args()
    args.session = args.session.resolve()
    if args.command == "init":
        initialize(args)
        return
    models = project(args.session)["models"]
    if args.command == "calibrate-blink":
        calibrate_blink(args.session, args.references)
        return
    if args.command == "report":
        report(args.session, models)
        return
    if args.command == "status":
        for name in models:
            loc = args.session / name
            sha = digest(loc / "working.inx")
            latest = read(loc / "latest.json") if (loc / "latest.json").exists() else {}
            published = read(loc / "published.json") if (loc / "published.json").exists() else {}
            print(name, "compared" if latest.get("working") == sha else "needs comparison",
                  "post-review-retake" if has_post_retake(loc, sha) else
                  "verified-published" if published.get("verified") == VERIFICATION_VERSION and published.get("working") == sha and digest(Path(models[name]["production"])) == sha
                  else "shadow-adjustment-published" if sha == approved_shadow_repair(loc).get("after") and digest(Path(models[name]["production"])) == sha
                  else "unpublished")
        return
    if args.command == "run":
        if args.diagnose_only and not args.reviewer and not args.agent:
            parser.error("--diagnose-only requires --reviewer or --agent")
        if not args.diagnose_only and not args.agent:
            parser.error("--agent requires a command that reads the assignment on stdin")
        if args.minutes is not None and (args.minutes <= 0 or not math.isfinite(args.minutes * 60)):
            parser.error("--minutes must be positive and finite")
        if args.deadline is not None and not args.worker:
            parser.error("--deadline is for the internal worker")
        names = args.model or list(models)
        if set(names) - models.keys():
            parser.error("Unknown model")
        expired = []
        for name in names:
            loc = args.session / name
            if args.worker:
                run_loop(args, loc, models[name], Path(args.scratch), args.deadline, diagnose_only=args.diagnose_only)
            else:
                with lock(str(loc) + "/worker"):
                    try:
                        supervise(args, loc)
                    except DeadlineExpired as exc:
                        write(loc / "timeout.json", {"reason": str(exc), "ended": time.time()})
                        expired.append(name)
        if args.worker:
            return
        if not args.diagnose_only:
            report(args.session, models)
        if expired:
            raise ValueError("Unverified at deadline: " + ", ".join(expired))
        return
    state = models[args.model]
    loc = args.session / args.model
    with lock(loc):
        if args.command == "brief":
            print(brief(args.session, args.model))
        elif args.command == "inventory":
            inventory(loc)
        elif args.command == "edit":
            edit(loc, args.recipe)
        elif args.command == "publish":
            publish(args.session, loc, state)
        else:
            compare(args, loc, state)


if __name__ == "__main__":
    try:
        main()
    except DeadlineExpired as exc:
        print(exc, file=sys.stderr)
        sys.exit(124)
    except (KeyError, OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f"rig review: {exc}")
