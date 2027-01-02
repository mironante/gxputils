"""Generated sources for the vector schedules in src/compiler.

The families follow the rules noted in pairs.h, inputs.h and branches.h. Each
one varies a single decision of the SDK compiler, such as operand order, lane
selection or register placement. Names count the cases of a family and enter
the binaries, so record the digests again after changing a family.
"""
import re
from itertools import combinations, permutations, product

LANES = "xyzw"


def vertex(expression, width=4):
    return "vertex", ("uniform float4 a; uniform float4 b; uniform float4 c; "
                      f"float4 main(float{width} p : POSITION) : POSITION {{ return {expression}; }}")


def body(text):
    return "fragment", f"uniform float4 a; uniform float4 b; uniform float4 c; float4 main() : COLOR {{ {text} }}"


def color(expression):
    return body(f"return {expression};")


def shaded(params, expression, sampler=False):
    texture = "uniform sampler2D s : TEXUNIT0; " if sampler else ""
    return "fragment", (f"uniform float4 a; uniform float4 b; {texture}"
                        f"float4 main({params}) : COLOR {{ return {expression}; }}")


def position(params, expression):
    return "vertex", f"uniform float4x4 m; uniform float4 z; float4 main({params}) : POSITION {{ return {expression}; }}"


def arithmetic():
    operands = ["p", "a", "b", "p.x", "p.w", "a.x", "a.w", "0.5", "0.3"]
    for op, x, y in product("*+-", operands, operands):
        if {x, y} & {"p", "p.x", "p.w"} and {x, y} & {"p", "a", "b"}:
            yield vertex(x + op + y)
    operands = ["a", "b", "a.x", "b.w", "0.5", "0.3", "1"]
    for op, x, y in product("*+-", operands, operands):
        if {x, y} & {"a", "b"}:
            yield color(x + op + y)


def multiply_add():
    for x, y, z in product(("p", "a", "b"), ("p", "b", "p.y", "b.z", "0.5", "0.3"), ("p", "c", "p.x", "c.y", "1", "0.7")):
        if "p" in (x, y, z) and ((x, y, z).count("p") < 2 or z == "c"):
            yield vertex(f"{x}*{y}+{z}")
    for x, y, z in product("ab", ("b", "a", "b.z", "b.w", "a.y", "0.5", "0.3"), ("c", "a", "c.y", "c.x", "0.5", "0.7")):
        if x != y:
            yield color(f"{x}*{y}+{z}")
    operands = (("p", "a", "b"), ("p", "a.x", "b"), ("p", "0.5", "b"), ("p", "a", "0.5"), ("p", "0.5", "0.5"),
                ("a", "p.x", "b"), ("p", "0.3", "0.7"), ("p", "2", "1"), ("a", "p", "p"), ("p", "a", "p.x"))
    for shape in ("{2}+{0}*{1}", "{0}*{1}-{2}", "{2}-{0}*{1}", "{1}*{0}+{2}"):
        for x in operands:
            yield vertex(shape.format(*x))
    for text in ("c+a*b", "c*a+b", "b*c+a", "a*b-c", "c-a*b", "a-b*c", "a*b.x-c", "c-a*b.x", "a*b-0.5", "0.5-a*b",
                 "1-a*b", "a*b-1", "a*2-1", "a*0.5+0.5", "a*0.3-0.3", "a*0.3+0.3", "a.wzyx*b+c", "a*b.wzyx+c",
                 "a.wzyx*b.x+c", "a.wzyx*0.3+c", "a.yxwz*b+c", "a.xyzz*b+c", "a.xxyy*b+c", "a.xyxy*b.xyxy+c.xyxy",
                 "a*b+c.wzyx", "a.wzyx*b.wzyx+c"):
        yield color(text)
    for text in ("p.wzyx*a+b", "p.wzyx*a.x+b", "p.wzyx*2.0+a", "p.wzyx*a+0.3", "p.yxwz*a+b", "p.xyzz*a+b",
                 "p.xxyy*a+b", "p.wzyx*a-b", "p.xyxy*a+b", "p*a.zwxy+b", "p*a+b.zwxy", "p.xyxy*a.xyxy+b.zwzw",
                 "p*a.wzyx+b", "p*a+b.wzyx", "a-p.wzyx*b"):
        yield vertex(text)


def constants():
    for value in ("0", "1", "2", "3", "4", "8", "16", "32", "0.5", "0.25", "0.125", "0.0625", "0.75", "1.5", "6", "10",
                  "100", "255", "3.14159265", "6.2831853", "2.7182818", "1.41421356", "0.70710678", "0.31830989",
                  "1e-3", "1024", "0.33333333", "0.69314718", "0.36787944", "1.57079633", "0.78539816", "-0.5", "-2"):
        yield color("a*" + value)
        yield color("a+" + value)
        yield color(value)
        yield vertex(value)
        yield vertex("p*" + value)
        yield vertex("p+" + value)
        yield vertex("p*a+" + value)


