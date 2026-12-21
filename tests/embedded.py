"""Compare complete embedded GXP output to independent desktop compilation."""
from pathlib import Path
import hashlib
import struct
import subprocess
import sys
import tempfile

embedded, desktop = sys.argv[1:]
root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)
    cases = [root / "examples/vita/cube" / f"cube_{stage}.cg" for stage in "vf"]
    cases.extend(root / "tests/shaders" / name for name in ("project_v.cg", "composite_f.cg"))
    for name, source in [
        ("identity_v.cg", "float4 main(float4 coord:POSITION):POSITION{return coord;}"),
        ("sample_f.cg", "float4 main(float2 st:TEXCOORD0, uniform sampler2D mapA:TEXUNIT0):COLOR"
                        "{return tex2D(mapA,st);}"),
        ("varying_v.cg", cases[0].read_text().replace(", uniform float4x4 mvp", "")
                         .replace("mul(mvp, position)", "position")),
    ]:
        path = folder / name
        path.write_text(source)
        cases.append(path)
    for path in cases:
        stage = "vertex" if path.stem.endswith("_v") else "fragment"
        result = bytes.fromhex(subprocess.check_output([embedded, path, stage], text=True))
        target = folder / (path.stem + ".gxp")
        subprocess.check_call([desktop, "compile", path, "--stage", stage, "-o", target])
        expected = target.read_bytes()
        if result != expected:
            offsets = [hex(i) for i, (x, y) in enumerate(zip(result, expected)) if x != y]
            raise RuntimeError(f"{path.name} sizes {len(result)}, {len(expected)} differ at {offsets[:12]}")

    for ext, stage, reference in [("vert", "vertex", "cube_v"), ("frag", "fragment", "cube_f")]:
        path = root / "examples/vita/cube" / ("cube." + ext)
        result = bytes.fromhex(subprocess.check_output([embedded, path, stage, "glsl"], text=True))
        if result != (folder / (reference + ".gxp")).read_bytes():
            raise RuntimeError(f"Runtime GLSL differs from Cg for {stage}")
        edited = folder / path.name
        old, new = ("mvp", "viewProjection") if stage == "vertex" else ("tint", "customTint")
        edited.write_text(path.read_text().replace(old, new))
        renamed = bytes.fromhex(subprocess.check_output([embedded, edited, stage, "glsl"], text=True))
        if new.encode() + b"\0" not in renamed or old.encode() + b"\0" in renamed:
            raise RuntimeError("GLSL reflection did not follow source rename")
        edited.write_text(path.read_text().replace("binding =", "binding = 9"))
        if subprocess.run([embedded, edited, stage, "glsl"], capture_output=True).returncode == 0:
            raise RuntimeError("Unexpected binding accepted")

    # Exercise general matrix expressions and an early return outside the corpus.
    for cg, glsl in [
        ("mul(p, m)", "p * m"),
        ("mul(m, mul(m, p))", "m * (m * p)"),
    ]:
        vertex = folder / "matrix.vert"
        vertex.write_text("#version 450\nlayout(binding=16, row_major) uniform U { mat4 m; };"
                          "layout(location=0) in vec4 p; void main() {"
                          "if (p.x > p.z) {gl_Position = " + glsl + "; return;} gl_Position = p;}")
        source = folder / "matrix.cg"
        source.write_text("uniform float4x4 m; float4 main(float4 p:POSITION):POSITION {"
                          "if (p.x > p.z) return " + cg + "; return p;}")
        if subprocess.check_output([embedded, vertex, "vertex", "glsl"]) != subprocess.check_output(
                [embedded, source, "vertex"]):
            raise RuntimeError(f"Matrix output differs for {glsl}")

    # Both frontends must agree on SA ranges, branch targets and texture instructions.
    def fragment_pair(body):
        cg = folder / "indexed.cg"
        gl = folder / "indexed.frag"
        cg.write_text("uniform sampler2D img:TEXUNIT0; uniform float4 colors[4];"
                      "float4 main(float2 uv:TEXCOORD0):COLOR{" + body + "}")
        gl.write_text("#version 450\nlayout(binding=0) uniform sampler2D img;"
                      "layout(binding=17) uniform U{vec4 colors[4];};"
                      "layout(location=2) in vec2 uv;layout(location=0) out vec4 col;"
                      "void main(){" + body.replace("float2", "vec2").replace("tex2D", "texture")
                      .replace("return ", "col=") + "}")
        data = subprocess.check_output([embedded, cg, "fragment"])
        assert data == subprocess.check_output([embedded, gl, "fragment", "glsl"])
        image = folder / "indexed.gxp"
        image.write_bytes(bytes.fromhex(data.decode()))
        return tuple(subprocess.check_output([desktop, cmd, image], text=True)
                     for cmd in ("disasm", "bindings"))

    code, bindings = fragment_pair(
        "const float k=2.75;int i=int(uv.x*4.0);"
        "return tex2D(img,uv*k+float2(-.25,1e-1))*colors[i];")
    assert "coord=r4.F32 sampler=sa16" in code and "SMP_SPEC" in code
    assert code.count("VTST ") == 4 and "partial 0, unknown 0" in code
    for expected in ("sa0..sa15", "word=3 -> sa19", "0x40300000 -> sa20",
                     "0x40800000 -> sa21", "0xbe800000 -> sa26", "0x3dcccccd -> sa27", "TEXCOORD0 -> pa0..pa1"):
        assert expected in bindings, bindings
    code, bindings = fragment_pair("return tex2D(img,uv)*colors[3][int(uv.y*4.0)];")
    assert "SMP " not in code and code.count("VTST ") == 4
    assert "TEXCOORD0 -> pa4" in bindings
    code, bindings = fragment_pair("return tex2D(img,uv)+tex2D(img,uv*0.5+5e-1);")
    assert code.count("SMP 2D.sample") == 2 and bindings.count("0x3f000000") == 1

    # Check source-level desktop lowering against the independently invoked C API.
    def parity(path, stage):
        args = [embedded, path, stage]
        if path.suffix != ".cg":
            args.append("glsl")
        expected = bytes.fromhex(subprocess.check_output(args, text=True))
        out = folder / (path.name + ".gxp")
        subprocess.check_call([desktop, "compile", path, "--stage", stage, "-o", out])
        assert out.read_bytes() == expected, path
        return expected

    # Sparse indirect arrays keep API offsets even when unused float4s
    # disappear and the scheduler loads a wider vector before a scalar.
    sparse = folder / "sparse_f.cg"
    sparse.write_text("float4 main(float2 uv:TEXCOORD0, uniform sampler2D surface:TEXUNIT0,"
                      "uniform float4 data[16]):COLOR{float2 p=uv+data[8].xy;"
                      "return tex2D(surface,p)*data[15].x;}")
    sparse_image = parity(sparse, "fragment")
    assert int.from_bytes(sparse_image[0x64:0x68], "little") == 64
    sparse_code = subprocess.check_output([desktop, "disasm", folder / "sparse_f.cg.gxp"], text=True)
    assert sparse_code.count("LDA 32 ") == 2
    assert "offset=#32 extra=#0 mode=0 fetch=2" in sparse_code
    assert "offset=#60 extra=#0 mode=0 fetch=1" in sparse_code

    prism = root / "examples/vita/prism"
    ggx = parity(prism / "prism_f.cg", "fragment")
    assert ggx == parity(prism / "prism.frag", "fragment")

    def field(offset, size=4):
        return int.from_bytes(ggx[offset:offset+size], "little")

    # F32 dependent samples use the same parameter and query precision as
    # psp2cgc -O3. The earlier compiler wrote the packed F16 pair instead.
    assert field(0x28 + field(0x28) + 16 + 4) == 0x10402
    assert field(0x98 + field(0x98)) == 0x301
    assert field(0x34, 2) == 49
    assert field(0x3c) == 162
    listing = subprocess.check_output([desktop, "disasm", folder / "prism_f.cg.gxp"], text=True)
    requests = [line for line in listing.splitlines() if "SMP " in line or "SMP_SPEC" in line]
    assert "".join("W" if "SMP_SPEC" in line else "S" for line in requests) == "SSWSWSSWS"
    for offset in (8, 6):
        assert f"VMAD2.F32 r0.xy, r4.xyzw, sa28.xxxx, sa{offset}.xyzw" in listing
    assert "VPCK F32 r4.xy, F32 r12+r14.yzxx" not in listing
    assert "VMOV F32 i2.xyz, r2.yyyy" in listing and "VMOV F32 i1.xyz, r6.yyyy" in listing
    assert "VMOV F32 r30.y, r2.yyyy" not in listing
    assert "partial 0, unknown 0" in listing
    start = 0x74 + field(0x74)
    literals = dict(struct.iter_unpack("<If", ggx[start:start+8*field(0x70)]))
    assert len(literals) == field(0x70) == 27
    assert hashlib.sha256(ggx[start:start+8*27]).hexdigest() == (
        "1865af3305ec68b12f0125f16b0068757086d7b3143957b35b98b08ca042bb38")
    assert abs(literals[1]-0.39) < 1e-7 and literals[31] == 1
    assert [literals[i] for i in range(6,14)] == [0.375,0.875,0.125,0.875,0,0.25,0,0.5]
    assert [literals[i] for i in range(14,24,2)] == [4.5,3.5,2.5,-1.5,1.5]
    assert "#0.11xx" not in listing
    assert ".y, #0.x1xx, c1.yyyy" not in listing
    # Count active arithmetic lanes, so packing two channels does not
    # look like a loss of multiply-add coverage.
    mads = [line for line in listing.splitlines() if "VMAD2.F32" in line]
    lanes = sum(len(line.split(",")[0].split(".")[-1]) for line in mads)
    rgb = [line for line in listing.splitlines() if "VMAD4 " in line]
    assert len(rgb) == 12
    assert all("VMAD4 i1.xyz, i2.xxxx" in line for line in rgb[:5])
    # The Schlick pair and key light reuse 1-F0. Two fill highlights
    # are combined with the ambient before the final three additions.
    assert "VMAD4 r22.xy, i2.xyzw, r0.xxxx, i1.xyzw" in rgb[5]
    assert "VMAD4 r24.x, i2.zzzz, r0.xxxx, i1.zzzz" in rgb[6]
    assert "VMAD4 i1.xyz, i2.xyzw, sa50.xxxx, i1.xyzw" in rgb[7]
    assert "VMAD2.F32 pa0.xy, r0.xxxx, sa66.xyzw, i2.xyzw" in listing
    assert "VMAD2.F32 i2.z, i1.xxxx, r28.xxxx, sa96.xxxx" in listing
    for line, factor in zip(rgb[-3:], ("sa16.yyyy", "sa14.yyyy", "r44.xxxx")):
        assert "VMAD4 i0.xyz" in line and factor in line
    assert literals[21] == literals[27] == -1
    assert "VMAD2.F32 r48.x, pa0.xxxx, r18.yyyy, sa20.yyyy" in listing
    assert "VMAD2.F32 r4.xy, r46.xyzw, r48.xxxx, sa30.yyyy" in listing
    assert listing.count("VMAD2.F32 pa0.x, r20.xxxx, r0.xxxx, r32.xxxx") == 1
    assert "VDUAL F32 FMUL r21.x, i1.x, sa25.x || FMUL i1.x, i2.x, i2.x" in listing
    assert "VMAD3 r32.x, i1.xxx, sa28.yyy, i0.000" in listing
    assert "VMAD2.F32 r20.x, i1.xxxx, -sa28.yyyy, sa30.yyyy" in listing
    assert abs(literals[25]-0.07957747) < 1e-8 and literals[26] == 0.5
    assert literals[29] == 0.125 and abs(literals[30]-1e-7) < 1e-13
    assert "000008a0ff43d34b" in listing
    # The base color stays together from the metal blend through the
    # diffuse product. The first light seeds the sum before the bias.
    assert literals[23] == literals[24] and abs(literals[24]-0.045) < 1e-8
    assert abs(literals[15]-0.31831) < 1e-7 and literals[17] == 6
    assert abs(literals[19]-0.46) < 1e-7
    assert "008028a0ff84330b" in listing
    assert "VMAD2.F32 r26.xy, r6.yyyy, r4.xyzw, i2.xxxx" in listing
    assert "VMAD2.F32 r28.x, r6.yyyy, r6.xxxx, i2.xxxx" in listing
    assert "VMUL F32 i1.xyz, sa54.xyzw, r14.xxxx" in listing
    assert listing.index(rgb[4]) < listing.index("18a18b84cf5d1049") < listing.index("088418a03fa490cf")
    assert "VMAD3 i2.xyz, i2.xxx, r4.xyz, i0.000" in listing
    assert "VMAD3 r40.xy, i1.xyz, i2.xyz, i0.000" in listing
    assert "VMUL F32 r42.x, i2.zwxx, i1.zzzz" in listing
    assert "VPCK F32 i0.xyz, F32 r18+r20.yzwx" not in listing
    assert "VMOV F32 r18.y, i0.xxxx" not in listing
    assert listing.count("VDUAL ") == 8
    assert "VDUAL F32 VDP i2.x, sa72.xyz, i0.xyz || FMUL r46.x, i2.x, i2.x" in listing
    assert "VDUAL F32 VDP i1.x, sa78.xyz, i0.xyz || FMUL pa1.x, i1.x, i2.x" in listing
    assert "VDUAL F32 VMUL i0.xyz, r22.xyz, i0.xyz || FRCP pa0.x, i1.x" in listing
    assert "VDUAL F32 FMUL r0.x, i1.x, r21.x || FRCP i1.x, i2.x" in listing
    lanes += sum(len(line.split(",")[0].split(".")[-1]) for line in rgb)
    assert lanes >= 65 and "VMAX" not in listing
    assert listing.count(" < 0 ? c0.xxxx : ") == 10
    assert "18818880cf523454" in listing and "38c24d00411fd03d" in listing
    assert "VMOVC F32 r2.x, i1.xyzw < 0 ? c0.xxxx : i1.xxxx" in listing
    assert "VADD F32 r0.xy, pa0.xyzw" in listing
    assert "VADD F32 pa0.xy, pa0.xyzw" in listing
    # The lighting block falls through. The two short branches still
    # fetch the full uniform only on their respective paths.
    primary = [field(0x40 + field(0x40) + 8*i, 8) for i in range(field(0x3c))]
    branches = [(i, w >> 56, i+(w & 0xfffff)) for i,w in enumerate(primary)
                if (w >> 20) in (0xf9000040000, 0xf8000040000)]
    assert len(branches) == 4
    outer, lit_exit, inner, sample_exit = branches
    assert outer == (2, 0xf9, inner[0]-1) and primary[outer[2]] >> 56 == 0x48
    assert inner[1:] == (0xf9, sample_exit[0]+1)
    assert lit_exit[1:] == (0xf8, len(primary))
    assert sample_exit[1:] == (0xf8, len(primary))
    assert primary[lit_exit[0]-1] == 0x40810d7e2019bc00
    assert "VMOV F32 i0.w, sa34.yyyy" in listing
    assert primary[3] >> 56 == primary[inner[0]+1] >> 56 == 0xe0
    assert "SMP 2D.sample r4, coord=pa0.F32" in listing
    assert "SMP 2D.sample r0, coord=r0.F32" in listing
    assert "VMAD3 i0.xyz, i0.111, -r0.xyz, i0.xyz" in listing
    assert "VMAD2.F32 r16.xy, i0.xyzw, sa36.xxxx, r0.xyzw" in listing
    assert "VDP3 i1.x, i0.xyz, i0.xyz" in listing
    assert "VDUAL F32 VMUL i0.xyz, i0.xyz, i1.xxx || FADD r19.x, i2.x, r11.x" in listing
    assert "VPCK F32 i0.xyz" not in listing.split("VDUAL F32 VMUL",1)[1].split("VDP3 ",1)[0]
    assert listing.count("VMOVC F32 i2.x, i2.xyzw < 0 ? c0.xxxx : i2.xxxx") == 2
    assert "VDP3 i1.x, sa46.yzw, i0.xyz" in listing
    assert "VTST VSUB.F32 p0 channel=1 dst=c0, sa34, c0.xxxx" in listing
    assert listing.count("VDUAL F32 FRCP i2.x, i2.x || VDP r0.x") == 1
    assert "VMAD2.F32" in listing and ".xy, " in listing
    # Both XY dots run before lighting. Only the two Z terms wait
    # until immediately before the projected UV multiply-adds.
    projection = ["18018880c4fe4213", "18018900c4fe4216", "18a18b84cf5d1049",
                  "18618180c009813b", "08244184008414c0", "00208180f0002384"]
    positions = [listing.index(word) for word in projection]
    assert positions == sorted(positions)
    assert "VPCK F32 sa118.xy, F32 sa40+sa46.xzxx" in listing
    assert "coord=pa0.F32 sampler=sa2" in listing
    assert primary[inner[0]+2:sample_exit[0]] == [
        0xe8873004a0000200, 0xf920080000000000, 0x40c00dbc0f998206,
        0x40800dbc0fb98002, 0x10a4478600040f3d]
    assert primary[sample_exit[0]+1:] == [0xe8873004a0000200, 0xf920000000000000, 0x40800d7e00198002]
    assert field(0x18) == 0x20000000 and field(0x44) == 44
    assert field(0x78) == 1 and field(0x7c + field(0x7c)) == 14
    assert listing.count("LDA 32") == 23 and listing.count("WDF drc=0") == 3
    assert listing.count("WDF drc=1") == 2
    assert listing.count("VTSTMSK ") == listing.count("VMOVC F32")-10 == 5
    assert listing.count("VPCK F32 i0.xyz") < listing.count("VDP3 ")+listing.count("|| VDP ")
    assert field(0x32, 2) == 120 and field(0x64) == 84
    assert listing.count("fetch=3 ") == 18 and listing.count("fetch=4 ") == 5
    for base in range(98,118,4):
        assert f"VMOV F32 sa{base}.xy," in listing and f"VMOV F32 sa{base+2}.x," in listing
    assert "VPCK F32 i1.xyz, F32 sa110+sa112.xyzx" in listing
    # SA91..94 are staging space. Save XY before reusing SA91,92,94.
    secondary = [field(0x48 + field(0x48) + i*8, 8) for i in range(field(0x44))]
    # Exact SDK matches for prism_f.cg (-profile sce_fp_psp2 -O3).
    # Check the independent regions without requiring the SDK in CI.
    assert hashlib.sha256(struct.pack("<44Q", *secondary)).hexdigest() == (
        "bad729c514cc16089922deeaa9ffb86b0d4f44014851344f6807a453ed45164d")
    assert hashlib.sha256(struct.pack("<162Q", *primary)).hexdigest() == (
        "59321e686d45c4a19953b8d7245d2b89b5a17107cda7e0323ba8624936df3152")
    assert secondary[2:5] == [0xf920000000000000, 0x5081000aa4a02e00, 0x5081000aa4802d80]
    offsets, destinations, waits = [], [], []
    outstanding = [0, 0]
    for w in secondary:
        drc = (w >> 32) & 1
        if w >> 56 == 0xe8:
            outstanding[drc] += 1
            assert outstanding[drc] <= 7
            destinations.append((w >> 21) & 127)
            offsets.append((w >> 7) & 127)
            width = 1 + ((w >> 44) & 15)
            assert width == (4 if offsets[-1] in (0, 20, 8) else 3)
        elif (w & ~(1 << 32)) == 0xf920000000000000:
            waits.append((len(offsets), drc, outstanding[drc]))
            outstanding[drc] = 0
        elif w >> 56 in (0x38, 0x78, 0x40):
            assert outstanding == [7, 5]
    assert waits == [(2, 0, 2), (16, 1, 7), (21, 1, 5)] and outstanding == [7, 0]
    assert field(0x5c) == 32
    assert offsets == [0,20,16,12,32,8,44,28,4,52,48,56,76,80,72,68,64,60,40,36,24]
    assert destinations == [32,91,38,41,44,47,51,54,57,60,63,66,69,72,75,78,81,84,87,90,94]
    assert "VMOV F32 i0.xyz, sa92.yyyy" in listing
    assert "VMAD3 i0.xyz, i0.xyz, i0.xyz, i0.000" in listing
    assert "VMAD3 i2.xyz, i0.111, sa0.yyy, i0.xyz" in listing
    assert "VDUAL F32 FRCP r0.x, i2.x || VMOV i1.xyz, sa114.xyz" in listing
    assert "VRCP F32 r0.y, F32 i2.y" in listing and "VRCP F32 r2.x, F32 i2.z" in listing
    assert "VMAD3 i0.xyz, i0.xyz, r0.xyz, i0.000" in listing
    assert "VMOV F32 i1.xyz, sa98.xxxx" not in listing
    assert "offset=#80" in listing and "NOP end" in listing
    source = (prism / "prism_f.cg").read_text()
    # Swapping the half-vector uniforms changes only the two LDA
    # offsets, as verified with the same SDK profile.
    swapped = folder / "swapped_f.cg"
    swapped.write_text(source.replace("tint[19]", "half_vector")
                       .replace("tint[20]", "tint[19]").replace("half_vector", "tint[20]"))
    swapped_image = parity(swapped, "fragment")
    expected = bytearray(ggx)
    for index, offset in ((15, 80), (16, 76)):
        word = (secondary[index] & ~(127 << 7)) | (offset << 7)
        struct.pack_into("<Q", expected, 0x48 + field(0x48) + 8*index, word)
    assert swapped_image == expected
    # Reweight material parameters without freezing the original literals.
    weighted = folder / "weighted_f.cg"
    weighted.write_text(source.replace("0.045", "0.065").replace("0.31831", "0.29"))
    weighted_image = parity(weighted, "fragment")
    expected = bytearray(ggx)
    for i, slot in enumerate(literals):
        if slot in (15, 23, 24):
            struct.pack_into("<f", expected, start+8*i+4, 0.29 if slot == 15 else 0.065)
    assert weighted_image == expected
    # Changing the Schlick exponent must not introduce a fifth power.
    cubic = folder / "cubic_f.cg"
    cubic.write_text(source.replace("x*x*x*x*x", "x*x*x"))
    cubic_image = parity(cubic, "fragment")
    cubic_code = subprocess.check_output([desktop, "disasm", folder / "cubic_f.cg.gxp"], text=True)
    assert cubic_image != ggx and "partial 0, unknown 0" in cubic_code
    assert "|| FMUL pa1.x" not in cubic_code
    # A fourth component read in the lighting block requires the full load.
    alpha = folder / "alpha_f.cg"
    alpha.write_text(source.replace("float3 radiance = tint[6].rgb;",
                                    "float3 radiance = tint[6].rgb + tint[1].www;"))
    parity(alpha, "fragment")
    alpha_code = subprocess.check_output([desktop, "disasm", folder / "alpha_f.cg.gxp"], text=True)
    assert "LDA 32 r0," not in alpha_code and "partial 0, unknown 0" in alpha_code
    # A later consumer needs the spilled normal even after projected sampling.
    saved = folder / "saved_f.cg"
    saved.write_text(source.replace("radiance += env*env", "radiance += n; radiance += env*env"))
    parity(saved, "fragment")
    saved_code = subprocess.check_output([desktop, "disasm", folder / "saved_f.cg.gxp"], text=True)
    assert "VMOV F32 r18.y, i0.xxxx" in saved_code and "partial 0, unknown 0" in saved_code
    # A nonstandard normal scale must keep the original multiplier.
    scaled = folder / "scaled_f.cg"
    scaled.write_text(source.replace("enc*2.0-1.0", "enc*1.75-1.0"))
    scaled_bytes = parity(scaled, "fragment")
    scaled_code = subprocess.check_output([desktop, "disasm", folder / "scaled_f.cg.gxp"], text=True)
    assert "c4.xxxx, sa26.yyyy" not in scaled_code and "partial 0, unknown 0" in scaled_code
    assert struct.pack("<f", 1.75) in scaled_bytes
    # A different visibility input invalidates the shared factor.
    varied = folder / "varied_f.cg"
    varied.write_text(source.replace("*(nv*(1.0-k)+k)", "*(nl*(1.0-k)+k)", 1))
    parity(varied, "fragment")
    varied_code = subprocess.check_output([desktop, "disasm", folder / "varied_f.cg.gxp"], text=True)
    assert "|| FMUL pa1.x" not in varied_code
    assert "FMUL r24.x, i1.x, r20.x" not in varied_code and "partial 0, unknown 0" in varied_code
    # Extra uniforms leave too little room for five four-word masks.
    tight = folder / "tight_f.cg"
    tight.write_text(source.replace("tint[21]", "tint[22]").replace(
        "float3 radiance = tint[6].rgb;", "float3 radiance = tint[6].rgb + tint[21].rgb;"))
    compact = parity(tight, "fragment")
    compact_code = subprocess.check_output([desktop, "disasm", folder / "tight_f.cg.gxp"], text=True)
    assert int.from_bytes(compact[0x32:0x34], "little") <= 120
    assert compact_code.count("VTSTMSK ") == 5 and "VMOV F32 sa102.y," in compact_code
    # An intervening read of radiance prevents grouping the two lights.
    exposed = folder / "exposed_f.cg"
    exposed.write_text(source.replace("radiance += f0*tint[12].rgb*(v*gloss);",
                                      "radiance += f0*tint[12].rgb*(v*gloss); diffuse += radiance;"))
    parity(exposed, "fragment")
    exposed_code = subprocess.check_output([desktop, "disasm", folder / "exposed_f.cg.gxp"], text=True)
    assert "VMAD4 r10.xy, i1.xyzw, r26.xyzw" not in exposed_code
    assert "VMAD4 r28.xy, i1.xyzw, r8.xyzw" not in exposed_code
    assert "partial 0, unknown 0" in exposed_code
    # A different diffuse weight cannot reuse the Fresnel complement.
    separate = folder / "separate_f.cg"
    separate.write_text(source.replace("diffuse*base*(1.0-bump.w)", "diffuse*base*(1.0-flatN.w)"))
    parity(separate, "fragment")
    separate_code = subprocess.check_output([desktop, "disasm", folder / "separate_f.cg.gxp"], text=True)
    assert "VMAD3 i2.xyz, i2.xxx, r0.xyz" not in separate_code
    assert "partial 0, unknown 0" in separate_code
    # A second consumer keeps the fourth power live past the paired multiplies.
    extra = folder / "extra_f.cg"
    extra.write_text(source.replace("float3 f = f0", "radiance += a2; float3 f = f0"))
    parity(extra, "fragment")
    extra_code = subprocess.check_output([desktop, "disasm", folder / "extra_f.cg.gxp"], text=True)
    assert "VDUAL F32 FMUL" not in extra_code and "partial 0, unknown 0" in extra_code
    # Reading the running sum before the next light prevents deferral.
    observed = folder / "observed_f.cg"
    observed.write_text(source.replace("diffuse += tint[10].rgb*v;",
                                       "radiance += diffuse*tint[10].w; diffuse += tint[10].rgb*v;"))
    parity(observed, "fragment")
    fallback = subprocess.check_output([desktop, "disasm", folder / "observed_f.cg.gxp"], text=True)
    assert "VMAD4 i1.xyz, i2.yyyy" not in fallback and "VMAD2.F32" in fallback
    # A second consumer of the interpolated Fresnel color needs its
    # original temporary. Do not discard the value into internal registers.
    retained = folder / "retained_f.cg"
    retained.write_text(source.replace("float3 diffuse =", "radiance += f; float3 diffuse ="))
    parity(retained, "fragment")
    retained_code = subprocess.check_output([desktop, "disasm", folder / "retained_f.cg.gxp"], text=True)
    assert "VMAD4 i1.xyz, i1.xyzw, sa" not in retained_code
    assert "VMAD2.F32" in retained_code and "partial 0, unknown 0" in retained_code
    # Mixed products must not become a squared length. Keep the
    # individual lanes even when the sample and blend structure matches.
    mixed = folder / "mixed_f.cg"
    mixed.write_text(source.replace("n.x*n.x", "n.x*n.y"))
    parity(mixed, "fragment")
    mixed_code = subprocess.check_output([desktop, "disasm", folder / "mixed_f.cg.gxp"], text=True)
    assert "VDP3 i1.x, i0.xyz, i0.xyz" not in mixed_code
    assert "SMP 2D.sample r4, coord=pa0.F32" not in mixed_code
    assert "partial 0, unknown 0" in mixed_code
    # The dual-issue rewrite relies on a unit interpolation endpoint.
    limited = folder / "limited_f.cg"
    limited.write_text(source.replace("(1.0-paint.w)", "(0.5-paint.w)"))
    parity(limited, "fragment")
    limited_code = subprocess.check_output([desktop, "disasm", folder / "limited_f.cg.gxp"], text=True)
    assert "VDUAL F32 VMUL i0.xyz, i0.xyz, i1.xxx || FADD" not in limited_code
    assert "VDP3 i1.x, i0.xyz, i0.xyz" in limited_code
    # A nonzero vertical offset cannot reuse the (0, dx) swizzle.
    shifted = folder / "shifted_f.cg"
    shifted.write_text(source.replace("st+float2(0.25,0.0)", "st+float2(0.25,0.125)"))
    parity(shifted, "fragment")
    other = subprocess.check_output([desktop, "disasm", folder / "shifted_f.cg.gxp"], text=True)
    assert other.count("SMP 2D.sample") == 6 and other.count("SMP_SPEC") == 5
    assert "VMAD2.F32 r0.xy, r4.xyzw, sa28.xxxx" not in other
    assert "VPCK F32 sa118.xy" not in other and "sa38.xy0" not in other
    assert "partial 0, unknown 0" in other
    glass = parity(prism / "glass_f.cg", "fragment")
    assert glass == parity(prism / "glass.frag", "fragment")
    lens = subprocess.check_output([desktop, "disasm", folder / "glass_f.cg.gxp"], text=True)
    assert lens.count("VRSQ ") == 2 and "VRCP " in lens
    assert "partial 0, unknown 0" in lens
    extended = root / "tests/extended"
    m = parity(extended / "matrix_v.cg", "vertex")
    assert m == parity(extended / "matrix.vert", "vertex")
    listing = subprocess.check_output([desktop, "disasm", folder / "matrix_v.cg.gxp"], text=True)
    # Row-major offsets 1, 6, 11 and 12, also checked against psp2cgc.
    assert [line.split()[-1] for line in listing.splitlines() if "VADD " in line] == [
        "sa0.yyyy", "sa6.xxxx", "sa10.yyyy", "sa12.xxxx"]
    alias = folder / "alias.cg"
    alias.write_text((extended / "matrix_v.cg").read_text().replace("_m01_m12_m23_m30", "_12_23_34_41"))
    assert m == parity(alias, "vertex")
    assert parity(extended / "indexed_f.cg", "fragment") == parity(extended / "indexed.frag", "fragment")
    # Dynamic column then row selection, integer updates and aliased writes.
    for path, stage, body in [
        ("indices.cg", "vertex", "uniform float4x4 m;float4 main(float4 p:POSITION):POSITION{"
         "int i=int(p.x);i+=1;float4 v=p;v[i]=v[0];v[0]+=m[i][1];return v;}"),
        ("indices.vert", "vertex", "#version 450\nlayout(binding=16,row_major) uniform U{mat4 m;};"
         "layout(location=0) in vec4 p;void main(){int i=int(p.x);i+=1;vec4 v=p;v[i]=v[0];"
         "v[0]+=m[1][i];gl_Position=v;}"),
    ]:
        target = folder / path
        target.write_text(body)
        parity(target, stage)

    cg = folder / "scratch.cg"
    gl = folder / "scratch.frag"
    body = "int i=1;int a[3]={1,2,3};a[i]*=3;--i;a[i]=a[i+1]-2;return float4(float(a[0]));}"
    cg.write_text("half4 main():COLOR{" + body)
    gl.write_text("#version 450\nlayout(location=0) out vec4 c;void main(){"
                  + body.replace("{1,2,3}", "int[3](1,2,3)").replace("return float4", "c=vec4"))
    assert parity(cg, "fragment") == parity(gl, "fragment")
