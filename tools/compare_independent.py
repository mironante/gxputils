"""Compare standalone Cg shaders with psp2cgc -O3, without Prism inputs."""
import argparse

from compare_prism import compare


def fragment(body, count, sampler=False):
    params = ["float2 uv : TEXCOORD0"]
    if sampler:
        params.append("uniform sampler2D s : TEXUNIT0")
    params.extend("uniform float4 " + chr(97+i) for i in range(count))
    return f"float4 main({', '.join(params)}) : COLOR {{ {body} }}"


def cases():
    for i, expr in enumerate((
        "a+b", "a*b", "a*uv.x+b", "a*uv.x+b*uv.y", "a*uv.x+uv.y",
        "a*uv.x*uv.y", "a+uv.x*uv.y", "a-b", "b-a", "a*uv.y+b",
        "b*uv.y+a*uv.x", "a*uv.y+b*uv.x", "a*uv.x+a*uv.y", "a*b+uv.x",
        "a*uv.y*uv.x", "a*uv.x*uv.x", "a*uv.y*uv.y", "a*b+uv.y",
        "b*a+uv.x", "a*uv.y+a*uv.x", "a*uv.x+b*uv.x", "a*uv.y+b*uv.y",
    )):
        # Include one unused trailing parameter in the common-factor case.
        count = 2 if "b" in expr or expr == "a*uv.x+a*uv.y" else 1
        yield f"arithmetic{i}", "fragment", fragment(f"return {expr};", count)

    for i, test in enumerate((
        "uv.x>uv.y", "uv.x<uv.y", "uv.x>0.0", "uv.y<0.0",
        "uv.x>0.5", "uv.x<a.x", "uv.y>uv.x", "uv.y>0.5",
        "uv.x<1.0", "uv.y<uv.x", "uv.x<0.25", "uv.x>0.125",
    )):
        yield f"branch{i}", "fragment", fragment(f"if ({test}) return a; return b;", 2)

    for i, expr in enumerate((
        "mul(a,v)", "mul(v,a)", "mul(a,mul(b,v))", "mul(mul(v,a),b)",
        "mul(b,mul(a,v))", "mul(mul(v,a),a)", "mul(mul(mul(v,a),b),c)", "mul(a,mul(a,v))",
    )):
        params = ["float4 v : POSITION"]
        params.extend("uniform float4x4 " + name for name in "abc" if name in expr)
        yield f"matrix{i}", "vertex", f"float4 main({', '.join(params)}) : POSITION {{ return {expr}; }}"

    for i, suffix in enumerate((
        "", "*a", "+a", "*a+b", "*uv.x", "*a*uv.y", "+uv.x", "*uv.x+uv.y",
        "*uv.y", "+uv.y", "*uv.y+uv.x", "*uv.x+a", "*a*uv.x", "*uv.y+a",
        "*uv.x+uv.x", "*uv.y+uv.y",
    )):
        count = sum(name in suffix for name in "ab")
        yield f"sample{i}", "fragment", fragment(f"return tex2D(s,uv){suffix};", count, True)

    for i, expr in enumerate((
        "a*uv.x+b*uv.y+a*uv.x", "a*uv.y+b*uv.x+a*uv.y",
        "b*uv.x+a*uv.y+b*uv.x", "a*uv.x+b*uv.y+a*uv.x+b*uv.y",
        "a*uv.x+b*uv.y+a*uv.x+b*uv.y+a*uv.x", "a*uv.x+b*uv.y+b*uv.x",
        "a*uv.x+b*uv.y+a*uv.x+c*uv.y",
    )):
        yield f"reuse{i}", "fragment", fragment(f"return {expr};", 3 if "c" in expr else 2)

    for count in range(3, 15):
        terms = [f"{chr(97+i)}*uv.{'xy'[i%2]}" for i in range(count)]
        yield f"pressure{count}", "fragment", fragment("return " + "+".join(terms) + ";", count)


def variants(folder):
    for stem, stage, source in cases():
        path = folder / (stem + ".cg")
        path.write_bytes(source.encode("ascii"))
        yield path, stage


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gxputils")
    parser.add_argument("psp2cgc")
    compare(parser.parse_args(), variants)