def swizzles():
    for lanes in map("".join, product(LANES, repeat=4)):
        yield vertex(f"p.{lanes}*a")
        yield vertex("p." + lanes)
        yield color("a." + lanes)
    for lanes in [*map("".join, permutations(LANES)), "xyxy", "zwzw", "xxyy", "zzww", "xyzx", "xyzz", "yzww", "xxyz",
                  "xxzz", "xyxz", "yyzz", "xzxz", "ywyw", "zzxy", "wwwx", "xyww", "yyxx", "xxzw", "zwxx", "yyww"]:
        yield color(f"a.{lanes}*b")
        yield color(f"a+b.{lanes}")
        yield vertex(f"p*a.{lanes}")
        yield vertex(f"a-p.{lanes}")
    for text in ("p.wzyx*2.0", "p.wzyx*0.3", "p.wzyx*a.x", "p-a.wzyx", "p-a.xxyy", "a.zzzz-p", "p.wzyx-a.wzyx",
                 "p.xyxy*a.zwzw", "p.xyxy+a.xyxy", "p.xyxy*a.wzyx", "p.xxyy*a.zwzw", "-p", "-p.yyyy", "-p.xyxy",
                 "-p.yxwz", "-p.wzyx", "-a", "-a.wzyx", "p.wzyx-a", "p.wzyx*a.wzyx"):
        yield vertex(text)
    for text in ("a.wzyx*b.wzyx", "a.wzyx*b.yxwz", "a.xyxy*b.xyxy", "a.xyxy*b.wzyx", "a.wzyx*2.0", "a.wzyx*b.x",
                 "a.wzyx-b.wzyx", "-a.wzyx", "a-b.zzzz", "b.wwww-a", "a.xxyy*b.xxyy", "(a*b).wzyx", "(a*b).xyxy",
                 "a.wzyx-b", "(a+b).xxxx", "(a*b+c).wzyx"):
        yield color(text)


def constructors():
    for lanes in ("$.xyz,1", "$.xyz,0", "$.xyz,2", "$.xyz,0.5", "$.xy,0,1", "$.zw,0,1", "$.xy,1,1", "$.xy,0.5,1",
                  "$.x,0,0,1", "$.y,0,0,1", "$.z,0,0,1", "0,$.y,0,1", "0,$.x,0,1", "0,0,$.x,1", "0,0,$.z,1", "1,$.xyz",
                  "0,$.yzw", "1,1,$.xy", "0,1,$.zw", "1,$.xy,1", "$.zyx,1", "$.xzy,1", "$.yxz,1", "$.yzw,1", "$.xxx,1",
                  "$.yyy,1", "$.zzz,1", "$.www,1", "$.xx,0,1", "$.x,1,$.y,1", "$.x,0,$.z,1", "$.xzw,0", "$.xyw,1",
                  "0,$.xw,1", "$.xyx,1", "$.xxy,1", "$.w,$.xy,1"):
        yield color(f"float4({lanes.replace('$', 'a')})")
        yield vertex(f"float4({lanes.replace('$', 'p')})")
    for lanes in ("a.xy,0,1", "a.xyz,1", "a.x,0,0,1", "1,a.xyz", "p.xyz,a.x", "p.xyz,a.w", "p.xyz,0.3", "p.xy,a.zw",
                  "a.xy,p.zw", "p.zw,a.xy", "p.zw,a.xx", "p.x,a.yzw", "p.xx,a.xx", "p.yx,a.yx", "p.xy,-1,1",
                  "0,0,0,0", "1,1,1,1", "a.xyz,p.w", "p.xy,a.x,1", "0.5,0.5,0,1", "-p.xyz,1", "p.xyz,4", "p.xyz,0.25", "p.xyz,16", "a.xyz,4", "a.xyz,3"):
        yield vertex(f"float4({lanes})")


def chains():
    for text in ("(a*b)*p", "p*(a*b)", "(a+b)*p", "p*(a+b)", "(a+b)*p.x", "p.x*(a*b)", "(a*b)*p.x", "(a*b)+p",
                 "p+(a+b)", "a+p+b", "a*p*b", "(a*2.0)*p", "p*(a*2.0)", "p*a*2.0", "p*2.0*a", "a*b.x*p", "p*b.x*a",
                 "a.wzyx*b+p", "p*a*c+b"):
        yield vertex(text)


def flat_positions():
    for text in ("p,0,1", "p,1,0", "p,0.5,1", "p,0.3,1", "p,0,0", "p.yx,0,1", "p*a.xy,0,1", "a.xy*p,0,1", "p+a.xy,0,1",
                 "p-a.xy,0,1", "p*a.xy+a.zw,0,1", "p*a.zw+a.xy,0,1", "p*a.xy+b.xy,0.5,1", "a.xy*p+b.zw,1,1",
                 "b.xy+p*a.xy,0,1", "p*2-1,0,1", "p*a.xy-1,0,1", "p*a.xy-b.xy,0,1", "b.xy-p*a.xy,0,1", "p*p,0,1",
                 "p.x,0,p.y,1", "a.xy-p,0,1", "p*2.0,0,1", "p*a.x,0,1", "-p,0,1", "p*a.xy,a.zw"):
        yield vertex(f"float4({text})", 2)
    for width, text in ((2, "p,0,1"), (2, "p,0.5,1"), (2, "p,1,1"), (3, "p,1"), (4, "p.xy,0,1"), (2, "p+z.xy,0,1"),
                        (2, "p*z.xy+z.zw,0,1"), (2, "p*z.xy,0.5,1"), (2, "p,0.3,1"), (2, "p,z.x,1"), (4, "p")):
        yield position(f"float{width} p : POSITION", f"mul(m,float4({text}))")
    for width, text in ((3, "p.xy*z.xy+z.zw,0,1"), (3, "p.xy*z.xy+z.zw,p.z,1"), (3, "p*z.xyz,1"), (3, "p*z.w+z.xyz,1")):
        yield position(f"float{width} p : POSITION", f"float4({text})")


