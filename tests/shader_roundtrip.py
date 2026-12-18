"""Exercise public Cg, GLSL and SPIR-V paths without an SDK, emulator or private samples."""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_cg import check_streams, inspect, public_shaders, run


def check(cli, shader, stage, root):
    print(shader.name)
    original = root / "original.gxp"
    run(cli, "compile", shader, "--stage", stage, "-o", original)
    before = inspect(cli, original, stage)

    def compare(source):
        rebuilt = root / (source.name + ".gxp")
        run(cli, "compile", source, "--stage", stage, "-o", rebuilt)
        after = inspect(cli, rebuilt, stage)
        if before[1:3] != after[1:3] or not check_streams(original, rebuilt):
            raise RuntimeError(f"{shader.name} through {source.name} changed bindings or instructions")

    for target, extension in (("cg", "cg"), ("glsl", "glsl"), ("spirv", "spv")):
        source = root / f"rebuilt.{extension}"
        run(cli, "decompile", original, "--target", target, "-o", source)
        if target == "spirv" and not source.read_bytes().startswith(bytes.fromhex("03022307")):
            raise RuntimeError("Missing little-endian SPIR-V magic")
        compare(source)

    glsl = shader.with_name(shader.stem[:-2] + "." + stage[:4])
    if glsl.exists():
        compare(glsl)


def check_failures(cli, root):
    def reject(*args):
        result = subprocess.run([cli, *args], capture_output=True)
        if result.returncode != 1 or not result.stderr or result.stdout:
            raise RuntimeError(f"Expected a diagnostic for {args}, got {result}")

    shader = next(public_shaders())[0]
    original, module = root / "original.gxp", root / "vertex.spv"
    run(cli, "compile", shader, "--stage", "vertex", "-o", original)
    export = ("decompile", original, "--target", "spirv", "-o", module)
    run(cli, *export)
    data = module.read_bytes()
    reject(*export)
    if module.read_bytes() != data:
        raise RuntimeError("Overwrote an existing module")
    output = root / "unexpected.gxp"
    reject("compile", module, "--stage", "fragment", "-o", output)
    for corrupt in (data[:-1], bytes(len(data)), data[:20] + bytes(4)):
        module.write_bytes(corrupt)
        reject("compile", module, "--stage", "vertex", "-o", output)
    invalid = root / "invalid.frag"
    invalid.write_text("#version 450\nvoid main( {", encoding="ascii")
    reject("compile", invalid, "--stage", "fragment", "-o", output)
    if output.exists():
        raise RuntimeError("Invalid shader left a partial output")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        check_failures(sys.argv[1], Path(folder))
    for source, kind in public_shaders():
        with tempfile.TemporaryDirectory() as folder:
            check(sys.argv[1], source, kind, Path(folder))
