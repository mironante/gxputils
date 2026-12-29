"""Exercise the compiler's scalar and vector paths through the independent GXP decoder."""
import math
import random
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

    def lanes(token, width):
        sign = -1 if token.startswith("-") else 1
        bank, base, swizzle = re.fullmatch(r"-?(pa|sa|i|r|o)(\d+)\.([xyzw]+)", token).groups()
        def component(lane):
            index = "xyzw".index(lane)
            if bank == "i":
                return vectors[bank + base][index]
            return regs[bank, int(base) + index]
        return [sign * component(c) for c in swizzle[:width]]

    def write(dest, values):
        bank, base, mask = re.fullmatch(r"(pa|sa|i|r|o)(\d+)\.([xyzw]+)", dest).groups()
        assert len(values) == len(mask)
        if bank == "i":
            vectors.setdefault(bank + base, [])
            vectors[bank + base] += [None] * (4 - len(vectors[bank + base]))
        for c, value in zip(mask, values):
            index = "xyzw".index(c)
            if bank == "i":
                vectors[bank + base][index] = value
            else:
                regs[bank, int(base) + index] = value

    def vector_op(text):
        opcode, args = text.split(" ", 1)
        dst, *src = args.split(", ")
        width = len(dst.split(".")[1])
        if opcode == "VDP":
            return dst, [sum(x * y for x, y in zip(lanes(src[0], 3), lanes(src[1], 3)))]
        if opcode == "FEXP":
            opcode = "VEXP"
        if opcode == "VSSQ":
            return dst, [sum(x * x for x in lanes(src[0], 3))]
        if opcode == "FRSQ":
            opcode = "VRSQ"
        return dst, [ops[opcode](*v) for v in zip(*(lanes(x, width) for x in src))]

    primary, _, secondary = listing.partition("Secondary (")
    for line in secondary.splitlines() + primary.splitlines():
        if not re.match(r"^[0-9a-f]{8} ", line):
            continue
        _, _, op, args = line.split(maxsplit=3)
        if op in ("PHAS", "NOP", "EMIT"):
            continue
        if op == "VDUAL":
            # Resolve both sources against the pre-issue state.
            pending = [vector_op(half) for half in args[4:].split(" || ")]
            for dest, values in pending:
                write(dest, values)
            continue
        if op in ("VMOV", "VMUL", "VRSQ") and "c1.yyyy" not in args and re.search(r"\bi\d\.", args):
            write(*vector_op(op + " " + args.replace("F32 ", "").split(" repeat=")[0]))
            continue
        if op == "VPCK" and args.startswith("F32 sa"):
            dst, first, second, x, y = re.fullmatch(
                r"F32 sa(\d+)\.xy, F32 sa(\d+)\+sa(\d+)\.([xy])([zw])xx repeat=0(?: end)?", args).groups()
            regs["sa", int(dst)] = regs["sa", int(first) + (x == "y")]
            regs["sa", int(dst) + 1] = regs["sa", int(second) + (y == "w")]
            continue
        if op == "VPCK" and args.startswith("F32 i"):
            dst, mask, bank, first, second = re.fullmatch(
                r"F32 (i\d)\.(xyzw?), F32 (pa|sa|r)(\d+)\+\3(\d+)\.xyz[wx] repeat=0", args).groups()
            vectors[dst] = [regs[bank, int(first if j < 2 else second) + j % 2] for j in range(len(mask))]
            continue
        if op in ("VDP3", "VDP4"):
            dst, mask, src, internal, swz, repeat, mode = re.fullmatch(
                r"((?:r|sa|o|i)\d+)\.([xy]), ((?:sa|pa|r|i)\d+\.xyzw?), (i\d)\.(xyz[1w]?) repeat=(\d) mode=(0|3)", args).groups()
            v = vectors[internal][:int(op[-1])]
            if swz == "xyz1":
                v = v[:3] + [1]
            assert len(v) == int(op[-1])
            assert mode == "0" or repeat == "0"
            results = []
            for j in range(int(repeat) + 1):
                row = re.sub(r"\d+", lambda m: str(int(m[0]) + 4*j), src)
                results.append(sum(x * y for x, y in zip(v, lanes(row, len(v)))))
            first = "xyzw".index(mask)
            write(dst + "." + "xyzw"[first:first + len(results)], results)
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
        if op == "VMUL" and ".xy," in args:
            dst, bank, base, scale = re.fullmatch(
                r"F32 o(\d+)\.xy, (pa|sa)(\d+)\.xyzw, (.+)", args).groups()
            for j in range(2):
                regs["o", int(dst) + j] = regs[bank, int(base) + j] * read(scale)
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