FIELDS = {"p": ("p", "float4", "POSITION"), "c": ("c", "float4", "COLOR0"), "d": ("d", "float4", "COLOR1")}
FIELDS.update({str(i): (f"t{i}", f"float{width}", f"TEXCOORD{i}") for i, width in enumerate((2, 2, 2, 2, 4, 3, 2, 4, 2, 2))})


def interface(order, position="p", width=4, color="c"):
    """Pass attributes, declared in any order, to outputs in semantic order."""
    inputs = [(FIELDS[k][0], f"float{width}" if k == "p" else FIELDS[k][1], FIELDS[k][2]) for k in order]
    outputs = [field for key, field in FIELDS.items() if key in order]
    members = " ".join(f"{kind} {name} : {semantic};" for name, kind, semantic in outputs)
    params = ", ".join(f"{kind} {name} : {semantic}" for name, kind, semantic in inputs)
    values = {"p": position, "c": color}
    copies = " ".join(f"o.{name} = {values.get(name, name)};" for name, _, _ in outputs)
    return "vertex", (f"uniform float4x4 m; uniform float4 z; struct Output {{ {members} }}; "
                      f"Output main({params}) {{ Output o; {copies} return o; }}")


def interfaces():
    for group in ("p0c", "pcd", "p01"):
        yield from map(interface, map("".join, permutations(group)))
    # A fixed sample of longer attribute lists.
    keys = sorted(FIELDS)
    state = 7
    for _ in range(100):
        order = list(keys)
        for i in range(len(order)-1, 0, -1):
            state = (state*1103515245 + 12345) % 2**31
            j = (state >> 16) % (i+1)
            order[i], order[j] = order[j], order[i]
        count = 3 + state % 5
        order = [key for key in order if key != "p"][:count]
        order.insert(state % (count+1), "p")
        yield interface("".join(order))
    for order in ("p0", "0p", "pc", "cp", "pc0", "p0c"):
        for width, text in ((4, "mul(m,p)"), (3, "mul(m,float4(p,1))"), (2, "mul(m,float4(p,0,1))"), (3, "float4(p,1)"),
                            (2, "float4(p,0,1)"), (2, "float4(p*z.xy+z.zw,0,1)"),
                            (2, "mul(m,float4(p*z.xy+z.zw,0,1))")):
            yield interface(order, text, width)
            if "c" in order and width != 3:
                yield interface(order, text, width, "c*z")


def varyings():
    c, d, t, u = "float4 c : COLOR0", "float4 d : COLOR1", "float2 uv : TEXCOORD0", "float4 u : TEXCOORD1"
    for params, texts in (
            (c, ("c", "c*a", "a*c", "c+a", "c*a+b", "c-a", "a-c", "c*0.5", "c*a.x", "c*c", "a", "c*a.w+b", "c*0.5+0.5",
                 "c*2-1", "1-c", "c*a*b", "c*(a+b)", "c*a+c", "float4(c.xyz,1)", "c*c.w", "c+0.3", "c*0.3", "c*a-b",
                 "b-c*a", "c*a+0.5", "-c", "c.wzyx*a", "c*a.wzyx", "c*a.xyxy", "c*a.xxyy", "a.wzyx*c", "c.xyxy*a",
                 "a*c.xyxy", "c.wzyx", "c.xxyy", "c.xxxx*a", "a.x*c", "a.xyxy+c", "c.wzyx+a", "c.wzyx-a", "c-a.wzyx",
                 "c.wzyx*a+b", "c*c.wzyx", "c.wzyx*0.5", "c.xxyy*0.5", "c.xxyy*a.x", "(c+a)*b", "c+a+b",
                 "float4(c.xyz*a.xyz,c.w)", "c*a.wzyx+b")),
            (d, ("d", "d*a")), (f"{c}, {d}", ("c*d", "c+d", "c*a+d", "d*a+c", "c*d+a", "c", "d")),
            (f"{d}, {c}", ("c*a+d", "c*d")), (u, ("u", "u*a", "u*a+b")), (f"{c}, {t}", ("c*uv.x", "c+uv.y")),
            (t, ("uv.xyxy", "float4(uv,0,1)", "a*uv.x", "a+uv.y")),
            ("float3 v : TEXCOORD0", ("float4(v,1)",)), ("float3 v : COLOR0", ("float4(v,1)",))):
        for text in texts:
            yield shaded(params, text)


