"""Compare selected, visually approved paint and its receiving surfaces after an edit."""
import base64
from array import array
from collections import defaultdict
from collections.abc import Mapping
import hashlib
import io
import json
import math
from pathlib import Path
import re
import sys
import zlib

from comparison import walk
from PIL import Image


HAIR = "hair/ties-and-shadows"
GARMENT = "garment/multiply-shadow"
HAIR_NAME = re.compile(r"hair|fringe|bangs|ponytail|beret|髪|ベレー|帽子", re.I)


def _values(data):
    if isinstance(data, (list, tuple)):
        for v in data:
            yield from _values(v)
    else:
        yield data


def _float_block(values):
    numbers = array("f", _values(values))
    if sys.byteorder != "little":
        numbers.byteswap()
    return base64.b64encode(zlib.compress(numbers.tobytes())).decode("ascii")


def _unpack(block):
    numbers = array("f")
    numbers.frombytes(zlib.decompress(base64.b64decode(block)))
    if sys.byteorder != "little":
        numbers.byteswap()
    return numbers


def _same_block(actual, expected, tolerance):
    if actual == expected:
        return True
    a, b = _unpack(actual), _unpack(expected)
    return len(a) == len(b) and all(
        math.isclose(x, y, rel_tol=2e-6, abs_tol=tolerance) for x, y in zip(a, b))


