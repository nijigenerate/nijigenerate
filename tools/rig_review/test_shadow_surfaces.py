import copy
import io
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from PIL import Image
from shadow_surfaces import GARMENT, HAIR, build_profile, check
from shadow_visibility import assess, changed_pixels, forbidden_pixels


def write_images(path, colors):
    data = bytearray(b"TRNSRTS\0" + struct.pack(">I", 2) + b"{}TEX_SECT" + struct.pack(">I", len(colors)))
    for color in colors:
        image = io.BytesIO()
        Image.new("RGBA", (2, 3), color).save(image, "PNG")
        payload = image.getvalue()
        data.extend(struct.pack(">IB",len(payload),0) + payload)
    path.write_bytes(data)


class ShadowSurfacesTest(unittest.TestCase):
    def test_shadow_under_foreground_cloth(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "matte.png"
            matte = Image.new("RGBA",(12,9),(0,0,0,255))
            matte.paste((255,255,255,255),(5,0,12,9))
            matte.save(path)
            change = Image.new("L",matte.size)
            change.putpixel((2,4),255)  # Correctly visible over the receiver.
            change.putpixel((5,4),255)  # Antialiased silhouette edge.
            self.assertEqual(forbidden_pixels(change,path,"visible_foreground"),0)
            change.putpixel((8,4),255)
            leaked = forbidden_pixels(change,path,"visible_foreground")
            self.assertEqual(leaked,1)
            group = dict(name="coat",criterion=GARMENT,pixels=[80],occluders=[20])
            self.assertIn(GARMENT,assess({"groups":[group],"poses":[[]]},
                          {"coat":[80],"coat/occluders":[leaked]})["issues"])

    def test_outline_hidden_by_coat_in_neutral(self):
        group = dict(name="pleat",criterion=GARMENT,pixels=[0,30],hidden_poses=[0])
        spec = {"groups":[group],"poses":[[],[]]}
        self.assertEqual(assess(spec,{"pleat":[0,30]})["status"],"pass")
        self.assertEqual(assess(spec,{"pleat":[16,30]})["status"],"retake")

    def setUp(self):
        self.mesh = {"indices":[0,1,2], "uvs":[0,0,1,0,1,1], "verts":[0,0,2,0,2,3]}
        self.receiver = {"uuid":20,"type":"Part","name":"surface","textures":[]}
        self.paint = {"uuid":21,"type":"Part","name":"shade","mesh":self.mesh,"textures":[0],
                      "blend_mode":"Multiply","masks":[{"source":20,"mode":"Mask"}]}
        self.doc = {"nodes":{"uuid":10,"type":"GridDeformer","children":[self.receiver,self.paint]},
                    "param":[{"name":"Face::Roll","uuid":30,"bindings":[{
                        "node":21,"param_name":"deform","values":[[0.0, 0.3]],"isSet":[True]}]}]}

    def test_slot_reordering_and_transparent_replacement(self):
        red,blue,blank = (128,0,0,255),(0,0,255,255),(128,0,0,0)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"fixture.inx"
            write_images(path,[red,blue])
            profile = build_profile(self.doc,[21],path)
            self.paint["textures"][0] = 1
            write_images(path,[blue,red])
            self.assertEqual(check(self.doc,profile,path)["status"],"pass")
            write_images(path,[blue,blank])
            self.assertIn(GARMENT,check(self.doc,profile,path)["issues"])
            self.paint["textures"][0] = 55
            self.assertIn("textures",check(self.doc,profile,path)["differences"]["21"]["nodes"]["21"])

    def test_native_rounding_and_changed_receiver_or_driver(self):
        profile = build_profile(self.doc,{21:HAIR})
        self.mesh["verts"][2] += .00004
        self.assertEqual(check(self.doc,profile)["status"],"pass")
        changed = copy.deepcopy(self.doc)
        changed["param"][0]["bindings"] = []
        changed["nodes"]["children"][1]["masks"] = []
        result = check(changed,profile)
        self.assertIn(HAIR,result["issues"])
        self.assertEqual(set(result["differences"]["21"]["nodes"]["21"]),{"binding 30/deform","masks"})

    def test_screen_contribution_and_reuse_of_exact_verification(self):
        from harness import shadow_surface_check, write
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            a,b = base/"on.png",base/"off.png"
            Image.new("RGB",(10,10),(0,0,0)).save(a)
            img = Image.new("RGB",(10,10),(0,0,0))
            img.putpixel((0,0),(0,10,0))
            img.putpixel((1,0),(9,9,9))
            img.save(b)
            self.assertEqual(changed_pixels(a,b),1)
            spec = {"groups":[{"name":"fringe","criterion":HAIR,"pixels":[102,99,107]}],
                    "poses":[[],[],[]]}
            self.assertIn(HAIR,assess(spec,{"fringe":[100,5,100]})["issues"])
            profile = build_profile(self.doc,[21])
            profile["visibility"] = spec
            config = base/"profile.json"
            write(config,profile)
            cached = {"source_sha256":"model","profile_sha256":"profile",
                      "visibility":{"counts":{"fringe":[102,99,107]}}}
            with (patch("harness.model_header",return_value=self.doc),
                  patch("harness.executable",return_value="renderer"),
                  patch("shadow_visibility.measure",return_value={"fringe":[0,0,0]}) as render):
                same = shadow_surface_check(base/"m",config,base,"model","profile",cached)
                self.assertFalse(same["issues"])
                render.assert_not_called()
                different = shadow_surface_check(base/"m",config,base,"changed","profile",cached)
                self.assertIn(HAIR,different["issues"])
                render.assert_called_once()


if __name__ == "__main__":
    unittest.main()
