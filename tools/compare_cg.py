"""Compare gxputils with a local psp2cgc installation. No SDK files are distributed."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile


def run(*cmd):
    process = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if process.returncode:
        raise RuntimeError(f"{cmd[0]} exited {process.returncode}: "
                           f"{process.stdout.strip()} {process.stderr.strip()}")
    return process.stdout


def inspect(cli, path, stage):
    run(cli, "validate", path)
    info = run(cli, "info", path)
    if not info.splitlines()[0].endswith(" " + stage):
        raise RuntimeError(f"{path} has the wrong stage")
    binary = path.read_bytes()
    flags = struct.unpack_from("<I", binary, 20)[0]
    pa, sa, temps = struct.unpack_from("<HHI", binary, 48)
    primary, secondary = (struct.unpack_from("<I", binary, i)[0] for i in (60, 68))
    # Keep semantic names, widths and resource slots. Ignore usage counts
    # and compiler-generated literal allocations when comparing interfaces.
    bindings = run(cli, "bindings", path).splitlines()[1:]
    layout = sorted(re.split(r" (?:primary|secondary)\(r=", line)[0]
                    for line in bindings if not line.startswith("literal "))
    # The CLI intentionally abstracts away control bits in the iterator table.
    # Compare the records too, so premature end markers surface in this check.
    if stage == "fragment":
        limit = struct.unpack_from("<I", binary, 8)[0]
        base = 44 + struct.unpack_from("<i", binary, 44)[0]
        if not 0 <= base <= limit - 20 or limit > len(binary):
            raise RuntimeError(f"Invalid interface in {path}")
        count = struct.unpack_from("<H", binary, base + 12)[0]
        first = base + 16 + struct.unpack_from("<i", binary, base + 16)[0]
        if count and not 0 <= first <= limit - count * 16:
            raise RuntimeError(f"Invalid descriptor table in {path}")
        for i in range(count):
            record = struct.unpack_from("<4I", binary, first + i * 16)
            layout.append(f"descriptor {i} " + " ".join(f"{word:08x}" for word in record))
    params = sorted(line.strip() for line in info.splitlines() if line.startswith("  "))
    instructions = re.sub(r"^[0-9a-f]{8}  ", "", run(cli, "disasm", path), flags=re.MULTILINE)
    summary = (f"{len(binary)} bytes, flags {flags:#010x}, PA/SA/temp {pa}/{sa}/{temps}, "
               f"primary/secondary {primary}/{secondary}")
    return binary, params, layout, instructions, summary


def compile_sdk(compiler, source, stage, reference):
    profile = {"vertex": "sce_vp_psp2", "fragment": "sce_fp_psp2"}[stage]
    run(compiler, "-profile", profile, "-O3", "-o", reference, source)


def instruction_streams(path):
    """Extract raw USSE words from a validated GXP, ignoring metadata and padding."""
    data = path.read_bytes()
    size = struct.unpack_from("<I", data, 8)[0]
    if not 0x98 <= size <= len(data):
        raise RuntimeError(f"Invalid program length in {path}")
    streams = {}
    for name, field in (("primary", 0x40), ("secondary", 0x48)):
        count, delta = struct.unpack_from("<II", data, field - 4)
        start = field + delta
        if count and (start < 0x98 or start > size or count > (size - start) // 8):
            raise RuntimeError(f"Invalid {name} stream in {path}")
        streams[name] = data[start:start + count * 8]
    return streams


def check_streams(expected, actual, label="SDK"):
    reference = instruction_streams(expected)
    compiled = instruction_streams(actual)
    for name, before in reference.items():
        after = compiled[name]
        if before == after:
            print(f"    {label} {name}: {len(before) // 8} instructions match")
        else:
            first = next((i for i, (x, y) in enumerate(zip(before, after)) if x != y),
                         min(len(before), len(after))) // 8
            print(f"    {label} {name}: first difference at instruction {first} "
                  f"({len(before) // 8} expected, {len(after) // 8} actual)")
    return reference == compiled


def compare(cli, compiler, source, stage, generated, reference):
    compile_sdk(compiler, source, stage, reference)
    ours = inspect(cli, generated, stage)
    sdk = inspect(cli, reference, stage)
    print("    gxputils:", ours[-1])
    print("    psp2cgc: ", sdk[-1])
    fields = ("bytes", "parameters", "layout", "instructions")
    print("    " + ", ".join(f"{label} {'match' if ours[i] == sdk[i] else 'differ'}"
                            for i, label in enumerate(fields)))
    for index in (1, 2):
        if ours[index] != sdk[index]:
            for label, result in (("gxputils", ours), ("psp2cgc", sdk)):
                for line in result[index]:
                    print(f"      {label} {fields[index]}: {line}")
    return ours[1:3] == sdk[1:3]


def public_shaders():
    root = Path(__file__).resolve().parents[1]
    for name in ("triangle", "cube"):
        for stage in ("vertex", "fragment"):
            yield root / "examples/vita" / name / f"{name}_{stage[0]}.cg", stage
    yield root / "tests/shaders/sprite_v.cg", "vertex"
    yield root / "tests/shaders/composite_f.cg", "fragment"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--psp2cgc", required=True, type=Path)
    parser.add_argument("--vertex", type=Path, action="append", default=[])
    parser.add_argument("--fragment", type=Path, action="append", default=[])
    parser.add_argument("--require-backend-streams", action="store_true",
                        help="also require identical raw instructions from gxputils compile")
    parser.add_argument("--require-layout", action="store_true",
                        help="fail on parameter or physical binding differences")
    parser.add_argument("--require-sdk-streams", action="store_true",
                        help="require identical raw instructions after SDK GXP -> Cg -> SDK GXP")
    args = parser.parse_args()
    if not args.vertex and not args.fragment:
        for path, stage in public_shaders():
            getattr(args, stage).append(path)
    failed = False
    for stage, sources in (("vertex", args.vertex), ("fragment", args.fragment)):
        for source in sources:
            print(f"{source.name} ({stage})")
            try:
                with tempfile.TemporaryDirectory() as tmp:
                    generated = Path(tmp) / "gxputils.gxp"
                    run(args.cli, "compile", source, "--stage", stage, "-o", generated)
                    sdk = Path(tmp) / "sdk.gxp"
                    same = compare(args.cli, args.psp2cgc, source, stage, generated, sdk)
                    failed |= args.require_layout and not same
                    if args.require_backend_streams:
                        failed |= not check_streams(sdk, generated, "SDK vs backend")
                    if args.require_sdk_streams:
                        cg = Path(tmp) / "reconstructed.cg"
                        cg.write_text(run(args.cli, "decompile", sdk, "--target", "cg"), encoding="utf-8")
                        rebuilt = Path(tmp) / "rebuilt.gxp"
                        compile_sdk(args.psp2cgc, cg, stage, rebuilt)
                        run(args.cli, "validate", rebuilt)
                        failed |= not check_streams(sdk, rebuilt)
            except (OSError, RuntimeError, struct.error) as error:
                failed = True
                print("    failed:", error)
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
