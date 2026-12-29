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


HARDWARE = {("c0", "x"): 0, ("c0", "y"): 0, ("c0", "z"): 0, ("c0", "w"): 1,
            ("c1", "y"): 1, ("c2", "x"): 1, ("c4", "x"): 2, ("c12", "x"): 0.5}
IMMEDIATE = {"0": 0, "1": 1, "2": 2, "h": 0.5}
ARITHMETIC = {"mul": lambda x, y: x*y, "add": lambda x, y: x+y, "mad": lambda x, y, z: x*y+z,
              "or": lambda x, y: x or y, "rcp": lambda x: 1/x}


class Machine:
    """Execute the emitted IR subset on exactly representable values.

    Registers hold one value per lane. An F32 pair has two lanes and may read
    on into its neighbour, a half vector has four, and i0..i2 have four of
    either format. Undefined lanes are None and poison what they reach.
    """

    def __init__(self, uniforms, inputs):
        self.regs = {("sa", i): v for i, v in enumerate(uniforms)}
        self.regs.update({("pa", i): v for i, v in enumerate(inputs)})
        self.predicate = False

    @staticmethod
    def lane(bank, base, lane, kind):
        if bank == "i":
            return "i", 4*base + lane
        return (bank, base + lane) if kind in ("f32", "u32") else (bank + kind, 2*base + lane)

    def read(self, token, count=4):
        name, swizzle, kind = re.fullmatch(r"-?(\w+|#0)(?:\.(\w+))?:(\w+)", token).groups()
        sign, result = -1 if token[0] == "-" else 1, []
        for c in (swizzle or "xyzw")[:count]:
            if c in IMMEDIATE:
                value = IMMEDIATE[c]
            elif name == "#0":
                value = 0
            elif name[0] == "c":
                value = HARDWARE[name, c]
            else:
                bank, base = re.fullmatch(r"([a-z]+)(\d+)", name).groups()
                value = self.regs.get(self.lane(bank, int(base), "xyzw".index(c), kind))
            result.append(None if value is None else sign*value)
        return result

    def convert(self, args, width):
        """VPCK prints one selector over the XY lanes of both F32 pairs."""
        swizzle = re.search(r"\.([xyzw]+):", args[0])
        if len(args) == 1 or args[0].startswith("i") or not args[0].endswith("f32"):
            return self.read(args[0], width)
        pool = [self.read(re.sub(r"(\.\w+)?:", f".{c}:", arg), 1)[0] for arg in args for c in "xy"]
        return [pool["xyzw".index(c)] for c in (swizzle[1] if swizzle else "xyzw")[:width]]

    def test(self, fields, args):
        a, b = args
        if "alu=0:14" in fields:
            b = [None if y is None else -y for y in b]
        sign = re.search(r"sign=(\d)", fields)[1]
        result = [None if None in pair else sum(pair) for pair in zip(a, b)]
        return [None if v is None else v < 0 if sign == "1" else v > 0 for v in result]

    def execute(self, op):
        dst, rhs = op.removesuffix(" end").split(" = ")
        kind, rest = rhs.split(" ", 1)
        if kind in ("test", "test_mask"):
            fields, args = re.fullmatch(r"((?:\w+=\S+ )+)(.*)", rest).groups()
            result = self.test(fields, [self.read(a) for a in args.split(", ")])
            if kind == "test":
                self.predicate = result["xy".index(re.search(r"channel=(\w)", fields)[1])]
                return
        else:
            args = rest.split(", ")
        base, mask, form = re.fullmatch(r"(\w+)\.([xyzw]+):(\w+)", dst).groups()
        bank, base = re.fullmatch(r"([a-z]+)(\d+)", base).groups()
        targets = ["xyzw".index(c) for c in mask]
        width = max(targets) + 1
        if kind in ("move", "convert"):
            result = self.read(args[0], width) if kind == "move" else self.convert(args, width)
        elif kind == "select.ne":
            test, a, b = [self.read(arg, width) for arg in args]
            result = [y if t else z for t, y, z in zip(test, a, b)]
        elif kind == "dot4":
            product = [x*y for x, y in zip(*map(self.read, args))]
            result = [sum(product)]*width
        elif kind != "test_mask":
            sources = [self.read(arg, width) for arg in args]
            if kind == "or":
                sources = [(source + [0]*width)[:width] for source in sources]
            result = [None if None in lanes else ARITHMETIC[kind](*lanes) for lanes in zip(*sources)]
        for lane in targets:
            if lane < len(result):
                self.regs[self.lane(bank, int(base), lane, form)] = result[lane]


def evaluate(ir, uniforms, inputs):
    """Return the position or color that a listing computes."""
    machine = Machine(uniforms, inputs)
    if "Secondary IR\n" in ir:
        # Uniform arithmetic runs once. Only SA survives into the primary.
        for line in ir.split("Secondary IR\n")[1].split("Primary IR\n")[0].splitlines():
            if " = " in line:
                # The matrix schedule pairs an independent row load with a MAD.
                for op in line.split(None, 1)[1].split(" || "):
                    machine.execute(op)
        machine.regs = {key: value for key, value in machine.regs.items() if key[0] != "i"}

    blocks = {}
    for line in ir.split("Primary IR\n")[1].splitlines():
        if line.startswith("B"):
            edges = dict(re.findall(r"(target|next)=(B\d+)", line))
            ops = []
            blocks[line.split()[0]] = edges, ops
        elif line.strip():
            ops.append(line.split(None, 1)[1])
    block = "B0"
    for _ in range(100):
        edges, ops = blocks[block]
        block = edges.get("next")
        for op in ops:
            if op.startswith(("phase ", "nop")):
                continue
            if guard := re.match(r"if (!?)p0 ", op):
                if machine.predicate == bool(guard[1]):
                    continue
                op = op[guard.end():]
            if op == "branch":
                block = edges["target"]
                break
            if op.startswith("emit "):
                return [machine.regs["o", i] for i in range(4)]
            machine.execute(op)
        if block is None:
            return [machine.regs["paf16", i] for i in range(4)]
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
        # The combined query places its coordinate before the sample.
        inputs = weight[:2] + v if name == "texture_f" else v + weight
        actual = evaluate(ir, uniforms, inputs)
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