def samples():
    uv, c = "float2 uv : TEXCOORD0", "float4 c : COLOR0"
    for text in ("$", "$*uv.xyxy", "$*uv.yxyx", "$*uv.xxyy", "$*uv.xyyx", "uv.xyxy*$", "$+uv.xyxy", "$*uv.xyyy", "$*0.5",
                 "$*a.x", "$*a.w+b", "$*a", "a*$", "$+a", "$-a", "a-$", "$*a+b", "$*a-b", "b-$*a", "$*(a+b)", "$*a*b",
                 "$.wzyx", "$.xxxx", "$*$", "float4($.xyz,1)", "1-$", "$*2", "$*0.3", "$+0.5", "$-0.5", "0.5-$", "$+0.3",
                 "$*0.5+0.5", "$*2-1", "$*0.3+0.7", "$*0.5+a", "$*a+0.5", "-$", "$*$+a", "$*a.x+b.y", "$*a.x+a.y",
                 "$.xxyy", "$.zzzz", "$.wwww", "$.yxwz", "$.xyzx", "float4($.xyz,0)", "float4($.xyz,0.5)", "$*a+a",
                 "$*a*2", "$.xxxx*a", "$.wzyx*a", "$*a.wzyx", "$*a.xyxy", "$*a.xxyy", "$*uv.yyxx", "$*uv.yyyy",
                 "$*uv.xxxx", "$+uv.yxyx", "$-uv.xyxy", "uv.xyxy-$", "$*uv.xyxy+a", "$*a+uv.xyxy", "$*0.25", "$*4", "$*8",
                 "$*0.125", "$*3.0", "$+1", "$-1", "1+$", "$*-1", "$*-2", "2-$", "$*0.25+1", "$*1.5+0.1", "1-$*2",
                 "1-$*0.5", "$*4-$", "$+$", "$*0.5-1", "$.wzyx*0.5", "0.5*$", "-$+1", "$-$*0.5", "$*2+b", "b-$*2",
                 "$*2-b", "$.xyxy", "$.zwzw", "$.xzyw", "$.yyxx", "$*$*a", "float4($.xyz*a.xyz,1)", "float4($.xyz,a.w)",
                 "($+a)*b", "$*0.5*a"):
        yield shaded(uv, text.replace("$", "tex2D(s,uv)"), True)
    for params in (f"{c}, {uv}", f"{uv}, {c}"):
        for text in ("$*c", "c*$", "$+c", "$*c+a", "$", "$*c*a", "float4($.xyz*c.xyz,c.w)", "$*c.w"):
            yield shaded(params, text.replace("$", "tex2D(s,uv)"), True)


def branches():
    for op in (">", "<", ">=", "<=", "==", "!="):
        yield body(f"if (a.x{op}b.x) return a; return b;")
        yield body(f"if (a.x{op}0.5) return a; return b;")
        yield body(f"float4 s=a; if (a.x{op}a.z) {{ s=b; }} return s;")
        yield body(f"float v=a.x; if (a.y{op}a.z) v=a.w; return float4(v,a.yzw);")
        yield "vertex", ("uniform float4x4 m; float4 main(float4 p : POSITION) : POSITION "
                         f"{{ if (p.x{op}p.z) return mul(m,p); return p; }}")
        yield "fragment", ("float4 main(float2 uv : TEXCOORD0, uniform float4 a, uniform float4 b) : COLOR "
                           f"{{ if (uv.x{op}0.5) return a; return b; }}")
    for test in ("a.x>a.z", "a.x<a.z", "a.x>a.y", "a.y>a.x", "a.w<a.x", "a.z>0.5", "a.x>0", "0.3<a.y", "a.z>a.x", "a.z>b.z",
                 "a.w>a.z", "b.x>a.x", "a.y>0.3", "1.0>a.z", "a.x>1.0", "a.y>b.w", "a.x*a.y>a.z"):
        yield body(f"if ({test}) return a; return a.zwxy;")
    for yes, no in (("a.zwxy", "a"), ("a", "a.wzyx"), ("a", "b"), ("b", "a"), ("a.wzyx", "a.zwxy"), ("a*b", "a"), ("a", "a+b")):
        yield body(f"if (a.x>a.z) return {yes}; return {no};")
    for test in ("a.x<a.z", "a.y<a.x", "a.y<0.5", "a.x>b.x", "a.x<0.3", "a.z<a.w"):
        yield body(f"float v=a.x; if ({test}) v=a.w; return float4(v,a.yzw);")
    for test, yes, no in (("a.x>a.y", "a.yzwx", "a.wxyz"), ("a.x<a.y", "a.yzwx", "a.wxyz"), ("a.x>a.z", "a.yzwx", "a.wxyz"),
                          ("a.x>a.y", "b", "b.wzyx")):
        yield body(f"float4 c=a; if ({test}) {{ if (a.z{test[3]}a.w) c={yes}; else c={no}; }} return c;")
    for text in ("p.x>p.z", "p.y<p.w", "p.x<0.5", "p.x<z.x", "z.x<z.z"):
        for yes, no in (("mul(m,p)", "p"), ("p", "mul(m,p)")):
            yield "vertex", ("uniform float4x4 m; uniform float4 z; float4 main(float4 p : POSITION) : POSITION "
                             f"{{ if ({text}) return {yes}; return {no}; }}")


def loops():
    for op, lane, step in product("+-*", LANES, LANES):
        yield body(f"float4 s=a; while (s.x>b.x) {{ s.{lane}{op}=b.{step}; }} return s;")
    for op, step in product("+-*", LANES):
        yield body(f"float v=a.x; while (v>a.z) {{ v{op}=a.{step}; }} return float4(v,a.yzw);")
    for limit, lane, step in product("yz", "xyw", "yzw"):
        yield body(f"float4 s=a; while (s.x>a.{limit}) {{ s.{lane}+=a.{step}; }} return s;")
    for limit, lane, step in product("xz", "zw", LANES):
        yield body(f"float4 s=a; while (s.x>b.{limit}) {{ s.x-=b.y; s.{lane}+=b.{step}; }} return s;")
    for text in ("while (s.x>b.x) { s-=b; }", "while (s.x>b.x) { s*=b; }", "while (s.x>=b.z) { s.x-=b.y; }",
                 "while (s.y<a.w) { s.y+=a.x; }", "while (s.x>a.z) { s.x-=a.y; s.y+=a.z; }"):
        yield body(f"float4 s=a; {text} return s;")


