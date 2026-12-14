"""Convert the M40 binary glTF to the native AutoRig surface template."""

import argparse
import base64
import hashlib
import json
import struct
from pathlib import Path


def convert(path):
    source = path.read_bytes()
    magic, version, size, length, chunk = struct.unpack_from("<4sIII4s", source)
    if (magic, version, size, chunk) != (b"glTF", 2, len(source), b"JSON"):
        raise ValueError("Expected a binary glTF 2.0")
    document = json.loads(source[20:20 + length])
    offset = 20 + length
    binary_length, binary_kind = struct.unpack_from("<I4s", source, offset)
    if binary_kind != b"BIN\0":
        raise ValueError("Expected an internal vertex buffer")
    binary = memoryview(source)[offset + 8:offset + 8 + binary_length]

    def view(index):
        entry = document["bufferViews"][index]
        if entry["buffer"] != 0:
            raise ValueError("Expected an internal buffer view")
        start = entry.get("byteOffset", 0)
        return binary[start:start + entry["byteLength"]]

    def read(index):
        entry = document["accessors"][index]
        count = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}[entry["type"]]
        fmt = "<" + {"5123": "H", "5125": "I", "5126": "f"}[str(entry["componentType"])] * count
        stride = document["bufferViews"][entry["bufferView"]].get("byteStride", struct.calcsize(fmt))
        buffer = view(entry["bufferView"])
        return [struct.unpack_from(fmt, buffer, entry.get("byteOffset", 0) + row * stride)
                for row in range(entry["count"])]

    parts = []
    for node in document["nodes"]:
        if any(key in node for key in ("matrix", "rotation", "scale", "children")):
            raise ValueError(f"Expected baked independent nodes in M40: {node['name']}")
        pivot = node.get("translation", [0., 0., 0.])
        primitives = document["meshes"][node["mesh"]]["primitives"]
        attrs = primitives[0]["attributes"]
        if any(p["attributes"] != attrs for p in primitives):
            raise ValueError(f"M40 primitives have different vertex streams: {node['name']}")
        positions = [(x + pivot[0], -(y + pivot[1]), z + pivot[2])
                     for x, y, z in read(attrs["POSITION"])]
        parts.append({
            "name": node["name"],
            "pivot": [pivot[0], -pivot[1], pivot[2]],
            "positions": positions,
            "normals": [(x, -y, z) for x, y, z in read(attrs["NORMAL"])] if "NORMAL" in attrs else [],
            "uv": read(attrs["TEXCOORD_0"]) if "TEXCOORD_0" in attrs else [],
            "primitives": [{"material": p.get("material", -1), "indices": [i for i, in read(p["indices"])]}
                           for p in primitives],
        })

    images = [{"mimeType": item["mimeType"],
               "base64": base64.b64encode(view(item["bufferView"])).decode("ascii")}
              for item in document.get("images", [])]
    return {
        "schema_version": "autorig-body-surface/1",
        "id": "m40_body",
        "units": "meters",
        "axes": ["right", "down", "front"],
        "winding": "original glTF indices, restored by the Y flip on export",
        "source_sha256": hashlib.sha256(source).hexdigest(),
        "parts": parts,
        "materials": document.get("materials", []),
        "textures": document.get("textures", []),
        "images": images,
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    data = convert(args.source)
    args.output.write_text(json.dumps(data, ensure_ascii=True, separators=(",", ":")) + "\n", encoding="utf-8")
