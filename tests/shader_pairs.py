"""Compare complete GXP files and raw primary/secondary USSE from both frontends."""
from pathlib import Path
import csv
import struct
import subprocess
import sys
import tempfile

embedded, desktop = sys.argv[1:3]
folder = Path(__file__).parent / "shaders"


def streams(data):
    def stream(header):
        count, offset = struct.unpack_from("<II", data, header)
        start = header + 4 + offset
        if start > len(data) or count > (len(data) - start) // 8:
            raise ValueError("Instruction range exceeds file")
        return data[start:start + 8*count]
    return stream(0x3c), stream(0x44)


def compare(a, b):
    if a == b:
        return "identical"
    if streams(a) == streams(b):
        return "metadata"
    return "instructions"


def compile_pair(path, tmp):
    vertex = path.stem.endswith("_v")
    stage = "vertex" if vertex else "fragment"
    glsl = path.with_suffix(".vert" if vertex else ".frag")
    data = []
    for source in (path, glsl):
        args = [embedded, source, stage]
        if source == glsl:
            args.append("glsl")
        native = bytes.fromhex(subprocess.check_output(args, text=True))
        target = tmp / (source.name + ".gxp")
        subprocess.check_output([desktop, "compile", source, "--stage", stage, "-o", target])
        subprocess.check_output([desktop, "validate", target])
        data.extend((native, target.read_bytes()))
    return data


def check_desktop(name, cg, glsl):
    if cg == glsl:
        return
    if name in ("quad_v", "sprite_v") and streams(cg) == streams(glsl):
        return
    if name == "project_v":
        primary, secondary = streams(cg)
        other, other_secondary = streams(glsl)
        # The 1.4 position-only path inserts a scheduling NOP after PHAS.
        nop = struct.pack("<Q", 0xf800094000000000)
        if secondary == other_secondary and primary == other[:8] + nop + other[8:]:
            return
    raise RuntimeError(f"{name}: unexpected desktop difference ({compare(cg, glsl)})")


def main():
    sources = sorted(folder.glob("*.cg"))
    expected = {p.with_suffix(".vert" if p.stem.endswith("_v") else ".frag") for p in sources}
    if len(sources) < 20 or expected != set(folder.glob("*.vert")) | set(folder.glob("*.frag")):
        raise RuntimeError("Every public Cg fixture needs exactly one matching GLSL fixture")
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["shader", "embedded_cg_vs_glsl", "desktop_cg_vs_glsl", "cg_embedded_vs_desktop",
                     "glsl_embedded_vs_desktop", "embedded_bytes", "desktop_cg_bytes", "desktop_glsl_bytes"])
    with tempfile.TemporaryDirectory() as tmp:
        for source in sources:
            a, b, c, d = compile_pair(source, Path(tmp))
            writer.writerow([source.stem, compare(a,c), compare(b,d), compare(a,b), compare(c,d),
                             len(a), len(b), len(d)])
            if a != c:
                offset = next((i for i, (x,y) in enumerate(zip(a,c)) if x != y), min(len(a),len(c)))
                raise RuntimeError(f"{source.stem}: embedded GXP mismatch at {offset:#x}")
            check_desktop(source.stem, b, d)


if __name__ == "__main__":
    main()
