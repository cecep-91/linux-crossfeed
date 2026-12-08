#!/usr/bin/env python3
"""Embed measured C++ impulse responses into the offline walkthrough."""
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def fail(message: str) -> "NoReturn":  # type: ignore[name-defined]
    print(f"error: {message}", file=sys.stderr)
    sys.exit(1)


def validate_response_data(data: object) -> dict:
    if not isinstance(data, dict):
        fail("render_response output root must be a JSON object")
    presets = data.get("presets")
    if not isinstance(presets, list) or len(presets) != 6:
        fail(f"expected 6 presets from render_response, got {len(presets) if isinstance(presets, list) else type(presets).__name__}")
    for preset in presets:
        if not isinstance(preset, dict) or not preset.get("id") or not preset.get("name"):
            fail("preset entry missing 'id' or 'name'")
        modes = preset.get("modes")
        if not isinstance(modes, list) or len(modes) != 2:
            fail(f"preset '{preset.get('id')}' must contain 2 delay modes")
        for mode in modes:
            if not isinstance(mode, dict) or not mode.get("name"):
                fail(f"preset '{preset.get('id')}' has a mode missing 'name'")
            points = mode.get("points")
            if not isinstance(points, list) or len(points) != 161:
                fail(f"preset '{preset.get('id')}' mode '{mode.get('name')}' must contain 161 points")
            for pt in points:
                if (
                    not isinstance(pt, list)
                    or len(pt) != 3
                    or not all(isinstance(v, (int, float)) and math.isfinite(v) for v in pt)
                ):
                    fail(f"non-finite or malformed response point in preset '{preset.get('id')}'")
    return data


def main(argv: list[str]) -> int:
    require_template = False
    for arg in argv:
        if arg == "--require-template":
            require_template = True
        elif arg in ("-h", "--help"):
            print("Usage: render-walkthrough.py [--require-template]")
            return 0
        else:
            fail(f"unknown argument: {arg}")

    root = Path(__file__).resolve().parents[1]
    renderer = root / "bin" / "render_response"
    if not renderer.is_file() or not os.access(renderer, os.X_OK):
        fail(f"{renderer} not found or not executable; run 'make preview' to build it first")

    result = subprocess.run(
        [str(renderer)],
        check=True,
        capture_output=True,
        text=True,
        timeout=30,
    )
    data = validate_response_data(json.loads(result.stdout))
    encoded = json.dumps(data, separators=(",", ":"), allow_nan=False).replace("</", "<\\/")

    template_path = root / "docs" / "walkthrough.template.html"
    if not template_path.is_file():
        if require_template:
            fail(f"missing template: {template_path}")
        print(
            f"Verified 6 preset responses from {renderer.name}; "
            f"skipping HTML generation because {template_path.relative_to(root)} is absent (docs/ is gitignored)."
        )
        return 0

    template = template_path.read_text(encoding="utf-8")
    placeholder_count = template.count("@@RESPONSE_DATA@@")
    if placeholder_count != 1:
        fail(f"expected exactly 1 @@RESPONSE_DATA@@ placeholder in {template_path}, found {placeholder_count}")

    rendered = template.replace("@@RESPONSE_DATA@@", encoded)
    output = root / "docs" / "walkthrough.html"
    fd, tmp_name = tempfile.mkstemp(prefix=".walkthrough-", suffix=".html", dir=str(output.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(rendered)
        os.chmod(tmp_name, 0o644)
        os.replace(tmp_name, output)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise

    print(f"Generated {output}: six presets, default and extra-delay mono/side responses from the compiled DSP.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
