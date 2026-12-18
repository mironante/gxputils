"""Compile the public source corpus, independent of any local sample directory."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

cli = sys.argv[1]
sdk = sys.argv[2] if len(sys.argv) > 2 else None
folder = Path(__file__).parent / "shaders"
portable = {"solid_f", "quad_v", "project_v", "offset_v", "texture_f", "tint_v",
            "scale_v", "bias_v", "flip_v", "sprite_v", "composite_f"}
# These SDK programs currently use secondary predicates.
inspect_only = {"step_f", "nested_f", "threshold_f"}


def run(*args):
    return subprocess.check_output(args, text=True)


def check(shader, compiler, tmp):
    stage = "vertex" if shader.stem.endswith("_v") else "fragment"
    binary = tmp / "input.gxp"
    if compiler:
        run(compiler, "-profile", "sce_" + stage[0] + "p_psp2", "-o", binary, shader)
    else:
        run(cli, "compile", shader, "--stage", stage, "-o", binary)
    run(cli, "validate", binary)
    info = json.loads(run(cli, "info", binary, "--json"))
    if info["stage"] != stage or not info["primary_instructions"]:
        raise RuntimeError(f"{shader.name}: unexpected reflection")
    for command in ("disasm", "cfg", "ir", "ssa"):
        if not run(cli, command, binary).strip():
            raise RuntimeError(f"{shader.name}: empty {command}")
    if compiler and shader.stem in inspect_only:
        return
    cg = run(cli, "decompile", binary, "--target", "cg")
    if " main(" not in cg or "return " not in cg:
        raise RuntimeError(cg)
    if compiler and shader.stem == "mirror_v":
        if "mul(transform, coord)" not in cg or "float4x4 transform" not in cg or "dot(" in cg:
            raise RuntimeError(cg)
    if compiler and shader.stem == "countdown_f":
        if "for (" not in cg or " -= " not in cg or "while (true)" in cg:
            raise RuntimeError(cg)
    if compiler and shader.stem == "falloff_f":
        if "while (" not in cg or "while (true)" in cg or "energy.w" not in cg:
            raise RuntimeError(cg)
    if "void main" not in run(cli, "decompile", binary, "--target", "glsl"):
        raise RuntimeError("missing GLSL entry point")
    module = tmp / "result.spv"
    run(cli, "decompile", binary, "--target", "spirv", "-o", module)
    if module.read_bytes()[:4] != bytes.fromhex("03022307"):
        raise RuntimeError("invalid SPIR-V header")


for shader in sorted(folder.glob("*.cg")):
    for compiler in ([None] if shader.stem in portable else []) + ([sdk] if sdk else []):
        print(shader.name, "SDK" if compiler else "bundled", flush=True)
        with tempfile.TemporaryDirectory() as tmp:
            check(shader, compiler, Path(tmp))
