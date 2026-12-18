"""Exercise public Cg shaders without an SDK, emulator or private samples."""
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_cg import check_streams, inspect, public_shaders, run


def check(cli, shader, stage, root):
    print(shader.name)
    original, rebuilt = root / "original.gxp", root / "rebuilt.gxp"
    run(cli, "compile", shader, "--stage", stage, "-o", original)
    cg = root / "rebuilt.cg"
    cg.write_text(run(cli, "decompile", original, "--target", "cg"), encoding="utf8")
    run(cli, "compile", cg, "--stage", stage, "-o", rebuilt)
    before = inspect(cli, original, stage)
    after = inspect(cli, rebuilt, stage)
    if before[1:3] != after[1:3] or not check_streams(original, rebuilt):
        raise RuntimeError(f"{shader.name} changed bindings or instructions")


if __name__ == "__main__":
    for source, kind in public_shaders():
        with tempfile.TemporaryDirectory() as folder:
            check(sys.argv[1], source, kind, Path(folder))
