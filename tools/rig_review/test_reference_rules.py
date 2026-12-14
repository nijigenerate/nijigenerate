import unittest

from blink_checks import BLINK_FRAMES, fixed_gaze, reflection_decay
from face_attachment import body_face_offsets
from relations import RULES, assess_relations, repair_context, shadow_relation
from solid_attachment import projection_coverage
from visual_review import WINDOWS


class ReferenceRulesTests(unittest.TestCase):
    def test_every_model_and_every_artwork_check_is_represented(self):
        self.assertEqual(set(RULES), {key for key in WINDOWS if not key.startswith("comparison/")})
        self.assertEqual({m for r in RULES.values() for m in r.sources.split()}, {"M01","M03","M12","M30","M43"})

    def test_contact_requires_both_parts_and_intermediate_evidence(self):
        key = "ear/weld-and-reversal"
        poses = {key:[15,25]}
        evidence = {"roles":{"耳前面":3,"耳背面":4}, "frame":18, "preservation":"sound", "observation":"縁が接する"}
        rows = {key:{"status":"preserved", "parts":[3,4], "relation":evidence}}
        def inspect():
            return assess_relations(rows, poses, {3,4,5})
        self.assertEqual(inspect(), {})
        for field, wrong in (("frame", 25), ("roles", {"耳前面":3,"耳背面":5}),
                             ("roles", {"耳前面":3,"耳背面":3}), ("preservation", "defect")):
            with self.subTest(field=field, wrong=wrong):
                original = evidence[field]
                evidence[field] = wrong
                self.assertIn(key, inspect())
                evidence[field] = original

    def test_fixed_gaze_rejects_shear_with_stationary_centroid(self):
        neutral = {0:(0.,0.),1:(20.,2.)}
        off = {(i,8):neutral for i in (4,9,10)}
        on = dict(off)
        on[9,8] = {0:(1.,0.),1:(19.,2.)}
        obs, errors = fixed_gaze(on,off,{"L":[8]},[9,10])
        self.assertEqual(obs["8"]["frame"], 9)
        self.assertTrue(errors)
        self.assertEqual(fixed_gaze(off,off,{"L":[8]},[9,10])[1], [])
        self.assertTrue(fixed_gaze(off,off,{"R":[]},[9])[1])

    def test_reflection_requires_tail_and_recovery(self):
        samples = [{"tail_pixels":0} for _ in range(BLINK_FRAMES)]
        for f in (9,25):
            for i in range(f,f+3):
                samples[i]["tail_pixels"] = 85
        self.assertFalse(any(p["tail"] for p in reflection_decay(samples,64)["pulses"]))
        for f in (9,25):
            for i in range(f+3,f+12):
                samples[i]["tail_pixels"] = 50-4*(i-f-3)
        observed = reflection_decay(samples,64)
        self.assertTrue(all(p["tail"] for p in observed["pulses"]) and observed["settled"])
        samples[-1]["tail_pixels"] = 60
        self.assertFalse(reflection_decay(samples,64)["settled"])

    def test_body_lean_translates_head_without_shearing_features(self):
        poses = [(0,0,0,0,0,0),(0,0,0,0,.5,0),(0,0,0,0,1,0)]
        points = {0:(0,0),1:(10,0),2:(6,10)}
        shifted = {v:(x+835,y-12) for v,(x,y) in points.items()}
        meshes = {(0,1):points,(1,1):shifted,(2,1):dict(shifted)}
        meshes[2,1][2] = (845,-2)
        anchors = [([0,1,2], weights) for weights in ((1,0,0),(0,1,0),(0,0,1))]
        self.assertEqual(body_face_offsets(poses,meshes,1,anchors,10), {1:0,2:.4})

    def test_mount_needs_measured_projection_for_improvement(self):
        key = "accessory/near-far-3d-mount"
        row = {"status":"improved","parts":[6,7],"relation":{"roles":{"装具":6,"頭部":7},
               "preservation":"sound","frame":13,"observation":"取付点で帯と台座が接する"}}
        poses = {key:[10,16]}
        self.assertIn(key, assess_relations({key:row},poses,{6,7}))
        metrics = {"solid_attachment":{"anchors":{"base":{},"tip":{}},"issues":{}}}
        self.assertEqual(assess_relations({key:row},poses,{6,7},metrics), {})

    def test_editor_gets_the_target_parent_weld_mask_and_driver(self):
        key = "garment/side-and-straps"
        doc = {"nodes":{"uuid":1,"name":"shoulder","children":[{"uuid":2,"name":"strap",
               "masks":[{"source":3}],"weldedLinks":[{"targetUUID":1}]}]},
               "param":[{"name":"Body::Yaw-Pitch","bindings":[{"node":2,"param_name":"deform"}]}]}
        context = repair_context(doc, {key:"gap"}, {key:{"parts":[2,99]}})
        self.assertEqual(context["items"][key], [2])
        self.assertEqual(context["nodes"][2], {"name":"strap","parent":1,"masks":[{"source":3}],
                         "welds":[1],"bindings":[["Body::Yaw-Pitch","deform"]]})

    def test_opposite_eye_or_unrelated_drawable_cannot_certify_reflection(self):
        key = "eye-motion/local-reflection"
        roles = {"開閉駆動":2,"眼部描画":11}
        row = {"status":"preserved","parts":[1,2,11,12,13],"relation":{"roles":roles,"frame":4,
               "observation":"反射が残り、虹彩は静止する","preservation":"sound"}}
        metrics = {"drivers":{"L":[1],"R":[2]}, "blink_layers":{"reflection":{"L":{"parts":[11]},"R":{"parts":[12]}}}}
        for node, good in ((11,False),(13,False),(12,True)):
            roles["眼部描画"] = node
            incomplete = {}
            issues = assess_relations({key:row},{key:[2,8]},set(row["parts"]),metrics,incomplete)
            self.assertEqual(not issues, good)
            self.assertEqual(not incomplete, good)

    def test_mount_profile_requires_depth_and_intermediate_pitch(self):
        profile = {"anchors":{"base":{"xyz":[0,0,0]},"tip":{"xyz":[0,3,2]}},"parameters":["Face::Yaw-Pitch"],
                   "poses":[{"parameters":[y,p]} for y in (-1,0,1) for p in (-1,0,.5,1)]}
        self.assertIsNone(projection_coverage(profile))
        profile["anchors"]["tip"]["xyz"][2] = 0
        self.assertIsNotNone(projection_coverage(profile))
        profile["anchors"]["tip"]["xyz"][2] = 2
        profile["poses"] = [p for p in profile["poses"] if p["parameters"] != [-1,.5]]
        self.assertIsNotNone(projection_coverage(profile))

    def test_separate_shadow_uses_its_receiver_or_identified_mask(self):
        shadow = {"uuid":2,"type":"Part","blend_mode":"Normal","masks":[{"source":9,"mode":"Mask"}]}
        nodes = {i:{"uuid":i,"type":"Part"} for i in (3,9)}
        nodes.update({2:shadow,1:{"uuid":1,"type":"Composite","blend_mode":"Multiply","children":[shadow]}})
        self.assertIsNotNone(shadow_relation(2,3,nodes,{}))
        self.assertIsNone(shadow_relation(2,3,nodes,{"mask_part":9}))
        self.assertIsNone(shadow_relation(2,9,nodes,{}))
        nodes[1]["type"] = "Part"
        self.assertIsNotNone(shadow_relation(2,9,nodes,{}))
