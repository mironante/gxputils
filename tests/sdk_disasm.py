"""Compare synthetic USSE fields with a caller-supplied SDK disassembler."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

cli, sdk = sys.argv[1:]
data = bytearray(Path("dependencies.gxp").read_bytes())
start = 64 + struct.unpack_from("<I", data, 64)[0]
special = (31 << 59) | (3 << 52)
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "probe.gxp"
    for half in (0, 1):
        for pred in range(4):
            rlp = (14 << 59) | (1 << 56) | (half << 34) | (5 << 21) | (pred << 14) | (3 << 7)
            mad = (25 << 59) | (1 << 43) | (1 << 35) | (1 << 34) | (2 << 14) | (3 << 7) | 4
            struct.pack_into("<4Q", data, start, rlp, mad, special, special | (1 << 47))
            path.write_bytes(data)
            ref = subprocess.check_output([sdk, "-disasm", path], text=True)
            local = subprocess.check_output([cli, "disasm", path], text=True)
            width, mask = (16, "xy") if half else (32, "x")
            for output, patterns in (
                (ref, [f"p0 rlp.u{width} r5.{mask}, r3.{mask}, p{pred}",
                       "mad.sat.u8 r0.xyzw, r3.xyzw, r4.xyzw, -pa2.xyzw", "2: pcoeff", "3: ptoff"]),
                (local, [f"(p0) RLP U{width} r5, r3, p{pred}",
                         "I8MAD2 U8.sat r0, r3, r4, -pa2", "PCOEFF ; partial", "PTOFF ; partial"]),
            ):
                for pattern in patterns:
                    if pattern not in " ".join(output.split()):
                        raise RuntimeError(f"Missing {pattern!r} in {output}")
