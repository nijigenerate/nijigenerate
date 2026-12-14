"""Model-independent repair and preservation conditions extracted from five reviewed rigs."""
from dataclasses import dataclass
from comparison import walk


@dataclass(frozen=True)
class Relation:
    sources: str
    roles: tuple
    repair: str
    preserve: str


RULES = {}

# Explicit local targets are separate from transferable relationships.
CASE_NOTES = {
    "M01": "上向き対角とPitch=1までの途中で、正面から投影した奥側の台座・突起と帯の接触を見る。",
    "M03": "着物の合わせを保ち、対角で顎から襟までの首の見かけの長さと切れ目を見る。",
    "M12": "Yaw=1の顎輪郭、結び髪の結合、肩下の頭・胴への追従配分、頭の十字と時計の剛性を見る。",
    "M30": "E以下の顎は各姿勢で全自動版に合わせる。ジャケットの脇と肩紐、身頃の内側から見える袖を確認する。",
    "M43": "頭部の比率は指示された約90〜95%を目安に首との接続を合わせる。影の受け面・白地と衣服の描画順、"
           "帽体と開口の投影、固定視線での再開眼を確認する。描画負荷の目標はC++実機で16.7ms。モデル側で調整し、"
           "頂点数やマスク数だけで実機の達成を判定しない。",
}


def register(items, sources, roles, repair, preserve):
    rule = Relation(sources, tuple(roles.split()), repair, preserve)
    for item in items.split():
        RULES[item] = rule


register("neck/yaw-neck neck/chin-neck-length neck/shoulders-roll body/head-translation", "M01 M03 M30",
         "頭部 首 肩", "顔Yaw単独と体Pitch単独を分けて調べる。首の切れ端と顎下の長さを支点・追従元から直す。",
         "顔Yawでは首の根元、体Pitchでは顔の形と向きを保つ。顔Rollと体の対角で顎・肩・襟の接続を確認。")
register("body/chest-depth body/lean-range garment/collar-pattern-hem", "M03 M12 M30",
         "胴体 衣装", "衣装を外した胸のGrid・深度と基準の回転幅を照合する。着物の合わせを崩す追加変形は駆動元で直す。",
         "全自動版の前後傾幅と胸の起伏を保ち、衣装を戻した姿勢でも模様と襟が潰れない。")
register("contour/cheek-above-E contour/jaw-below-E", "M30 M12", "頬輪郭 顎",
         "補正が必要な頬で全自動版の急な屈曲点Eを特定し、その点を通る上側の輪郭だけを滑らかにする。",
         "E以下から顎先の輪郭を同じ姿勢の全自動版に合わせる。髪や別の描画を重ねて隠さない。")
register("eyelid/closed-outline-lashes eyelid/shadow-occlusion", "M01 M30",
         "まぶた 虹彩", "目頭と目尻を含め閉じ線を作り、まつ毛を閉じ線の下に向け、虹彩と瞳の影を開口で遮蔽する。",
         "閉じ線の太さを保つ。半閉じ、完全な閉じ目、開き始めに鉤形や瞳の影が復活しない。")
register("eye-motion/reopening-moisture eye-motion/local-reflection eye-motion/lash-lag", "M01 M03 M12 M30 M43",
         "開閉駆動 眼部描画", "左右別に開閉→水平駆動の物理→反射・まつ毛までを追い、途切れた段を直す。",
         "固定視線で再開眼後の虹彩本体は静止し、局所反射と毛先だけに減衰する余韻がある。")
register("mouth/closed-line mouth/interior-clipping mouth/oblique-closure", "M30 M12",
         "唇輪郭 開口", "閉口は唇の輪郭を描き替え、口内と舌・歯を開口にクリップする。",
         "斜めの半開き・閉じ口でも線が消えず、口内が漏れず、口全体を縦に潰さない。")
register("contour/nose-shadow eyelid/iris-placement", "M01 M12",
         "顔面 対象部品", "顔面から対象までの親・Grid・変形をたどり、顔から浮く部品と後頭部の形を修正する。",
         "上下対角・切り返しでも眼鼻口が同じ顔面に乗り、結び髪に引かれて頭蓋が突き出さない。")
register("contour/back-of-head", "M01 M12", "後頭部 顔面",
         "頭蓋の後縁、髪の厚み、装具の縁を区別し、横顔と上向き対角で頭の奥行きを合わせる。",
         "顔の向きが変わっても後頭部は突き出さず、元の頭蓋の丸みを保つ。")
register("ear/front-back-depth ear/weld-and-reversal", "M01 M30", "耳前面 耳背面",
         "同じ片耳の前面を前、背面を後ろに張り出させ、共通の縁から離れた位置で厚みを作る。",
         "耳先から付け根まで前後面の継ぎ目が途中姿勢と物理の切り返しでも開かない。")
