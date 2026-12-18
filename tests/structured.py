"""Exercise structured Cg and both export paths using synthetic primary words."""
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

cli = sys.argv[1]
base = Path("values.gxp").read_bytes()
pack = struct.unpack_from("<Q", base, 0xa0)[0]
# Swap the two source pairs, retaining the same output packing.
swap = pack ^ (1 << 8) ^ (1 << 1)
branch = 31 << 59
p0 = 1 << 56
nop = branch | (5 << 38)
test = (9 << 59) | (1 << 47) | (2 << 42) | (2 << 40) | (2 << 14) | (3 << 30) | (3 << 28) | (4 << 7) | 5


def write(*words):
    data = bytearray(base)
    struct.pack_into("<II", data, 0x3c, len(words), len(data) - 0x40)
    data.extend(struct.pack(f"<{len(words)}Q", *words))
    struct.pack_into("<I", data, 8, len(data))
    path.write_bytes(data)


def run(command, *args):
    return subprocess.check_output([cli, command, path, *args], text=True)


def check(ok, what):
    if not ok:
        raise RuntimeError(what)


def exports():
    glsl = run("decompile", "--target", "glsl")
    check("void main" in glsl, glsl)
    spv = path.with_suffix(".spv")
    run("decompile", "--target", "spirv", "-o", spv)
    check(spv.read_bytes()[:4] == b"\x03\x02#\x07", "invalid SPIR-V")
    spv.unlink()


with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "control.gxp"
    # Each arm defines all four outputs. No subsequent USSE word reads them.
    write(test, branch | p0 | 4, pack, branch | 5, swap, nop)
    cfg = run("cfg")
    check("ipdom=B3" in cfg and "if/else merge=B3" in cfg and "B3 [5..5] idom=B0" in cfg, cfg)
    cg = run("decompile", "--target", "cg")
    yes, no = cg.split("} else {")
    check("if (gxpSSA" in yes and "return half4(" in no, cg)
    check(re.findall(r"half\(testTint\.(.)\)", yes) == list("zwxy"), yes)
    check(re.findall(r"half\(testTint\.(.)\)", no) == list("xyzw"), no)
    check(yes.count("half gxpSSACopy") == no.count("half gxpSSACopy") == 4, cg)
    check(run("pseudocode") == cg, cg)
    exports()

    # A one-arm overwrite needs the original value on the bypass edge.
    write(pack, test, branch | p0 | 4, swap, nop)
    check(" if merge=B2" in run("cfg"), run("cfg"))
    cg = run("decompile", "--target", "cg")
    check("if (gxpSSA" in cg and "gxpSSACopy" in cg, cg)

    # Independent exits have no concrete post-dominator.
    write(test, branch | p0 | 3, pack | (1 << 50), swap)
    cg = run("decompile", "--target", "cg")
    check(cg.count("return half4(") == 2 and "if (" in cg, cg)
    exports()

    write(pack, test, swap | (5 << 56))
    cg = run("decompile", "--target", "cg")
    check(cg.count(" ? ") == 4 and "= !gxpSSA" in cg, cg)

    # Initialize r0..3, test r0.x, update it, branch back, then pack.
    mov = (7 << 59) | (5 << 40) | (4 << 35) | (15 << 24) | (3 << 30) | (4 << 6)
    compare = (9 << 59) | (1 << 47) | (2 << 42) | (2 << 40) | (2 << 14) | (3 << 30) | (5 << 7) | (1 << 50)
    sub = (1 << 59) | (1 << 39) | (1 << 37) | (3 << 30) | (1 << 15) | (1 << 12) | (4 << 6)
    pack_temp = pack & ~((15 << 28) | (63 << 8) | (63 << 1)) | (1 << 1)
    write(mov, compare, branch | (5 << 56) | 5, sub, branch | 1, pack_temp)
    cfg = run("cfg")
    check("loop=B1 size=2 latches=1 exit=B3" in cfg, cfg)
    cg = run("decompile", "--target", "cg")
    check("while (true)" in cg and "break;" in cg and "continue;" in cg and "gxpSSACopy" in cg, cg)
    exports()

    # Two nested loop headers.
    write(mov, compare, branch | (5 << 56) | 8, compare, branch | (5 << 56) | 7,
          sub, branch | 3, branch | 1, pack_temp)
    cg = run("decompile", "--target", "cg")
    check(cg.count("while (true)") == 2, cg)

    # Missing output, opaque operation, infinite loop, and two-entry cycle.
    for words in [(test, branch | p0 | 3, pack, nop), (test, 14 << 59, pack), (branch,),
                  (test, branch | p0 | 3, branch | 3, branch | p0 | 2, pack)]:
        write(*words)
        result = subprocess.run([cli, "decompile", path, "--target", "cg"], capture_output=True)
        check(result.returncode == 1 and not result.stdout, result)

    if len(sys.argv) > 2:
        # Use an original source as a second check on the synthetic encodings.
        sdk = sys.argv[2]
        source = path.with_suffix(".cg")
        source.write_text("uniform float4 tint; half4 main() : COLOR { float4 a = tint; "
                          "while (a.x > tint.z) { a.x -= tint.y; a.w += tint.z; } return half4(a); }")
        cmd = [sdk, "-profile", "sce_fp_psp2", "-o", path, source]
        subprocess.check_call(cmd)
        cg = run("decompile", "--target", "cg")
        check("while (true)" in cg and "tint.z" in cg and "tint.y" in cg, cg)
        exports()
        source.write_text(cg)
        path.unlink()
        subprocess.check_call(cmd)
        run("validate")
