"""Exercise the compiler's scalar and vector paths through the independent GXP decoder."""
import math
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def cli(*args):
    return subprocess.check_output([sys.argv[1], *args], text=True)


def compile_shader(source, stage, directory, name=None):
    path = directory / ((name or stage) + ".cg")
    path.write_text(source, encoding="ascii")
    binary = path.with_suffix(".gxp")
    cli("compile", path, "--stage", stage, "-o", binary)
    cli("validate", binary)
    bindings = cli("bindings", binary)
    listing = cli("disasm", binary)
    assert "partial 0, unknown 0" in listing
    return bindings, listing


def evaluate(program, attributes, uniforms):
    """Evaluate decoded lanes with host arithmetic, without modeling GPU precision or timing."""
    bindings, listing = program
    regs = {("pa", i): x for i, x in enumerate(attributes)}
    regs.update({("sa", i): x for i, x in enumerate(uniforms)})
    for bits, slot in re.findall(r"literal 0x([0-9a-f]+) -> sa(\d+)", bindings):
        regs["sa", int(slot)] = struct.unpack("<f", struct.pack("<I", int(bits, 16)))[0]

    def key(token):
        bank, index, lane = re.fullmatch(r"(pa|sa|r|o)(\d+)\.([xy])\3*", token).groups()
        return bank, int(index) + (lane == "y")

    def read(token):
        return -regs[key(token[1:])] if token.startswith("-") else regs[key(token)]

    ops = {
        "VMUL": lambda x, y: x * y, "VADD": lambda x, y: x + y,
        "VMAD2.F32": lambda x, y, z: x * y + z,
        "VMOV": lambda x: x, "VMAX": max, "VMIN": min,
        "VRCP": lambda x: 1 / x, "VRSQ": lambda x: 1 / math.sqrt(x),
        "VLOG": lambda x: math.log2(x) if x else -math.inf, "VEXP": lambda x: 2 ** x,
    }
    vectors = {}
    for line in listing.splitlines():
        if line.startswith("Secondary ("):
            break
        if not re.match(r"^[0-9a-f]{8} ", line):
            continue
        _, _, op, args = line.split(maxsplit=3)
        if op in ("PHAS", "NOP", "EMIT"):
            continue
        if op == "VPCK" and args.startswith("F32 i"):
            dst, bank, first, second = re.fullmatch(
                r"F32 (i\d)\.xyzw, F32 (pa|sa)(\d+)\+\2(\d+)\.xyzw repeat=0", args).groups()
            vectors[dst] = [regs[bank, int(i) + j] for i in (first, second) for j in range(2)]
            continue
        if op == "VMAD2.F16":
            operands = re.fullmatch(r"pa0\.xz, (i\d)\.xyzw, (i\d)\.xyzw, (i\d)\.xyzw", args).groups()
            return [a * b + c for a, b, c in zip(*(vectors[i] for i in operands))]
        if op == "VMUL" and args.endswith(", c1.yyyy"):
            dst, source = args[4:].split(", ")[:2]
            if dst.startswith("i"):
                bank, base = re.fullmatch(r"(pa|sa)(\d+)\.xyz1", source).groups()
                vectors[dst[0:2]] = [regs[bank, int(base) + j] for j in range(3)] + [1]
            else:
                base = int(re.fullmatch(r"o(\d+)\.xy", dst).group(1))
                reg, swizzle = source.split(".")
                for j, lane in enumerate(swizzle[:2]):
                    regs["o", base + j] = ({"h": 0.5, "0": 0, "1": 1}[lane] if reg == "#0"
                                           else regs["pa", int(reg[2:]) + "xy".index(lane)])
            continue
        if op == "VMOV" and ".xy," in args:
            dst, src, repeat = map(int, re.fullmatch(
                r"F32 o(\d+)\.xy, pa(\d+)\.xyzw repeat=(\d+)", args).groups())
            for j in range(2 * (repeat + 1)):
                regs["o", dst + j] = regs["pa", src + j]
            continue
        if op == "VPCK":
            assert args == "F16 pa0.xyzw, F32 r0+r2.xyzw repeat=0 end"
            return [regs["r", i] for i in range(4)]
        dest, *src = args.replace("F32 ", "").split(" repeat=")[0].split(", ")
        regs[key(dest)] = ops[op](*map(read, src))
    return [regs["o", i] for i in range(sum(bank == "o" for bank, _ in regs))]


