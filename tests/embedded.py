"""Compare complete embedded GXP output to independent desktop compilation."""
from pathlib import Path
import subprocess
import sys
import tempfile

embedded, desktop = sys.argv[1:]
root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)
    cases = [root / "examples/vita/cube" / f"cube_{stage}.cg" for stage in "vf"]
    cases.extend(root / "tests/shaders" / name for name in ("project_v.cg", "composite_f.cg"))
    for name, source in [
        ("identity_v.cg", "float4 main(float4 coord:POSITION):POSITION{return coord;}"),
        ("sample_f.cg", "float4 main(float2 st:TEXCOORD0, uniform sampler2D mapA:TEXUNIT0):COLOR"
                        "{return tex2D(mapA,st);}"),
        ("varying_v.cg", cases[0].read_text().replace(", uniform float4x4 mvp", "")
                         .replace("mul(mvp, position)", "position")),
    ]:
        path = folder / name
        path.write_text(source)
        cases.append(path)
    for path in cases:
        stage = "vertex" if path.stem.endswith("_v") else "fragment"
        result = bytes.fromhex(subprocess.check_output([embedded, path, stage], text=True))
        target = folder / (path.stem + ".gxp")
        subprocess.check_call([desktop, "compile", path, "--stage", stage, "-o", target])
        expected = target.read_bytes()
        if result != expected:
            offsets = [hex(i) for i, (x, y) in enumerate(zip(result, expected)) if x != y]
            raise RuntimeError(f"{path.name} sizes {len(result)}, {len(expected)} differ at {offsets[:12]}")

    for ext, stage, reference in [("vert", "vertex", "cube_v"), ("frag", "fragment", "cube_f")]:
        path = root / "examples/vita/cube" / ("cube." + ext)
        result = bytes.fromhex(subprocess.check_output([embedded, path, stage, "glsl"], text=True))
        if result != (folder / (reference + ".gxp")).read_bytes():
            raise RuntimeError(f"Runtime GLSL differs from Cg for {stage}")
        edited = folder / path.name
        old, new = ("mvp", "viewProjection") if stage == "vertex" else ("tint", "customTint")
        edited.write_text(path.read_text().replace(old, new))
        renamed = bytes.fromhex(subprocess.check_output([embedded, edited, stage, "glsl"], text=True))
        if new.encode() + b"\0" not in renamed or old.encode() + b"\0" in renamed:
            raise RuntimeError("GLSL reflection did not follow source rename")
        edited.write_text(path.read_text().replace("binding =", "binding = 9"))
        if subprocess.run([embedded, edited, stage, "glsl"], capture_output=True).returncode == 0:
            raise RuntimeError("Unexpected binding accepted")
