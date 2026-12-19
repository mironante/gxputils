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