def _same(a, b):
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(_same(a[k], b[k]) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(_same(x, y) for x,y in zip(a,b))
    if isinstance(a, float) and isinstance(b, (int,float)):
        return math.isclose(a, b, rel_tol=2e-6, abs_tol=.0005)
    return a == b


def _index(doc):
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    parents = {c["uuid"]: n["uuid"] for n in nodes.values() for c in n.get("children", [])}
    bindings = defaultdict(dict)
    incoming = defaultdict(list)
    for p in doc["param"]:
        for binding in p.get("bindings", []):
            target, key = binding["node"], binding["param_name"]
            bindings[target][f"{p['uuid']}/{key}"] = binding
            if target not in nodes and key in ("X","Y"):
                incoming[target].append([p["uuid"],key])
    for n in nodes.values():
        if n["type"] == "SimplePhysics" and n.get("enabled",True) and "param" in n:
            incoming[n["param"]].append([n["uuid"],"physics"])
    return nodes, parents, bindings, incoming


def _signature(value):
    return hashlib.sha256(json.dumps(value,separators=(",",":")).encode()).hexdigest()


def _node_state(uid, index):
    nodes, parents, bindings, incoming = index
    n = nodes.get(uid)
    if n is None:
        return None
    lineage = []
    current = uid
    while current in parents:
        current = parents[current]
        parent = nodes[current]
        # A grid's coefficients can be retuned without losing the connection.
        # Track the source and target channel rather than freezing every ancestor pose.
        lineage.append([current, parent["type"], parent.get("enabled", True),
                        sorted(bindings[current]), parent.get("formation"),
                        parent.get("dynamic"), parent.get("lockToRoot", False),
                        parent.get("pinToMesh", False)])
    mesh = n.get("mesh", {})
    transforms = {}
    for channel, b in bindings[uid].items():
        key = b["param_name"]
        if key not in ("deform","opacity","zSort","zsort") and not key.startswith("transform."):
            continue
        param = int(channel.split("/",1)[0])
        upstream = []
        pending = [param]
        seen = set()
        while pending:
            current = pending.pop()
            if current in seen:
                continue
            seen.add(current)
            for source, axis in sorted(incoming[current]):
                upstream.append([current,source,axis])
                if axis != "physics":
                    pending.append(source)
        transforms[channel] = {
            "source": sorted(upstream), "interpolation": b.get("interpolate_mode"),
            "keys": _signature(b.get("isSet")), "values": _float_block(b["values"])}
    state = {
        "hierarchy": lineage,
        "placement": [n.get("transform"), n.get("zsort"), n.get("lockToRoot",False), n.get("pinToMesh",False)],
        "material": [n["type"], n.get("enabled",True), n.get("blend_mode"), n.get("opacity",1),
                     n.get("mask_threshold"), n.get("tint"), n.get("screenTint")],
        "masks": [[m["source"],m["mode"]] for m in n.get("masks",[])],
        "texture_slots": n.get("textures",[]),
        "topology": [mesh.get("uuid"),mesh.get("id"),_signature(mesh.get("indices",[]))],
        "origin": mesh.get("origin"),
        "uv": _float_block(mesh.get("uvs",[])), "vertices": _float_block(mesh.get("verts",[])),
        "bindings": transforms}
    if n.get("weldedLinks"):
        state["welds"] = sorted(
            ([w["targetUUID"], w.get("weight"), _signature(w.get("indices", []))]
             for w in n["weldedLinks"]), key=lambda row:row[0])
    return state


def _image_identities(states, model_path, strict=True):
    # Native save may renumber slots and encode the same pixels as a different
    # format. Only decode the selected images, once per slot, from the INX.
    wanted = {slot for state in states.values() if state for slot in state["texture_slots"]
              if slot not in (-1, 0xffffffff)}
    images = {-1:None, 0xffffffff:None}
    with Path(model_path).open("rb") as stream:
        if stream.read(8) != b"TRNSRTS\0":
            raise ValueError("Invalid INX signature for shadow texture check")
        stream.seek(int.from_bytes(stream.read(4), "big"), 1)
        if stream.read(8) != b"TEX_SECT":
            raise ValueError("Missing INX texture section for shadow texture check")
        for slot in range(int.from_bytes(stream.read(4), "big")):
            size = int.from_bytes(stream.read(4), "big")
            stream.read(1)
            if slot not in wanted:
                stream.seek(size, 1)
                continue
            data = stream.read(size)
            try:
                with Image.open(io.BytesIO(data)) as texture:
                    rgba = texture.convert("RGBA")
            except OSError:
                if strict:
                    raise
                images[slot] = ["unreadable image"]
                continue
            # Fully transparent texels have no visible RGB contribution.
            rgba.paste((0,0,0,0), mask=rgba.getchannel("A").point([255]+[0]*255))
            images[slot] = [rgba.width, rgba.height, hashlib.sha256(rgba.tobytes()).hexdigest()]
    if strict and not wanted.issubset(images):
        raise ValueError("Missing referenced INX texture slot")
    for state in states.values():
        if state is not None:
            state["textures"] = [images.get(slot, ["missing image"]) for slot in state.pop("texture_slots")]


def build_profile(doc, shadow_ids, model_path=None):
    """Capture selected paint and each explicit mask receiver from a reviewed native save.

    Supply an iterable of drawable UUIDs, or a UUID-to-CHECK-key mapping to override
    the name-based hair/garment reporting category. Tracking always uses the UUID.
    """
    index = _index(doc)
    nodes = index[0]
    selected = shadow_ids.items() if isinstance(shadow_ids,Mapping) else ((i,None) for i in shadow_ids)
    profile = {"version":1,"surfaces":{},"nodes":{}}
    for raw, category in selected:
        uid = int(raw)
        node = nodes.get(uid)
        if node is None or node["type"] != "Part":
            raise ValueError(f"Unknown shadow surface Part {uid}")
        category = category or (HAIR if HAIR_NAME.search(node["name"]) else GARMENT)
        if category not in (HAIR,GARMENT):
            raise ValueError(f"Unknown shadow review category {category}")
        receivers = sorted({m["source"] for m in node.get("masks",[])})
        profile["surfaces"][str(uid)] = {"name":node["name"],"criterion":category,"receivers":receivers}
        for i in [uid,*receivers]:
            if str(i) not in profile["nodes"]:
                state = _node_state(i,index)
                if state is None:
                    raise ValueError(f"Missing mask receiver {i} on {node['name']}")
                profile["nodes"][str(i)] = state
    if not profile["surfaces"]:
        raise ValueError("A shadow profile needs at least one reviewed surface")
    if model_path is not None:
        _image_identities(profile["nodes"], model_path)
        profile["texture_identity"] = "rgba"
    return profile


def _differences(old, new):
    if new is None:
        return ["missing node"]
    result = []
    texture_key = "textures" if "textures" in old else "texture_slots"
    for key in ("hierarchy","placement","material","masks",texture_key,"topology","origin"):
        if not _same(old[key],new[key]):
            result.append(key)
    if not _same(old.get("welds", []),new.get("welds", [])):
        result.append("welds")
    for key,tolerance in (("uv",.00002),("vertices",.003)):
        if not _same_block(old[key],new[key],tolerance):
            result.append(key)
    before, after = old["bindings"], new["bindings"]
    for channel in sorted(before.keys() | after.keys()):
        if channel not in before or channel not in after:
            result.append(f"binding {channel}")
            continue
        a, b = before[channel], after[channel]
        if (any(a[k] != b[k] for k in ("source","interpolation","keys"))
                or not _same_block(a["values"],b["values"],.003)):
            result.append(f"binding {channel}")
    return result


def check(doc, profile, model_path=None):
    """Return normal harness issues and a complete list of affected paint layers."""
    if profile.get("version") != 1 or not profile.get("surfaces") or not profile.get("nodes"):
        raise ValueError("Invalid shadow surface profile")
    index = _index(doc)
    actual = {uid: _node_state(int(uid),index) for uid in profile["nodes"]}
    if profile.get("texture_identity") == "rgba":
        if model_path is None:
            raise ValueError("This shadow profile requires the INX to verify visible texture pixels")
        _image_identities(actual,model_path,strict=False)
    changed = {uid: _differences(state,actual[uid]) for uid,state in profile["nodes"].items()}
    differences = {}
    issues = defaultdict(list)
    for uid, paint in profile["surfaces"].items():
        failures = {}
        for i in [uid,*(str(r) for r in paint["receivers"])]:
            if changed[i]:
                failures[i] = changed[i]
        if failures:
            differences[uid] = {"name":paint["name"],"nodes":failures}
            details = ", ".join(f"{i}: {'/'.join(keys)}" for i,keys in failures.items())
            issues[paint["criterion"]].append(f"{paint['name']} [{uid}] ({details})")
    return {"status":"retake" if differences else "pass","checked":len(profile["surfaces"]),
            "issues":{k:"; ".join(v) for k,v in issues.items()},"differences":differences}
