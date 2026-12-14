import json
from pathlib import Path
import tempfile
import unittest

from PIL import Image, ImageDraw

from adaptive_diagnosis import diagnose, local_plan, make_request, motion_candidates, validate_results, variants
from structure_review import VIEWS, structure_graph


class AdaptiveDiagnosisTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.path = Path(scratch.name)
        self.doc = {
            "nodes": {"uuid": 1, "type": "Part", "mesh": {"verts": [0, 0, 10, 10]},
                      "children": [{"uuid": 2, "type": "SimplePhysics"}]},
            "param": [
                {"uuid": 3, "name": "Custom unfolding", "min": [0, 0], "max": [4, 0],
                 "defaults": [1, 0], "bindings": []},
                {"uuid": 4, "name": "Face::Roll", "defaults": [.2, 0], "bindings": []},
            ],
        }
        self.nodes = {1: self.doc["nodes"], 2: self.doc["nodes"]["children"][0]}
        self.graph = structure_graph(self.doc)
        self.plan = {"parameters": ["Face::Roll"], "frames": [[0, .5, 0]] * 36,
                     "fps": 18, "size": 448, "cameras": [[0,0,1]]}
        self.hypothesis = {
            "view": "material", "parts": [1], "frame": 18, "roi": [.3,.3,.2,.2],
            "expected": "The bead pivots at its loop", "observed": "The bead appears to shear",
            "basis": "A painted metal rim connects to a loop", "observable": "Track the two edges relative to the loop",
        }

    def test_follow_up_accepts_a_model_specific_control_and_never_repeats_an_identical_capture(self):
        calls = []
        evidence = []
        first = {"coverage": dict.fromkeys(VIEWS, "Inspected shape in motion"), "observations": [self.hypothesis]}
        next_probe = {"kind": "motion", "sweep": [{"Custom unfolding":[0,0]}, {"Custom unfolding":[4,0]}]}
        unresolved = {"results": [{"id": 1, "status": "unresolved", "reason": "The loop is hidden",
                                   "evidence": [], "next_probe": next_probe}]}
        answers = iter([first, unresolved, unresolved])

        def review(prompt):
            calls.append(prompt)
            return {"capture": self.path.name, **next(answers)}

        def capture(row, request, index):
            evidence.append(request)
            plan, _, _ = local_plan(self.plan, row, request, self.graph["controls"])
            if index:
                self.assertEqual(plan["parameters"], ["Face::Roll", "Custom unfolding"])
                self.assertEqual(plan["frames"][0][-2:], [0, 0])
                self.assertEqual(plan["frames"][-1][-2:], [4, 0])
            return {"variants": ["original"], "frames": len(plan["frames"]), "directory": "native"}

        _, rows = diagnose(self.path, self.path, 18, self.doc, self.graph, self.plan, review, capture, lambda *_: None)
        self.assertEqual(len(calls), 3)
        self.assertEqual(len(evidence), 2)
        self.assertEqual(rows[0]["status"], "unresolved")
        self.assertIn("既に調査済み", rows[0]["reason"])

    def test_motion_uses_authored_neutral_and_only_mutes_specified_drivers(self):
        request = make_request(self.hypothesis, {"drivers":[2]}, self.nodes, self.graph["controls"], 36)
        plan, _, _ = local_plan(self.plan, self.hypothesis, request, self.graph["controls"])
        probes = variants(plan, request, self.nodes, self.doc, self.graph)
        self.assertEqual(probes["face-held"]["frames"][0], [0, .2, 0])
        self.assertEqual(probes["physics-off"]["mute_physics"], [2])
        self.assertNotIn("body-held", probes)
        with self.assertRaisesRegex(ValueError, "parameter ranges"):
            make_request(self.hypothesis, {"values":{"Custom unfolding":[-1,0]}},
                         self.nodes, self.graph["controls"], 36)

    def test_confirmation_cites_each_side_of_the_counterfactual(self):
        result = {"results":[{"id": 1, "status": "defect", "reason": "A painted patch crosses the edge",
                              "evidence": [{"variant":"original", "frame": 2, "observation":"A patch is visible"}]}]}
        batch = {1: (self.hypothesis, {"variants":["original","hidden-1"], "frames": 8})}
        with self.assertRaisesRegex(ValueError, "comparison variant"):
            validate_results(result, batch, self.nodes, self.graph["controls"], 36)
        result["results"][0]["evidence"].append(
            {"variant":"hidden-1", "frame":2, "observation":"The patch disappears with this layer"})
        self.assertEqual(validate_results(result, batch, self.nodes, self.graph["controls"], 36)[0]["status"],
                         "defect")

    def test_temporal_outliers_follow_the_local_model_and_ignore_camera_cuts(self):
        for frame in range(36):
            image = Image.new("RGB",(96,96), "black" if frame < 18 else "white")
            if frame == 8:
                ImageDraw.Draw(image).rectangle((16,16,24,24), fill="white")
            image.save(self.path/f"{frame}.png")
        plan = {**self.plan, "frames": [[int(f>=18)] for f in range(36)]}
        motion_candidates(self.path, plan, self.path)
        ranked = json.loads((self.path/"outlier-candidates.json").read_text())
        self.assertEqual(ranked[0]["frame"], 8)
        self.assertNotIn(17, {r["frame"] for r in ranked})
        self.assertNotIn(18, {r["frame"] for r in ranked})


if __name__ == "__main__":
    unittest.main()