def check_vita_triangle(directory):
    source = Path(__file__).resolve().parents[1] / "examples/vita/triangle"
    vertex = compile_shader((source / "triangle_v.cg").read_text(), "vertex", directory, "triangle_v")
    fragment = compile_shader((source / "triangle_f.cg").read_text(), "fragment", directory, "triangle_f")
    assert "Primary (5)" in vertex[1] and "repeat=3" in vertex[1]
    assert "Primary (6)" in fragment[1] and "VMAD2.F16" in fragment[1]
    binary = (directory / "triangle_f.gxp").read_bytes()
    interface = 44 + struct.unpack_from("<I", binary, 44)[0]
    assert struct.unpack_from("<H", binary, interface + 12)[0] == 2
    first = interface + 16 + struct.unpack_from("<I", binary, interface + 16)[0]
    assert [binary[first + 16 * i + 3] for i in range(2)] == [0x0c, 0x0e]
    for i in range(2):
        assert f"output COLOR{i} -> o{4+i*4}..o{7+i*4}" in vertex[0]
        assert f"input COLOR{i} -> pa{i*4}..pa{3+i*4}" in fragment[0]
    assert "uniform tint buffer=14 offset=0 -> sa0..sa3" in fragment[0]
    for shade, bias, expected in (
        ([0, 0, 0, 1], [0, 0, 0, 0], [0, 0, 0, 1]),
        ([0, 1, 1, 1], [0, 0.25, 0, 0], [0, 0.75, 1, 1]),
    ):
        result = evaluate(vertex, [-0.75, 0.75, 0, 0] + shade + bias, [])
        assert result == [-0.75, 0.75, 0.5, 1] + shade + bias, result
        assert evaluate(fragment, result[4:], [1, 0.5, 1, 1]) == expected


def main(directory):
    check_vita_triangle(directory)
    vertex = compile_shader("""
uniform float4x4 basis;
struct Result { float2 uv : TEXCOORD1; float4 pos : POSITION; float3 color : COLOR0; };
Result main(float4 posIn : POSITION, float2 uv : TEXCOORD0) {
    Result r;
    r.pos = mul(basis, posIn);
    r.color = basis._23_21_24 + r.pos.yzx;
    r.uv = uv;
    return r;
}
""", "vertex", directory)
    assert "VMAD2.F32" in vertex[1]
    assert "output COLOR0 -> o4..o7" in vertex[0]
    assert "output TEXCOORD1 -> o8..o9" in vertex[0]
    # Distinct entries reveal transposition and wrong row or lane selections.
    actual = evaluate(vertex, [1, 2, 3, 4, 0.25, 0.75], range(1, 17))
    assert actual == [30, 70, 110, 150, 77, 115, 38, 1, 0.25, 0.75], actual

    lighting = compile_shader("""
uniform float4x4 m;
struct Outputs { float3 b : COLOR1; float4 p : POSITION; float3 a : COLOR0; };
Outputs main(float4 v : POSITION) {
    Outputs r;
    float4x4 t = transpose(m) * (1.0 / determinant(m));
    r.p = mul(m, v);
    r.a = float3(t[0].w, t[1].w, t[2].w);
    float3 n = normalize(v.xyz);
    r.b = reflect(n, n) * pow(max(v.w, 0.0), v.y);
    return r;
}
""", "vertex", directory, "lighting")
    matrix = [2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 4, 6, 8, 1]
    actual = evaluate(lighting, [0, 2, 0, 3], matrix)
    expected = [0, 2, 0, 15, 2, 3, 4, 1, 0, -9, 0, 1]
    assert len(actual) == len(expected) and all(
        math.isclose(a, b, abs_tol=1e-6) for a, b in zip(actual, expected)), actual

    fragment = compile_shader("""
uniform sampler2D diffuse : TEXUNIT2;
float4 main(float2 uv : TEXCOORD1, float3 tint : COLOR0) : COLOR {
    return tex2D(diffuse, uv) * float4(tint, 1.0) + float4(tint.zyx, 0.5);
}
""", "fragment", directory)
    assert "texture query unit=2 via TEXCOORD1 -> pa0..pa3" in fragment[0]
    assert "input COLOR0 -> pa4..pa7" in fragment[0]
    actual = evaluate(fragment, [1, 2, 3, 4, 5, 6, 7], [])
    assert actual == [12, 18, 26, 4.5], actual

    textured = compile_shader("""
uniform sampler2D atlas : TEXUNIT2;
float4 main(float2 uv : TEXCOORD1, float3 a : COLOR0, float3 b : COLOR1) : COLOR {
    return float4(b, 1) + tex2D(atlas, uv) * float4(a, 1);
}
""", "fragment", directory, "textured")
    assert "input COLOR0 -> pa0..pa3" in textured[0]
    assert "texture query unit=2 via TEXCOORD1 -> pa4..pa7" in textured[0]
    assert "input COLOR1 -> pa8..pa11" in textured[0]
    assert "Primary (6)" in textured[1]
    assert evaluate(textured, [2, 3, 4, 0, 5, 6, 7, 8, 10, 20, 30, 0], []) == [20, 38, 58, 9]

    bad = directory / "bad.cg"
    bad.write_text("uniform float4x4 m; float4 main() : POSITION { return m._11_22_33_44; }")
    output = bad.with_suffix(".gxp")
    result = subprocess.run([sys.argv[1], "compile", bad, "--stage", "vertex", "-o", output],
                            capture_output=True, text=True)
    assert result.returncode == 1 and "multi-row matrix swizzle" in result.stderr, result.stderr
    assert not output.exists()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp))
