"""Check complete GXP files against SDK 3.5.0 -O3 digests without the SDK."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_independent import variants

cli = Path(sys.argv[1]).resolve()
expected = {}
for line in Path(__file__).with_suffix(".sha256").read_text().splitlines():
    digest, name = line.split()
    expected[name] = digest

with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)
    for source, stage in variants(folder):
        # Compile with only the basename to keep the source identifier portable.
        output = source.with_suffix(".gxp")
        subprocess.run([cli, "compile", source.name, "--stage", stage, "-o",
                        output.name, "--sdk-header"], cwd=folder, check=True)
        subprocess.run([cli, "validate", output], check=True, stdout=subprocess.DEVNULL)
        if hashlib.sha256(output.read_bytes()).hexdigest() != expected.pop(output.name):
            raise RuntimeError(f"SDK binary mismatch for {source.name}: {source.read_text()}")
if expected:
    raise RuntimeError(f"Missing cases: {list(expected)}")