def vertex_outputs():
    """Two outputs beside the position, which the program assigns in both orders."""
    positions = ["o=mul(m,p);", "o=mul(p,m);", "o=mul(m,float4(p.xyz,1));", "float4 w=mul(r,p); o=mul(m,w);",
                 "p.xyz+=n*s; o=mul(m,p);"]
    outputs = [
        ["t=uv;", "t=uv*a.xy+a.zw;", "t=uv+g*s;", "t=float2(uv.x,1-uv.y);"],
        ["v=n;", "v=mul(q,n);", "v=normalize(mul(q,n));", "v=e-p.xyz;", "v=normalize(e-p.xyz);"],
        ["k=c;", "k=c*b;", "k=float4(c.rgb*b.rgb,c.a*s);", "k=b+d*max(dot(n,l),0);", "k=float4((d*dot(n,l)).rgb,b.a);"],
        ["f=o.w*h.x+h.y;", "f=saturate((o.w-h.x)*h.y);", "f=exp(-o.w*h.x);", "f=sin(uv.x+s);"]]
    names = {"t": "float2 t : TEXCOORD0", "v": "float3 v : TEXCOORD1", "k": "float4 k : COLOR0", "f": "float f : TEXCOORD2"}
    for number, place in enumerate(positions):
        for one, two in combinations(outputs, 2):
            for first, second in product(one, two):
                for pair in ((first, second), (second, first))[:1 if number else 2]:
                    yield "vertex", ("uniform float4x4 m; uniform float4x4 r; uniform float3x3 q; uniform float4 a; uniform float4 b; "
                                     "uniform float4 d; uniform float4 h; uniform float3 l; uniform float3 e; uniform float2 g; uniform float s; "
                                     "void main(float4 p : POSITION, float3 n : NORMAL, float2 uv : TEXCOORD0, float4 c : COLOR0, "
                                     f"out float4 o : POSITION, out {names[pair[0][0]]}, out {names[pair[1][0]]}) "
                                     f"{{ {place} {pair[0]} {pair[1]} }}")


def vertex_program(text):
    """A vertex program with the inputs, uniforms and outputs that its statements name."""
    inputs = {"p": "float4 p : POSITION", "n": "float3 n : NORMAL", "uv": "float2 uv : TEXCOORD0", "c": "float4 c : COLOR0"}
    uniforms = {"m": "float4x4", "r": "float4x4", "q": "float3x3", "b": "float4", "d": "float4", "h": "float4", "l": "float3", "e": "float3", "g": "float2", "s": "float"}
    outputs = {"k": "float4 k : COLOR0", "t": "float2 t : TEXCOORD0", "v": "float3 v : TEXCOORD1", "w": "float3 w : TEXCOORD2", "f": "float f : TEXCOORD3"}
    names = set(re.findall(r"(?<![\w.])[a-z]+", text))
    written = set(re.findall(r"(?<![\w.])([a-z]+)(?:\.\w+)?\s*[-+*]?=", text))
    parameters = [inputs[x] for x in inputs if x == "p" or x in names] + [f"uniform {t} {x}" for x, t in uniforms.items() if x in names]
    return "vertex", f"void main({', '.join(parameters + ['out float4 o : POSITION'] + ['out ' + outputs[x] for x in outputs if x in written])}) {{ {text} }}"


def vertex_forms():
    """Numbers beside an alpha, attributes that change before the position reads them, copied attributes and reflections."""
    place = "o=mul(m,p); "
    for light, alpha in product(("dot(n,l)", "max(dot(n,l),0)", "dot(n,l)*s", "dot(n,l)*0.5+0.5", "uv.x*s", "uv.x+s"),
                                ("s", "c.a", "b.w", "c.x", "c.a*s", "c.a*b.x", "c.a+b.x", "1")):
        yield vertex_program(f"{place}k.rgb={light}; k.a={alpha};")
    for change, transform, rest in product(("p.xyz*=s;", "p.xyz*=b.xyz;", "p.xy+=g;", "p.y+=s;", "p.xyz+=n*s;", "p.xyz=p.xyz*b.xyz+d.xyz;"),
                                           ("mul(m,p)", "mul(p,m)", "mul(m,float4(p.xyz,1))"),
                                           ("", " v=p.xyz;", " v=e-p.xyz;", " k=c*s;", " v=mul(q,n);", " v=normalize(mul(q,n));", " t=uv*s; v=n;")):
        yield vertex_program(f"{change} o={transform};{rest}")
    copies = ("k=c;", "k=p;", "v=n;", "v=p.xyz;", "t=uv;", "t=p.xy;", "t=p.zw;", "f=p.x;", "f=uv.y;", "f=dot(n,l);", "f=uv.x*s;")
    for first, second in combinations(copies, 2):
        if first[0] != second[0]:
            yield vertex_program(place + f"{first} {second}")
    for normal, view, text in product(("n", "mul(q,n)", "normalize(n)"), ("v", "w"), ("reflect(-view,normal)", "reflect(view,normal)", "normal*dot(view,normal)")):
        other = "vw"[view == "v"]
        yield vertex_program(f"{place}float3 view=e-p.xyz; float3 normal={normal}; {view}=view; {other}={text};")
        yield vertex_program(f"{place}float3 view=e-p.xyz; float3 normal={normal}; {view}=view; {other}=c.xyz; k.rgb={text}; k.a=s;")
    for fog, rest in product(("f=o.w;", "f=o.w*h.x+h.y;", "f=saturate((o.w-h.x)*h.y);", "f=o.z*h.x;"),
                             ("k=b+d*dot(mul(q,n),l);", "k=b+d*max(dot(normalize(n),l),0);", "v=normalize(mul(q,n));", "v=e-p.xyz;")):
        yield vertex_program(f"{place}{rest} {fog}")


