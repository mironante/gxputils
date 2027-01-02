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
import math
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import sys
import tempfile

from shader_eval import Parser, close, run

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from compare_independent import cases as independent, fragment

cli = shutil.which(sys.argv[1]) or Path(sys.argv[1]).resolve()
count = int(sys.argv[2]) if len(sys.argv) > 2 else 320
WORKERS = min(8, os.cpu_count() or 1)  # PROCESSORS in CMakeLists.txt
# Sources that --sdk-header does not support. All others must compile in both modes.
# The condition has to survive a block that changes the variable it reads.
UNSUPPORTED = {mode: {"changed_condition_shared"} for mode in ("header", "default")}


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


def vertex(outputs, text, uniforms="uniform float4 a, uniform float4 b, uniform float4x4 m", inputs="float4 v : POSITION"):
    """outputs lists types and semantics after the position."""
    fields = "".join(f" {kind} {name} : {semantic};" for kind, name, semantic in outputs)
    return f"struct O {{ float4 p : POSITION;{fields} }}; O main({inputs}, {uniforms}) {{ O o; {text} return o; }}"


def interface(pick):
    """Several outputs of any width, with constant lanes, scalar attributes and shared uniforms."""
    widths = [pick.choice((1, 2, 3, 4)) for _ in range(pick.randint(1, 3))]
    attributes = [("v", 4, "POSITION")] + [(f"i{n}", pick.choice((1, 2, 3, 4)), f"TEXCOORD{n}")
                                          for n in range(pick.randint(1, 5))]
    kind = lambda n: "float" if n == 1 else f"float{n}"

    def value(width):
        source, size, _ = pick.choice(attributes + [("a", 4, ""), ("b", 4, "")])
        lanes = [f"{source}.{pick.choice('xyzw'[:size])}" if size > 1 else source for _ in range(width)]
        if pick.random() < 0.3:
            lanes[-1] = pick.choice(("0.0", "1.0", "0.5", "0.25"))
        return lanes[0] if width == 1 else f"float{width}({','.join(lanes)})"

    def expression(width):
        text = value(width)
        for _ in range(pick.randint(0, 2)):
            text += pick.choice("*+-") + value(width)
        return text

    text = pick.choice(("o.p=mul(m,v);", "o.p=v*a;", "o.p=a+b;", "o.p=v;"))
    text += "".join(f" o.t{n}={expression(width)};" for n, width in enumerate(widths))
    return vertex([(kind(width), f"t{n}", f"TEXCOORD{n}") for n, width in enumerate(widths)], text,
                  inputs=", ".join(f"{kind(width)} {name} : {tag}" for name, width, tag in attributes))


def shapes():
    """Forms that schedulers once accepted and translated wrongly."""
    normal, coordinate = ("float3", "n", "TEXCOORD0"), ("float2", "t", "TEXCOORD0")
    many = ", ".join(["float4 v : POSITION"] + [f"float4 i{n} : TEXCOORD{n}" for n in range(9)])
    for name, text in (
        ("copy3", vertex([normal], "o.p=mul(m,v); o.n=n;", inputs="float4 v : POSITION, float3 n : TEXCOORD0")),
        ("swizzled_copy", vertex([("float4", "c", "COLOR0")], "o.p=mul(m,v); o.c=c.yzwx;",
                                 inputs="float4 v : POSITION, float4 c : COLOR0")),
        ("scalar_output", vertex([("float", "f", "TEXCOORD0")], "o.p=v; o.f=t.x;",
                                 inputs="float4 v : POSITION, float2 t : TEXCOORD0")),
        ("scalar_pair", vertex([("float", "f", "TEXCOORD0"), ("float2", "g", "TEXCOORD1")], "o.p=v; o.f=t.x; o.g=t.yz;",
                               inputs="float4 v : POSITION, float3 t : TEXCOORD0")),
        ("shared_product", vertex([("float4", "c", "COLOR0")], "o.p=v*a; o.c=a*b;")),
        ("shared_sum", vertex([("float4", "c", "COLOR0")], "o.p=a+b; o.c=a;")),
        ("shared_matrix", vertex([("float4", "c", "COLOR0")], "o.p=mul(m,v); o.c=a*b;")),
        ("odd_output", vertex([normal, ("float4", "c", "TEXCOORD1")], "o.p=mul(m,v); o.n=n; o.c=c*a;",
                              inputs="float4 v : POSITION, float3 n : TEXCOORD0, float4 c : COLOR0")),
        ("constant_output", vertex([coordinate], "o.p=mul(m,v); o.t=float2(0.25,0.75);")),
        ("attributes10", vertex([("float4", "c", "COLOR0")], "o.p=v; o.c=i8+i0;", inputs=many)),
        ("constant_lane", "float4 main(float4 v : POSITION, uniform float4 a, uniform float4 b) : POSITION "
                          "{ return float4(v.xyz,1.0)*a+b; }"),
        ("constant_lanes", "float4 main(float4 v : POSITION, uniform float4 a, uniform float4 b) : POSITION "
                           "{ return float4(v.xy,0.0,1.0)*a+b; }"),
        ("scale_bias", "float4 main(float4 v : POSITION) : POSITION { return v.zyxw*2.0-1.0; }"),
        ("scale_bias2", "float4 main(float4 v : POSITION) : POSITION { return v.yxwz*0.5+0.5; }"),
    ):
        yield name, "vertex", text
    for name, text in (
        ("negated_constant", "float4 main(float4 c : COLOR0) : COLOR { return float4(1.0,c.yz,c.z)-c; }"),
        ("negated_half", "float4 main(float4 c : COLOR0) : COLOR { return float4(c.xyz,0.5)-c; }"),
        ("uniform_lanes", "float4 main(uniform float4 a) : COLOR { return float4(0.0,a.zw,a.x)*a+a; }"),
        ("scale_bias_f", "float4 main(uniform float4 a) : COLOR { return a.zyxw*2.0-1.0; }"),
        ("scalar_varying", "float4 main(float f : TEXCOORD0, float4 c : TEXCOORD1) : COLOR { return c*f; }"),
        ("scalar_unused", "float4 main(float f : TEXCOORD0, float4 c : COLOR0) : COLOR { return c; }"),
        ("scaled_sample", "uniform sampler2D s : TEXUNIT0; float4 main(float2 t : TEXCOORD0, uniform float4 b) "
                          ": COLOR { return tex2D(s,t)*tex2D(s,t).a+b; }"),
        ("sample_lane", "uniform sampler2D s : TEXUNIT0; float4 main(float4 c : TEXCOORD1, float2 t : TEXCOORD0) "
                        ": COLOR { return tex2D(s,t)*c.x; }"),
        ("repeated_lanes", "float4 main(float2 a : TEXCOORD0, float4 b : COLOR0) : COLOR { return a.xyxy*b; }"),
        ("negative_literal", "uniform float4 c; float4 main(float4 d : TEXCOORD0) : COLOR "
                             "{ return d-float4(-1.0,1.0,1.0,1.0)*c.yyyy; }"),
    ):
        yield name, "fragment", text


def desktop():
    """Interfaces and control flow that only the desktop compiler accepts."""
    main = "float4 main(float4 p : TEXCOORD0, float4 q : TEXCOORD1) : COLOR "
    one = "uniform float4 u; float4 main(float4 p : TEXCOORD0) : COLOR "
    for name, text in (
        ("struct_input", "struct I { float4 a : TEXCOORD0; }; uniform float4 k; float4 main(I i) : COLOR { return i.a*k; }"),
        ("struct_mixed", "struct I { float4 a : COLOR0; float4 b : TEXCOORD0; }; float4 main(I i) : COLOR { return i.a*i.b; }"),
        ("second_input", main + "{ return q; }"),
        ("out_swizzle", "void main(float4 q : COLOR0, out float4 o : COLOR) { o = q.wzyx; }"),
        ("literal_after_uniform", "struct I { float4 p : COLOR0; }; uniform float4 u; float4 main(I i) : COLOR { return i.p*u*4.0; }"),
        ("half_literal", "uniform float4 u; half4 main(half4 p : COLOR0) : COLOR { return p*u+0.5; }"),
        ("if_assign", one + "{ float4 c = p; if (p.z<p.x) c = p*u; return c*u; }"),
        ("if_else_assign", one + "{ float4 c; if (p.z<p.x) c = p*u; else c = p+u; return c*u; }"),
        ("constructor_inputs", main + "{ return float4(q.y,p.z,0.5,p.y)*p; }"),
        ("branch_narrow", "float4 main(float4 p : TEXCOORD0, float2 q : TEXCOORD1) : COLOR "
                          "{ if (q.y<q.x) return p; return p+float4(q.xyy,p.z); }"),
        ("power", "float4 main(float4 p : TEXCOORD0) : COLOR { float t = dot(p,p)+pow(abs(p.y),p.w); return p*t; }"),
        ("branch_inputs", main + "{ if (p.x<q.x) return p; return q; }"),
        ("lane_pair", "float4 main(uniform float4 u) : COLOR { return u.yxyx+u.yzxx; }"),
        ("constant_lane", "float4 main(float2 p : TEXCOORD0) : COLOR { return float4(p.yyy,0.5)-p.yyxx; }"),
    ):
        yield "desktop_" + name, "fragment", text
    for name, text in (
        ("transposed", "void main(float4 p : POSITION, uniform float4x4 u, out float4 hp : POSITION) { hp = mul(p,u); }"),
        ("local_swizzle", "void main(float4 p : POSITION, float3 q : TEXCOORD0, out float4 hp : POSITION) "
                          "{ float2 t = q.yz; hp = t.yyxx; }"),
    ):
        yield "desktop_" + name, "vertex", text


def mixed(pick):
    """Fragment inputs with any semantics, as parameters or in a struct, and a local that branches assign."""
    tags = pick.sample(["COLOR0"] + [f"TEXCOORD{n}" for n in range(10)], pick.randint(1, 3))
    fields = [(pick.choice(("float2", "float3", "float4", "float4")), f"i{n}", tag) for n, tag in enumerate(tags)]
    packed = pick.random() < 0.4
    names = [(("i." if packed else "") + name, int(kind[-1])) for kind, name, _ in fields] + [("u", 4), ("k", 4)]

    def lane():
        name, size = pick.choice(names)
        return f"{name}.{pick.choice('xyzw'[:size])}"

    def vector():
        name, size = pick.choice(names)
        choice = pick.random()
        if choice < 0.2:
            return f"float4({lane()},{lane()},{lane()},{pick.choice(('1.0', '0.5', lane()))})"
        if size == 4 and choice < 0.7:
            return name
        return f"{name}.{''.join(pick.choice('xyzw'[:size]) for _ in range(4))}"

    def expression():
        text = vector()
        for _ in range(pick.randint(0, 2)):
            text += pick.choice("*+-") + pick.choice((vector, vector, lane, lambda: pick.choice(("0.5", "2.0"))))()
        return text

    body = f"float4 c = {expression()}; "
    style = pick.randrange(4)
    if style:
        body += f"if ({lane()}{pick.choice(('<', '>', '<=', '>='))}{pick.choice((lane(), '0.5'))}) c = {expression()}; "
        body += f"else c = {expression()}; " if style == 2 else ""
    result = pick.choice(("c", "c*k", "c+u"))
    kind = pick.choice(("float4", "half4"))
    if packed:
        inputs, head = "I i", "struct I { " + " ".join(f"{t} {n} : {tag};" for t, n, tag in fields) + " }; "
    else:
        inputs, head = ", ".join(f"{t} {n} : {tag}" for t, n, tag in fields), ""
    head += "uniform float4 u; uniform float4 k; "
    if pick.random() < 0.3:
        return f"{head}void main({inputs}, out {kind} o : COLOR) {{ {body}o = {result}; }}"
    return f"{head}{kind} main({inputs}) : COLOR {{ {body}return {result}; }}"