register("hair/root-and-lower-length hair/ties-and-shadows hair/side-occlusion", "M12 M30 M43",
         "毛束 追従先", "根元・結び目・肩より下で頭と胴への追従を配分し、同じ束の表裏と影を対応付ける。",
         "毛先にも頭への追従を少し残す。表裏や影が離れず、横髪が途中で顔の手前に飛ばない。")
register("accessory/hair-attachments accessory/rigid-swing", "M01 M12 M43",
         "装着物 支点", "縫い付けた飾り、硬い十字・時計・ペンダント、柔らかい紐を識別し、支点と揺れ方を分ける。",
         "根元を接続したまま、剛体の絵が折れず、紐は長さに応じて遅れて収まる。")
register("dynamics/material-response dynamics/settling", "M01 M12 M43", "揺れる部品 取付元",
         "実際に揺れる耳・髪・布・装飾の材質と長さを特定し、取付元と独立する運動を選ぶ。",
         "切り返しから停止後まで接点が離れず、固い部位は折れず、毛先や紐は遅れて収まる。")
register("accessory/near-far-3d-mount", "M01 M43", "装具 頭部",
         "正面で頭部上の取付点・向き・奥行きを定め、同じ立体から中間Pitch・上向き対角にも投影する。",
         "奥側の台座と突起がずれず、帽体の厚みと開口が頭を包む。疑義のある角度は投影と重ねる。")
register("garment/hood-depth-and-seam garment/side-and-straps garment/sleeve-waist-leg-mask", "M30 M43",
         "衣装 接合先", "親と回転を先に直す。前傾はフードを胴に沿わせ、後傾の変化は小さくする。残る貫通は受け面でマスクする。",
         "肩紐は肩に届き、フード背面は身頃の後ろ、身頃は袖の前。脇・腰・スカート・脚が横から漏れない。")
register("garment/multiply-shadow", "M01 M43", "影 受け面",
         "影を対応する肌・布・髪にクリップし、方向性のある影は入射方向に応じて乗算の濃度を変える。",
         "影を消さず、暗部に白い地や隠れる輪郭が出ない。顔・体・手足でそれぞれ受け面を確認。")
register("dynamics/reversal-and-welds", "M12 M30 M43",
         "可動部 接合先", "腰と脚、手と指、衣服の前後側面を組み合わせ姿勢で追い、対応する接合と相互Weldを保つ。",
         "手指の立体的な位置差を出しても付け根は離れず、方向を反転しても隙間や貫通を生じない。")
register("body/hip-leg", "M12 M30", "腰 脚",
         "腰から脚への継承と接合を確認し、衣装を外した状態でも前後傾・横回転を連動させる。",
         "体の可動域と腰の厚みを保ち、脚の付け根に隙間ができない。")
register("body/hand-fingers", "M30 M43", "掌 指",
         "掌に指の付け根を接続し、体の回転では指先と掌に奥行きに応じた位置差を出す。",
         "個別に動く指は付け根が滑らず、指先も描画される。")


def instructions(keys):
    groups = {}
    for key in keys:
        if key in RULES:
            groups.setdefault(RULES[key], []).append(key)
    return "\n".join(f"{', '.join(items)} [{rule.sources}] 役割 {' / '.join(rule.roles)}。"
                     f"{rule.repair} 保持条件 {rule.preserve}" for rule, items in groups.items())


def shadow_relation(shadow_id, receiver_id, nodes, evidence):
    if not isinstance(nodes, dict) or shadow_id == receiver_id:
        return None
    parents = {c["uuid"]: n["uuid"] for n in nodes.values() for c in n.get("children", [])}
    def lineage(i):
        while i in nodes:
            yield i
            i = parents.get(i)
    branch = [nodes[i] for i in lineage(shadow_id)]
    if any(not n.get("enabled", True) for n in branch):
        return f"影 {shadow_id} の描画が親階層で無効。"
    stack = [branch[0], *(n for n in branch[1:] if n.get("type") in ("Composite","DynamicComposite"))]
    if not any(n.get("blend_mode") == "Multiply" for n in stack):
        return f"独立した影 {shadow_id} とその合成先に乗算が設定されていない。"
    masks = {m["source"] for n in stack for m in n.get("masks", []) if m["mode"]=="Mask"}
    proxy = evidence.get("mask_part")
    has_proxy = type(proxy) is int and proxy in nodes and proxy in masks
    if masks and not has_proxy and not (masks & set(lineage(receiver_id))):
        return f"影 {shadow_id} のマスク先 {sorted(masks)} と受け面 {receiver_id} の関係を示す。"
    return None