def vertex_views():
    """View vectors from a world position, the order of a changed position and a normal, and lit colors with a scaled alpha."""
    world = "float4 a=mul(r,p); o=mul(m,a); float3 view=e-a.xyz; "
    for text, fog in product(("v=view;", "v=normalize(view);", "v=reflect(-view,n);", "v=reflect(-view,normalize(n));", "v=reflect(-view,mul(q,n));",
                              "v=reflect(-view,normalize(mul(q,n)));", "v=n; w=view;", "v=mul(q,n); w=view;", "v=view; w=reflect(-view,normalize(n));"),
                             ("", " f=o.z;", " f=o.w*h.x+h.y;", " f=exp(-o.w*h.x);", " f=saturate((o.w-h.x)*h.y);")):
        yield vertex_program(world + text + fog)
    for change, text in product(("p.xyz+=n*s;", "p.xy+=g;", "p.xy+=g*s;", "p.xyz*=s;", "p.y+=uv.x*s;", "p.xy=p.xy*g+b.xy;"),
                                ("v=normal*dot(normal,normal);", "v=normalize(normal);", "f=dot(normalize(normal),l);", "k=max(dot(normalize(normal),l),0);",
                                 "k=c*max(dot(normalize(normal),l),0);", "v=normalize(normal); t=uv*s;", "v=normalize(normal); t=uv*g;")):
        yield vertex_program(f"{change} float3 normal=mul(q,n); o=mul(m,p); {text}")
    for change, transform, text in product(("p.xy+=g;", "p.xy+=g*s;", "p.xyz+=n*s;", "p.xyz+=b.xyz*s;"), ("mul(m,p)", "mul(p,m)"), ("v=p.xyz;", "v=e-p.xyz;", "k=p;")):
        yield vertex_program(f"{change} o={transform}; {text}")
    for light, color, alpha in product(("dot(n,l)", "max(dot(n,l),0)", "(dot(n,l)*0.5+0.5)"), ("c.rgb*{}", "b.rgb*{}", "(c*b*{}).rgb", "(b+d*{}).rgb"), ("c.a*s", "s", "c.a")):
        yield vertex_program(f"o=mul(m,p); k.rgb={color.format(light)}; k.a={alpha};")


def vertex_colors():
    """Lit and plain colors with an alpha of their own: what shares an operation, which registers it takes and when it is evaluated."""
    for color, light, alpha in product(("(c*{}).rgb", "c.rgb*{}", "(b*{}).rgb", "b.rgb*{}", "e*{}", "(c*b*{}).rgb", "c.rgb*b.rgb*{}", "b.rgb*e*{}"),
                                       ("dot(n,l)", "max(dot(n,l),0)", "max(dot(mul(q,n),l),0)"), ("c.a*s", "d.w*s", "b.w*s", "d.x*s", "c.a*b.w", "b.w", "1")):
        yield vertex_program(f"o=mul(m,p); k.rgb={color.format(light)}; k.a={alpha};")
    for coordinates, color, alpha in product(("t=uv*s;", "t=uv+g*s;"), ("c.rgb*b.rgb", "b.rgb*c.rgb", "c.rgb*dot(n,l)", "(b*dot(n,l)).rgb", "b.rgb*dot(n,l)"), ("c.a*s", "h.w*s", "h.w")):
        yield vertex_program(f"o=mul(m,p); {coordinates} k.rgb={color}; k.a={alpha};")
        yield vertex_program(f"o=mul(m,p); k.rgb={color}; k.a={alpha}; {coordinates}")
    for other, color, alpha in product(("", "t=uv;", "t=uv+g*s;", "t=uv; v=mul(q,n);", "f=o.z;"), ("b.rgb", "e"), ("s", "d.w", "d.w*s", "1-s")):
        yield vertex_program(f"o=mul(m,p); {other} k=float4({color},{alpha});")


