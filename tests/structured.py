"""Exercise structured Cg and both export paths using synthetic primary and secondary words."""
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


def secondary(*words):
    data = bytearray(path.read_bytes())
    start = len(data)
    data.extend(struct.pack(f"<{len(words)}Q", *words))
    struct.pack_into("<III", data, 0x44, len(words), start - 0x48, len(data) - 0x4c)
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
    # Secondary VTSTMSK + VMOVCU8 overwrites just sa8.x before the primary pack.
    write(pack)
    mask = (15 << 59) | (1 << 47) | (1 << 42) | (2 << 40) | (1 << 20) | (2 << 32) | (6 << 21) | (4 << 7) | 5 | (14 << 14) | (15 << 28)
    select = (7 << 59) | (5 << 40) | (2 << 46) | (1 << 39) | (1 << 24) | (4 << 18) | (6 << 12) | (5 << 6) | 4 | (0x2F << 28) | (1 << 34)
    secondary(mask, select)
    cg = run("decompile", "--target", "cg")
    check("(testTint.x - testTint.z) < 0.0" in cg and "condition ? testTint.z : testTint.x" in cg, cg)
    check(", testTint.y, testTint.z, testTint.w)" in cg, cg)
    exports()

    # Secondary branch either replaces sa8.x or leaves it intact.
    overwrite = (7 << 59) | (5 << 40) | (1 << 24) | (4 << 18) | (5 << 6) | (0x2F << 28)
    secondary(test, branch | p0 | 3, overwrite, nop)
    cg = run("decompile", "--target", "cg")
    check("if (" in cg and "merged" in cg and "testTint.z" in cg, cg)
    exports()
    # Two terminal setup blocks must both supply the primary live-ins.
    secondary(test, branch | p0 | 3, overwrite | (1 << 50), nop)
    cg = run("decompile", "--target", "cg")
    check("if (" in cg and "secondary = testTint.z;" in cg and "secondary = testTint.x;" in cg, cg)
    exports()

    # The secondary loop carries sa8.x across a back edge into the primary pack.
    secondary(test, branch | p0 | 4, overwrite, branch, nop)
    cg = run("decompile", "--target", "cg")
    check("while (" in cg and "loopValue" in cg and cg.index("while (") < cg.index("half4("), cg)
    exports()

    # Each arm defines all four outputs. No subsequent USSE word reads them.
    write(test, branch | p0 | 4, pack, branch | 5, swap, nop)
    cfg = run("cfg")
    check("ipdom=B3" in cfg and "if/else merge=B3" in cfg and "B3 [5..5] idom=B0" in cfg, cfg)
    cg = run("decompile", "--target", "cg")
    yes, no = cg.split("} else {")
    check("if ((testTint.x + testTint.z) > 0.0)" in yes and "return " in no, cg)
    check("half4(testTint.zwxy)" in yes and "half4(testTint)" in no, cg)
    check("Copy" not in cg, cg)
    check(run("pseudocode") == cg, cg)
    exports()

    # A one-arm overwrite needs the original value on the bypass edge.
    write(pack, test, branch | p0 | 4, swap, nop)
    check(" if merge=B2" in run("cfg"), run("cfg"))
    cg = run("decompile", "--target", "cg")
    check("if (" in cg and "half4(testTint.zwxy)" in cg and "half4(testTint)" in cg, cg)

    # A predicated KILL becomes a discard and surviving fragments continue.
    kill = (31 << 59) | (1 << 56) | (3 << 52) | (0x6F << 28)
    for number, sign in (3, ""), (1, "!"):
        write(test, kill | (number << 41), pack)
        cg = run("decompile", "--target", "cg")
        check(cg.count("discard;") == 1 and cg.index("discard;") < cg.index("return "), cg)
        check((f"if ({sign}" in cg) and ("(testTint.x + testTint.z) > 0.0" in cg), cg)
        exports()

    # Independent exits have no concrete post-dominator.
    write(test, branch | p0 | 3, pack | (1 << 50), swap)
    cg = run("decompile", "--target", "cg")
    check(cg.count("return ") == 2 and "if (" in cg, cg)
    exports()

    write(pack, test, swap | (5 << 56))
    cg = run("decompile", "--target", "cg")
    check(cg.count(" ? ") == 4 and "= !condition" in cg, cg)

    # Initialize r0..3, test r0.x, update it, branch back, then pack.
    mov = (7 << 59) | (5 << 40) | (4 << 35) | (15 << 24) | (3 << 30) | (4 << 6)
    compare = (9 << 59) | (1 << 47) | (2 << 42) | (2 << 40) | (2 << 14) | (3 << 30) | (5 << 7) | (1 << 50)
    sub = (1 << 59) | (1 << 39) | (1 << 37) | (3 << 30) | (1 << 15) | (1 << 12) | (4 << 6)
    pack_temp = pack & ~((15 << 28) | (63 << 8) | (63 << 1)) | (1 << 1)
    write(mov, compare, branch | (5 << 56) | 5, sub, branch | 1, pack_temp)
    cfg = run("cfg")
    check("loop=B1 size=2 latches=1 exit=B3" in cfg, cfg)
    cg = run("decompile", "--target", "cg")
    check("for (" in cg and " -= testTint.y" in cg and "testTint.z" in cg and "while (true)" not in cg, cg)
    exports()

    # Two parallel loop phis exchange x/y. Sequential assignments would
    # overwrite the old x before it can reach y.
    copy = (7 << 59) | (5 << 40)
    save_x = copy | (1 << 24) | (2 << 18)
    x_from_y = copy | (1 << 24) | (1 << 35)
    y_from_saved = copy | (2 << 24) | (2 << 6)
    write(mov, compare, branch | (5 << 56) | 7, save_x, x_from_y, y_from_saved, branch | 1, pack_temp)
    cg = run("decompile", "--target", "cg")
    check("while (" in cg and "while (true)" not in cg and cg.count("Copy") == 4, cg)
    exports()

    # A contiguous two-component add in only one arm of a diamond.
    pair_add = ((1 << 59) | (4 << 44) | (3 << 39) | (3 << 30) | (3 << 28)
                | (8 << 15) | (1 << 12) | (4 << 6) | 5)
    write(mov, test, branch | p0 | 4, pair_add, pack_temp)
    cg = run("decompile", "--target", "cg")
    check("testTint.xy + testTint.zw" in cg, cg)
    exports()

    # Loop with distinct exit tails that reconverge at a color phi.
    write(mov, compare, branch | p0 | 7, test, branch | p0 | 9, sub, branch | 1,
          pack_temp, branch | 10, swap, nop)
    cg = run("decompile", "--target", "cg")
    check(cg.count("break;") == 2 and "continue;" in cg and cg.count("return ") == 1, cg)
    exports()
    # No real common post-dominator when each tail returns independently.
    write(mov, compare, branch | p0 | 7, test, branch | p0 | 8, sub, branch | 1,
          pack_temp | (1 << 50), swap)
    cg = run("decompile", "--target", "cg")
    check("while (true)" in cg and cg.count("return ") == 2, cg)
    exports()

    # Two nested loop headers.
    write(mov, compare, branch | (5 << 56) | 8, compare, branch | (5 << 56) | 7,
          sub, branch | 3, branch | 1, pack_temp)
    cg = run("decompile", "--target", "cg")
    check(cg.count("while (") + cg.count("for (") == 2, cg)

    # Missing output, opaque operation, infinite loop, and two-entry cycle.
    for words in [(test, branch | p0 | 3, pack, nop), (test, 14 << 59, pack), (branch,),
                  (test, branch | p0 | 3, branch | 3, branch | p0 | 2, pack)]:
        write(*words)
        result = subprocess.run([cli, "decompile", path, "--target", "cg"], capture_output=True)
        check(result.returncode == 1 and not result.stdout, result)

    # Build a conditional matrix transform from the public projection shader.
    # The two arms share a position output, forcing a vector phi at EMIT.
    shaders = Path(__file__).parent / "shaders"
    projection = path.with_name("project.gxp")
    subprocess.check_call([cli, "compile", shaders / "project_v.cg", "--stage", "vertex", "-o", projection])
    data = bytearray(projection.read_bytes())
    count, offset = struct.unpack_from("<II", data, 0x3c)
    phase, padding, load, dot, emit = struct.unpack_from("<5Q", data, 0x40 + offset)
    check(count == 5 and dot >> 59 == 3, count)
    test_coord = (test & ~((15 << 28) | (127 << 7) | 127)) | (2 << 30) | (2 << 28) | 1
    passthrough = (mov & ~((3 << 30) | (63 << 6))) | (2 << 30) | (1 << 32)
    words = [phase, test_coord, branch | p0 | 5, passthrough, branch | 8, padding, load, dot, emit]
    struct.pack_into("<II", data, 0x3c, len(words), len(data) - 0x40)
    data.extend(struct.pack(f"<{len(words)}Q", *words))
    struct.pack_into("<I", data, 8, len(data))
    path.write_bytes(data)
    cg = run("decompile", "--target", "cg")
    check("float4x4 projection" in cg and "mul(projection, coord)" in cg and "dot(" not in cg, cg)
    check(" = coord;" in cg and "Copy" not in cg, cg)
    exports()

    # Reuse a reflected sampler and branch on its texel before packing.
    texture = path.with_name("texture.gxp")
    subprocess.check_call([cli, "compile", shaders / "composite_f.cg", "--stage", "fragment", "-o", texture])
    data = bytearray(texture.read_bytes())
    sample_pack = pack_temp | (2 << 30) | (2 << 28)
    gain_pack = pack_temp | (3 << 30) | (3 << 28)
    words = [test_coord, branch | p0 | 4, sample_pack, branch | 5, gain_pack, nop]
    struct.pack_into("<II", data, 0x3c, len(words), len(data) - 0x40)
    data.extend(struct.pack(f"<{len(words)}Q", *words))
    struct.pack_into("<I", data, 8, len(data))
    path.write_bytes(data)
    cg = run("decompile", "--target", "cg")
    check(cg.count("tex2D(") == 1 and cg.index("tex2D(") < cg.index("if ("), cg)
    check("half4(texel)" in cg and "half4(gain)" in cg, cg)
    exports()

    if len(sys.argv) > 2:
        # Use an original source as a second check on the synthetic encodings.
        sdk = sys.argv[2]
        source = path.with_suffix(".cg")
        source.write_text((Path(__file__).parent / "shaders" / "falloff_f.cg").read_text())
        cmd = [sdk, "-profile", "sce_fp_psp2", "-o", path, source]
        subprocess.check_call(cmd)
        cg = run("decompile", "--target", "cg")
        check("while (" in cg and "while (true)" not in cg and "energy.z" in cg and "energy.y" in cg, cg)
        exports()
        source.write_text(cg)
        path.unlink()
        subprocess.check_call(cmd)
        run("validate")

        # The SDK emits SMP plus a SPEC word for a computed texture coordinate.
        for gain in (False, True):
            source.write_text("float4 main(float2 uv:TEXCOORD0,uniform float2 offset,"
                              "uniform sampler2D img:TEXUNIT0" + (",uniform float4 gain" if gain else "") +
                              "):COLOR {return tex2D(img,uv+offset)" + ("*gain" if gain else "") + ";}")
            path.unlink()
            subprocess.check_call(cmd)
            cg = run("decompile", "--target", "cg")
            check(cg.count("tex2D(img,") == 1 and "offset.xy" in cg, cg)
            check((" * " in cg) == gain, cg)
            exports()
