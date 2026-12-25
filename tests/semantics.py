"""Check compiled programs by meaning, without the SDK.

Each source is compiled, decompiled to Cg and GLSL and evaluated next to the
original on the same inputs. Random sums, products and matrix chains sit close
to the shapes that the instruction schedulers match, so a scheduler that
accepts the wrong expression changes the result here even if the binary is
otherwise valid. Seeds are fixed. Pass a count to try more random cases.
"""
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
import hashlib
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

from shader_eval import Parser, close, run

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from compare_independent import cases as independent, fragment

cli = Path(sys.argv[1]).resolve()
count = int(sys.argv[2]) if len(sys.argv) > 2 else 320


def color_sum(pick):
    """Mix rows and coordinates with repeated rows, lanes and signs."""
    rows = "abcd"[:pick.randint(1, 4)]
    lanes = ["uv.x", "uv.y"]
    terms = []
    for _ in range(pick.randint(2, 7)):
        factors = [pick.choice(rows)] if pick.random() < 0.9 else []
        factors += [pick.choice(lanes) for _ in range(pick.choice((0, 1, 1, 1, 1, 2)))]
        if not factors:
            factors = [pick.choice(lanes)]
        pick.shuffle(factors)
        terms.append("*".join(factors))
    text = terms[0]
    signs = "+" if pick.random() < 0.7 else "+-"
    for term in terms[1:]:
        text += pick.choice(signs) + term
    # Declare unused rows as well. They must not move the used ones.
    return fragment(f"return float4(1.0,1.0,1.0,1.0)*({text});" if not re.search(r"\b[a-d]\b", text)
                    else f"return {text};", pick.randint(len(rows), 4))


def texture_sum(pick):
    text = "tex2D(s,uv)"
    for _ in range(pick.randint(1, 3)):
        text += pick.choice("**+") + pick.choice(("a", "b", "uv.x", "uv.y"))
    return fragment(f"return {text};", 2, True)


def branch(pick):
    left = pick.choice(("uv.x", "uv.y", "a.x", "b.y", "a.w"))
    right = pick.choice(("uv.x", "uv.y", "0.0", "0.5", "a.z", "b.x", "1.0"))
    if left == right:
        right = "0.5"
    yes, no = pick.sample(("a", "b", "a+b", "a*uv.x", "b*uv.y"), 2)
    return fragment(f"if ({left}{pick.choice(('<', '>', '<=', '>=', '==', '!='))}{right}) return {yes}; return {no};", 2)


def matrix_chain(pick):
    value = "v"
    for _ in range(pick.randint(1, 3)):
        matrix = pick.choice("abc")
        value = f"mul({matrix},{value})" if pick.random() < 0.5 else f"mul({value},{matrix})"
    params = "".join(f", uniform float4x4 {name}" for name in "abc")
    return f"float4 main(float4 v : POSITION{params}) : POSITION {{ return {value}; }}"


def sources():
    for path in sorted((ROOT / "tests/shaders").glob("*.cg")):
        yield path.stem, "vertex" if path.stem.endswith("_v") else "fragment", path.read_text()
    for name, stage, text in independent():
        yield name, stage, text
    for name, stage, text in (
        # One sample feeds several scalar products.
        ("texel_reuse", "fragment", fragment(
            "float4 c=tex2D(s,uv); return float4(c.x*a.x,c.y*a.y,c.z*a.z,c.w);", 1, True)),
        ("row_mix", "fragment", fragment("return a*uv.x+b*uv.y+c*uv.x+a*uv.y;", 3)),
        ("unused_first", "fragment", fragment("return c*uv.x+c*uv.y;", 4)),
        ("unused_middle", "fragment", fragment("return a*uv.x+d*uv.y;", 4)),
        # Lanes on either side of a comparison, and a splat of a high lane.
        ("compare_right", "fragment", fragment("if (0.5<a.z) return a; return b;", 2)),
        ("compare_lanes", "fragment", fragment("if (a.w>b.y) return a; return b;", 2)),
        ("compare_mixed", "fragment", fragment("if (uv.x<a.w) return a; return b;", 2)),
        ("splat_high", "fragment", fragment("return a.w;", 1)),
        ("splat_middle", "fragment", fragment("float x=a.z; return float4(x,x,x,x);", 1)),
        # A coordinate that is not the first interpolator.
        ("texcoord1", "fragment", "uniform sampler2D s; float4 main(float2 uv : TEXCOORD1) : COLOR { return tex2D(s,uv); }"),
        ("texcoord3_tint", "fragment", "uniform sampler2D s; float4 main(float4 q : TEXCOORD0, float2 uv : TEXCOORD3, "
                                       "uniform float4 a) : COLOR { return tex2D(s,uv)*a; }"),
        ("texcoord_color", "fragment", "uniform sampler2D s; float4 main(float4 c : COLOR0, float2 uv : TEXCOORD0) "
                                       ": COLOR { return tex2D(s,uv); }"),
    ):
        yield name, stage, text
    for i in range(count):
        make = (color_sum, color_sum, color_sum, texture_sum, branch, matrix_chain)[i % 6]
        yield f"random{i}", "vertex" if make is matrix_chain else "fragment", make(random.Random(i))


