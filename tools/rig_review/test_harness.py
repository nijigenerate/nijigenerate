import argparse
from pathlib import Path
import tempfile
import subprocess
import sys
import time
from PIL import Image
import unittest
from unittest.mock import patch

import harness
from relations import RULES
from comparison import PARAMETERS, pose_trace, timeline


class ReviewSessionTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.run = self.root / "session"
        self.target = self.root / "production.inx"
        header = b'{"nodes":{"uuid":1,"name":"fixture"},"param":[]}'
        content = b"TRNSRTS\0" + len(header).to_bytes(4, "big") + header
        self.target.write_bytes(content + b"production")
        (self.root / "auto.inx").write_bytes(content + b"automatic")
        config = self.root / "inputs.json"
        harness.write(config, [{"id": "M01", "autorig": "auto.inx", "production": "production.inx"}])
        harness.initialize(argparse.Namespace(session=self.run, inputs=config, autorig_dir=None,
                                              production_dir=None, models=None))
        self.loc = self.run / "M01"
        self.state = harness.project(self.run)["models"]["M01"]
        self.work = self.loc / "working.inx"

    def capture_fixture(self):
        capture = self.loc / "captures" / harness.uuid.uuid4().hex
        capture.mkdir(parents=True)
        video = capture / "comparison.mp4"
        video.write_bytes(b"fixture")
        record = dict(reference=self.state["autorig"], working=harness.digest(self.work),
                      video=str(video.relative_to(self.loc)), sha256=harness.digest(video))
        harness.write(capture / "record.json", record)
        harness.write(self.loc / "latest.json", record)
        checks = {key: {"status": "pass", "evidence": "fixture"} for key in harness.criteria(self.run)}
        checks["ear"]["status"] = "improved"
        harness.write(self.loc / "review.json", dict(capture=capture.name, decision="accept", checks=checks))
        return video

    def publish(self):
        harness.publish(self.run, self.loc, self.state)

    def test_rejects_stale_inputs_retake_and_external_update(self):
        self.work.write_bytes(self.work.read_bytes() + b"-edit")
        original = self.target.read_bytes()
        video = self.capture_fixture()
        video.write_bytes(b"different")
        with self.assertRaisesRegex(ValueError, "no longer matches"):
            self.publish()
        self.capture_fixture()
        self.work.write_bytes(self.work.read_bytes() + b"2")
        with self.assertRaisesRegex(ValueError, "no longer matches"):
            self.publish()
        self.capture_fixture()
        path = self.loc / "review.json"
        review = harness.read(path)
        review["checks"]["neck"]["status"] = "retake"
        harness.write(path, review)
        with self.assertRaisesRegex(ValueError, "Unresolved"):
            self.publish()
        self.assertEqual(self.target.read_bytes(), original)
        self.capture_fixture()
        self.target.write_bytes(original + b"external")
        with self.assertRaisesRegex(ValueError, "Production changed"):
            self.publish()
        self.assertEqual(self.target.read_bytes(), original + b"external")

    def test_old_free_text_pass_is_rejected(self):
        self.capture_fixture()
        with self.assertRaisesRegex(ValueError, "Missing independent"):
            self.publish()

    def test_edit_failure_discards_partial_transaction(self):
        recipe = self.root / "recipe.json"
        harness.write(recipe, [dict(tool="NodeCommand_SetNodeName", arguments={})] * 2)
        opened = []
        def call(tool, args):
            if tool == "FileCommand_OpenFile":
                opened.append(Path(args["file"]))
            elif opened[0].read_bytes() == b"partial":
                raise ValueError("failed command")
            else:
                opened[0].write_bytes(b"partial")
        old = self.work.read_bytes()
        with patch.object(harness, "njc_call", call), self.assertRaisesRegex(ValueError, "failed command"):
            harness.edit(self.loc, recipe)
        self.assertEqual(opened[-1], self.work)
        self.assertEqual(self.work.read_bytes(), old)
        self.assertEqual(self.target.read_bytes(), old)

    def test_run_only_uses_the_time_limit_from_this_invocation(self):
        old_budget = {"started": time.time() - 1900, "expires": time.time() - 100}
        harness.write(self.loc / "budget.json", old_budget)
        for minutes in (None, 45):
            with self.subTest(minutes=minutes):
                argv = ["harness.py", "run", str(self.run), "--model", "M01"]
                if minutes is not None:
                    argv.extend(["--minutes", str(minutes)])
                with patch.object(sys, "argv", [*argv, "--agent", "unused"]), \
                     patch.object(subprocess, "Popen") as proc, \
                     patch.object(harness.os, "killpg"), patch.object(harness, "report"), \
                     patch.object(time, "monotonic", return_value=100):
                    proc.return_value.wait.return_value = 0
                    harness.main()
                cmd = proc.call_args.args[0]
                timeout = proc.return_value.wait.call_args_list[0].kwargs["timeout"]
                if minutes is None:
                    self.assertNotIn("--deadline", cmd)
                    self.assertIsNone(timeout)
                else:
                    self.assertEqual(float(cmd[cmd.index("--deadline") + 1]), 2800)
                    self.assertEqual(timeout, 2700)
        self.assertEqual(harness.read(self.loc / "budget.json"), old_budget)

    def test_worker_times_out_and_kills_children(self):
        args = argparse.Namespace(session=self.run, minutes=.002, reviewer=None, agent=["unused"])
        with patch.object(harness, "HERE", self.root):
            (self.root / "harness.py").write_text("import time; time.sleep(60)")
            with self.assertRaises(harness.DeadlineExpired):
                harness.supervise(args, self.loc)
        self.assertFalse((self.loc / "published.json").exists())
        self.assertFalse((self.loc / "budget.json").exists())

    def test_diagnose_only_can_run_with_a_reviewer_and_without_an_editor(self):
        argv = ["harness.py", "run", str(self.run), "--model", "M01", "--diagnose-only", "--reviewer", "test"]
        before = self.target.read_bytes()
        with patch.object(sys, "argv", argv), patch.object(subprocess, "Popen") as proc, \
             patch.object(harness.os, "killpg"):
            proc.return_value.wait.return_value = 0
            harness.main()
        self.assertIn("--diagnose-only", proc.call_args.args[0])
        self.assertNotIn("--agent", proc.call_args.args[0])
        self.assertEqual(self.target.read_bytes(), before)

    def test_diagnose_only_uses_only_the_registered_autorig_and_saves_it_separately(self):
        args = argparse.Namespace(session=self.run, agent=None, reviewer="reviewer")
        source = self.loc/"autorig.inx"
        scratch = self.root/"scratch"
        scratch.mkdir()
        result = {"capture": "diagnostic-capture", "checks": {}, "findings": []}

        def run_measurements(model, renderer, output, **kwargs):
            self.assertEqual(model, source)
            harness.write(output/"functional.json", {"issues": {}})
            return {"issues": {}}

        def capture(loc, state, right, *_args, single=False):
            self.assertEqual((state, right, single), ({"initial": self.state["autorig"]}, source, True))
            path = loc/"captures"/result["capture"]
            path.mkdir(parents=True)
            harness.write(path/"right-capture.json", {"cameras": [[0,0,1]]*3})
            return path, scratch, {}

        # A different production version must not be consulted for diagnosis.
        with patch.object(harness, "capture_pair", side_effect=capture), \
             patch.object(harness, "functional_checks", side_effect=run_measurements), \
             patch.object(harness, "structural_motion_checks", return_value={}), \
             patch.object(harness, "executable", return_value="fake"), \
             patch.object(harness, "diagnose_model", return_value=result), \
             patch.object(harness, "publish") as publish:
            harness.run_loop(args, self.loc, {"autorig": self.state["autorig"]}, scratch, diagnose_only=True)
        found = harness.read(self.loc/"autorig-diagnosis.json")
        self.assertEqual(found["method"], harness.DIAGNOSIS_VERSION)
        self.assertEqual(found["source"], self.state["autorig"])
        self.assertFalse((self.loc/"diagnosis.json").exists())
        publish.assert_not_called()

    def test_retake_edit_full_review_and_publish(self):
        args = argparse.Namespace(session=self.run, agent=["editor"], reviewer="reviewer")
        harness.write(self.loc / "budget.json", {"started": 0, "expires": 1})
        harness.write(self.loc / "timeout.json", {"ended": 1})
        scratch = self.root / "scratch"
        scratch.mkdir()
        captures, phases = [], []
        def capture(loc, state, right, tmp, fps, size, cameras=None, *, single=False):
            captures.append((right.name, fps))
            video = self.capture_fixture()
            path = video.parent
            record = harness.read(path / "record.json")
            record["working"] = harness.digest(right)
            if single:
                record["reference"] = state["initial"]
            harness.write(path / "record.json", record)
            harness.write(path / "geometry.json", {"issues": {}})
            harness.write(path / "right-capture.json", {"cameras": [[0,0,1]]*3, "frames": [[0]]*(18*fps),
                                                       "parameters": [], "fps": fps, "size": size})
            frames = tmp / path.name / "right"
            frames.mkdir(parents=True)
            color = 210 if right == self.work else 110
            # Tiny frames suffice for the synthetic evidence; all cited crops include the center.
            required_frames = {j*fps+k for bounds in harness.WINDOWS.values() for j in [bounds[0]] for k in (0,1)}
            required_frames.update(f for frames in harness.coverage_poses(fps).values() for f in frames)
            required_frames.update(sum(frames)//2 for frames in harness.coverage_poses(fps).values())
            for i in range(0,18*fps):
                if i in required_frames:
                    Image.new("RGB",(size,size),(color,0,0)).save(frames/f"{i}.png")
            if single:
                self.assertEqual(right.name, "initial.inx")
            else:
                (frames.parent/"left").symlink_to(frames, target_is_directory=True)
            return path, frames, record
        def respond(cmd, prompt, loc):
            import re
            self.assertNotIn("残り ", prompt)
            capture_id = re.search(r"撮影ID ([a-f0-9]+)", prompt)[1]
            phase = re.search(r"審査段階 (\w+)", prompt)[1]
            phases.append(phase)
            if phase == "diagnose":
                self.assertNotIn("全自動版（左）", prompt)
                self.assertNotIn("チェックリスト", prompt)
                return {"capture": capture_id, "coverage": dict.fromkeys(harness.VIEWS, "Actual footage"),
                        "observations": [dict(view="anatomy", item="mouth/closed-line", parts=[1], frame=75,
                            roi=[.4,.4,.1,.1], expected="The contour stays attached",
                            observed="The lips detach at the contact", basis="Joined edge in the drawing",
                            observable="Track the distance between the marked vertices")]}
            if phase == "investigate":
                return {"capture":capture_id, "results":[dict(id=1, status="defect", reason="Visible gap",
                    evidence=[dict(variant="original", frame=1, observation="A gap opens")])]}
            fps = 30 if phase == "final" else 18
            rows = {}
            prescribed=harness.coverage_poses(fps)
            for key, (start, end) in harness.WINDOWS.items():
                status = "sound" if phase == "diagnose" else "preserved"
                if key == "mouth/closed-line":
                    status = "sound" if phase == "diagnose" else "improved"
                    if phase == "final" and phases.count("final") == 1:
                        status = "retake"
                rows[key] = dict(status=status, before="line break", after="observed contour", parts=[1],
                                 poses=[dict(frame=f,result="sound",autorig="observed",candidate="observed") for f in prescribed[key]],
                                 frames=[start*fps,start*fps+1], roi=[.4,.4,.1,.1])
                if key in RULES:
                    rows[key]["relation"] = dict(roles={r:1 for r in RULES[key].roles},
                        frame=sum(prescribed[key])//2, observation="Tracked seam", integrated="Two marked vertices",
                        preservation="sound")
            structure = harness.read(loc / "captures" / capture_id / "rig-structure.json")
            self.assertEqual("autorig" in structure, phase == "final")
            relationships = [
                dict(view=view, item="mouth/closed-line", status="sound", parts=[1], frame=75,
                     roi=[.4, .4, .1, .1], expected="The contour stays attached",
                     observed="The contact stays closed", basis="Both drawn areas have one joined edge")
                for view in harness.VIEWS
            ]
            regressions = harness.read(loc / "captures" / capture_id / "regression-cases.json")
            return {"capture":capture_id, "checks":rows, "model_relationships":relationships,
                    "regression_review": {
                        k: dict(item=c["item"], status="sound", part="lips", autorig="attached",
                                candidate="attached", reason="The contact stays closed")
                        for k, c in regressions.items()
                    },
                    "blink_trials":{"1":{"side":"B","observation":"Lower iris brightens"}}}
        def editor(cmd, **kwargs):
            self.assertIn("mouth/closed-line", kwargs["input"])
            self.assertNotIn("残り ", kwargs["input"])
            self.work.write_bytes(self.work.read_bytes()+b"E")
        def functional(model, renderer, output, **kwargs):
            output.mkdir(parents=True, exist_ok=True)
            metrics = {"issues": {}}
            harness.write(output / "functional.json", metrics)
            return metrics
        def revisit_cases(auto, initial, candidate, fps, size, output, *, revisit):
            cases = {}
            for i, finding in enumerate(revisit):
                image = f"revisit-{i}.png"
                Image.new("RGB", (16, 16)).save(output / image)
                cases[image] = dict(kind="revisit", center=round(finding["seconds"] * fps),
                                    normalized_box=finding["box"], item=finding["item"], image=image)
            return cases
        with patch.object(harness, "capture_pair", side_effect=capture), \
             patch.object(harness, "review", side_effect=respond), \
             patch.object(harness, "render_probe", return_value={"frames": 3, "variants": ["original"],
                                                                "directory": "close-up"}), \
             patch.object(harness, "executable", return_value="fake"), \
             patch.object(harness, "inspect_capture_start", return_value={"issues": {}}), \
             patch.object(harness, "propose_repair", return_value=False), \
             patch.object(harness, "structural_motion_checks", return_value={}), \
             patch.object(harness, "regression_cases", side_effect=revisit_cases), \
             patch.object(harness, "blind_playback", return_value={"1":"B"}), \
             patch.object(harness, "functional_checks", side_effect=functional), \
             patch.object(subprocess, "run", side_effect=editor):
            harness.run_loop(args, self.loc, self.state, scratch)
        self.assertEqual(phases, ["diagnose","investigate","final","final"])
        self.assertEqual(captures.count(("initial.inx",18)), 1)
        self.assertEqual(captures.count(("initial.inx",30)), 1)
        self.assertEqual(harness.read(self.loc/"published.json")["verified"], harness.VERIFICATION_VERSION)
        self.assertFalse((self.loc / "timeout.json").exists())
        # The first candidate regressed and was discarded before the next edit.
        self.assertEqual(self.target.read_bytes(), (self.loc/"initial.inx").read_bytes()+b"E")
        proof = harness.read(self.loc/"verification.json")
        diagnosis = harness.read(self.loc / "diagnosis.json")
        self.assertEqual(diagnosis["findings"][0]["seconds"], 75 / 18)
        self.assertEqual(diagnosis["findings"][0]["parts"], [1])
        self.assertTrue((self.loc / proof["record"]["video"]).with_name("citations").is_dir())

    def test_independent_structure_review_rejects_a_relationship_without_pixel_diffs(self):
        from structure_review import VIEWS, inspect_model_relationships, structure_graph
        doc = {"nodes": {"uuid": 1, "children": [{"uuid": 2, "type": "Part", "masks": [{"source": 3}]}]},
               "param": [{"uuid": 10, "name": "Body::Yaw-Pitch",
                          "bindings": [{"node": 2, "param_name": "deform"}]}]}
        graph = structure_graph(doc)
        self.assertEqual(graph["nodes"][2]["parent"], 1)
        self.assertEqual(graph["nodes"][2]["bindings"], [(10, "deform")])
        self.assertEqual(graph["nodes"][2]["masks"], [{"source": 3}])
        item = "eyelid/iris-placement"
        rows = [dict(view=view, item=item, status="sound", parts=[1, 2], frame=291,
                     roi=[.4, .4, .1, .1], expected="Tracks the eye socket",
                     observed="Eye separates", basis="The cutout is driven by the torso") for view in VIEWS]
        with self.assertRaisesRegex(ValueError, "missing model relationships"):
            inspect_model_relationships(rows[:-1], graph["nodes"], 30)
        rows[2]["status"] = "defect"
        issues, findings = inspect_model_relationships(rows, graph["nodes"], 30)
        self.assertIn(item, issues)
        self.assertEqual(findings[0]["seconds"], 291 / 30)

    def test_invisible_iris_revealing_white_does_not_pass(self):
        import common_checks
        from PIL import ImageDraw
        size = 128
        model = {"param": [], "nodes": {"uuid": 1, "type": "Node"}}
        plan = dict(size=size, fps=30, frames=[[0], [0]], cameras=[[64, 64, 1]])
        eyes = [(40, 52), (87, 52)]
        def draw(directory, mode):
            directory.mkdir(exist_ok=True)
            im = Image.new("RGB", (size, size), "peachpuff")
            art = ImageDraw.Draw(im)
            if mode != "mouth":
                art.line((58, 88, 72, 88), fill="red", width=2)
            if mode == "eyes":
                for x, y in eyes:
                    art.rectangle((x-7,y-6,x+7,y+6), fill="white")
            elif mode != "orbit":
                x, y = eyes[0]
                art.rectangle((x-7,y-6,x+7,y+6), fill="blue")
            for i in range(2):
                im.save(directory/f"{i}.png")
        images = self.root/"actual"
        draw(images, "on")
        def render(renderer, source, capture, output):
            draw(output, output.name)
        with patch.object(common_checks, "model_header", return_value=model), \
             patch.object(common_checks, "invoke", side_effect=render):
            result = common_checks.inspect_capture_start(self.work, "fake", plan, images, self.root, eyes)
        self.assertEqual(set(result["issues"]), {"eyelid/iris-placement"})
        self.assertGreater(result["samples"]["L"][0]["visible_iris_pixels"], 0)
        self.assertEqual(result["samples"]["R"][0]["visible_iris_pixels"], 0)
        self.assertGreater(result["samples"]["R"][0]["pixels"], 0)

    def test_dispatch_stages_measured_repair_without_touching_production(self):
        import shutil
        target_before=self.target.read_bytes()
        def generate(src,dst,report):
            self.assertEqual(report["status"],"retake")
            dst.write_bytes(src.read_bytes()+b"-constraint")
            return True
        opened=[]
        def native(tool,args):
            if tool=="FileCommand_OpenFile":
                opened.append(Path(args["file"]))
            else:
                self.assertEqual(tool,"FileCommand_SaveFile")
                shutil.copy2(opened[-1],args["file"])
        findings={"mouth/interior-clipping":"mouth drifts on the return turn"}
        measurement={"face_attachment":{"status":"retake","issues":findings}}
        attempted=set()
        with patch("repair_face.propose_face",side_effect=generate) as builder, patch.object(harness,"njc_call",side_effect=native):
            self.assertTrue(harness.propose_repair(self.loc,findings,measurement,attempted))
            self.assertFalse(harness.propose_repair(self.loc,findings,measurement,attempted))
            builder.assert_called_once()
        self.assertEqual(self.target.read_bytes(),target_before)
        self.assertEqual(self.work.read_bytes(),target_before+b"-constraint")

    def test_preserved_requires_two_prescribed_poses(self):
        from visual_review import inspect_coverage
        poses={"ear/front-back-depth":[12,18]}
        row=dict(status="preserved",parts=[5],poses=[
            dict(frame=12,result="sound",autorig="front joined",candidate="front joined"),
            dict(frame=18,result="defect",autorig="root joined",candidate="back root separates")])
        self.assertIn("ear/front-back-depth",inspect_coverage({"ear/front-back-depth":row},poses,{5}))
        row["poses"].pop()
        with self.assertRaisesRegex(ValueError,"both prescribed"):
            inspect_coverage({"ear/front-back-depth":row},poses,{5})

    def test_whole_iris_motion_cannot_impersonate_reflections(self):
        from blink_checks import signed_difference, visible_signal, check_blind_answer
        grey=Image.new("RGB",(40,32),"grey")
        white=Image.new("RGB",grey.size,"white")
        rest=signed_difference(grey,grey,grey,grey)
        identical_shift=signed_difference(white,grey,white,grey)
        self.assertEqual(visible_signal(identical_shift,rest,40)["pixels"],0)
        answers={str(i):dict(side="A",observation="edge follows") for i in range(1,5)}
        expected={str(i):"A" for i in range(1,5)}
        answers["3"]["side"]="unclear"
        self.assertIn("eye-motion/lash-lag",check_blind_answer(expected,answers))

    def test_changed_tile_outside_claimed_area_requires_review(self):
        from regression_review import regression_cases, check_regressions
        auto, initial, candidate = (self.root/d for d in ("auto-f","initial-f","candidate-f"))
        for d in (auto,initial,candidate):d.mkdir()
        for i in range(18):
            im=Image.new("RGB",(64,64),"gray")
            im.save(auto/f"{i}.png")
            im.save(initial/f"{i}.png")
            if 6<=i<12:im.paste("red",(32,16,48,32))
            im.save(candidate/f"{i}.png")
        cases=regression_cases(auto,initial,candidate,1,64,self.root)
        self.assertTrue(cases)
        with self.assertRaisesRegex(ValueError,"every supplied"):
            check_regressions(cases,{})
        review={k:dict(item="hair/side-occlusion",status="retake",part="rear hair",autorig="smooth",
                       candidate="corner",reason="new corner") for k in cases}
        self.assertIn("hair/side-occlusion", check_regressions(cases, review))

    def test_comparison_keeps_local_and_previous_findings_after_other_edits(self):
        from regression_review import check_regressions, detected_findings, regression_cases
        dirs = [self.root / name for name in ("automatic", "intake", "changed")]
        for folder in dirs:
            folder.mkdir()
        for frame in range(18):
            for folder in dirs:
                image = Image.new("RGB", (192, 192), "gray")
                if folder != dirs[0] and 6 <= frame < 12:
                    image.paste("red", (8, 8, 90, 120))
                    if frame == 9:
                        image.paste("black", (166, 156, 167, 170))
                if folder == dirs[2] and 6 <= frame < 12:
                    image.paste("blue", (20, 110, 160, 135))
                image.save(folder / f"{frame}.png")
        auto, intake, changed = dirs
        diagnosis = regression_cases(auto, intake, intake, 1, 192, self.root)
        case = next(k for k, v in diagnosis.items() if v["kind"] == "detail" and v["center"] == 9
                    and v["normalized_box"][0] > .7)
        answers = {k: dict(item="eyelid/iris-placement", status="sound", part="iris", autorig="whole",
                           candidate="whole", reason="edge matches") for k in diagnosis}
        answers[case].update(status="retake", candidate="edge detached", reason="detached during head turn")
        findings = detected_findings({}, diagnosis, answers, 1)
        self.assertEqual(len(findings), 1)
        repeat = regression_cases(auto, intake, changed, 1, 192, self.root, revisit=findings)
        key = next(k for k, v in repeat.items() if v["kind"] == "revisit")
        self.assertEqual(repeat[key]["center"], 9)
        verdicts = {k: dict(answers[case], status="sound") for k in repeat}
        verdicts[key] = answers[case]
        self.assertIn("eyelid/iris-placement", check_regressions(repeat, verdicts))
        verdicts[key] = dict(answers[case], status="intentional")
        with self.assertRaisesRegex(ValueError, "original defect"):
            check_regressions(repeat, verdicts)

    def test_defect_can_be_cited_at_a_single_frame_outside_suggested_window(self):
        from visual_review import inspect_rows
        rows = {k: dict(status="sound", frames=[start * 30, start * 30 + 1],
                        roi=[0, 0, .2, .2], before="baseline", after="observed")
                for k, (start, _) in harness.WINDOWS.items()}
        item = "eyelid/iris-placement"
        rows[item].update(status="defect", frames=[322, 322], after="Far iris detaches during the turn")
        self.assertEqual(inspect_rows({"capture": "x", "checks": rows}, "x", 30, 640), {item: rows[item]["after"]})

    def test_wrong_region_and_unresolved_initial_defect_fail(self):
        from visual_review import inspect_rows
        a, b = self.root/"old", self.root/"new"
        a.mkdir()
        b.mkdir()
        for frame in (0,1):
            im = Image.new("RGB",(40,40))
            im.save(a/f"{frame}.png")
            im.paste((255,255,255),(30,30,39,39))
            im.save(b/f"{frame}.png")
        rows = {k: dict(status="preserved", frames=[start*18, start*18+1],
                        roi=[0,0,.2,.2], before="source", after="result")
                for k,(start,end) in harness.WINDOWS.items()}
        diagnosis = {k: {**r, "status":"sound"} for k,r in rows.items()}
        rows["eye-motion/lash-lag"]["status"] = "improved"
        diagnosis["mouth/closed-line"]["status"] = "defect"
        issues = inspect_rows({"capture":"x","checks":rows},"x",18,40,a,b,diagnosis)
        self.assertEqual(set(issues), {"eye-motion/lash-lag","mouth/closed-line"})
        del rows["neck/yaw-neck"]
        with self.assertRaisesRegex(ValueError,"Incomplete"):
            inspect_rows({"capture":"x","checks":rows},"x",18,40,a,b,diagnosis)


class PlaybackTest(unittest.TestCase):
    def test_standard_camera_and_motion_coverage(self):
        frames = timeline(30)
        self.assertEqual(len(frames), 540)
        self.assertEqual([frames[i][0] for i in (0, 180, 360)], [0, 1, 2])
        self.assertTrue(all(len(f) == 1+2*len(PARAMETERS) for f in frames))
        blink = 1 + 2*PARAMETERS.index("Eye::L::Blink")
        self.assertGreaterEqual(sum(f[blink] == 1 for f in frames[:60]), 3)
        self.assertTrue(all(f[1:3] == [0, 0] for f in frames[:60]))
        self.assertTrue(any(f[1]*f[5] < -.8 for f in frames[360:]))
        self.assertTrue(any(f[1] == 0 and abs(f[6]) > .9 for f in frames[360:]))

    def test_persistent_weld_gap_rejected(self):
        from comparison import seam_observations
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            header = "frame,seconds,pair,gap_px\n"
            (path/"left-seams.csv").write_text(header+"360,12,0,1\n361,12.03,0,1\n")
            (path/"right-seams.csv").write_text(header+"360,12,0,8\n361,12.03,0,8\n")
            result = seam_observations(path, [[1,2,3,4]], [], 640, 30)
            self.assertIn("dynamics/reversal-and-welds", result["issues"])

    def test_highlight_translation_is_not_local_optical_response(self):
        from common_checks import reshapes
        shifts = {"values": [[[[0,0],[0,0]]], [[[3,4],[3,4]]]]}
        self.assertFalse(reshapes(shifts, 0))
        shifts["values"][1][0][1] = [4,5]
        self.assertTrue(reshapes(shifts, 0))

    def test_custom_pose_retains_unspecified_controls_and_end_frame(self):
        keys = [{"seconds": 0, "values": {"Face::Roll": [1, 0]}},
                {"seconds": 1, "values": {"Body::Roll": [-1, 0]}, "camera": 2}]
        trace = pose_trace(keys, 12)
        self.assertEqual(len(trace), 13)
        self.assertEqual(trace[-1][0], 2)
        self.assertEqual(trace[6][3], 1)
        self.assertEqual(trace[6][7], -.5)
        with self.assertRaises(ValueError):
            pose_trace([{"seconds": 1}], 12)


if __name__ == "__main__":
    unittest.main()
