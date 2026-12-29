"""Black-box tests of comparison policies and mixed-stage folder conversion."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

cli = sys.argv[1]
sources = Path(__file__).parent / "shaders"


def run(*args, status=0):
    proc = subprocess.run([cli, *args], capture_output=True, text=True)
    if proc.returncode != status:
        raise RuntimeError(f"{args}: exit {proc.returncode}\n{proc.stdout}\n{proc.stderr}")
    return proc.stdout


def fails(text, *args, status=1):
    proc = subprocess.run([cli, *args], capture_output=True, text=True)
    if proc.returncode != status or text not in proc.stderr:
        raise RuntimeError(f"{args}: exit {proc.returncode}, expected {text!r}\n{proc.stderr}")


def compare(a, b, match="file", status=0):
    return json.loads(run("compare", a, b, "--json", "--match", match, status=status))


with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    src = base / "source files"
    sub = src / "nested"
    sub.mkdir(parents=True)
    for name in ("scale_v.cg", "scale_v.vert", "solid_f.frag"):
        (src / name).write_bytes((sources / name).read_bytes())
    (src / "ignored.txt").write_text("ignored")
    (sub / "scale_v.cg").write_bytes((sources / "scale_v.cg").read_bytes())
    binaries = base / "binaries"
    args = ("batch", "compile", src, "--recursive", "-o", binaries)
    assert "4 converted, 0 failed" in run(*args)
    a = binaries / "scale_v.cg.gxp"
    b = binaries / "scale_v.vert.gxp"
    assert compare(a,b)["equal"] and compare(a,binaries / "nested" / a.name)["equal"]
    assert not compare(a,binaries / "solid_f.frag.gxp","bindings",1)["stage"]["equal"]
    original = a.read_bytes()
    run(*args, status=1)
    assert a.read_bytes() == original
    delta = base / "delta.gxp"
    delta.write_bytes(original + b"padding")
    assert compare(a,delta,status=1)["file"]["first_difference"] == len(original)
    assert compare(a,delta,"streams")["equal"]
    delta.write_bytes(original.replace(b"coord\0",b"other\0"))
    assert not compare(a,delta,"streams")["bindings"]["equal"]
    compare(a,delta,"bindings",1)
    edited = bytearray(original)
    edited[0x40 + struct.unpack_from("<I", edited, 0x40)[0] + 8] ^= 1
    delta.write_bytes(edited)
    assert compare(a,delta,"streams",1)["primary"]["first_difference"] == 1
    assert compare(a,delta,"bindings")["equal"]
    # Insert a secondary word then change it without touching primary.
    edited = bytearray(original)
    start = len(edited)
    edited.extend(bytes(8))
    struct.pack_into("<I", edited, 8, len(edited))
    struct.pack_into("<III", edited, 0x44, 1, start-0x48, len(edited)-0x4c)
    delta.write_bytes(edited)
    assert compare(a,delta,"streams",1)["secondary"]["first_difference"] == 0
    delta.write_bytes(b"bad")
    assert not run("compare",a,delta,"--json",status=2)
    run("compare",a,b,"--match","unknown",status=2)

    for target, suffix in [("cg",".vert.cg"),("glsl",".vert"),("spirv",".vert.spv")]:
        out = base / target
        assert "3 converted" in run("batch","decompile",binaries,"--target",target,"-o",out)
        assert (out / (a.name + suffix)).is_file()
        assert "3 converted" in run("batch","compile",out,"-o",base / ("rebuilt-"+target))
    (src / "plain.cg").write_bytes((sources / "solid_f.cg").read_bytes())
    assert "2 converted" in run("batch","compile",src,"--from","cg","--stage","fragment","-o",base/"cg-only")
    assert "3 converted, 1 failed" in run("batch","compile",src,"-o",base/"missing",status=1)
    (binaries / "bad.gxp").write_bytes(b"bad")
    assert "3 converted, 1 failed" in run("batch","decompile",binaries,"--target","cg","-o",base/"mixed",status=1)
    assert not (base/"mixed"/"bad.gxp.frag.cg").exists()
    run("batch","decompile",src,"--target","cg","-o",base/"empty",status=1)
    run("batch","decompile",src,"-o",base/"invalid",status=2)

    # Options may follow or precede the file. Errors name the problem.
    source = src / "scale_v.cg"
    run("compile", "--stage", "vertex", "-o", base / "first.gxp", source)
    run("compile", source, "-o", base / "last.gxp", "--sdk-header", "--stage", "vertex")
    assert compare(base / "first.gxp", base / "last.gxp", "streams")["equal"]
    assert run("info", "--json", a) == run("info", a, "--json")
    assert run("compile", "--help") == run("--help") == run("-h")
    assert run("compare", a, b) and run("compare", a, delta, status=2) == ""
    fails("missing value for -o", "compile", source, "--stage", "vertex", "-o", "--sdk-header", status=2)
    fails("missing value for --stage", "compile", source, "--stage", status=2)
    fails("expected --stage", "compile", source, "--stage", "pixel", "-o", base / "x.gxp", status=2)
    fails("missing -o", "compile", source, "--stage", "vertex", status=2)
    fails("unknown option --deps", "info", a, "--deps", status=2)
    fails("unexpected argument", "info", a, b, status=2)
    fails("missing input", "info", status=2)
    fails("Usage", "unknown", a, status=2)
    fails("Usage", "batch", "compile", src, "--stage", "pixel", "-o", base / "x", status=2)
    fails("Usage", "batch", "compile", src, "--from", "c", "-o", base / "x", status=2)
    fails("disagrees with --stage", "compile", src / "scale_v.vert", "--stage", "fragment", "-o", base / "x.gxp")
    fails("requires Cg input", "compile", src / "scale_v.vert", "--stage", "vertex", "-o", base / "x.gxp", "--sdk-header")
    fails("is a directory", "info", src)
    fails("cannot open file", "info", base / "missing.gxp")
    fails("output file exists", "compile", source, "--stage", "vertex", "-o", base / "first.gxp")
    fails("cannot create output file", "compile", source, "--stage", "vertex", "-o", base / "missing folder" / "x.gxp")
    wrong = base / "wrong.cg"
    for text in (b"", b"float4 main() : COLOR { return 1; }\0"):
        wrong.write_bytes(text)
        fails("without embedded NUL", "compile", wrong, "--stage", "fragment", "-o", base / "x.gxp")
    wrong.write_text("uniform float4 a;\nfloat4 main() : COLOR {\n  return b;\n}\n")
    fails("wrong.cg:3:10: ", "compile", wrong, "--stage", "fragment", "-o", base / "x.gxp", "--sdk-header")
    # The pinned HLSL parser used to crash here.
    body = "float4 main(float4 p : TEXCOORD0) : COLOR { return float4(u++,p.xyz); }"
    wrong.write_text("static const float u = 1; " + body)
    fails("HLSL parsing failed", "compile", wrong, "--stage", "fragment", "-o", base / "x.gxp")
    # Cg lets a shader change its copy of a uniform.
    changed = base / "changed.cg"
    changed.write_text("uniform float u; " + body)
    run("compile", changed, "--stage", "fragment", "-o", base / "changed.gxp")
    # Names outside the ANSI code page must reach the right file.
    names = base / "names"
    names.mkdir()
    for name in ("e_v.cg", "\u00e9_v.cg", "\u65e5\u672c_v.cg"):
        (names / name).write_bytes((sources / ("scale_v.cg" if name == "e_v.cg" else "tint_v.cg")).read_bytes())
    assert "3 converted, 0 failed" in run("batch", "compile", names, "-o", base / "names-out")
    outputs = {path.name: path.read_bytes() for path in (base / "names-out").iterdir()}
    assert len(outputs) == 3 and outputs["\u00e9_v.cg.gxp"] == outputs["\u65e5\u672c_v.cg.gxp"] != outputs["e_v.cg.gxp"]
    if Path("/dev/full").exists():
        for command, status in ((("info", a), 1), (("disasm", a), 1), (("compare", a, b), 2)):
            with open("/dev/full", "w") as full:
                proc = subprocess.run([cli, *command], stdout=full, stderr=subprocess.PIPE, text=True)
            assert proc.returncode == status and "cannot write standard output" in proc.stderr