def vertex_normals():
    """Normals beside view vectors: where both lie, which one gives its register back, and which one is computed first."""
    normals = ("n", "normalize(n)", "mul(q,n)", "normalize(mul(q,n))")
    views = ("e-p.xyz", "normalize(e-p.xyz)")
    for normal, view, text in product(normals, views, ("o=mul(m,p); f=dot({0},{1});", "f=dot({0},{1}); o=mul(m,p);", "o=mul(m,p); v=reflect(-({1}),{0});", "v=reflect(-({1}),{0}); o=mul(m,p);")):
        yield vertex_program(text.format(normal, view))
    for first, second, view, text in product(normals, normals, views, ("v={0}; f=dot({1},{2});", "v={0}; w=reflect(-({2}),{1});", "v=reflect(-({2}),{0}); k=c*max(dot({1},l),0);")):
        yield vertex_program("o=mul(m,p); " + text.format(first, second, view))
    for transform, text in product(("mul(m,p)", "mul(p,m)"), ("e-p.xyz*s", "n*s+l", "p.xyz*l+e", "e-p.xyz", "n+p.xyz", "max(n,p.xyz)", "reflect(-p.xyz,n)", "normalize(mul(q,n))")):
        yield vertex_program(f"o={transform}; v=n; w={text};")
    for change, normal, text in product(("p.xy+=g*s;", "p.xyz*=s;", "p.xyz+=n*s;"), ("normalize(n)", "normalize(mul(q,n))"),
                                        ("f=dot(normal,l);", "k=c*saturate(dot(normal,l));", "k=b*max(dot(normal,l),0);", "k=float4((b*saturate(dot(normal,l))).rgb,1);",
                                         "k=float4((b*(dot(normal,l)*0.5+0.5)).rgb,h.w);", "k=c*b*saturate(dot(normal,l));", "k=b+d*max(dot(normal,l),0);")):
        yield vertex_program(f"{change} float3 normal={normal}; o=mul(m,p); v=normal; {text}")


def vertex_clamps():
    """Light and fog that are both clamped: whether one operation does it, two beside each other, or each on its own."""
    lights = ("max(dot(n,l),0)", "saturate(dot(n,l))", "max(uv.x*s,0)")
    fogs = ("f=saturate((o.w-h.x)*h.y);", "f=max(o.z*h.x+h.y,0);", "f=saturate(uv.y*s);")
    colors = ("k=b*{};", "k=c*{};", "k=b+d*{};", "k=c*(b+d*{});", "k.rgb=b.rgb*{}; k.a=s;", "k=float4((b+d*{}).rgb,1);", "k.rgb=c.rgb*{}; k.a=b.w*s;", "t=uv*{};")
    for light, fog, color in product(lights, fogs, colors):
        yield vertex_program(f"o=mul(m,p); {color.format(light)} {fog}")
        yield vertex_program(f"o=mul(m,p); {fog} {color.format(light)}")
    for first, second in product(lights, ("max(dot(n,e),0)", "saturate(dot(n,e))", "max(uv.y*s,0)")):
        for text in ("k=b*{}; t=uv*{};", "k=b*{}+d*{};", "k=c*{}+d*{};", "k=(b+d*{})*{};"):
            yield vertex_program("o=mul(m,p); " + text.format(first, second))


def vertex_changes():
    """Colors of which some lanes change after all four were computed: what the other lanes share with them and where they are computed."""
    lights = ("uv.x", "dot(n,l)", "max(dot(n,l),0)", "(dot(n,l)*0.5+0.5)")
    changes = ("k.rgb+=d.rgb;", "k.rgb+=d.rgb*uv.y;", "k.rgb+=d.rgb*max(dot(n,e),0);", "k.rgb+=d.rgb*pow(1-saturate(dot(n,normalize(e-p.xyz))),3);",
               "k.rgb*=d.rgb;", "k.a*=s;", "k.rgb=lerp(k.rgb,d.rgb,uv.y);")
    for color, light, change in product(("b*{}", "c*{}", "c*b*{}", "h+b*{}", "c*(h+b*{})", "(h+b*{})*d", "{}"), lights, changes):
        yield vertex_program(f"o=mul(m,p); k={color.format(light)}; {change}")
    for other, change in product(("t=uv;", "v=n;", "v=normalize(e-p.xyz);", "f=saturate((o.w-h.x)*h.y);"), changes):
        yield vertex_program(f"o=mul(m,p); {other} k=b*max(dot(n,l),0); {change}")


def vertex_rims():
    """Lit colors with a rim light: the clamp and the cube for the rim beside the clamped light, and where the normal and the view vector lie."""
    normals = ("n", "normalize(n)", "mul(q,n)", "normalize(mul(q,n))")
    views = ("e", "e-p.xyz", "normalize(e-p.xyz)")
    light = "dot(normal,l)"
    colors = ("k=c;", "k=b;", f"k=c*max({light},0);", f"k=c*saturate({light});", f"k=c*({light}*0.5+0.5);", f"k=b*max({light},0);", f"k=b+d*max({light},0);",
              f"k=b+d*({light}*0.5+0.5);", f"k=c*(b+d*max({light},0));", f"k.rgb=b.rgb*max({light},0); k.a=c.a;", f"k=float4(b.rgb*max({light},0),1);",
              f"k=float4(c.rgb*max({light},0),c.a*s);")
    for normal, view, color in product(normals, views, colors):
        yield vertex_program(f"o=mul(m,p); float3 normal={normal}; float3 view={view}; {color} k.rgb+=d.rgb*pow(1-saturate(dot(normal,view)),3);")