def sources():
    yield from desktop()
    yield from shapes()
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
        ("texcoord_color", "fragment", "uniform sampler2D s : TEXUNIT0; float4 main(float4 c : COLOR0, float2 uv : TEXCOORD0) "
                                       ": COLOR { return tex2D(s,uv); }"),
        # A pair computes a fourth lane from one that nothing has written, and nothing reads the result.
        ("spare_lane", "fragment", "uniform sampler2D s; uniform sampler2D m; uniform float4 a; uniform float3 l; uniform float3 k; "
                                   "uniform float3 b; uniform float g; float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1) : COLOR "
                                   "{ float4 c=tex2D(s,uv)*a; float d=max(0,dot(normalize(n),l)); d*=0.8; c.rgb*=b+k*d; "
                                   "c.rgb*=tex2D(m,uv).rgb*2; c.rgb=lerp(dot(c.rgb,float3(0.3,0.59,0.11)),c.rgb,g); return c; }"),
        # Two clamps side by side leave too few registers here, so they are computed one by one.
        ("crowded_clamps", "fragment", "uniform sampler2D s; uniform sampler2D m; uniform float2 o; uniform float3 l; uniform float3 h; "
                                       "uniform float4 a; uniform float g; float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1, "
                                       "float f : TEXCOORD2) : COLOR { float4 c=tex2D(s,uv+o); float d=max(dot(n,l),0); d=d*d; c.rgb*=d; "
                                       "c.rgb+=pow(saturate(dot(n,h)),16)*0.5; c.rgb+=tex2D(m,uv).rgb; "
                                       "c.rgb=lerp(c.rgb,a.rgb,f*a.a); return c*g; }"),
        # Two dot products write neighbouring lanes while the texture is still being read.
        ("dots_beside_lookup", "fragment", "uniform sampler2D s; uniform float2 r; uniform float3 l; uniform float a; uniform float3 h; "
                                           "uniform float g; float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1) : COLOR "
                                           "{ float4 c=tex2D(s,uv*r); float3 m=normalize(n); float d=saturate(dot(m,l)); c.rgb*=d+a; "
                                           "c.rgb+=pow(saturate(dot(m,h)),32)*0.5; return c*g; }"),
        # One factor of the color waits outside of the internal registers, and its last lane has a sign.
        ("waiting_factor", "fragment", "uniform sampler2D s; uniform float3 l; uniform float3 a; uniform float3 k; uniform float g; "
                                       "float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1) : COLOR { float4 c=tex2D(s,uv); "
                                       "float d=max(dot(n,l),0); c.rgb*=a+k*d; c.a*=-g; return c; }"),
        # A dot product of halves has to stay in an internal register while three vectors are in use.
        ("crowded_half_dot", "fragment", "uniform sampler2D s; uniform sampler2D m; uniform float3 l; "
                                         "float4 main(float2 uv : TEXCOORD0, float4 k : COLOR0, float3 v : TEXCOORD1) : COLOR "
                                         "{ float4 c=tex2D(s,uv)*k; float3 n=tex2D(m,uv).xyz*2-1; float d=dot(n,l)*0.5+0.5; d=d*d*(3-2*d); "
                                         "c.rgb*=d; c.rgb+=pow(saturate(dot(n,normalize(l+normalize(v)))),32)*0.5; return c; }"),
        # The length of a vector is issued with a difference, which only the last internal register allows.
        ("length_beside_rim", "fragment", "uniform sampler2D s; uniform float3 a; uniform float3 k; uniform float3 r; "
                                          "float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1, float3 l : TEXCOORD2, float3 v : TEXCOORD3) : COLOR "
                                          "{ float4 c=tex2D(s,uv); float d=dot(n,normalize(l))*0.5+0.5; c.rgb*=a+k*d; "
                                          "c.rgb+=r*pow(1-saturate(dot(n,normalize(v))),3); return c; }"),
        # The sign of a vector goes into each of its functions or stays with the operation that reads them.
        ("negative_root", "fragment", "uniform float3 l; float4 main(float4 c : COLOR0, float4 d : COLOR1) : COLOR { float3 g=sqrt(d.xyz); return c*dot(-g,l); }"),
        ("negative_root_color", "fragment", "float4 main(float4 d : COLOR1) : COLOR { float3 g=sqrt(d.xyz); return float4(-g,1); }"),
        ("negative_function_color", "fragment", "float4 main(float4 d : COLOR1) : COLOR { float3 g=exp2(d.xyz); return float4(-g,1); }"),
        ("negative_root_twice", "fragment", "float4 main(float4 c : COLOR0, float4 d : COLOR1) : COLOR { float3 g=sqrt(d.xyz); return c*dot(-g,g); }"),
        ("negative_root_signs", "fragment", "float4 main(float x : TEXCOORD2) : COLOR { float g=1/x; return float4(-g,g,-g,1); }"),
        ("negative_root_position", "vertex", "void main(float4 p : POSITION, float4 n : NORMAL, uniform float4 k, out float4 o : POSITION) { float3 g=sqrt(p.xyz); o=n*dot(-g,k.xyz); }"),
        # A number of all lanes with a sign keeps the constant behind it.
        ("negative_number_zero", "fragment", "uniform float3 l; float4 main(float4 c : COLOR0, float x : TEXCOORD2) : COLOR { float k=dot(c.rgb,l)*x; return float4(-k.xxx,0); }"),
        ("negative_number_half", "fragment", "uniform float3 l; float4 main(float4 c : COLOR0, float x : TEXCOORD2) : COLOR { float k=dot(c.rgb,l)*x; return float4(-k.xxx,0.5); }"),
        ("absolute_number_one", "fragment", "uniform float3 l; float4 main(float4 c : COLOR0, float x : TEXCOORD2) : COLOR { float k=dot(c.rgb,l)*x; return float4(abs(k).xxx,1); }"),
        # A product of halves is added to a color that keeps its alpha: as a row, behind a test of this alpha and beside a product with it.
        ("half_product_row", "fragment", "uniform sampler2D s; float4 main(float2 uv : TEXCOORD0, float4 t : COLOR0) : COLOR { float4 c=t; c.rgb+=tex2D(s,uv).rgb*2; return c; }"),
        ("half_product_tested", "fragment", "uniform sampler2D s; uniform float a; float4 main(float2 uv : TEXCOORD0, float4 t : COLOR0) : COLOR "
                                            "{ float4 c=t; clip(c.a-a); c.rgb+=tex2D(s,uv).rgb*2; return c; }"),
        ("half_products_tested", "fragment", "uniform sampler2D s; uniform sampler2D w; uniform float a; float4 main(float2 uv : TEXCOORD0, float2 uw : TEXCOORD1, float4 t : COLOR0) : COLOR "
                                             "{ float4 c=tex2D(s,uv)*t; clip(c.a-a); c.rgb+=tex2D(w,uv).rgb*tex2D(s,uw).rgb*2; return c; }"),
        ("half_product_subtracted", "fragment", "uniform sampler2D s; uniform sampler2D w; float4 main(float2 uv : TEXCOORD0, float4 t : COLOR0) : COLOR "
                                                "{ float4 c=tex2D(s,uv)*t; c.rgb-=tex2D(w,uv).rgb*2; return c; }"),
        ("half_product_beside_alpha", "fragment", "uniform sampler2D s; uniform sampler2D w; uniform float2 k; uniform float a; float4 main(float2 uv : TEXCOORD0) : COLOR "
                                                  "{ float4 c=tex2D(s,uv*k); c.rgb+=tex2D(w,uv).rgb*2; c.a*=a; return c; }"),
        ("half_product_lane", "fragment", "uniform sampler2D s; float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1, float x : TEXCOORD2) : COLOR { return float4(tex2D(s,uv).rgb*2+n,x); }"),
        # A light map that is doubled: with a product of uniforms, behind a lookup that depends on another one and behind a discard.
        ("light_map_uniforms", "fragment", "uniform sampler2D s; uniform sampler2D w; uniform float3 k; uniform float b; float4 main(float2 uv : TEXCOORD0) : COLOR "
                                           "{ float3 c=tex2D(s,uv).rgb*k; c*=tex2D(w,uv).rgb*2; c*=b; return float4(c,1); }"),
        ("light_map_contrast", "fragment", "uniform sampler2D s; uniform sampler2D w; uniform float2 k; uniform float b; float4 main(float2 uv : TEXCOORD0) : COLOR "
                                           "{ float3 c=tex2D(s,uv*k).rgb*(tex2D(w,uv).rgb*2); return float4((c-0.5)*b,1); }"),
        ("light_map_tested", "fragment", "uniform sampler2D s; uniform sampler2D w; uniform float3 l; uniform float a; uniform float b; "
                                         "float4 main(float2 uv : TEXCOORD0, float4 t : COLOR0, float3 n : TEXCOORD1) : COLOR { float4 c=tex2D(s,uv)*t; clip(c.a-a); "
                                         "c.rgb*=max(0,dot(n,l)); c.rgb*=tex2D(w,uv).rgb*2; c.a*=b; return c; }"),
        ("glow_tested", "fragment", "uniform sampler2D s; uniform sampler2D w; uniform float4 k; uniform float a; float4 main(float2 uv : TEXCOORD0) : COLOR "
                                    "{ float4 c=tex2D(s,uv)*k; clip(c.a-a); c.rgb+=tex2D(w,uv).rgb; return c; }"),
        # The number in the last lane is a factor of the other ones as well.
        ("sum_beside_factor", "fragment", "float4 main(float3 n : TEXCOORD0, float3 l : TEXCOORD1, float x : TEXCOORD2) : COLOR { return float4(n*x+l,x); }"),
        ("difference_beside_factor", "fragment", "float4 main(float3 n : TEXCOORD0, float3 l : TEXCOORD1, float x : TEXCOORD2) : COLOR { return float4(l-n*x,x*x); }"),
        ("difference_from_one", "fragment", "float4 main(float3 n : TEXCOORD0, float3 l : TEXCOORD1, float x : TEXCOORD2) : COLOR { return float4(n*x-l,1-x); }"),
        ("difference_from_two", "fragment", "float4 main(float3 n : TEXCOORD0, float3 l : TEXCOORD1, float x : TEXCOORD2) : COLOR { return float4(n*x-l,2-x); }"),
        # An exponent that is written to several lanes leaves the alpha which waits in the same register.
        ("exponent_beside_alpha", "fragment", "uniform sampler2D s; uniform float3 l; uniform float3 h; uniform float3 k; uniform float b; uniform float a; "
                                              "float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1) : COLOR { float4 c=tex2D(s,uv); float d=max(0,dot(n,l)); "
                                              "c.rgb*=k*d; c.rgb+=pow(saturate(dot(n,h)),16); c.rgb*=b; c.a*=a; return c; }"),
        # A half vector from a light that the normal meets as well, and a color that leaves its register to neither of them.
        ("light_before_normal", "fragment", "uniform sampler2D s; uniform float3 k; "
                                            "float4 main(float2 uv : TEXCOORD0, float4 t : COLOR0, float3 n : TEXCOORD1, float3 l : TEXCOORD2, float3 v : TEXCOORD3) : COLOR "
                                            "{ float4 c=tex2D(s,uv)*t; float3 m=normalize(n); float3 g=normalize(l); c.rgb*=max(dot(m,g),0); "
                                            "c.rgb+=k*pow(saturate(dot(m,normalize(g+normalize(v)))),32); return c; }"),
        ("color_beside_normal", "fragment", "uniform sampler2D s; uniform float3 k; uniform float3 l; "
                                            "float4 main(float2 uv : TEXCOORD0, float4 t : COLOR0, float3 n : TEXCOORD1, float3 v : TEXCOORD2) : COLOR "
                                            "{ float4 c=tex2D(s,uv)*t; float3 m=normalize(n); c.rgb*=dot(m,l)*0.5+0.5; "
                                            "c.rgb+=k*pow(saturate(dot(m,normalize(l+normalize(v)))),16); return c; }"),
        # A number times a constant is added to a vector, and a color is written over its input.
        ("number_beside_vector", "fragment", "uniform float3 l; uniform float a; float4 main(float4 c : COLOR0, float3 n : TEXCOORD0, float3 e : TEXCOORD1) : COLOR "
                                             "{ c.rgb*=dot(n,l); c.rgb+=max(dot(n,e),0)*a+e; return c; }"),
        ("color_over_input", "fragment", "uniform float3 l; uniform float g; float4 main(float4 c : COLOR0, float3 n : TEXCOORD0, float3 v : TEXCOORD1) : COLOR "
                                         "{ c.rgb*=max(dot(n,l),0); c.rgb+=pow(saturate(dot(n,normalize(l+normalize(v)))),g); return c; }"),
        # Three reciprocals and a clamped number that both factors of the color read.
        ("number_beside_reciprocals", "fragment", "uniform sampler2D s; uniform float4 k; uniform float3 l; uniform float a; "
                                                  "float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1) : COLOR { float4 c=tex2D(s,uv)*k; "
                                                  "c.rgb*=max(dot(n,l),0); c.rgb=c.rgb/(c.rgb+1); return c*a; }"),
        # Colors that take their lanes from several variables of halves.
        ("half_alpha", "fragment", "half4 main(half4 c : COLOR0, half4 d : COLOR1) : COLOR { return half4(c.rgb,d.a); }"),
        ("half_front", "fragment", "half4 main(half4 c : COLOR0, half4 d : COLOR1) : COLOR { return half4(c.r,d.gba); }"),
        ("half_texel_alpha", "fragment", "uniform sampler2D s; half4 main(half3 n : COLOR0, float2 uv : TEXCOORD0) : COLOR "
                                         "{ half4 h=tex2D(s,uv); return half4(n,h.a); }"),
        ("half_texel_lane", "fragment", "uniform sampler2D s; half4 main(half3 n : COLOR0, float2 uv : TEXCOORD0) : COLOR "
                                        "{ half4 h=tex2D(s,uv); return half4(n,h.r); }"),
        ("half_words", "fragment", "uniform sampler2D s; half4 main(half3 n : COLOR0, float2 uv : TEXCOORD0) : COLOR "
                                   "{ half4 h=tex2D(s,uv); return half4(n.xy,h.zw); }"),
        # What a discard reads stays in its register, and the color is put together behind it.
        *((f"alpha_test{i}", "fragment", "uniform sampler2D s, t; float4 main(float2 uv : TEXCOORD0, float2 q : TEXCOORD1, "
           "float4 c : COLOR0, float x : TEXCOORD2, uniform float a, uniform float b) : COLOR "
           f"{{ float4 g=tex2D(s,uv), w=tex2D(t,q); if ({test}) discard; return {color}; }}") for i, (test, color) in enumerate((
               ("g.a<0.5", "float4(g.rgb,1)"), ("g.a<0.5", "float4(g.gba,0)"), ("g.a<0.5", "float4(g.rgb,g.a*a)"),
               ("g.a<0.5", "float4(g.rgb,(g.a-b)*a)"), ("g.a<0.5", "float4(c.rgb,g.a*a)"), ("c.a<0.5", "float4(c.rgb,c.a*x)"),
               ("x<0.5", "float4(g.rgb,x)"), ("x<0.5", "float4(g.rgb,sqrt(x)*a)"), ("x<0.5", "float4(g.rgb,w.a)"),
               ("x<0.5", "float4(g.rgb,w.a*a)"), ("w.a<0.5", "float4(g.rgb,g.a*x)"), ("w.a<g.a", "w*g.a"),
               ("max(q.x,q.y)>0", "c"), ("min(q.x-a,q.y-b)<0", "g"), ("max(c.y,x)<0", "g*c")))),
    ):
        yield name, stage, text
    # Globals declared const are uniforms, and a shader may change its copy of one.
    for name, stage, text in (
        ("constant_global", "vertex", "const float4x4 m; float4 main(float4 p : POSITION) : POSITION { return mul(m,p); }"),
        ("diagonal", "vertex", "uniform float4x4 m; float4 main() : POSITION { return m._11_22_33_44; }"),
        ("changed_uniform", "fragment", "uniform float u; float4 main(float4 p : TEXCOORD0) : COLOR { u=u*2; return float4(u,p.xyz); }"),
    ):
        yield name, stage, text
    # Vectors with constant, negated and swizzled lanes, also behind a float3 that ends in half a register pair.
    for name, widths, body in (
        ("uniform_halves", "3", "float3(u.xy*s,1)"),
        ("half_sum", "2", "float2(n.z,0.5)+u.yw"),
        ("uniform_lane", "4", "float4(u.xyz,u.x*s)*b"),
        ("negated_mix", "2", "lerp(-float2(f.x,1),g,f.y)"),
        ("negated_literal", "4", "min(float4(n,-1),b+b)"),
        ("pooled_zero", "4", "float4(n.x,0,3,0)*s"),
        ("pooled_third", "3", "float3(-n.x,0.5,3)*dot(a,a)"),
        ("pooled_signs", "4", "-float4(b.xy,-1,1)+a*b"),
        ("literal_sum", "4", "float4(n,0)-0.5"),
        ("internal_copy", "3", "float3(1,a.x*s,f.y)+e*dot(f,g)"),
        ("odd_absolute", "33", "e;q1=abs(exp2(a.xyz))"),
        ("odd_product", "33", "f.yyy*n;q1=(a.xyz*n)*float3(u.ww,f.x*f.y)"),
        ("odd_uniform", "33", "float3(u.wy,-u.y);q1=float3(-a.y*f.y,f.yx*f.y)"),
        ("kept_scalar", "33", "n*3.0+l.zyx;q1=n.zyx*float3(b.zy,a.y*s)"),
        ("kept_weight", "33", "lerp(float3(n.z,1,0),n,t);q1=n*dot(a,b)+e.zxx"),
        ("kept_product", "4", "float4(u.z*s,-n.yz*f.y,3)"),
        ("integer_copy", "44", "min(a+b,float4(-u.xy*2,0.5,1));q1=float4(b.xyz,3)"),
    ):
        outputs = ",".join(f"out float{w} q{i} : TEXCOORD{i}" for i, w in enumerate(widths))
        yield f"lanes_{name}", "vertex", (
            "void main(float4 a : POSITION, float4 b : TEXCOORD0, float2 f : TEXCOORD1, float3 n : NORMAL, "
            "uniform float4 u, uniform float3 l, uniform float3 e, uniform float2 g, uniform float s, uniform float t, "
            f"out float4 o : POSITION, {outputs}) {{ o=a; q0={body}; }}")
    # Colors that share registers and constants between lanes, or change some lanes only.
    for name, text in (
        ("lanes_after_load", "o=c*d*c; if (x>s) o=c*float4(u.y,c.w,v.w,1);"),
        ("signed_product", "o=(1-a*c)*d+u;"),
        ("signed_scalar", "o=(1-a*x)*d-1;"),
        ("signed_exponent", "o=exp2(a)*(c-d*u);"),
        ("shared_one", "o=float4(1-c.xyz*d.xyz,1);"),
        ("screen", "o=1-(1-c)*(1-d);"),
        ("limited", "o=2-max(c*d,2)*a;"),
        ("distributed", "o=exp2(a)*(0.5-c*s);"),
        ("register_pressure", "o=(a*c+d)*(u-c*a);"),
        ("repeated_lanes", "float4 g=c*2; if (x>s) g=a.xxyx*2; o=g;"),
        ("partial_choice", "float4 g=a; if (x>s) g.xyz=g.xyz*d.xyz; o=g;"),
        ("partial_scale", "float4 g=tex2D(T,uv)*c; g.xyz*=x; o=g;"),
        ("partial_half", "half4 g=tex2D(T,uv)*c; g.w*=0.5; o=g;"),
        ("partial_sum", "half4 g=tex2D(T,uv)*c; g.xyz+=u.xyz; o=g;"),
        ("partial_blend", "float4 g=c*d; g.xyz=lerp(g.xyz,a.xyz,x); o=g;"),
        ("mixed_lanes", "half4 h=tex2D(T,uv); o=float4(s,h.y,s,h.z);"),
        ("absolute_sign", "o=c*sign(abs(r));"),
        ("compared_texel", "o=c*(tex2D(T,uv).y>s?2:3);"),
        ("last_lane_choice", "o=float4(a.xyz,x>s?r:s);"),
        ("last_lane_uniforms", "o=float4(a.xyz,s>r?r:s);"),
        ("last_lane_test", "o=float4(a.xyz,a.x>s?a.x:s);"),
        ("last_lane_texel", "float4 t=tex2D(T,uv); o=float4(t.xyz,x>s?t.w:0);"),
        ("last_lane_scale", "float4 g=tex2D(T,uv)*c; g.w*=x*a.x; o=g;"),
        ("widened_choice", "o=float4((a.x<c.x?0:d).xyz,c.w);"),
        ("known_lane", "float4 g=float4(c.xyz,1)*0.5; o=d*(g.w<x?2:3);"),
        ("known_choice", "float4 g=float4(c.xyz,1)*0.5; o=d*(g.w<0?2:x);"),
        ("known_discard", "float4 g=float4(c.xyz,1)*0.5; if (g.w<0) discard; o=g*s;"),
        ("tangent", "o=c*tan(x);"),
        ("half_lane", "half4 h=tex2D(T,uv); o=float4(c.xy,h.x,0.5);"),
        ("half_last_lane", "half4 h=tex2D(T,uv); o=float4(c.x,x,s,h.y);"),
        ("sampled_last_lane", "float4 t=tex2D(T,uv); o=float4(c.xyz*d.xyz,t.w);"),
        ("sampled_front", "float4 t=tex2D(T,uv); o=float4(t.xy,x*s,c.w);"),
        ("sampled_scaled_lane", "o=float4(tex2D(T,uv).x*tex2D(T,a.xy).x,a.xyz);"),
        ("upper_square", "o=dot(c.zw,c.zw)<0.3?c:d;"),
        ("level", "o=tex2Dlod(T,float4(uv,0,s));"),
        ("shared_level", "o=tex2Dlod(T,float4(uv,0,r))*tex2Dlod(T,float4(a.xy,0,r));"),
        ("moved_level", "o=tex2Dlod(T,float4(uv,0,a.w))*a.w;"),
        ("computed_level", "o=tex2Dlod(T,float4(uv,0,x*s))*c;"),
        ("bias", "o=tex2Dbias(T,float4(uv,0,2))*tex2D(T,uv);"),
        ("distortion", "float4 t=tex2D(T,a.xy); o=tex2D(T,uv+t.xy*0.1);"),
        ("blur", "float4 g=0; for (int i=-2; i<=2; i++) g+=tex2D(T,uv+u.xy*i)*0.25; o=g;"),
        ("lanes_scaled", "o=tex2D(T,float2(uv.x*s,uv.y*r));"),
        ("lanes_repeated_factor", "o=tex2D(T,float2((uv.x+s)*x,(uv.y+r)*x));"),
        ("lanes_swapped", "o=tex2D(T,float2((uv.x+u.y)*x,(uv.y+u.x)*x));"),
        ("lanes_three_factors", "o=tex2D(T,float2(uv.x*s*x,uv.y*s*x));"),
        ("lanes_shared_product", "o=tex2D(T,float2(uv.x*s*r*x,uv.y*s*r*x));"),
        ("lanes_literals", "o=tex2D(T,float2((uv.x+0.1)*x,(uv.y+0.2)*x));"),
        ("lanes_functions", "o=tex2D(T,float2(exp2(uv.x*s),exp2(uv.y*r)));"),
        ("lanes_floor", "o=tex2D(T,float2(floor(uv.x*s)/s,floor(uv.y*r)/r));"),
        ("lanes_rotated", "o=tex2D(T,float2(uv.x*s-uv.y*r,uv.x*r+uv.y*s));"),
        ("lanes_apart", "o=tex2D(T,float2(uv.x*s+x,uv.y+a.x));"),
        ("lanes_of_uniforms", "o=tex2D(T,(uv+float2(s,r))*float2(s,r)+r)*s;"),
        ("floor_front", "o=float4(floor(c.xyz),1);"),
        ("floor_texel_front", "float4 t=tex2D(T,uv); o=float4(floor(t.xyz),1);"),
        ("floor_swapped", "float4 t=tex2D(T,uv); o=floor(t.zyxw);"),
        ("negated_shared_product", "float4 g=c*s; o=(d-g)*g;"),
        ("sampled_beside_input", "float4 g=lerp(float4(tex2D(T,uv*x).xyz,c.w),lerp(v,c,x),s); if(g.w<0.3) discard; o=g;"),
        ("sampled_beside_input_scaled", "float4 g=lerp(float4(tex2D(T,uv*x).xyz,c.w),lerp(v,c,x),s); clip(g.w-0.3); o=float4(g.xyz*x,1);"),
        ("uniform_rows_packed", "float4 t=tex2D(T,uv); o=float4(u.xyz*r+v.xyz,t.w);"),
        ("choice_halves_own_alpha", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(x>=0.5?h.xyz:k.xyz,h.w);"),
        ("choice_halves_beside_alpha", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); float4 t=tex2D(T,uv*x); o=float4((h.y>=0.5?k:k.xxxx).xyz,t.w);"),
        ("choice_halves_repeated", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); float4 t=tex2D(T,uv*x); o=float4((u.z<x?h.www:k.xyz),t.w);"),
        ("choice_halves_pairs", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=(h.w<k.x?h.zwzw:k.xxyy)+u;"),
        ("choice_uniforms_swapped", "o=x<0.5?u.yxwz:v.yxwz;"),
        ("choice_uniforms_exchanged", "o=x<0.5?v.yxwz:u.yxwz;"),
        ("choice_uniforms_mirrored", "o=x<0.5?u.yxxy:v.yxxy;"),
        ("choice_uniforms_repeated", "o=x<0.5?u.yxwz:v.zzww;"),
        ("choice_alpha_behind_uniform", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(u.xyz,(u.z>=0.3?uv.y:h.y));"),
        ("choice_alpha_of_inputs", "o=float4(u.xyz,(s<0.5?a.x:c.w));"),
        ("choice_middle_lane", "o=float4(c.x,((s+r)>0?v.y:a.z),c.zw);"),
        ("choice_middle_lane_uniforms", "o=float4(c.x,(u.w>v.y?u.y:a.y),c.zw);"),
        ("choice_scales_texel", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(k.xyz*(x>0?c.z:x*s),k.w);"),
        ("choice_scales_texel_uniform", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(k.xyz*((s+r)>0?c.z:x*s),k.w);"),
        ("halves_and_product", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(h.xy,x*r,1);"),
        ("halves_and_sum", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(h.xy,x+s+r,1);"),
        ("halves_and_negated", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(h.xy,-x*s,1);"),
        ("halves_around_value", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(h.x,x*s,h.zw);"),
        ("halves_around_other", "half4 h=tex2D(T,uv),k=tex2D(T,a.xy); o=float4(h.y,k.x*k.y,h.zw);"),
        ("guard_other_mad", "o=c*(x>s?1:x*r+s);"),
        ("guard_halves", "float4 g=u; if (x>s) g=c*d+a; o=g;"),
        ("guard_halves_shared", "float4 g=u; if (x>s) g=c*x+d; o=g*x;"),
        ("guard_halves_constant", "float4 g=1; if (x>s) g=1-c*0.5; o=g;"),
        ("guard_uniform_factors", "float4 g=c; if (x>s) g=g+u*r; o=g;"),
        ("guard_uniform_constant", "float4 g=c; if (x>s) g=g-u*0.5; o=g;"),
        ("guard_uniform_vectors", "float4 g=c; if (x>s) g.xyz=g.xyz+u.xyz*v.xyz; o=g;"),
        ("guard_in_place", "float4 g=c; if (x>s) g=g*2-1; o=g;"),
        ("guard_replaced", "float4 g=c*s; if (x>r) g=a*u; o=g*c;"),
        ("guard_all", "float4 g=c; if (x>s && a.x>r) g=g*u; o=g*d;"),
        ("guard_any", "float4 g=c; if (x>s || a.x>r || uv.y<0.5) g=u; o=g;"),
        ("block", "float4 g=c; if (x>s) g=(g+d)*u-a; o=g;"),
        ("block_both", "float4 g; if (x>s) g=(c+d)*u; else g=c*d*r+a; o=g*a;"),
        ("block_scalar", "float k=x; if (a.y>s) k=(k+r)*x+s; o=c*float4(k,k,k,1);"),
        ("block_unread_lane", "float4 g=c; if (x>s) { g.xyz=g.xyz*d.xyz; g.w=exp2(x)*r+s; } o=float4(g.xyz,1);"),
        ("block_lanes", "float4 g=c*d; if (x>s) { g.xyz=g.xyz*a.xyz+u.xyz; g.w=0.5; } o=g;"),
        ("texels_added", "float4 t=tex2D(T,uv),w=tex2D(T,a.xy); o=float4(t.xyz+w.xyz,1);"),
        ("texels_overlay", "float3 t=tex2D(T,uv).xyz,w=tex2D(T,a.xy).xyz; o=float4(t<0.5?2*t*w:1-2*(1-t)*(1-w),1);"),
        ("alpha_flag", "float4 t=tex2D(T,uv); o=float4(t.xyz*u.xyz,s>0?t.w:1);"),
        ("alpha_flag_lane", "float4 t=tex2D(T,uv); o=float4(t.xyz,u.w>0?t.w:t.y);"),
        ("alpha_threshold", "float4 t=tex2D(T,uv); o=float4(t.xyz,t.w>s?t.w:0);"),
    ):
        yield f"color_{name}", "fragment", (
            "void main(float4 c : COLOR0, float4 d : COLOR1, float4 a : TEXCOORD0, float x : TEXCOORD1, float2 uv : TEXCOORD2, "
            "uniform float4 u, uniform float4 v, uniform float s, uniform float r, uniform sampler2D T, "
            f"out float4 o : COLOR) {{ {text} }}")
    # Statements that change one value one after the other, and lookups that only one side of a condition makes.
    for name, text in (
        ("block_result", "float4 g=c; if (s>0) g*=tex2D(T,uv); if (x>r) g*=d; o=g;"),
        ("block_twice", "float4 g=c; if (s>0) g*=tex2D(T,uv); if (r>0) g+=tex2D(T,a.xy); o=g;"),
        ("block_replaced", "float4 g=c; if (s>0) g=tex2D(T,uv); if (r>0) g=d; o=g;"),
        ("block_narrow", "float4 g=c*u; if (s>0) g.xyz=tex2D(T,uv).xyz; if (r>0) g*=d; "
                         "if (c.w>0.5) g=float4(g.xyz*x,g.w); o=float4(g.xyz,1);"),
        ("base_kept", "float4 g=tex2D(T,uv*2); if (s>0) g=g*c+d; o=g;"),
        ("condition_again", "float4 g=c; if (s>0) g*=d; if (x>s) g*=d; if (x>s && s>0) g+=d; o=g;"),
        ("condition_any_all", "float4 g=c; if (x>s || s>0) g*=d; if (x>s && s>0) g+=d; o=g;"),
        ("condition_first", "float4 g=c; if (s>0.5) g=lerp(g,d,x); if (g.w>s) g*=d; if (d.x>s || s>0.5) g*=d; o=g;"),
        ("condition_changed", "float4 g=c; if (s>0) g.xyz*=tex2D(T,uv).w; if (r>0) g*=d; if (c.w>0.5) g+=d; o=g;"),
        ("condition_shared", "float4 g=c; if (c.w>0.5) g=lerp(g,d,x); if (c.w>0.5) g=1; o=g;"),
        ("lane_copied", "float4 g=c; if (s>0) g.xy=d.xy; if (g.x<0) g*=d; if (s>0) g.xy=d.xy; else g.xy=d.xy; o=float4(g.xyz,1);"),
        ("condition_behind", "float4 g=tex2D(T,uv*2); if (s>0) g=tex2D(T,uv); if (c.w>0.5) g=1; o=float4(g.xyz,1);"),
        ("order", "float4 g=tex2D(T,uv*2); if (x>s) g=lerp(g,d,x); if (s>0) g.xy=d.xy; else g=tex2D(T,a.xy); o=g;"),
        ("repeats_behind", "float4 g=u; if (s<0.25) g.xyz+=s; if (uv.x>s) g=lerp(g,d,x); else g+=tex2D(T,a.xy); o=g*tex2D(T,uv);"),
        ("vector_blocks", "float4 g=float4(tex2D(T,uv).xyz,c.w); if (s>0) g=lerp(g,d,x); if (r>0) g*=d; o=g;"),
        ("any_behind", "float4 g=c; if (x>s) g*=tex2D(T,uv); if (d.x>s || s>0.5) g.w=x; else g=d*u; o=g;"),
        ("both_then_more", "float4 g=float4(tex2D(T,uv).xyz,c.w); if (s>0.5) g.xyz=tex2D(T,a.xy).xyz; if (c.w>0.5) g=d*u; o=g;"),
        ("around_block", "float4 g=c; if (s>0) g*=d; if (x>s) g=lerp(g,d,x); if (r>0) g*=d; o=g;"),
        ("blocks", "float4 g=c; if (s>0) g=lerp(g,d,x); if (x>s) g*=tex2D(T,uv); o=g*c;"),
        ("single_lane", "float4 g=c; if (s>0) g.w*=x; if (x>s) g*=d; o=g;"),
        ("selected_base", "float4 g=x>s?c:d; if (r>0) g*=tex2D(T,uv); o=g;"),
        ("negated_base", "float4 g=-c.wzyx; if (r>0) g*=tex2D(T,uv); o=g;"),
        ("constructed_base", "float4 g=float4(c.xyz,x*s); if (r>0) g*=tex2D(T,uv); o=g;"),
        ("turned_tests", "float4 g=c; if (s>0) g*=d; if (x>s) g*=u; if (s>0.5) g+=d; o=g;"),
        ("lit", "o=float4(u.xyz*saturate(dot(normalize(c.xyz),a.xyz))+d.xyz*r,u.w);"),
        ("lit_uniform", "o=float4(u.xyz*x+s,u.w);"),
        ("one_side", "float4 g=c; if (x>s) g=lerp(g,tex2D(T,uv),d.w); o=g;"),
        ("both_sides", "if (x>s) o=tex2D(T,uv*2)*c; else o=tex2D(T,a.xy)*d;"),
        ("uniform_sides", "if (s>0) o=tex2D(T,uv*2)*c; else o=tex2D(T,uv*2+u.xy);"),
        ("either_value", "o=x>s?tex2D(T,uv+u.xy)*c:d;"),
    ):
        yield f"changed_{name}", "fragment", (
            "void main(float4 c : COLOR0, float4 d : COLOR1, float4 a : TEXCOORD0, float x : TEXCOORD1, float2 uv : TEXCOORD2, "
            "uniform float4 u, uniform float s, uniform float r, uniform sampler2D T, "
            f"out float4 o : COLOR) {{ {text} }}")
    # Vertex programs select in an internal register, or change an attribute in its registers.
    # Conditions on uniforms that are no real numbers, and statements that move lanes or change some of them.
    for name, text in (
        ("flag", "if (on && x>s) g*=d;"), ("flag_or", "if (x>s || on) g*=d;"), ("flag_first", "if (!on && x>s) g*=d;"),
        ("flag_parts", "if (on && d.x>0 && x<s) g*=d;"), ("flag_group", "if (on && (d.x>0 || s>0)) g*=d;"),
        ("flag_mixed", "if (d.x>0 && c.w>0.5 || x<s) g*=d;"), ("flag_groups", "if ((d.x>0 || c.w>0.5) && (x<s || d.y>0)) g*=d;"),
        ("flag_negated", "if (!(x>s && s>0)) g*=d;"), ("flag_scaled", "if (!(x*s>r || s>0.5)) g=d*x+c;"),
        ("flag_block", "if (on || x>s) g=g*d+u*x;"), ("flag_texel", "if (on && x>s) g=tex2D(T,uv);"),
        ("flag_twice", "if (on && x>s) g*=d; if (on || r>0) g+=u;"), ("number", "if (mode==1 && x>s) g*=d;"),
        ("number_range", "if (mode>1 && mode<4) g*=d;"), ("moved", "if (x>s) g.xyz=d.xyz;"), ("moved_pair", "if (x>s) g.xy=d.xy;"),
        ("moved_first", "if (x>s) g.x=d.x;"), ("moved_last", "if (x>s) g.zw=d.xy;"), ("moved_any", "if (x>s || s>0) g.xyz=d.xyz;"),
        ("moved_uniform", "if (x<0.5) g.xyz=l;"), ("moved_flag", "if (on) g.xyz=l;"), ("moved_zero", "if (x>0) g.xyz=u.xyz;"),
        ("moved_value", "g=c*u; if (x>s) g.xyz=d.xyz;"), ("moved_texel", "g=tex2D(T,uv); if (g.w<s) g.xyz=l;"),
        ("moved_built", "g.xyz*=x; if (x>s) g.xyz=u.xyz;"), ("moved_twice", "if (x>s) g.xyz=u.xyz; if (r>0) g.xyz=d.xyz;"),
        ("moved_read", "if (x>s) g.xyz=d.xyz; g*=d;"), ("moved_constant", "if (on) g.w=1;"), ("moved_constants", "g=c*u; if (on) g.xyz=0;"),
        ("moved_spread", "if (x>s) g.xyz=s;"), ("moved_spread_input", "if (on) g.xyz=x;"), ("moved_swapped", "if (x>s) g=g.zyxw;"),
        ("altered_alpha", "if (x>s) g=u; g.w*=s;"), ("altered_rgb", "if (x>s) g=u; g.xyz+=l;"), ("altered_flag", "if (on) g*=u; g.xy*=x;"),
        ("altered_block", "if (x>s) g=tex2D(T,uv); g.w*=s;"), ("altered_moved", "if (x>s) g.xyz=l; g.w*=x;"),
        # Statements inside of others.
        ("nested", "if (x>s) { if (r>0) g*=d; }"), ("nested_first", "if (x>s) { g*=u; if (r>0) g*=d; }"),
        ("nested_last", "if (x>s) { if (r>0) g*=d; g*=u; }"), ("nested_two", "if (x>s) { if (r>0) g*=d; if (s>0) g*=u; }"),
        ("nested_other", "if (x>s) { g=d; if (r>0) g*=u; }"), ("nested_read", "if (x>s) { g=c*d; if (r>0) g+=c; }"),
        ("nested_both", "if (x>s) { if (r>0) g*=d; else g*=u; }"), ("nested_row", "if (x>s) { if (r>0) g+=d; else g=u; }"),
        ("nested_block", "if (x>s) { if (r>0) g=g*d+u*x; }"), ("nested_texel", "if (s>0) { if (r>0) g*=tex2D(T,uv); }"),
        ("nested_selection", "if (x>r) { if (x<s) g=d; }"), ("nested_behind", "if (x>r) { if (on) g=d; } if (r>0) g*=d;"),
        ("nested_value", "g=c*d; if (x>s) { if (d.x>s) g=g*d+u*x; else g=g*u+d; }"),
        ("nested_changed", "g=c*d; if (x>s) { g=g*u+d; if (mode==1) g=g*d+u*x; }"),
        ("nested_lane", "g=c*d; if (x>s) { g.w*=s; if (d.x>s) g=g*d+u*x; }"),
        ("ladder", "if (x>s) g*=d; else if (r>0) g*=u;"), ("ladder_other", "if (x>s) g*=d; else if (r>0) g*=u; else g+=d;"),
        ("ladder_long", "if (mode==1) g*=d; else if (mode==2) g*=u; else if (mode==3) g+=u;"),
        ("ladder_block", "if (x>s) g=g*d+u*x; else if (r>0) g*=u;"), ("ladder_texel", "if (c.w>0.5) g=tex2D(T,uv); else if (x>0) { g.w*=s; g+=u; }"),
        ("ladder_rows", "g=c*d; if (r>0) { if (s>r) { g=u; g.xyz*=x; } } else if (c.w>0.5) g=1;"),
        ("ladder_nested", "g=tex2D(T,uv)*c; if (g.w<s) { if (r>0) { g+=u; g.w=x; } g.w*=s; } else if (d.x>s) g=d;"),
        ("ladder_again", "g=c*u; if (x<s) { if (d.x>s) g=d; } else if (r>0) g=g*u+d; if (r>0) g*=d;"),
        ("nested_twice", "if (s>r) { g.w*=s; if (x>s) g.xyz=d.xyz; } g.w*=s;"),
        ("numbers", "g=tex2D(T,uv)*tex2D(T,uv+u.xy); if (s>0.5) g=float4(0,0.5,0,0.3);"),
        ("numbers_last", "g=tex2D(T,uv)*tex2D(T,uv+u.xy); if (x>s) g=float4(0,0,0,1);"),
        ("ladder_lookup", "if (x<s) { g=tex2D(T,uv); if (s>r) g.w*=s; else g.w=0; } else if (g.w<s) g=1;"),
        # Rows of uniforms beside blocks, factors in another order of lanes, and lanes that a block replaces before it reads them.
        ("row_texel", "g=u; if (d.x>s) g.xyz=l; else g=tex2D(T,uv);"), ("row_selected", "g=x>s?float4(u.xyz,s):tex2D(T,uv);"),
        ("row_uniform", "g=u; if (s>r) g.xyz=l; else g=tex2D(T,uv);"), ("turned_factor", "g=tex2D(T,uv); if (r>0) g*=c.zyxw;"),
        ("turned_product", "g=c.zyxw; if (c.x>c.y) g*=u*s;"), ("replaced_lane", "g=mode==1?float4(c.xyz+l,d.x):d;"),
        ("replaced_product", "g=x>s||r>0?float4(u.xyz,c.x*d.x):c;"),
        ("changed_row", "g=float4(u.xyz,r); if (c.w>0.5) g*=u;"), ("changed_sum", "g=float4(l*s,r); if (mode==1) g+=c*u;"),
        # Constants for some lanes, whose value is read in an order of its own.
        ("doubled", "g.xy*=2; g=g.xxxx+c;"), ("doubled_product", "g.xy*=2; g=g.xxxx*d;"), ("doubled_only", "g.xyz*=2; g=max(g.xxxx,u);"),
        ("ordered", "g=max(g,d.yzwx); if (g.w<d.x) g.x=g.x*0.5+l.x; g=g.xxxx+u;"),
        ("ordered_sum", "g=u.yzwx*d.xxxx+c.yzwx; g=d*(g.w*g.y+u.x);"),
        # A dot product of lanes that a statement has changed.
        ("dot", "if (x>s) g*=d; g.w=dot(g.xyz,l);"), ("dot_square", "g=d; if (on) g=c; g.w=dot(g.xyz,g.xyz);"),
        ("dot_block", "g=d; if (on) g=c; if (on) g=float4(normalize(g.xyz),r);"),
        ("coordinate", "if (d.x>s) { g=g*d+u; g=g*g+u; } g=float4(normalize(g.xyz),x); g=tex2D(T,g.xy);"),
        ("kept_value", "float4 h=d*s; g=h+h; if (on) h=max(d,u); g+=h;"),
        ("turned_addend", "g=c*d+u; if (mode==1) g=u.wzyx; if (c.w<g.x) g=tex2D(T,uv)*g;"),
        ("chosen_sum", "g=x>r?c*c+d.wwww:d; if (r>0) g=c; if (c.w<g.x) g=d;"),
        ("blended", "g=float4(c.xyz*d.xyz,1); g=lerp(g,u,s);"), ("blended_normal", "g=lerp(float4(normalize(c.xyz),0.5),u,2);"),
        ("power_dot", "g=pow(abs(d),0.5); g=c.xxxx*dot(g.xyz,c.yzw);"), ("own_lane", "g=d; if (r>0) g=c*g.xxxx+g;"),
        # Vectors whose last lane comes from the others, and vectors with constants or lanes in another order.
        ("last_lane", "g=c*u; g.w=dot(g.xyz,l);"), ("last_greatest", "g.xyz=c.xyz*u.xyz; g.w=max(g.x,max(g.y,g.z));"),
        ("normal_map", "float3 n; n.xy=tex2D(T,uv).xy*2-1; n.z=sqrt(saturate(1-dot(n.xy,n.xy))); g=c*dot(n,l);"),
        ("normal_flat", "float3 n=float3(tex2D(T,uv).xy*2-1,1); g=c*saturate(dot(normalize(n),l));"),
        ("distance", "float2 k=abs(uv-0.5); g=c*(1-dot(k,k));"), ("constant_factors", "float3 k=float3(c.xy*2-1,1); g=d*dot(k,k);"),
        ("other_order", "float3 k=c.xyz*2-1; g=float4(k.zxy,x);"), ("picked_lanes", "g=float4(normalize(c.xyw),1);"),
        ("wave", "g=tex2D(T,uv+float2(sin(s+uv.y*8),0)*r);"), ("offset", "g=tex2D(T,uv+float2(x*s,0));"),
        ("offset_second", "g=tex2D(T,uv+float2(0,x*s));"), ("offset_product", "g=tex2D(T,uv*2+float2(x*s,0));"),
        # More values than there are internal registers.
        ("fog", "g=tex2D(T,uv); g.xyz=lerp(g.xyz,l,saturate(x)); g*=s;"), ("light_map", "g.xyz*=x; g.xyz*=tex2D(T,uv).xyz*2;"),
        ("fog_light", "g=tex2D(T,uv); g.xyz*=max(0,dot(c.xyz,l))+r; g.xyz=lerp(g.xyz,u.xyz,saturate(x)); g*=s;"),
        ("material", "float3 h=normalize(l+normalize(d.xyz)); g.xyz+=pow(saturate(dot(c.xyz,h)),16); g.xyz+=u.xyz*pow(1-saturate(dot(c.xyz,normalize(d.wzy))),3);"),
        ("tone", "g=tex2D(T,uv)*c; g.xyz=lerp(g.xyz,l,saturate(x)); g.xyz=g.xyz/(abs(g.xyz)+1);"),
        # A lookup that needs a computed coordinate waits for values that others read as well.
        ("late_lookup", "float3 n=normalize(c.xyz); g=tex2D(T,uv*2); g.xyz=g.xyz*dot(n,l)+dot(n,d.xyz);"),
        ("late_lookup_number", "float k=dot(c.xyz,l); g=tex2D(T,uv*2); g.xyz=g.xyz*k+k*k;"),
        ("early_lookup", "float3 k=c.xyz+l; g=tex2D(T,uv*2); g.xyz=g.xyz*dot(k,l)+dot(k,d.xyz);"),
        ("early_lookup_fog", "g=tex2D(T,uv*2); g.xyz=lerp(g.xyz,u.xyz,x*u.w);"),
        ("number_over_input", "float k=c.y*s; g=tex2D(T,uv*k)*k;"),
        # The alpha of a texel that a discard has tested.
        ("cut", "g=tex2D(T,uv*2); clip(g.w-s*0.1); g.xyz*=x;"), ("cut_lookups", "g=tex2D(T,uv*2); clip(g.w-s*0.1); g.xyz*=tex2D(T,uv).xyz;"),
        ("cut_copy", "float a=tex2D(T,uv).w; clip(a-s*0.1); g=float4(tex2D(T,uv*3).xyz,a);"),
        ("cut_normal", "g=tex2D(T,uv*2); clip(g.w-s*0.1); g.xyz*=dot(normalize(c.xyz),l);"),
        # Two clamped numbers side by side, and one number for three lanes.
        ("clamped_two", "float k=saturate(dot(d.xyz,l)), m=saturate(dot(c.xyz,l)); g=float4(tex2D(T,uv).xyz*k+m,1);"),
        ("clamped_lanes", "float k=max(x*s,0); g=float4(k,k,k,d.w)*c;"), ("clamped_lanes_sign", "float k=-max(x*s,0); g=float4(k,k,k,s)*c;"),
        ("number_lanes", "float k=dot(c.xyz,l)*s+x; g=float4(k,k,k,r);"), ("number_lanes_lerp", "g.xyz=lerp(dot(g.xyz,l),g.xyz,s);"),
        # Clamped numbers that are computed together although one needs more steps, or is a varying.
        ("lights", "float3 a=normalize(c.xyz), b=normalize(d.xyz); g=float4(u.xyz*max(dot(a,l),0)+max(dot(b,l),0),1);"),
        ("light_shine", "g=float4(u.xyz*max(dot(c.xyz,l),0)+pow(saturate(dot(d.xyz,l)),16),1);"),
        ("light_rim", "float3 a=normalize(c.xyz), b=normalize(d.xyz); g=float4(u.xyz*max(dot(a,l),0)+pow(1-saturate(dot(b,l)),3),1);"),
        ("light_fog", "g=tex2D(T,uv); g.xyz*=saturate(dot(c.xyz,l)); g.xyz=lerp(g.xyz,u.xyz,saturate(x));"),
        ("light_fog_sum", "g=float4(d.xyz*max(x,0)+max(dot(c.xyz,l),0),1);"),
        ("light_nested", "float k=max(dot(c.xyz,l),0); g=float4(d.xyz*k+max(k*x-s,0),1);"),
        ("light_far", "float k=saturate(dot(c.xyz,l)); g=float4(u.xyz*pow(k,s)*x+saturate(dot(d.xyz,l)),1);"),
        ("light_half", "float3 n=tex2D(T,uv).xyz*2-1, h=normalize(c.xyz); g=float4(d.xyz*max(dot(n,h),0)+saturate(x),1);"),
        ("light_half_two", "float3 n=tex2D(T,uv).xyz*2-1, h=normalize(c.xyz); g=float4(d.xyz*max(dot(n,h),0)+saturate(dot(n,l)),1);"),
        ("light_inverse", "g=float4(u.xyz*(1-saturate(dot(c.xyz,l)))+(1-saturate(dot(d.xyz,l))),1);"),
        # Normal maps of halves, which lie in internal registers when a load is issued with them.
        ("normal_color", "float3 n=normalize(tex2D(T,uv).xyz*2-1); g.xyz*=dot(n,l);"),
        ("normal_clamped", "float3 n=normalize(tex2D(T,uv).xyz*2-1); g.xyz*=saturate(dot(n,l));"),
        ("normal_whole", "float3 n=normalize(tex2D(T,uv).xyz*2-1); g=u*dot(n,l)+d;"),
        ("normal_ambient", "float3 n=normalize(tex2D(T,uv).xyz*2-1); g.xyz=g.xyz*dot(n,l)+x;"),
        ("normal_power", "float3 n=normalize(tex2D(T,uv).xyz*2-1); g.xyz*=pow(abs(dot(n,l)),s);"),
        ("normal_two", "float3 n=normalize(tex2D(T,uv).xyz*2-1), h=normalize(d.xyz); g.xyz*=dot(n,h);"),
        ("normal_flipped", "float3 n=normalize(tex2D(T,uv).xyz*2-1); g.xyz=g.xyz*dot(n,l)+pow(abs(dot(n,d.xyz)),s);"),
        ("both_normalized", "g=u*dot(normalize(c.xyz),normalize(d.xyz));"),
        ("power_beside", "g=float4(d.xyz*dot(normalize(c.xyz),l)+pow(abs(x),s),1);"),
        # Values that are read again and again. A search that follows every way would not come to an end.
        ("long", "g=g*u+max(g,d); g*=0.5; "*14),
        ("long_powers", "float4 h=d; " + "if (r>0) h*=g; h=float4(h.xyz*2+l,0.5); g=max(c,g.yzwx); if (r>0) g=pow(abs(h.yzwx),0.5); h=h*g+c.wzyx; "*3 + "g+=h;"),
        ("long_block", "if (x>s) { " + "g=lerp(g,g*u,x); "*14 + "}"),
        ("long_nested", "if (x>s) { if (r>0) { " + "g=lerp(g,g*u,x); "*14 + "} }"),
        ("long_steps", "".join(f"if (x>{i}*s) g.w*=0.75; if (r>{i}) g*=d; " for i in range(12))),
        ("long_ladder", " else ".join(f"if (x>{i}*s) {{ g*=d; g+=u*{i}.5; }}" for i in range(16))),
        ("long_pairs", "".join(f"if (x>{i}*s) {{ if (r>{i}) g*=d; }} " for i in range(16))),
    ):
        yield f"lanes_{name}", "fragment", (
            "float4 main(float2 uv : TEXCOORD0, float4 c : COLOR0, float4 d : COLOR1, float x : TEXCOORD1, uniform float4 u, "
            "uniform float3 l, uniform float s, uniform float r, uniform sampler2D T, uniform bool on, uniform int mode) : COLOR "
            f"{{ float4 g=c; {text} return g; }}")
    for name, text in (
        ("values", "x>0?c:d"), ("uniforms", "x>s?u:v"), ("lane", "p.y>0?u:v"), ("product", "s>0?c*u:c"),
        ("other", "x>0?c*u:d"), ("less", "x<=s?d+u:d"), ("lanes", "c<d?c:d"), ("constant", "x>0?c:0"),
        ("scaled", "(x>s?c*u:c)*v"), ("read_again", "(x>s?c*u:c)+c"), ("light", "dot(n,l)>0?u*dot(n,l):v"),
        ("power", "pow(abs(float4(d.xyz*x+l,0.5)),c.w)"),
    ):
        yield f"selected_{name}", "vertex", (
            "void main(float3 p : POSITION, float3 n : NORMAL, float4 c : COLOR0, float4 d : TEXCOORD0, float x : TEXCOORD1, "
            "uniform float4x4 m, uniform float4 u, uniform float4 v, uniform float3 l, uniform float s, "
            f"out float4 o : POSITION, out float4 k : COLOR0) {{ o=mul(m,float4(p,1)); k={text}; }}")
    # Whole vertex programs. Some of them need all internal registers, and one value that is read twice many times over stays cheap.
    for name, text in (
        ("light", "o=mul(m,p); float3 w=normalize(mul(q,n)); float f=max(dot(w,l),0); t=uv*a.xy+a.zw; v=w; k=float4((b*f+d).rgb,c.a);"),
        ("fog_first", "o=mul(m,p); k=float4(c.rgb,exp(-o.w*h.x)); v=normalize(e-p.xyz); t=uv;"),
        ("outline", "p.xyz+=n*s; o=mul(m,p); v=e-p.xyz; k=b+d*max(dot(n,l),0); t=uv;"),
        ("outline_wave", "p.xyz+=n*s; o=mul(m,p); v=normalize(e-p.xyz); k=c; t=float2(sin(uv.x+s),uv.y);"),
        ("mirror", "p.xyz*=s; o=mul(m,p); v=reflect(p.xyz-e,n); k=c; t=uv;"),
        # The view vector lies in an output that begins with the second lane of a register pair, and a sum reads two lanes of it.
        ("mirror_normal", "o=mul(m,p); float3 w=mul(q,n); float3 g=e-p.xyz; t=uv; k.rgb=reflect(-g,w); k.a=s; v=g;"),
        ("mirror_plus", "o=mul(p,m); float3 g=e-p.xyz; v=g; k.rgb=reflect(g,normalize(n)); k.a=c.a*s; t=uv;"),
        # One number fills three lanes beside an alpha, and a row of the position is needed again.
        ("number_fog", "p.xyz+=n*s; o=mul(m,p); k.rgb=max(dot(normalize(mul(q,n)),l),0); k.a=c.a; t=float2(o.w*h.x+h.y,o.z); v=p.xyz;"),
        ("number_alpha", "p.xy*=a.xy; o=mul(p,m); k.rgb=dot(n,l)*0.5+0.5; k.a=c.a*s; t=p.zw; v=p.xyz;"),
        ("wave", "p.y+=sin(p.x*h.x+s)*h.y; o=mul(m,p); k=c*b; t=uv; v=n;"),
        ("turn", "o=mul(m,p); float2 w=uv-0.5; t=float2(w.x*cos(s)-w.y*sin(s),w.x*sin(s)+w.y*cos(s))+0.5; k=c; v=n;"),
        ("order", "k=float4(c.rgb*b.rgb,c.a*s); t=float2(uv.x,1-uv.y); v=mul(q,n); o=mul(p,m);"),
        ("squares", "float g=uv.x; " + "g=g*g-0.5; "*16 + "o=mul(m,p); k=c*g; t=uv; v=n;"),
    ):
        yield f"program_{name}", "vertex", (
            "void main(float4 p : POSITION, float3 n : NORMAL, float2 uv : TEXCOORD0, float4 c : COLOR0, "
            "uniform float4x4 m, uniform float3x3 q, uniform float4 a, uniform float4 b, uniform float4 d, uniform float4 h, "
            "uniform float3 l, uniform float3 e, uniform float s, "
            f"out float4 o : POSITION, out float2 t : TEXCOORD0, out float3 v : TEXCOORD1, out float4 k : COLOR0) {{ {text} }}")
    yield "program_view", "vertex", (
        "void main(float4 p : POSITION, float3 n : NORMAL, float4 c : COLOR0, uniform float4x4 m, uniform float4 b, uniform float4 d, "
        "uniform float3 l, uniform float3 e, uniform float s, out float4 o : POSITION, out float4 k : COLOR0, out float3 t : TEXCOORD0, "
        "out float3 v : TEXCOORD1) { p.xyz*=s; o=mul(m,float4(p.xyz,1)); float3 w=normalize(n); float3 g=e-p.xyz; t=g; v=reflect(-g,w); "
        "k=float4((b+d*saturate(dot(w,l))).rgb,c.a*s); }")
    # More vectors than internal registers. Some wait in the registers of attributes or outputs and are loaded again.
    for name, text in (
        ("lights", "float4 a=mul(r,p); o=mul(m,a); float3 w=normalize(mul(q,n)); float3 g=normalize(e-a.xyz); v=w; u=g; "
                   "k=float4((b+d*max(dot(w,l),0)).rgb,c.a); k.rgb+=b.rgb*pow(1-saturate(dot(w,g)),3); f=o.z;"),
        ("mirror", "p.xyz*=s; o=mul(m,p); float3 w=normalize(n); float3 g=e-p.xyz; v=reflect(-g,w); u=w; k=float4((c*b*saturate(dot(w,l))).rgb,c.a*s); f=o.w;"),
        ("world_mirror", "p.xy+=h.xy*s; float4 a=mul(r,p); o=mul(m,a); float3 w=mul(q,n); float3 g=e-a.xyz; v=g; u=reflect(-g,w); "
                         "k=float4((c*b*(dot(w,l)*0.5+0.5)).rgb,c.a*s); f=exp(-o.w*h.z);"),
        ("colored", "p.xyz+=n*s; o=mul(m,p); float3 w=normalize(n); v=w; u=p.xyz; k.rgb=(c*(b+d*(dot(w,l)*0.5+0.5))).rgb; k.a=c.a*s; f=saturate((o.w-h.x)*h.y);"),
        # Normals beside view vectors. They wait in unified registers, are read at their outputs or go to an odd register lane by lane.
        ("normals", "o=mul(m,p); u=reflect(-(e-p.xyz),n); v=normalize(mul(q,n)); k=c; f=dot(n,normalize(e-p.xyz));"),
        ("two_normals", "o=mul(m,p); v=reflect(-(e-p.xyz),normalize(n)); k=c*max(dot(normalize(mul(q,n)),l),0); u=n; f=s;"),
        ("copied", "o=mul(m,p); v=normalize(mul(q,n)); u=mul(q,n); k=c; f=length(e-p.xyz);"),
        ("read_back", "o=mul(m,p); v=normalize(n); u=normalize(e-p.xyz); f=dot(normalize(n),normalize(e-p.xyz)); k=c*b;"),
        ("read_signed", "o=mul(m,p); v=normalize(mul(q,n)); u=normalize(e-p.xyz); k=float4(reflect(-normalize(e-p.xyz),normalize(mul(q,n))),s); f=o.z;"),
        ("two_lanes", "o=mul(m,p); v=mul(q,n); u=e-p.xyz; f=o.w; k=float4(reflect(-(e-p.xyz),mul(q,n)).xy*0.5+0.5,s,1);"),
        ("changed", "p.xy+=h.xy*s; o=mul(m,p); v=normalize(n); u=p.xyz*d.xyz+e; k=float4((b*saturate(dot(normalize(n),l))).rgb,h.w); f=exp(-o.w*h.z);"),
        # Clamps that are computed together, and colors that change in some lanes after all four were there.
        ("clamped", "o=mul(m,p); v=n; u=e; k=c*(b+d*saturate(dot(n,l))); f=saturate((o.w-h.x)*h.y);"),
        ("clamped_beside", "o=mul(m,p); v=n; u=e; f=max(o.z*h.x+h.y,0); k=b*max(dot(n,l),0);"),
        ("two_lights", "o=mul(m,p); v=n; u=e; k=c*saturate(dot(n,l)); k.rgb+=d.rgb*saturate(dot(n,e)); f=s;"),
        ("rim", "o=mul(m,p); v=n; u=normalize(e-p.xyz); k=(b+d*max(dot(n,l),0))*h; k.rgb+=h.rgb*pow(1-saturate(dot(n,normalize(e-p.xyz))),3); f=o.z;"),
        ("added", "o=mul(m,p); v=n; u=e; k=c*b; k.rgb+=d.rgb; f=c.w;"),
        ("added_attribute", "o=mul(m,p); v=n; u=e; k=h+b*dot(n,l); k.rgb+=c.rgb; f=o.w;"),
        ("number_color", "o=mul(m,p); v=n; u=e; k=max(dot(n,l),0); k.rgb+=d.rgb*c.y; f=s;"),
        ("dotted_color", "o=mul(m,p); v=n; u=e; k=dot(n,l); k.rgb+=d.rgb*c.y; f=s;"),
        ("mixed_number", "o=mul(m,p); v=n; u=e; k=saturate(dot(n,l)); k.rgb=lerp(k.rgb,d.rgb,c.y); f=s;"),
        ("tinted", "o=mul(m,p); v=n; u=e; k=c*dot(n,l); k.rgb*=d.rgb; f=s;"),
        ("scaled_alpha", "o=mul(m,p); v=n; u=e; k=h+b*dot(n,l); k.a*=s; f=s;"),
        # Outputs that begin in the second register of a pair, and others that read them.
        ("copied_behind", "o=mul(m,p); v=e-p.xyz; u=n; k=c; f=o.z;"),
        ("number_behind", "o=mul(m,p); v=n; u=c.rgb; k=c; f=h.y;"),
        ("read_behind", "o=mul(m,p); u=n*c.rgb; v=u*n+e; k=b; f=c.y;"),
        ("squared_behind", "o=mul(m,p); u=n*c.rgb+n; v=u*u; k=float4(u*c.rgb,s); f=s;"),
        ("turned_behind", "o=mul(m,p); u=mul(q,n); v=u*c.rgb; k=float4(u*0.5+0.5,1); f=o.w;"),
        ("reflected_behind", "o=mul(m,p); v=normalize(mul(q,n)); u=reflect(-normalize(e-p.xyz),v); k=c*s; f=n.x*s;"),
        # Cubes, squares and clamps that share registers with the rows of the position.
        ("rim_changed", "p.xyz+=n*h.w; o=mul(m,p); v=normalize(n); u=e; k=c*(dot(v,l)*0.5+0.5); k.rgb+=d.rgb*pow(1-saturate(dot(v,e-p.xyz)),3); f=exp(-o.w*h.x);"),
        ("rim_turned", "o=mul(m,p); v=normalize(mul(q,n)); u=normalize(e-p.xyz); k=b+d*max(dot(v,l),0); k.rgb+=d.rgb*pow(1-saturate(dot(v,u)),3); f=saturate((o.w-h.x)*h.y);"),
        ("chained_colors", "o=mul(m,p); v=n; u=p.xyz; k=c*b*d*s; k.a=c.a; f=exp(-o.w*h.x*o.w);"),
        ("uniform_color", "o=mul(m,p); v=n*s; u=e; k=b*float4(d.rgb,s); f=s;"),
        # Positions that move with a sine or change in some lanes, and world positions that leave the internal registers.
        ("wave", "p.y+=sin(p.x*h.x+s)*h.y; o=mul(m,p); v=normalize(n); u=e-p.xyz; k=c*max(dot(v,l),0); f=o.w*h.x+h.y;"),
        ("wave_rows", "p.y+=sin(p.x*h.x+s)*h.y; o=mul(p,m); v=mul((float3x3)r,n); u=p.xyz; k=b; f=saturate((o.w-h.x)*h.y);"),
        ("wave_point", "p.y+=sin(p.x*h.x+s)*h.y; o=mul(m,float4(p.xyz,1)); v=normalize(n); u=e-p.xyz; k=float4(reflect(-u,v),1); f=s;"),
        ("wave_world", "p.y+=cos(p.x*h.x+s)*h.y; float4 a=mul(r,p); o=mul(m,a); v=normalize(mul((float3x3)r,n)); u=e-a.xyz; k=c*max(dot(v,l),0); f=o.z;"),
        ("moved_point", "p.xy+=h.zw; o=mul(m,float4(p.xyz,1)); v=e-p.xyz; u=p.xyz-e; k=c; f=dot(p.xyz,n);"),
        ("scaled_lanes", "p.xy*=s; o=mul(m,p); v=e-p.xyz; u=p.xyz*h.w; k=c; f=o.z;"),
        ("world_reflected", "float4 a=mul(r,p); o=mul(m,a); v=normalize(n); u=reflect(-(e-a.xyz),v); k=c; f=exp(-o.w*h.x);"),
        ("world_turned", "float4 a=mul(r,p); o=mul(m,a); v=normalize(mul(q,n)); u=reflect(-(e-a.xyz),v); k=c*max(dot(v,l),0); f=o.z;"),
        ("color_beside_alpha", "o=mul(m,p); v=b.rgb*e; u=n; k=float4(b.rgb*e*max(dot(n,l),0),c.a*s); f=s;"),
        ("color_beside_uniform", "o=mul(m,p); v=n; u=e; k=float4((b.rgb+e)*max(dot(n,l),0),c.x*s); f=s;"),
    ):
        yield f"registers_{name}", "vertex", (
            "void main(float4 p : POSITION, float3 n : NORMAL, float4 c : COLOR0, uniform float4x4 m, uniform float4x4 r, uniform float3x3 q, "
            "uniform float4 b, uniform float4 d, uniform float4 h, uniform float3 l, uniform float3 e, uniform float s, "
            f"out float4 o : POSITION, out float3 v : TEXCOORD0, out float3 u : TEXCOORD1, out float4 k : COLOR0, out float f : TEXCOORD2) {{ {text} }}")
    # Colors that share an operation with their alpha. A factor of the alpha moves to the other side when the program has read it before.
    for name, text in (
        ("color_last", "k.rgb=(c*max(dot(n,l),0)).rgb; k.a=c.a*s; t=uv; f=c.y;"),
        ("color_uniform", "k.rgb=(b*(dot(n,l)*0.5+0.5)).rgb; k.a=c.a*s; t=uv+g*s; f=c.x;"),
        ("color_shared", "t=uv*s; k.rgb=(c*saturate(dot(n,l))).rgb; k.a=c.a*s; f=s*g.y;"),
        ("color_signs", "k.rgb=(-c*b*abs(dot(n,l))).rgb; k.a=-c.a*abs(s); t=uv*g; f=b.w;"),
        ("color_alphas", "f=s*g.x; k=float4(b.rgb*e*max(dot(n,l),0),b.w*d.w); t=uv*b.xy+b.zw;"),
        ("color_plain", "t=uv; k=float4(b.rgb,d.w*s); f=o.w;"),
        ("color_products", "f=1; k.rgb=c.rgb*b.rgb*dot(normalize(n),l); k.a=c.a*b.w; t=uv+g*d.y;"),
        ("color_turn", "k.rgb=c.rgb*(b.rgb+d.rgb*dot(n,l)); k.a=h.w; t=g; f=uv.x*(s*g.y);"),
    ):
        yield name, "vertex", (
            "void main(float4 p : POSITION, float3 n : NORMAL, float2 uv : TEXCOORD0, float4 c : COLOR0, uniform float4x4 m, uniform float4 b, "
            "uniform float4 d, uniform float4 h, uniform float3 l, uniform float3 e, uniform float2 g, uniform float s, "
            f"out float4 o : POSITION, out float4 k : COLOR0, out float2 t : TEXCOORD0, out float f : TEXCOORD1) {{ o=mul(m,p); {text} }}")
    yield "chained_lookups", "fragment", fragment("float2 g=uv; " + "g=tex2D(s,g+g.yx*0.5).xy; "*4 + "return float4(g,a.xy);", 2, True)
    for name, text in (
        ("texel", "if (b.x>0) return tex2D(s,uv)*a; return b;"),
        ("texels", "if (b.x>0) return tex2D(s,uv*2)*a; return tex2D(s,uv*2)*b;"),
        ("fallback", "if (uv.x>b.x) return (tex2D(s,uv)+a)*b; return a;"),
    ):
        yield f"returned_{name}", "fragment", (
            "float4 main(float2 uv : TEXCOORD0, float4 a : COLOR0, uniform float4 b, uniform sampler2D s) : COLOR "
            f"{{ {text} }}")
    # Coordinates that the shader computes before the read.
    for name, text in (
        ("offset", "return tex2D(s,uv*0.5+float2(0.25,-0.01));"),
        ("swapped", "return tex2D(s,uv.yx);"),
        ("uniform", "return tex2D(s,uv*a.xy+b.xy);"),
        ("tinted", "return tex2D(s,uv+a.zw)*b;"),
        ("chained", "float4 c=tex2D(s,uv); return tex2D(s,c.xy);"),
        ("chained_tint", "float4 c=tex2D(s,uv+a.xy); return tex2D(s,c.yz*0.5)*b;"),
        ("branch", "if (uv.x<a.x) return b; return tex2D(s,uv*2.0);"),
        ("two", "return tex2D(s,uv*2.0)+tex2D(s,uv+a.xy);"),
        ("slopes", "return float4(ddx(uv),ddy(uv*2.0));"),
        ("slope_lane", "return b*ddx(uv.x)+tex2D(s,uv);"),
    ):
        yield f"dependent_{name}", "fragment", fragment(text, 2, True)
    # A comparison with the product of two lookups reads floats, and every lane of a color that is computed in parts
    # reaches the output behind a discard.
    for name, text in (
        ("compared_product", "float4 c=tex2D(s,uv)*tex2D(s,uv.yx); if (c.w>0.5) c.xyz=float3(0.5,0.25,1); return c*a;"),
        ("compared_sum", "float4 c=tex2D(s,uv)+tex2D(s,uv.yx); if (c.x<=0.3) c=b; return c;"),
        ("compared_lane", "float4 c=tex2D(s,uv)*tex2D(s,uv.yx); if (c.z>1) c.xyz=float3(0.5,0.25,1); return c;"),
        ("chosen_by_product", "float4 c=tex2D(s,uv)*tex2D(s,uv.yx); return c.w>0.5 ? a : b;"),
        ("tested_sum", "float4 c=tex2D(s,uv); c.xyz=c.xyz*b.w+a.xyz; if (c.w<a.w) discard; return c;"),
        ("tested_alpha_sum", "float4 c=tex2D(s,uv); c.xyz*=c.w; c.xyz+=a.xyz; if (c.w<b.w) discard; return c;"),
        ("tested_difference", "float4 c=tex2D(s,uv); c.xyz*=tex2D(s,uv.yx).xyz; c.xyz=1-c.xyz; clip(c.w-0.5); return c;"),
    ):
        yield f"condition_{name}", "fragment", fragment(text, 2, True)
    # Vectors that are put together from the lanes of several textures.
    video = ("uniform sampler2D s; uniform sampler2D m; uniform sampler2D n; uniform float3x3 k; uniform float3 l; uniform float4 a; "
             "float4 main(float2 uv : TEXCOORD0) : COLOR { %s }")
    for name, text in (
        ("row_matrix", "float3 c=float3(tex2D(s,uv).x,tex2D(m,uv).x-0.5,tex2D(n,uv).x-0.5); return float4(mul(c,k),1);"),
        ("row_limited", "float3 c=float3(1.164*(tex2D(s,uv).x-0.0625),tex2D(m,uv).wx-0.5); return float4(mul(c,k),1);"),
        ("single_lanes", "float3 c=float3(tex2D(s,uv).x,tex2D(m,uv).xy); c.x=1.164*(c.x-0.0625); c.yz-=0.5; "
                         "return float4(c.x+1.596*c.z,c.x-0.391*c.y-0.813*c.z,c.x+2.018*c.y,1);"),
        ("plain_lane", "float y=tex2D(s,uv).x; float2 c=tex2D(m,uv).xy-0.5; return float4(y+1.4*c.y,y-0.3*c.x,y,1);"),
        ("crossed_words", "float3 c=float3(tex2D(s,uv).yz,tex2D(m,uv).w); return float4(c*l,1);"),
        ("matrix_words", "float3 c=float3(tex2D(s,uv).w,tex2D(m,uv).xy); return float4(mul(k,c),1);"),
        ("three_offsets", "float3 c=float3(tex2D(s,uv).x,tex2D(m,uv).y,tex2D(n,uv).z)-float3(0,0.5,0.25); return float4(c*l,a.w);"),
        ("offset_lookup", "float2 o=float2(tex2D(s,uv).x,tex2D(m,uv).x)*2-1; return tex2D(n,uv+o*a.xy);"),
        ("exchanged_sum", "float2 o=uv.yx-a.x; return float4(o,a.x,1)*a;"),
    ):
        yield f"video_{name}", "fragment", video % text
    # An if that changes some lanes of a color which was computed before it.
    for name, text in (
        ("kept_alpha", "float4 c=tex2D(s,uv)*b; c.xyz=1-c.xyz; if (c.w>0.5) c.xyz=a.xyz; return c;"),
        ("kept_function", "float4 c=tex2D(s,uv); c.xyz=pow(abs(c.xyz),b.x); if (c.w>a.w) c.xyz=b.xyz; return c*a;"),
        ("scaled_twice", "float4 c=tex2D(s,uv); c.xyz*=a.x; if (uv.x>0.5) c.xyz*=b.x; return c;"),
        ("scaled_alpha", "float4 c=tex2D(s,uv)*b; c.xyz=1-c.xyz; if (uv.x>a.w) c.xyz*=uv.x; return c;"),
        ("product_alpha", "float4 c=tex2D(s,uv)*tex2D(s,uv.yx); c.xyz=1-c.xyz; if (c.w>0.5) c.xyz=b.xyz; return c*a;"),
        ("moved_body", "float4 c=tex2D(s,uv); float k=uv.x*a.x; c.xyz=c.xyz*b.xyz+a.xyz; if (uv.y>0.5) c.xyz*=k; return c;"),
    ):
        yield f"changed_{name}", "fragment", fragment(text, 2, True)
    for i in range(count):
        make = (color_sum, interface, mixed, texture_sum, branch, matrix_chain, interface, color_sum)[i % 8]
        prefix = "desktop_random" if make == mixed else "random"
        yield f"{prefix}{i}", "vertex" if make in (matrix_chain, interface) else "fragment", make(random.Random(i))


def values(program, stage, pick):
    """Choose finite inputs from the parsed declarations."""
    # A narrow range makes equal operands of a comparison likely.
    top, unit = pick.choice(((24, 8), (24, 8), (3, 2)))
    numbers = lambda n: [pick.randint(1, top) / unit * pick.choice((1, 1, -1)) for _ in range(n)]
    uniforms, inputs = {}, {}

    def shaped(kind):
        if kind == "bool":
            return pick.random() < 0.5
        if kind == "int":
            return pick.randint(0, 4)
        if re.fullmatch(r"float[234]x[234]", kind):
            return [numbers(int(kind[-1])) for _ in range(int(kind[-3]))]
        return numbers(int(kind[-1])) if kind[-1].isdigit() else numbers(1)[0]

    def padded(value):
        """Rebuilt interfaces can declare the unread lanes of a register."""
        value = value if isinstance(value, list) else [value]
        return value + [0.0, 0.0, 0.0, 1.0][len(value):]

    for kind, name, size, semantic, qualifiers in program.functions["main"][1]:
        if kind == "sampler2D" or "out" in qualifiers:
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


def batch(folder, *args):
    # A missing output marks a rejected source.
    try:
        return subprocess.run([cli, "batch", *args], cwd=folder, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        raise RuntimeError(f"batch {' '.join(args)} does not come to an end") from None


def compare(name, stage, program, shown, tolerance, samples, undefined=False):
    """Evaluate the source next to one decompiled text. undefined accepts any result
    where the source has none, as for a power of a negative number."""
    rebuilt = Parser(shown)
    pick = random.Random(name)
    done = discarded = 0
    for _ in range(40 * samples):
        uniforms, inputs = values(program, stage, pick)
        if name in ("countdown_f", "falloff_f"):
            uniforms = {k: [abs(x) for x in v] for k, v in uniforms.items()}
        try:
            expected = run(program, uniforms, inputs)
        except RuntimeError as error:
            if str(error) != "evaluation limit":
                raise
            continue  # The loop does not end for these inputs. Draw others.
        actual = run(rebuilt, uniforms, inputs)
        if "discard" not in expected and "discard" not in actual:
            # The header has two components at least for a coordinate, and the
            # SDK copies the register behind a single uniform lane as well.
            for key, value in expected.items():
                if len(value) == 1 and len(actual.get(key, ())) == 2:
                    actual[key] = actual[key][:1]
            if undefined:
                actual = {key: [x if math.isnan(x) else y for x, y in zip(expected[key], value)]
                          if len(expected.get(key, ())) == len(value) else value for key, value in actual.items()}
        if not close(expected, actual, tolerance):
            raise RuntimeError(f"expected {expected}, got {actual}\n{uniforms} {inputs}")
        if "discard" in expected:
            discarded += 1  # Draw more, the outputs are to be compared as well.
            continue
        done += 1
        if done == samples:
            return
    if done + discarded < samples:
        raise RuntimeError(f"only {done} of {samples} inputs end the loops")


def check(cases, unsupported=UNSUPPORTED, tolerance=1e-4, samples=6, digests=None, undefined=False):
    """Compare both compiler modes with the sources. digests maps names to the
    first digits of the SHA-256 of a complete --sdk-header file."""
    outcome = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        for name, stage, text in cases:
            (folder / stage).mkdir(exist_ok=True)
            (folder / stage / f"{name}.cg").write_text(text, newline="\n")  # the file stores a hash of the source
        log = {}
        for stage in {stage for _, stage, _ in cases}:
            for mode, flags in (("default", []), ("header", ["--sdk-header"])):
                out = f"{mode}-{stage}"
                log[mode, stage] = batch(folder, "compile", stage, "--stage", stage, "-o", out, *flags).stderr
                for target in ("cg", "glsl"):
                    done = batch(folder, "decompile", out, "--target", target, "-o", f"{out}-{target}")
                    if done.returncode and any((folder / out).glob("*.gxp")):
                        raise RuntimeError(done.stderr)
        for name, stage, text in cases:
            program = Parser(text)
            for mode in ("default", "header"):
                if mode == "header" and name.startswith("desktop_"):
                    continue
                binary = folder / f"{mode}-{stage}" / f"{name}.cg.gxp"
                if name.startswith("desktop_random") and not binary.exists():
                    outcome["skipped"] += 1
                    continue
                if binary.exists() == (name in unsupported[mode]):
                    raise RuntimeError(f"{name} {mode}: {'now supported' if binary.exists() else 'rejected'}\n"
                                       f"{text}\n{log[mode, stage]}")
                if not binary.exists():
                    outcome["unsupported"] += 1
                    continue
                if mode == "header" and digests and name in digests:
                    if not hashlib.sha256(binary.read_bytes()).hexdigest().startswith(digests[name]):
                        raise RuntimeError(f"SDK binary mismatch for {name}: {text}")
                    outcome["exact"] += 1
                for target in ("cg", "glsl"):
                    suffix = (".vert" if stage == "vertex" else ".frag") + (".cg" if target == "cg" else "")
                    shown = (folder / f"{mode}-{stage}-{target}" / (binary.name + suffix)).read_text()
                    calls = len(re.findall(r"\b(?:tex2D(?:lod|bias)?|texture(?:Lod)?)\(", shown))
                    if calls > len(re.findall(r"\btex2D(?:lod|bias)?\(", text)) and "for" not in text:
                        raise RuntimeError(f"{name}: repeated texture call\n{text}\n{shown}")
                    try:
                        compare(name, stage, program, shown, tolerance, samples, undefined)
                    except (RuntimeError, SyntaxError) as error:
                        raise RuntimeError(f"{name} {mode} {target}: {error}\n{text}\n{shown}") from error
                outcome[mode] += 1
    return outcome


def check_all(cases, function=check, size=48):
    """Run the cases in groups, one folder and a few processes for each."""
    cases = list(cases)
    with ProcessPoolExecutor(WORKERS) as pool:
        return sum(pool.map(function, [cases[i:i + size] for i in range(0, len(cases), size)]), Counter())


if __name__ == "__main__":
    total = check_all(sources())
    print(", ".join(f"{total[key]} {key}" for key in ("default", "header", "unsupported", "skipped")))
    # The desktop compiler still rejects many of the mixed fragments, but not most of them.
    if total["skipped"] > count // 16:
        raise RuntimeError("The desktop compiler rejects more generated fragments than before")
