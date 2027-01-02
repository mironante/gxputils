"""Fragment shaders that return one expression over a fixed interface.

Each line of tests/expressions.sha256 holds a digest and an expression, or
statements that end with a return.
"""
from pathlib import Path
import re
import zlib

RECORD = Path(__file__).resolve().parents[1] / "tests/expressions.sha256"
INTERFACE = """float4 main(float4 c : COLOR0, float4 d : COLOR1, float4 a : TEXCOORD0, float4 b : TEXCOORD1,
    float2 f : TEXCOORD2, float x : TEXCOORD3, float2 uv : TEXCOORD4, float2 uw : TEXCOORD5,
    uniform float4 u, uniform float4 v, uniform float3 l, uniform float s, uniform float r,
    uniform sampler2D T, uniform sampler2D W%s) : COLOR {
"""
SWITCHES = (("on", "uniform bool on"), ("mode", "uniform int mode"), ("Z", "uniform sampler2D Z"),
            ("M", "uniform float3x3 M"))  # declared where they are read
TEXELS = (("t", "float4 t = tex2D(T, uv);"), ("w", "float4 w = tex2D(W, uw);"),
          ("h", "half4 h = tex2D(T, uv);"), ("k", "half4 k = tex2D(W, uw);"))


def case(text):
    """The name, stage and source of one expression. The name stays the same when others are added,
    because the file stores a hash of it."""
    texels = "".join(f"    {line}\n" for name, line in TEXELS if re.search(rf"(?<![.\w]){name}\b", text))
    switches = "".join(f", {line}" for name, line in SWITCHES if re.search(rf"\b{name}\b", text))
    body = text if "return" in text else f"return {text};"
    return f"expression{zlib.crc32(text.encode()):08x}", "fragment", f"{INTERFACE % switches}{texels}    {body}\n}}\n"


def recorded():
    """Maps each expression to its digest."""
    lines = RECORD.read_text().splitlines() if RECORD.exists() else []
    return {text: digest for digest, text in (line.split(" ", 1) for line in lines)}
