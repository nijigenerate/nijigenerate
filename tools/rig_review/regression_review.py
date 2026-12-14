"""Select spots to recheck after editing, using the matched comparison footage."""
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageOps

from visual_review import WINDOWS


def contrast(a, b):
    r, g, b = ImageChops.difference(a, b).split()
    return ImageChops.lighter(ImageChops.lighter(r, g), b)


def tile_scores(signal, grid, detail=False):
    # In the fine pass, count strong pixels before resampling. A narrow edge can
    # disappear if it is averaged together with the rest of a coarse tile.
    if detail:
        signal = signal.point([0] * 32 + [255] * 224)
    cells = signal.resize((grid * 8, grid * 8), Image.Resampling.BOX)
    means = cells.resize((grid, grid), Image.Resampling.BOX)
    for y in range(grid):
        for x in range(grid):
            box = (x * 8, y * 8, (x + 1) * 8, (y + 1) * 8)
            patch = cells.crop(box)
            if detail:
                coverage = means.getpixel((x, y)) / 255
                # Prefer isolated lines and small contacts in this pass. Broad changes
                # already have their own samples.
                score = patch.getextrema()[1] * (1 - coverage)
                if .001 <= coverage <= .25 and score >= 12:
                    yield score, x, y
            else:
                score = means.getpixel((x, y))
                if score >= 2:
                    yield score, x, y


def write_case(output, key, center, bbox, fps, size, sources, **details):
    chapter = center // (6 * fps)
    radius = max(1, round(.12 * fps))
    lo, hi = chapter * 6 * fps, (chapter + 1) * 6 * fps - 1
    frames = list(dict.fromkeys([max(lo, center - radius), center, min(hi, center + radius)]))
    crop = tuple(round(v * size) for v in bbox)
    crop = (*crop[:2], max(crop[0] + 1, crop[2]), max(crop[1] + 1, crop[3]))
    sheet = Image.new("RGB", (len(frames) * 192, len(sources) * 177), "#343438")
    draw = ImageDraw.Draw(sheet)
    for col, frame in enumerate(frames):
        for row, (name, folder) in enumerate(sources):
            with Image.open(folder / f"{frame}.png") as im:
                patch = ImageOps.contain(im.crop(crop).convert("RGB"), (190, 156))
            sheet.paste(patch, (col * 192, row * 177))
            draw.text((col * 192 + 3, row * 177 + 157), f"{name} {frame/fps:.2f}s")
    filename = key + ".png"
    sheet.save(output / filename)
    return {"frames": frames, "center": center, "normalized_box": bbox, "image": filename, **details}


def regression_cases(auto, initial, candidate, fps, size, output, *, revisit=()):
    auto, initial, candidate = map(Path, (auto, initial, candidate))
    unchanged = initial == candidate
    sources = [("auto", auto), ("candidate", candidate)]
    if not unchanged:
        sources.insert(1, ("initial", initial))

    fields = {}
    appearances = {}
    for frame in range(18 * fps):
        chapter = frame // (6 * fps) + 1
        images = []
        for _, folder in sources:
            with Image.open(folder / f"{frame}.png") as im:
                images.append(im.convert("RGB"))
        reference_diff = contrast(images[0], images[-1])
        signals = [("reference", reference_diff, 4, False), ("detail", reference_diff, 10, True)]
        if not unchanged:
            edit_diff = contrast(images[1], images[2])
            signals += [("edit", edit_diff, 4, False), ("edit-detail", edit_diff, 10, True)]
        for kind, signal, grid, detail in signals:
            ranked = fields.setdefault((chapter, kind), {})
            for score, x, y in tile_scores(signal, grid, detail):
                if detail:
                    key = chapter, kind, x, y
                    appearances[key] = appearances.get(key, 0) + 1
                # Keep one temporal peak per tile and one-second bin. This keeps
                # stationary differences from consuming the entire case list.
                bucket = (x, y, frame // fps)
                rank = (score, frame, x, y)
                if bucket not in ranked or rank > ranked[bucket]:
                    ranked[bucket] = rank

    selected = {}
    for (chapter, kind), peaks in fields.items():
        grid = 10 if kind.endswith("detail") else 4
        choices = []
        def priority(peak):
            score, frame, x, y = peak
            frequency = appearances.get((chapter, kind, x, y), 0) / (6 * fps)
            # Intermittent contacts should compete with persistent texture or outline differences.
            return score * (1 - .85 * frequency), -frame

        for score, frame, x, y in sorted(peaks.values(), key=priority, reverse=True):
            tile = (x, y)
            if any(tile == seen or (abs(frame - previous) < .30 * fps
                                    and max(abs(x - seen[0]), abs(y - seen[1])) <= 1)
                   for previous, seen in choices):
                continue
            choices.append((frame, tile))
            bbox = (max(0, (x - .5) / grid), max(0, (y - .5) / grid),
                    min(1, (x + 1.5) / grid), min(1, (y + 1.5) / grid))
            case = f"chapter{chapter}-{kind}-{len(choices)}"
            selected[case] = write_case(output, case, frame, bbox, fps, size, sources,
                                        kind=kind, score=round(score, 2))
            if len(choices) == (2 if kind in ("reference", "detail") else 1):
                break

    for i, finding in enumerate(revisit, 1):
        frame = min(round(finding["seconds"] * fps), 18 * fps - 1)
        case = f"chapter{frame // (6 * fps) + 1}-revisit-{i}"
        selected[case] = write_case(output, case, frame, finding["box"], fps, size, sources,
                                    kind="revisit", item=finding["item"], finding=finding["reason"])
    return selected


def check_regressions(cases, answers):
    if not cases:
        return {}
    if not isinstance(answers, dict) or cases.keys() != answers.keys():
        raise ValueError("Review every supplied crop against the references")
    issues = {}
    for key, case in cases.items():
        row = answers[key]
        if not isinstance(row, dict) or row.get("status") not in ("sound", "intentional", "retake", "unclear"):
            raise ValueError(f"{key}: specify sound, intentional, retake or unclear")
        if any(not isinstance(row.get(field), str) or not row[field].strip()
               for field in ("part", "autorig", "candidate", "reason")):
            raise ValueError(f"{key}: identify the visible part and movement on both references")
        item = case.get("item") or row.get("item")
        if item not in WINDOWS:
            raise ValueError(f"{key}: identify the review item for this crop")
        if case.get("item") and row.get("item") != item:
            raise ValueError(f"{key}: revisit the original review item")
        if case.get("kind") == "revisit" and row["status"] == "intentional":
            raise ValueError(f"{key}: state whether the original defect is now resolved")
        if row["status"] in ("retake", "unclear"):
            issues.setdefault(item, []).append(f"{key}: {row['reason']}")
    return {item: " / ".join(reasons) for item, reasons in issues.items()}


def detected_findings(rows, cases, answers, fps):
    """Carry filmed defects over to the next review independently of the new pixel ranking."""
    findings = []
    for item, row in rows.items():
        if row["status"] in ("defect", "retake"):
            x, y, w, h = row["roi"]
            findings.append(dict(item=item, seconds=sum(row["frames"]) / (2 * fps),
                                 box=(x, y, min(1, x + w), min(1, y + h)), reason=row["after"]))
    for case_id, case in cases.items():
        verdict = answers[case_id]
        if verdict["status"] in ("retake", "unclear") and case["kind"] != "revisit":
            findings.append(dict(item=verdict["item"], seconds=case["center"] / fps,
                                 box=case["normalized_box"], reason=verdict["reason"], image=case["image"]))
    return findings