def values(program, stage, pick):
    """Choose finite inputs from the parsed declarations."""
    # A narrow range makes equal operands of a comparison likely.
    top, unit = pick.choice(((24, 8), (24, 8), (3, 2)))
    numbers = lambda n: [pick.randint(1, top) / unit * pick.choice((1, 1, -1)) for _ in range(n)]
    uniforms, inputs = {}, {}

    def shaped(kind):
        if re.fullmatch(r"float[234]x[234]", kind):
            return [numbers(int(kind[-1])) for _ in range(int(kind[-3]))]
        return numbers(int(kind[-1])) if kind[-1].isdigit() else numbers(1)[0]

    def padded(value):
        """Rebuilt interfaces can declare the unread lanes of a register."""
        value = value if isinstance(value, list) else [value]
        return value + [0.0, 0.0, 0.0, 1.0][len(value):]

    for kind, name, size, semantic, qualifiers in program.functions["main"][1]:
        if kind == "sampler2D":
            continue
        if "uniform" in qualifiers:
            uniforms[name] = shaped(kind)
        elif kind in program.structs:
            for member, field, _, tag in program.structs[kind]:
                inputs[tag] = inputs[field] = padded(shaped(member))
        else:
            # Keep decreasing loops finite and reciprocals away from zero.
            inputs[name] = padded(shaped(kind))
            if semantic:
                inputs[semantic] = inputs[semantic + "0"] = inputs[name]
    for item in program.globals:
        if item[0] == "variable" and item[1][0] != "sampler2D" and "uniform" in item[3]:
            uniforms[item[1][1]] = shaped(item[1][0])
    return uniforms, inputs


def check(case, strict=True, tolerance=1e-4, samples=6, digests=None):
    """Compare both compiler modes with the source. Not strict accepts sources
    that the desktop backend rejects. digests maps names to the first digits of
    the SHA-256 of a complete --sdk-header file."""
    name, stage, text = case
    outcome = Counter()
    program = Parser(text)
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        # SDK headers hash the source path, so compile a plain file name.
        source = f"{name}.cg"
        (folder / source).write_text(text)
        for flags in ([], ["--sdk-header"]):
            binary = folder / f"output{len(flags)}.gxp"
            done = subprocess.run([cli, "compile", source, "--stage", stage, "-o", binary.name, *flags],
                                  cwd=folder, capture_output=True, text=True)
            if done.returncode:
                if not flags and strict:
                    raise RuntimeError(f"{name}: {done.stderr}\n{text}")
                outcome["unsupported"] += 1
                continue
            if flags and digests and name in digests:
                if not hashlib.sha256(binary.read_bytes()).hexdigest().startswith(digests[name]):
                    raise RuntimeError(f"SDK binary mismatch for {name}: {text}")
                outcome["exact"] += 1
            for target in ("cg", "glsl"):
                shown = subprocess.run([cli, "decompile", binary, "--target", target],
                                       capture_output=True, text=True)
                if shown.returncode:
                    raise RuntimeError(f"{name}: {shown.stderr}\n{text}")
                calls = len(re.findall(r"\b(?:tex2D|texture)\(", shown.stdout))
                if calls > len(re.findall(r"\btex2D\(", text)):
                    raise RuntimeError(f"{name}: repeated texture call\n{text}\n{shown.stdout}")
                try:
                    rebuilt = Parser(shown.stdout)
                except SyntaxError as error:
                    raise RuntimeError(f"{name}: {error}\n{shown.stdout}") from error
                pick = random.Random(name)
                for _ in range(samples):
                    uniforms, inputs = values(program, stage, pick)
                    if name in ("countdown_f", "falloff_f"):
                        uniforms = {k: [abs(x) for x in v] for k, v in uniforms.items()}
                    try:
                        expected = run(program, uniforms, inputs)
                    except RuntimeError as error:
                        if str(error) != "evaluation limit":
                            raise
                        outcome["endless"] += 1
                        break
                    actual = run(rebuilt, uniforms, inputs)
                    if not close(expected, actual, tolerance):
                        raise RuntimeError(f"{name} {flags} {target}: expected {expected}, got {actual}\n"
                                           f"{uniforms} {inputs}\n{text}\n{shown.stdout}")
                outcome["header" if flags else "default"] += 1
    return outcome


if __name__ == "__main__":
    with ProcessPoolExecutor(min(24, os.cpu_count() or 1)) as pool:
        total = sum(pool.map(check, sources(), chunksize=8), Counter())
    print(", ".join(f"{total[key]} {key}" for key in ("default", "header", "unsupported")))
    if total["header"] < 2 * (77 + count // 2):
        raise RuntimeError("Too few embedded cases to exercise the schedulers")
