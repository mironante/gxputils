"""Compile the public source corpus, independent of any local sample directory."""
from pathlib import Path
import json
import re
import subprocess
import sys
import tempfile

cli = sys.argv[1]
embedded = sys.argv[3] if sys.argv[2:3] == ["--embedded"] else None
sdk = sys.argv[2] if len(sys.argv) > 2 and not embedded else None
folder = Path(__file__).parent / "shaders"
sources = sorted(folder.glob("*.cg"))
if len(sources) < 20:
    raise RuntimeError("Incomplete public shader corpus")


def run(*args):
    return subprocess.check_output(args, text=True)


def evaluate(ir, uniforms, coord):
    """Execute the small emitted IR subset on exactly representable integers."""
    regs = {("sa", i): v for i, v in enumerate(uniforms)}
    regs.update({("pa", i): v for i, v in enumerate(coord)})

    def address(token):
        bank, base, lane = re.fullmatch(r"(sa|pa|o|r)(\d+)(?:\.([xy])\3*)?:f32", token).groups()
        return bank, int(base) + int(lane == "y")

    def read(token):
        return (-1 if token.startswith("-") else 1) * regs[address(token.lstrip("-"))]

    def lanes(token, count):
        bank, base, swizzle = re.fullmatch(r"(sa|pa|i|o)(\d+)(?:\.([xyzw0]+))?:f32", token).groups()
        start = int(base) * (4 if bank == "i" else 1)
        return [(bank, start + "xyzw".index(c)) for c in (swizzle or "xyzw")[:count]]

    def vector_op(op):
        dst, rhs = op.removesuffix(" end").split(" = ")
        kind, args = rhs.split(" ", 1)
        width = len(dst.split(".")[1].split(":")[0])
        inputs = args.split(", ")
        if kind == "move":
            result = [regs[key] for key in lanes(args, width)]
        elif kind == "convert":
            result = [regs[key] for pair in inputs for key in lanes(pair, 2)]
        else:
            size = 4 if kind == "dot4" else width
            values = [[regs[key] for key in lanes(token, size)] for token in inputs]
            if kind == "dot4":
                result = [sum(x*y for x, y in zip(*values))]
            else:
                op_fn = {"mul": lambda x, y: x*y, "add": lambda x, y: x+y,
                         "mad": lambda x, y, z: x*y+z}[kind]
                result = [op_fn(*args) for args in zip(*values)]
        regs.update(zip(lanes(dst, width), result, strict=True))

    # Uniform arithmetic runs before the primary program. Only SA survives.
    if "Secondary IR\n" in ir:
        secondary = ir.split("Secondary IR\n")[1].split("Primary IR\n")[0]
        for line in secondary.splitlines():
            if " = " in line:
                # The matrix schedule pairs an independent row load with a MAD.
                for op in line.split(None, 1)[1].split(" || "):
                    vector_op(op)
        regs = {key: value for key, value in regs.items() if key[0] != "i"}

    blocks = {}
    for line in ir.split("Primary IR\n")[1].splitlines():
        if line.startswith("B"):
            edges = dict(re.findall(r"(target|next)=(B\d+)", line))
            ops = []
            blocks[line.split()[0]] = edges, ops
        elif line.strip():
            ops.append(line.split(None, 1)[1])
    block = "B0"
    internal = {}
    for _ in range(100):
        edges, ops = blocks[block]
        block = edges.get("next")
        for op in ops:
            if op.startswith(("phase ", "nop")):
                continue
            if op == "branch" or op == "if !p0 branch":
                if op == "branch" or not predicate:
                    block = edges["target"]
                break
            if op.startswith("emit "):
                return [regs["o", i] for i in range(4)]
            dst, rhs = op.split(" = ")
            if dst == "p0:raw":
                sign, a, b = re.fullmatch(r"test alu=0:14 sign=([12]) zero=2 (\w+:f32), (\w+:f32)", rhs).groups()
                predicate = read(a) < read(b) if sign == "1" else read(a) > read(b)
                continue
            kind, args = rhs.removesuffix(" end").split(" ", 1)
            if kind == "dot4" or (dst.endswith((".xy:f32", ".xyzw:f32")) and "emit " in ir):
                vector_op(op)
            elif kind == "rcp":
                regs[address(dst)] = 1 / read(args)
            elif kind == "convert":
                vector = []
                for pair in args.replace(".xyzw", "").split(", "):
                    bank, start = address(pair)
                    vector.extend(regs[bank, start + i] for i in range(2))
                if dst == "pa0.xyzw:f16":
                    return vector
                internal[dst.replace("f32", "f16")] = vector
            elif kind == "mad" and dst == "pa0.xyzw:f16":
                return [x*y+z for x, y, z in zip(*(internal[s] for s in args.split(", ")))]
            else:
                if args.startswith("#0.") and args.endswith(", c1.yyyy:f32"):
                    values = [int(args[3 + (address(dst)[1] % 2)]), 1]
                else:
                    values = list(map(read, args.split(", ")))
                regs[address(dst)] = {"move": lambda x: x, "add": lambda x,y: x+y,
                                      "mul": lambda x,y: x*y}[kind](*values)
    raise RuntimeError("No output within 100 blocks")


