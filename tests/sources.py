"""Check whole shaders whose files equal SDK 3.5.0 -O3 output, without the SDK.

sources.sha256 holds the first 16 digits of the digest of each complete
--sdk-header file. Those that the decompiler can read must also keep their
meaning: it does not know buffers, colors in the form of their target and
attributes as they lie in memory. tools/compare_sources.py records new ones.
"""
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
import hashlib
from pathlib import Path
import re
import tempfile

import semantics
from shader_eval import Parser
from source_cases import case, recorded

# Programs that are right, but not yet the same as those of the SDK.
HALVES = ("uniform half4 k; uniform half4 p; uniform sampler2D s; "
          "half4 main(float2 uv : TEXCOORD0, half4 c : COLOR0) : COLOR { half4 g=tex2D(s,uv)%s }")
MEANING = tuple(HALVES % body for body in (
    "; if(g.a<p.y||g.b<p.w) g=k; return g*p;",
    "; if(g.a<p.y&&g.b<p.w) g=g*k+p; return g;",
    "*c; if(g.a<p.x||g.r>p.y) g.rgb=k.rgb; return g*k;",
    "; if(g.a<p.x||g.r>p.y) g.a=k.a; return g*p;",
    "; if(g.a<p.x) g.gb*=k.gb; return g;",
    "; if(g.a<p.x) g.rgb*=k.rgb; return g;",
    "*c; if(g.a<p.x) g.rgb=lerp(g.rgb,k.rgb,g.a); return g*p;",
    "*c; if(abs(g.a-p.x)<p.y||abs(g.a-p.z)<p.w) g.rgb=k.rgb; return half4(g.rgb*k.w,g.a);",
    "*c; g.a*=p.x; if(g.a<p.x||g.r>p.y) g.rgb=k.rgb; return half4(g.rgb*g.a+c.rgb,c.a);",
    "*c; g.rgb+=g.a-p.x; return g;",
    "; bool on=true; on=on&&g.a>p.y&&g.b<p.w; if(!on) discard; return g;")) + (
    "uniform sampler2D s; uniform float4 a; uniform float3 l; uniform float3 m; uniform float3 b; uniform float k; "
    "float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD2) : COLOR { float4 g=tex2D(s,uv)*a; "
    "g.rgb*=sin(uv.y*k)*0.1+0.9; g.rgb*=b+m*sin(dot(n,l)); return g*a; }",)


def check(group):
    outcome = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        cases = [(*case(text), digest) for text, digest in group]
        for name, stage, text, _ in cases:
            (folder / stage).mkdir(exist_ok=True)
            (folder / stage / f"{name}.cg").write_text(text, newline="\n")
        for stage in {stage for _, stage, _, _ in cases}:
            log = semantics.batch(folder, "compile", stage, "--stage", stage, "-o", f"out-{stage}", "--sdk-header").stderr
            semantics.batch(folder, "decompile", f"out-{stage}", "--target", "cg", "-o", f"cg-{stage}")
        for name, stage, text, digest in cases:
            binary = folder / f"out-{stage}" / f"{name}.cg.gxp"
            if not binary.exists():
                raise RuntimeError(f"rejected: {text}\n{log}")
            if digest and not hashlib.sha256(binary.read_bytes()).hexdigest().startswith(digest):
                raise RuntimeError(f"SDK binary mismatch: {text}")
            outcome["exact"] += bool(digest)
            shown = folder / f"cg-{stage}" / (binary.name + (".vert.cg" if stage == "vertex" else ".frag.cg"))
            plain = re.sub(r"\b(tex\w+)<(?:half|float)4>", r"\1", text)  # the type of four lanes changes nothing here
            if digest and ("BUFFER" in text or "__" in text or "<" in re.findall(r"tex\w+(.)", plain) or not shown.exists()):
                continue
            try:
                semantics.compare(name, stage, Parser(plain), shown.read_text(), 2e-3, 3, True)
            except (RuntimeError, SyntaxError) as error:
                raise RuntimeError(f"{error}\n{text}\n{shown.read_text()}") from error
            outcome["compared"] += 1
    return outcome


if __name__ == "__main__":
    cases = [*recorded().items(), *((text, None) for text in MEANING)]
    with ProcessPoolExecutor(semantics.WORKERS) as pool:
        total = sum(pool.map(check, [cases[i:i + 48] for i in range(0, len(cases), 48)]), Counter())
    print(f"{total['exact']} exact, {total['compared']} compared")
    if not recorded() or total["exact"] != len(recorded()) or total["compared"] <= len(MEANING):
        raise RuntimeError(f"Only {total['exact']} of {len(recorded())} recorded sources were checked")
