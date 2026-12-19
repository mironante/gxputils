"""Generate standalone modules. No source files are passed to the CLI."""
from pathlib import Path
import subprocess
import struct
import sys
import tempfile

generator, cli = sys.argv[1:]
root = Path(__file__).parent
with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)

    def compile_module(text, stage="fragment"):
        proc = subprocess.run([generator, stage], input=text, text=True, capture_output=True, check=True)
        words = [int(x) for x in proc.stdout.split()]
        binary = folder / "input.spv"
        binary.write_bytes(struct.pack("<%dI" % len(words), *words))
        out = folder / "out.gxp"
        result = subprocess.run([cli, "compile", binary, "--stage", stage, "-o", out],
                                text=True, capture_output=True)
        if result.returncode:
            raise RuntimeError(proc.stderr + result.stderr)
        code = subprocess.check_output([cli, "disasm", out], text=True)
        bindings = subprocess.check_output([cli, "bindings", out], text=True)
        out.unlink()
        assert "partial 0, unknown 0" in code
        return code, bindings

    code, bindings = compile_module((root / "extended/indexed.frag").read_text())
    assert "SMP 2D.sample" in code and "I32MAD2" in code and "dependent" in bindings
    code, bindings = compile_module("""#version 450
layout(binding=17) uniform U {vec4 palette[4];};
layout(location=2) in vec2 uv;
layout(location=0) out vec4 color;
void main() {
    int i = int(uv.x * 4.0);
    vec4 work = palette[i];
    work[i] = uv.y;
    color = work;
}""")
    assert "sa0..sa15" in bindings and code.count("VTST ") >= 6
    code, bindings = compile_module("""#version 450
layout(location=0) in vec4 p;
void main(){
    uint x = uint(p.x);
    uint n = ((x ^ 0x80000001u) * 3u + 7u) | 8u;
    gl_Position = vec4(float((n >> 24u) & 255u), float(x << 2u), float(~x), float(int(x) >> 3));
}""", "vertex")
    for op in ("I32MAD2", "AND U32", "OR U32", "XOR U32", "SHR U32", "SHL U32", "ASR U32"):
        assert op in code, code
    assert "0x80000001" in bindings

    code, bindings = compile_module("""#version 450
layout(location=0) in vec4 p;
layout(binding=16,row_major) uniform U {mat4 m;};
void main() {int i=int(p.x);gl_Position=m[i];}""", "vertex")
    assert "sa0..sa15" in bindings and code.count("VTST ") >= 3