def assess_relations(rows, poses, nodes, functional=None, incomplete=None):
    """Use the already rendered motion, including an intermediate frame for each relationship."""
    issues = {}
    measured = functional or {}
    iris_ids = {int(i) for i in measured.get("fixed_gaze", {})}
    motors = {i for ids in measured.get("drivers", {}).values() for i in ids}
    for key, row in rows.items():
        if key not in RULES:
            continue
        mounted = measured.get("solid_attachment", {})
        if key == "accessory/near-far-3d-mount":
            if row["status"] == "absent" and mounted.get("anchors"):
                issues[key] = "頭上装具には実測した取付点がある。頭部との位置関係を確認する。"
            if row["status"] == "improved" and (not mounted.get("anchors") or mounted.get("issues")):
                issues[key] = "正面の頭部に固定した装具の台座と外面を solid-attachment.json に記録し、対角・途中姿勢で投影する。"
        if row["status"] == "absent":
            continue
        rule = RULES[key]
        evidence = row.get("relation", {})
        roles = evidence.get("roles", {}) if isinstance(evidence, dict) else {}
        lo, hi = sorted(poses[key])
        expected = {}
        motor_pairs = set()
        if key.startswith("eye-motion/"):
            groups = {"local-reflection":("reflection",), "lash-lag":("lash",),
                      "reopening-moisture":("reflection","lash")}[key.split("/")[1]]
            artwork = {i for group in groups for eye in measured.get("blink_layers", {}).get(group, {}).values()
                       for i in eye["parts"]}
            expected.update({"開閉駆動":motors, "眼部描画":artwork})
            motor_pairs = {(driver,part) for side,drivers in measured.get("drivers",{}).items()
                           for driver in drivers for group in groups
                           for part in measured.get("blink_layers",{}).get(group,{}).get(side,{}).get("parts",[])}
        if key.startswith("mouth/"):
            expected["唇輪郭"] = set(measured.get("lip_parts", []))
        if "虹彩" in rule.roles:
            expected["虹彩"] = iris_ids
        invalid = True
        if (not isinstance(roles, dict) or set(roles) != set(rule.roles)
                or any(type(i) is not int or i not in nodes or i not in row.get("parts", [])
                       for i in roles.values())):
            issues[key] = f"役割 {' / '.join(rule.roles)} の実部品を特定して接続を確認する。{rule.repair}"
        elif any(ids and roles[role] not in ids for role,ids in expected.items()):
            issues[key] = "映像で挙げた役割と実際の駆動・描画部品が一致しない。" + str(
                {role: sorted(ids) for role,ids in expected.items() if ids and roles[role] not in ids})
        elif motor_pairs and (roles["開閉駆動"], roles["眼部描画"]) not in motor_pairs:
            issues[key] = "左右の目の接続が一致しない。同じ目の物理入力と出力先を対応付ける。"
        elif len(set(roles.values())) < len(roles) and not (
                isinstance(evidence.get("integrated"), str) and evidence["integrated"].strip()):
            issues[key] = "同じ部品を挙げた役割について、メッシュ上で別々に追跡した接点・輪郭を示す。"
        elif (type(evidence.get("frame")) is not int or not lo < evidence["frame"] < hi
              or not isinstance(evidence.get("observation"), str) or not evidence["observation"].strip()
              or evidence.get("preservation") not in ("sound","defect","unclear")):
            issues[key] = f"途中姿勢で保持条件を確認する。{rule.preserve} {evidence.get('observation', '')}"
        else:
            invalid = False
            if evidence["preservation"] != "sound":
                issues[key] = f"{evidence['frame']}フレームでの観察 {evidence['observation']}。保持条件 {rule.preserve}"
            elif key == "garment/multiply-shadow":
                problem = shadow_relation(roles["影"], roles["受け面"], nodes, evidence)
                if problem:
                    issues[key] = problem
        if invalid and incomplete is not None:
            incomplete[key] = issues[key]
    return issues


def repair_context(doc, issues, rows):
    """Resolve cited roles against the file being edited, including after a rollback."""
    nodes = {n["uuid"]: n for n in walk(doc["nodes"])}
    parents = {c["uuid"]: n["uuid"] for n in nodes.values() for c in n.get("children", [])}
    selected = {}
    for key in issues:
        if key not in RULES:
            continue
        row = rows.get(key, {})
        ids = set(row.get("parts", []))
        if key.startswith("eye-motion/"):
            for p in doc.get("param", []):
                if p["name"] in ("Eye::L::Blink", "Eye::R::Blink"):
                    ids.update(b["node"] for b in p["bindings"] if b["node"] in nodes)
        selected[key] = sorted(ids & nodes.keys())
    target_ids = set().union(*selected.values())
    bindings = {i: [] for i in target_ids}
    for p in doc.get("param", []):
        for b in p["bindings"]:
            if b["node"] in bindings:
                bindings[b["node"]].append([p["name"], b["param_name"]])
    return {"items": selected, "nodes": {i: {"name": nodes[i]["name"], "parent": parents.get(i),
            "masks": nodes[i].get("masks", []), "welds": [w["targetUUID"] for w in nodes[i].get("weldedLinks", [])],
            "bindings": bindings[i]} for i in sorted(target_ids)}}
