"""Propose a face-grid attachment repair for a measured regression in an existing rig."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile

from comparison import model_header
from face_attachment import FEATURE_KEYS, roles


def failed_features(result):
    failed = []
    for name, criterion in FEATURE_KEYS.items():
        if criterion not in result.get("issues", {}):
            continue
        samples = [r.get("features", {}).get(name, {}) for r in result.get("frames", [])]
        offsets = [r.get("offset_eye_separations", 0) for r in samples]
        missing = any(r.get("visible_pixels") is not None and r.get("visible_center_px") is None for r in samples)
        if (missing or max(offsets, default=0) > .24 or
                any(min(a, b) > .16 for a, b in zip(offsets, offsets[1:]))):
            failed.append(name)
    return failed


def translation_only(node):
    transform = node["transform"]
    return (all(abs(v) < 1e-6 for v in transform["rot"])
            and all(abs(v-1) < 1e-6 for v in transform["scale"])
            and not node.get("lockToRoot") and not node.get("pinToMesh"))


def group_problem(group, face, owner, nodes, bound):
    if owner is not face and not translation_only(face):
        return "Rotated, scaled, or pinned sibling face requires a different coordinate conversion"
    if not translation_only(group) or not group.get("enabled", True) or group["uuid"] in bound:
        return "Feature group has its own animated, pinned, or non-translation transform"
    if (group.get("masks") or group.get("blend_mode", "Normal") != "Normal" or
            group.get("opacity", 1) != 1 or group.get("tint", [1,1,1]) != [1,1,1] or
            group.get("screenTint", [0,0,0]) != [0,0,0]):
        return "Group compositing has an effect that cannot be moved to individual drawables"
    children = group.get("children", [])
    if not children or any(n["type"] != "Part" or n.get("lockToRoot") or n.get("pinToMesh") for n in children):
        return "The feature group has a nested deformer or children with independent coordinate space"
    if any(n.get("blend_mode") == "ClipToLower" and not n.get("masks") for n in children):
        return "An implicit clip depends on the group's render-target stack"
    for n in nodes.values():
        if any(mask.get("source") == group["uuid"] for mask in n.get("masks", [])):
            return "The outer group is a mask source"
        if any(link.get("targetUUID") == group["uuid"] for link in n.get("weldedLinks", [])):
            return "The outer group is a weld target"
    return None


def propose_face(source: Path, destination: Path, report: dict) -> bool:
    """Write a separate prospective INX. Store decisions in report['repair_face']."""
    source, destination = Path(source), Path(destination)
    result = report.get("face_attachment", report)
    details = {"status":"skipped", "groups":[], "skipped":{}}
    report["repair_face"] = details
    if source.resolve() == destination.resolve():
        raise ValueError("The candidate destination must differ from the source")
    if result.get("status") != "retake" or not result.get("face"):
        details["reason"] = "No measured face attachment failure"
        return False
    with source.open("rb") as stream:
        fingerprint = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024*1024), b""):
            fingerprint.update(chunk)
        digest = fingerprint.hexdigest()
    if result.get("model_sha256") and result["model_sha256"] != digest:
        details["reason"] = "Measurements belong to a different model revision"
        return False
    doc = model_header(source)
    try:
        nodes, features, candidates = roles(doc)
    except ValueError as error:
        details["reason"] = str(error)
        return False
    face_id = result["face"]["id"]
    if face_id not in {entry[-1] for entry in candidates}:
        details["reason"] = "Measured skin does not match a face drawable in the supplied model"
        return False
    face = nodes[face_id]
    parents = {c["uuid"]: n for n in nodes.values() for c in n.get("children", [])}
    bound = {b["node"] for p in doc["param"] for b in p["bindings"]}
    owner = parents.get(face_id)
    if owner is None or owner["type"] != "GridDeformer":
        details["reason"] = "Skin has no directly owning face grid"
        return False
    applied = set()
    for label in failed_features(result):
        if set(result.get("parts", {}).get(label, [])) != set(features[label]):
            details["skipped"][label] = "Measured feature layers differ from this model"
            continue
        ids = {parents[i]["uuid"] for i in features[label] if i in parents}
        if len(ids) != 1:
            details["skipped"][label] = "Driven layers do not share a single blocking group"
            continue
        group_id = next(iter(ids))
        if group_id in applied:
            continue
        group = nodes[group_id]
        parent = parents.get(group_id)
        if (group["type"] not in ("Node", "DynamicComposite") or
                (parent is not face and parent is not owner)):
            details["skipped"][label] = "Drawing layers do not pass through a blocking group on this face"
            continue
        problem = group_problem(group, face, parent, nodes, bound)
        if problem:
            details["skipped"][label] = problem
            continue
        children = group["children"]
        delta = list(group["transform"]["trans"])
        z = group.get("zsort", 0)
        if parent is owner:
            delta = [a-b for a,b in zip(delta, face["transform"]["trans"])]
            z -= face.get("zsort", 0)
        for child in children:
            child["transform"]["trans"] = [a+b for a,b in zip(child["transform"]["trans"], delta)]
            child["zsort"] = child.get("zsort", 0) + z
        index = parent["children"].index(group)
        parent["children"].pop(index)
        if parent is face:
            face["children"][index:index] = children
        else:
            face.setdefault("children", []).extend(children)
        details["groups"].append({"feature":label,"old_group":group_id,"new_parent":face_id,
                                  "layers":[n["uuid"] for n in children]})
        applied.add(group_id)
    if not applied:
        details["reason"] = "No measured deficient group can be safely transferred"
        return False
    # The edit rewrites only the model header. Texture slots, original texture
    # encodings, masks, mesh geometry and the extended data payload remain intact.
    data = json.dumps(doc, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temporary:
        staging = Path(temporary)/"proposal.inx"
        with source.open("rb") as src, staging.open("wb") as dst:
            raw_header = src.read(12)
            src.seek(12+int.from_bytes(raw_header[8:12], "big"))
            dst.write(raw_header[:8] + len(data).to_bytes(4, "big") + data)
            shutil.copyfileobj(src, dst)
        os.replace(staging, destination)
    details.update(status="proposed", source_sha256=digest)
    return True