def vertex_starts():
    """Outputs that begin in the second register of a pair: how they are copied or computed, and how others read them."""
    first = ("v=e-p.xyz;", "v=normalize(e-p.xyz);", "v=mul(q,n);", "v=normalize(mul(q,n));", "v=n;", "v=l;", "v=n*s;", "v=c.rgb;", "v=p.xyz;", "t=uv; v=e-p.xyz;")
    second = ("w=n;", "w=c.rgb;", "w=l;", "f=c.y;", "f=c.x;", "f=s;", "f=h.y;", "f=1;", "w=n*s;", "w=n+e;", "w=normalize(n);", "w=mul(q,n);", "w=normalize(mul(q,n));",
              "f=uv.x*s;", "f=o.w*h.x+h.y;")
    for one, other in product(first, second):
        yield vertex_program(f"o=mul(m,p); {one} {other}")
    for one, other in product(("w=n*c.rgb;", "w=n+e;", "w=e-p.xyz;", "w=n*s;"), ("v=w*n;", "v=w*s;", "v=w+e;", "v=w*n+e;", "v=w*w;", "v=w*n; k.rgb=w*c.rgb; k.a=s;")):
        yield vertex_program(f"o=mul(m,p); {one} {other}")


def vertex_waves():
    """Positions that move with a sine: where its series lies, what is computed in front of it, and which lanes of the position others read."""
    normals = ("n", "normalize(n)", "mul(q,n)", "normalize(mul(q,n))", "mul((float3x3)r,n)", "normalize(mul((float3x3)r,n))")
    places = ("o=mul(m,p);", "o=mul(p,m);", "o=mul(m,float4(p.xyz,1));", "float4 a=mul(r,p); o=mul(m,a);")
    for place, normal, text in product(places, normals, ("v=normal;", "k=c*max(dot(normal,l),0);", "v=normal; k=b*max(dot(normal,l),0);")):
        yield vertex_program(f"p.y+=sin(p.x*h.x+s)*h.y; float3 normal={normal}; {place} {text}")
    for place, text in product(places, ("", "v=e-p.xyz;", "v=normalize(e-p.xyz);", "f=saturate((o.w-h.x)*h.y);", "f=o.w*h.x+h.y;")):
        yield vertex_program(f"p.y+=sin(p.x*h.x+s)*h.y; {place} {text}")


def vertex_worlds():
    """World positions that a view vector and fog read, beside normals: which one comes first and which one leaves the internal registers."""
    for normal, view, text, fog in product(("n", "normalize(n)", "normalize(mul(q,n))", "normalize(mul((float3x3)r,n))"), ("e-a.xyz", "normalize(e-a.xyz)"),
                                           ("w=reflect(-view,normal);", "v=normal; w=view;", "v=normal; w=reflect(-view,normal);", "w=view; k=c*max(dot(normal,l),0);"),
                                           ("f=o.z;", "f=exp(-o.w*h.x);", "f=saturate((o.w-h.x)*h.y);")):
        yield vertex_program(f"float4 a=mul(r,p); o=mul(m,a); float3 normal={normal}; float3 view={view}; {text} {fog}")


def vertex_readers():
    """Attributes of which some lanes change: which operations read one vector, and which operand is copied for the fog."""
    for change, place, text in product(("p.xy+=g;", "p.y+=s;", "p.xy*=s;", "p.y+=uv.x*s;", "p.y=dot(n,l);"), ("o=mul(m,p);", "o=mul(p,m);", "o=mul(m,float4(p.xyz,1));"),
                                       ("v=e-p.xyz;", "v=p.xyz-e;", "v=p.xyz*s;", "v=normalize(e-p.xyz);", "v=reflect(-(e-p.xyz),n);", "f=dot(p.xyz,n);")):
        yield vertex_program(f"{change} {place} {text}")
    for change, fog in product(("", "p.y+=s*h.y;", "p.y+=s*h.z;", "p.xyz*=h.y;", "p.xyz+=b.xyz;", "k=c*h.y;"), ("f=saturate((o.w-h.x)*h.y);", "f=o.w*h.x+h.y;", "f=saturate((o.w-b.x)*b.y);")):
        yield vertex_program(f"{change} o=mul(p,m); {fog}")
    for color, alpha, other in product(("b.rgb*e*{}", "b.rgb*d.rgb*{}", "(b.rgb+e)*{}", "b.rgb*s*{}"), ("c.a*s", "c.a*h.w", "uv.x*s", "c.a", "s"), ("", "t=uv*s;")):
        yield vertex_program(f"o=mul(m,p); {other} k=float4({color.format('max(dot(n,l),0)')},{alpha});")
    for transform, other in product(("mul(m,p)", "mul(p,m)"), ("", "t=uv+g*s;", "t=uv+g*s; v=n;", "v=mul(q,n);", "t=uv*h.z;", "t=uv+g*s; v=mul(q,n);")):
        yield vertex_program(f"p.xy+=g*s; o={transform}; {other} f=saturate((h.y-o.w)/(h.x*h.x+1));")


FAMILIES = (arithmetic, multiply_add, constants, swizzles, constructors, chains, flat_positions, interfaces, varyings,
            samples, branches, loops, vertex_outputs,
            vertex_forms, vertex_views, vertex_colors, vertex_normals, vertex_clamps, vertex_changes,
            vertex_rims, vertex_starts, vertex_waves, vertex_worlds, vertex_readers)


def cases():
    """Yield (name, stage, source), without repeated sources."""
    seen = set()
    for family in FAMILIES:
        for i, (stage, source) in enumerate(family()):
            if source not in seen:
                seen.add(source)
                yield f"{family.__name__}{i}", stage, source


if __name__ == "__main__":
    for name, stage, source in cases():
        print(name, stage, source)