def check_matrix_chain(directory):
    program = compile_shader("""
uniform float4x4 outerMatrix;
uniform float4x4 innerMatrix;
struct Varyings { float4 clip : POSITION; float3 normal : COLOR0; float3 shade : COLOR1; };
Varyings main(float3 p : POSITION, float3 n : NORMAL) {
    Varyings result;
    float4x4 combined = mul(outerMatrix, innerMatrix);
    result.clip = mul(combined, float4(p, 1));
    result.normal = mul(innerMatrix, float4(n, 0)).xyz;
    result.shade = outerMatrix[1].xyz * p.x;
    return result;
}
""", "vertex", directory, "chain")
    primary, secondary = program[1].split("Secondary (")
    assert "VDP3" in primary and "xyz1 repeat=3 mode=0" in primary
    assert secondary.count("VPCK") == 8 and secondary.count(" end") == 1

    def transform(matrix, vector):
        return [sum(a * b for a, b in zip(matrix[i:i+4], vector)) for i in range(0, 16, 4)]

    rng = random.Random(42)
    for _ in range(32):
        outer, inner = ([rng.randrange(-5, 6) for _ in range(16)] for _ in range(2))
        p, n = ([rng.randrange(-5, 6) for _ in range(3)] for _ in range(2))
        result = evaluate(program, p + [0] + n + [0], outer + inner)
        clip = transform(outer, transform(inner, p + [1]))
        normal = transform(inner, n + [0])[:3]
        shade = [x * p[0] for x in outer[4:7]]
        assert result == clip + normal + [1] + shade + [1], result


def check_dual(directory):
    source = """
uniform float4x4 model;
uniform float4x4 view;
uniform float4x4 projection;
uniform float3 target;
struct Result {
    float4 clip : POSITION;
    float2 uv : TEXCOORD0;
    float3 a : COLOR0;
    float3 b : COLOR1;
};
Result main(float3 p : POSITION, float2 uv : TEXCOORD0, float3 n : NORMAL) {
    Result r;
    float4 world = mul(model, float4(p, 1));
    r.clip = mul(mul(projection, view), world);
    r.a = normalize(mul(model, float4(n, 0)).xyz);
    r.b = normalize(target - mul(model, world).xyz);
    r.uv = uv;
    return r;
}
"""
    # An extra late read of each attribute leaves too few dead PA lanes.
    live = source.replace("r.uv = uv;", "r.uv = uv + n.xy + p.xy;")
    program = compile_shader(source, "vertex", directory, "paired")
    guarded = compile_shader(live, "vertex", directory, "live")
    simple = compile_shader(source.replace("mul(mul(projection, view), world)", "world"),
                            "vertex", directory, "without_projection")
    assert simple[1].count("VDUAL ") == 2, simple[1]
    assert program[1].count("VDUAL ") == 4, program[1]
    assert "VDUAL " not in guarded[1]
    identity = [int(i % 5 == 0) for i in range(16)]
    view = [1, 2, 0, 3, 4, 0, 2, 1, 2, 4, 1, 3, 3, 1, 2, 2]
    projection = [2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 4, 0, 0, 0, 0, 5]
    uniforms = identity + view + projection + [1, 5, 7]
    attributes = [1, 2, 3, 0, 0.25, 0.5, 0, 0, 3, 4, 0, 0]
    plain = evaluate(simple, attributes, uniforms)
    assert all(math.isclose(a, b, abs_tol=1e-6) for a, b in zip(
        plain, [1, 2, 3, 1, 0.6, 0.8, 0, 1, 0, 0.6, 0.8, 1, 0.25, 0.5])), plain

    # Independent diffuse and power paths allow a fifth dual issue.
    powered = source.replace("r.a =", "float3 left =").replace("r.b =", "float3 right =")
    powered = powered.replace("r.uv = uv;", """
    float power = pow(max(left.x, 0.0), target.y);
    float diffuse = dot(left, right);
    r.a = left * power;
    r.b = right * diffuse;
    r.uv = uv;
    """)
    combined = compile_shader(powered, "vertex", directory, "exponent")
    assert combined[1].count("VDUAL ") == 5 and "|| VDP " in combined[1], combined[1]
    actual = evaluate(combined, attributes, uniforms)
    expected = [16, 33, 64, 65, 0.6**6, 0.8 * 0.6**5, 0, 1, 0, 0.288, 0.384, 1, 0.25, 0.5]
    assert len(actual) == len(expected) and all(
        math.isclose(a, b, abs_tol=1e-6) for a, b in zip(actual, expected)), actual

    for shader, uv in ((program, [0.25, 0.5]), (guarded, [4.25, 6.5])):
        expected = [16, 33, 64, 65, 0.6, 0.8, 0, 1, 0, 0.6, 0.8, 1] + uv
        actual = evaluate(shader, attributes, uniforms)
        assert len(actual) == len(expected) and all(
            math.isclose(a, b, abs_tol=1e-6) for a, b in zip(actual, expected)), actual