def check_values(name, ir):
    for v in ([7, 2, 3, 1], [4, 2, 1, 3], [1, 3, 4, 2], [2, 2, 2, 2]):
        x, y, z, w = v
        count = max(0, (x-z+y-1)//y)
        matrix = list(range(1, 17))
        outer = list(range(16, 0, -1))
        product = [sum(a*b for a,b in zip(v, matrix[i:i+4])) for i in range(0,16,4)]
        weight, haze = [3, 1, 2, 4], [1, 4, 2, 3]
        scaled = [a*b for a,b in zip(v, weight)]
        expected = {
            "mirror_v": product if x < z else v,
            "step_f": [w if y < z else x, y, z, w],
            "threshold_f": v if x > z else [z, w, x, y],
            "nested_f": v if x <= y else ([y,z,w,x] if z > w else [w,x,y,z]),
            "falloff_f": [x-count*y, y, z, w+count*z],
            "countdown_f": [x-count*y, y, z, w],
            "shuffle_f": v[::-1],
            "exposure_f": scaled,
            "blend_f": [a+b for a,b in zip(scaled, haze)],
        }
        if embedded:
            expected.update({
                "bias_v": [a*b+c for a,b,c in zip(v,weight,haze)],
                "scale_v": scaled,
                "offset_v": [a+b for a,b in zip(v,weight)],
                "flip_v": v[::-1],
                "solid_f": v,
                "quad_v": [x,y,1,1],
                "texture_f": [x*3,y*1,z*3,w*1],
                "row_v": [sum(a*b for a,b in zip(v,matrix[i::4])) for i in range(4)],
                "square_v": [sum(a*b for a,b in zip(product,matrix[i:i+4])) for i in range(0,16,4)],
                "chain_v": [sum(a*b for a,b in zip(product,outer[i:i+4])) for i in range(0,16,4)],
                "swap_f": [y,x,z,w],
                "divide_f": [a/b for a,b in zip(v,[2,4,1,2])],
                "math_f": [(a+b)*y-b for a,b in zip(v,weight)],
            })
        if name not in expected:
            return
        uniforms = v+weight+haze
        if name in ("mirror_v", "row_v", "chain_v", "square_v"):
            uniforms = matrix + outer
        elif name == "divide_f":
            uniforms = v + [2,4,1,2]
        elif name.endswith("_v"):
            uniforms = weight + haze
        actual = evaluate(ir, uniforms, v + weight)
        if actual != expected[name]:
            raise RuntimeError(f"{name} {v}: got {actual}, expected {expected[name]}")


def check(shader, compiler, tmp):
    stage = "vertex" if shader.stem.endswith("_v") else "fragment"
    binary = tmp / "input.gxp"
    if embedded:
        binary.write_bytes(bytes.fromhex(run(embedded, shader, stage)))
    elif compiler:
        run(compiler, "-profile", "sce_" + stage[0] + "p_psp2", "-o", binary, shader)
    else:
        run(cli, "compile", shader, "--stage", stage, "-o", binary)
    run(cli, "validate", binary)
    info = json.loads(run(cli, "info", binary, "--json"))
    if info["stage"] != stage or not info["primary_instructions"]:
        raise RuntimeError(f"{shader.name}: unexpected reflection")
    for command in ("disasm", "cfg", "ir", "ssa"):
        listing = run(cli, command, binary)
        if command == "ir" and not compiler:
            check_values(shader.stem, listing)
        if not listing.strip():
            raise RuntimeError(f"{shader.name}: empty {command}")
    cg = run(cli, "decompile", binary, "--target", "cg")
    if " main(" not in cg or "return " not in cg:
        raise RuntimeError(cg)
    if compiler and shader.stem == "mirror_v":
        if "mul(transform, coord)" not in cg or "float4x4 transform" not in cg or "dot(" in cg:
            raise RuntimeError(cg)
    if shader.stem == "countdown_f":
        if "for (" not in cg or " -= " not in cg or "while (true)" in cg:
            raise RuntimeError(cg)
    if shader.stem == "falloff_f":
        if "while (" not in cg or "while (true)" in cg or "energy.w" not in cg:
            raise RuntimeError(cg)
    if "void main" not in run(cli, "decompile", binary, "--target", "glsl"):
        raise RuntimeError("missing GLSL entry point")
    module = tmp / "result.spv"
    run(cli, "decompile", binary, "--target", "spirv", "-o", module)
    if module.read_bytes()[:4] != bytes.fromhex("03022307"):
        raise RuntimeError("invalid SPIR-V header")


for shader in sources:
    for compiler in ([None, sdk] if sdk else [None]):
        print(shader.name, "embedded" if embedded else "SDK" if compiler else "bundled", flush=True)
        with tempfile.TemporaryDirectory() as tmp:
            check(shader, compiler, Path(tmp))

if embedded:
    for name, source in {
        "row_v": "uniform float4x4 m; float4 main(float4 p:POSITION):POSITION{return mul(p,m);}",
        "square_v": "uniform float4x4 m; float4 main(float4 p:POSITION):POSITION{return mul(m,mul(m,p));}",
        "chain_v": "uniform float4x4 m; uniform float4x4 n;"
                   "float4 main(float4 p:POSITION):POSITION{return mul(n,mul(m,p));}",
        "swap_f": "uniform float4 u; half4 main():COLOR{float4 t=u; t.xy=t.yx; return half4(t);}",
        "divide_f": "uniform float4 a; uniform float4 b; half4 main():COLOR{return half4(a/b);}",
        "math_f": "uniform float4 u; uniform float4 a;"
                  "half4 main():COLOR{return half4((u+a)*u.y-a);}",
    }.items():
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / (name+".cg")
            path.write_text(source)
            check(path, None, Path(tmp))
