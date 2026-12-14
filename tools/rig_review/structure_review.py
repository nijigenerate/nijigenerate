"""Model-specific findings from the drawing, motion and bindings, independent of image diffs."""
import math

from comparison import walk
from visual_review import WINDOWS


VIEWS = {
    "anatomy": "Head, torso, joints and weight/volume during the motion",
    "style": "Authored silhouette, expression and intended 2.5D shape",
    "drive": "Actual deformation source versus the part it should follow",
    "visibility": "Depth, contact, masks and which artwork should be seen",
    "material": "Rigid, flexible and secondary motion through the turn and stop",
}


def structure_graph(doc):
    """Record connections for inspection without interpreting a part's name as its role."""
    nodes = list(walk(doc["nodes"]))
    parents = {child["uuid"]: node["uuid"] for node in nodes for child in node.get("children", [])}
    links = {}
    parameters = {}
    for parameter in doc["param"]:
        uid = parameter["uuid"]
        parameters[uid] = parameter["name"]
        for binding in parameter["bindings"]:
            links.setdefault(binding["node"], set()).add((uid, binding["param_name"]))
    aspects = ("name", "type", "enabled", "zsort", "masks", "blend_mode", "param")
    result = {}
    for node in nodes:
        uid = node["uuid"]
        record = {key: node[key] for key in aspects if key in node}
        record["parent"] = parents.get(uid)
        record["bindings"] = sorted(links.get(uid, ()))
        record["welds"] = sorted(weld["targetUUID"] for weld in node.get("weldedLinks", ()))
        result[uid] = record
    controls = {p["name"]: {k: p[k] for k in ("uuid", "min", "max", "defaults", "axis_points") if k in p}
                for p in doc["param"]}
    return {"nodes": result, "parameters": parameters, "controls": controls,
            "parameter_inputs": {uid: sorted(links[uid]) for uid in parameters if uid in links}}


def inspect_model_relationships(rows, node_ids, fps, baseline=()):
    """Do not allow unresolved model-specific findings to hide behind passing checklist rows."""
    if not isinstance(rows, list) or not all(isinstance(row, dict) for row in rows):
        raise ValueError("Supply model_relationships as a list of observations")
    covered = set()
    observed_relations = set()
    issues = {}
    findings = []
    for row in rows:
        view, item, status = (row.get(k) for k in ("view", "item", "status"))
        if view not in VIEWS or item not in WINDOWS or status not in ("sound", "defect", "unclear"):
            raise ValueError("Each model relationship needs a valid view, review item and status")
        covered.add(view)
        if not all(isinstance(row.get(k), str) and row[k].strip()
                   for k in ("expected", "observed", "basis")):
            raise ValueError(f"{view}: describe the expected relation, observation and artwork/rig basis")
        observed_relations.add((view, item, row["expected"]))
        parts = row.get("parts")
        if not isinstance(parts, list) or not parts or any(type(uid) is not int or uid not in node_ids for uid in parts):
            raise ValueError(f"{view}: identify the actual model nodes in this relationship")
        frame = row.get("frame")
        if type(frame) is not int or not 0 <= frame < 18 * fps:
            raise ValueError(f"{view}: cite a frame from the playback")
        roi = row.get("roi")
        if (not isinstance(roi, list) or len(roi) != 4
                or any(type(v) not in (int, float) or not math.isfinite(v) for v in roi)):
            raise ValueError(f"{view}: provide a normalized x,y,width,height")
        x, y, w, h = roi
        if min(x, y) < 0 or min(w, h) <= 0 or max(x+w, y+h) > 1.000001:
            raise ValueError(f"{view}: region must lie within one rendered panel")
        if status != "sound":
            reason = f"{view} / frame {frame}: {row['expected']} → {row['observed']}"
            issues.setdefault(item, []).append(reason)
            findings.append({"item": item, "seconds": frame / fps, "parts": parts,
                             "box": (x, y, min(1, x+w), min(1, y+h)), "reason": reason})
    if covered != VIEWS.keys():
        raise ValueError("Inspect the missing model relationships: " + ", ".join(sorted(VIEWS.keys() - covered)))
    expected_relations = {(row["view"], row["item"], row["expected"]) for row in baseline}
    if not expected_relations <= observed_relations:
        raise ValueError("Recheck the original model relationships against the same expectations")
    return {item: " / ".join(reasons) for item, reasons in issues.items()}, findings