def check_inverse_lighting(directory):
    # Use a generated minor expansion and a different resource order.
    def minor(channels):
        rows = ", ".join(f"camera[{i}].{channels}" for i in range(3))
        return f"determinant(float3x3({rows}))"

    source = """
uniform float4x4 projection;
uniform float4x4 model;
uniform float4x4 camera;
uniform float3 lamp;
uniform float3 rgb;
uniform float gloss;
uniform float strength;
struct Result {
    float4 pos : POSITION;
    float3 matte : COLOR0;
    float3 shine : COLOR1;
    float2 uv : TEXCOORD1;
};
Result main(float3 normal : NORMAL, float3 coord : POSITION, float2 uv : TEXCOORD1) {
    Result r;
    float3 eye = float3(-MINOR_X, MINOR_Y, -MINOR_Z) * (1.0 / determinant(camera));
    float4 q = mul(model, float4(coord, 1));
    float3 n = normalize(mul(model, float4(normal, 0)).xyz);
    float3 light = normalize(lamp - mul(model, q).xyz);
    float3 v = normalize(eye - q.xyz);
    float glossTerm = pow(max(dot(reflect(-light, n), v), 0.0), gloss);
    r.shine = rgb * (glossTerm * strength);
    r.matte = rgb * max(dot(n, light), 0.0);
    r.uv = uv;
    r.pos = mul(mul(projection, camera), q);
    return r;
}
"""
    for axis, channels in zip("XYZ", ("yzw", "xzw", "xyw")):
        source = source.replace("MINOR_" + axis, minor(channels))
    bindings, listing = compile_shader(source, "vertex", directory, "camera")
    assert "Primary (74)" in listing and "Secondary (53)" in listing, listing
    assert "literal 0x40000000 -> sa60" in bindings
    assert "sa32.yzw" in listing and "sa16.xyzw" in listing
    assert "pa4+pa6.xyzx" in listing
    assert "VMUL F32 pa4.x" in listing and "pa0+pa2.xyzx" in listing
    assert listing.index("pa0+pa2.xyzx") < listing.index("VSSQ pa0.x")
    assert "NORMAL" in cli("decompile", directory / "camera.gxp", "--target", "cg")
    assert "VDUAL F32 VMAD" in listing and "unresolved" not in bindings
    # A change of sign must bypass the specialized cofactor path.
    _, other = compile_shader(source.replace("eye - q.xyz", "eye + q.xyz"),
                              "vertex", directory, "other_eye")
    assert "VDUAL F32 VMAD" not in other


def main(directory):
    check_inverse_lighting(directory)
    check_dual(directory)
    check_matrix_chain(directory)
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
    assert "VDP4" in vertex[1] and "repeat=3 mode=0" in vertex[1]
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
    assert "Secondary (" in lighting[1] and "VMAD2.F32" in lighting[1]
    assert lighting[1].split("Secondary (")[1].count(" end") == 1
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
    bad.write_text("uniform float4x4 m; float4 main() : POSITION { return m._11_22_33_44 + m._11_99; }")
    output = bad.with_suffix(".gxp")
    result = subprocess.run([sys.argv[1], "compile", bad, "--stage", "vertex", "-o", output],
                            capture_output=True, text=True)
    assert result.returncode == 1 and "component out of range" in result.stderr, result.stderr
    assert not output.exists()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp))
