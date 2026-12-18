"""Check JSON reflection, byte escaping, IR blocks and malformed layouts."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]


def run(*args):
    return subprocess.check_output([cli, *args], text=True)


def check(ok, what):
    if not ok:
        raise RuntimeError(what)


value = json.loads(run("info", "values.gxp", "--json"))
check(value["stage"] == "fragment" and value["parameter_count"] == 1, value)
param, output = value["bindings"]
check(param["name"] == "testTint" and param["first"] == 8 and param["words"] == 4, param)
check(output["kind"] == "output" and output["components"] == 4, output)
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "escaped.gxp"
    data = bytearray(Path("synthetic.gxp").read_bytes())
    name = b'a"\\\n\x80\xffxy'
    data[0xc0:0xc8] = name
    path.write_bytes(data)
    row = json.loads(run("info", path, "--json"))["bindings"][0]
    check(row["name"].encode("latin1") == name, row)
    data[0x40] = 0xb0 - 0x40
    path.write_bytes(data)
    rejected = subprocess.run([cli, "info", path, "--json"], capture_output=True)
    check(rejected.returncode == 1 and not rejected.stdout and b"overlapping" in rejected.stderr, rejected)

flow = run("ir", "flow.gxp")
check("loop-header" in flow and "target=B0" in flow and "branch" in flow, flow)
typed = run("ir", "values.gxp")
check("convert" in typed and ":f16" in typed and ":f32" in typed, typed)
repeated = run("ir", "repeated.gxp")
check("dot3" in repeated and "0.1 " in repeated, repeated)

loop = run("ssa", "flow.gxp")
check("Primary SSA" in loop and "phi entry:%" in loop and ", B0:%" in loop, loop)
packed = run("ssa", "values.gxp")
check("pa0.x:f16 = convert" in packed and "pa1.y:f16 = convert" in packed, packed)
check("sa11:f32 = input" in packed and "phi" not in packed, packed)
