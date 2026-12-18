"""Compile original and reconstructed Cg side by side without changing the inputs."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--psp2cgc", type=Path, help="also compare both sources with a local SDK compiler")
    parser.add_argument("--require-sdk-streams", action="store_true",
                        help="require both SDK compilations to match the supplied GXP instructions")
    parser.add_argument("--require-backend-streams", action="store_true",
                        help="require both gxputils compilations to match the supplied GXP instructions")
    parser.add_argument("--require-pair-bytes", action="store_true",
                        help="require identical gxputils files for original and reconstructed Cg")
    parser.add_argument("pairs", nargs="+", type=Path, help="GXP files with matching .cg files")
    args = parser.parse_args()
    if args.require_sdk_streams and not args.psp2cgc:
        parser.error("--require-sdk-streams needs --psp2cgc")
    cli = args.cli.resolve()

    def run(*argv):
        return subprocess.run([cli, *argv], capture_output=True, check=False)

    def signature(path):
        listing = run("disasm", path)
        bindings = run("bindings", path)
        if listing.returncode or bindings.returncode:
            raise RuntimeError(f"Could not inspect {path}")
        # Exclude physical file offsets while retaining stream divisions.
        instructions = re.sub(rb"^[0-9a-f]{8}  ", b"", listing.stdout, flags=re.MULTILINE)
        return instructions, bindings.stdout

    failed = 0
    for binary in args.pairs:
        original = binary.with_suffix(".cg")
        info = run("info", binary)
        if info.returncode or not original.is_file():
            print(f"{binary}: missing Cg or unreadable GXP")
            failed += 1
            continue
        stage = info.stdout.splitlines()[0].split()[-1].decode()
        print(f"{binary.name} ({stage})")
        reference = signature(binary)
        results = []
        with tempfile.TemporaryDirectory(dir=cli.parent) as directory:
            root = Path(directory)
            generated = root / "reconstructed.cg"
            source = run("decompile", binary, "--target", "cg")
            if not source.returncode:
                generated.write_bytes(source.stdout)
            else:
                print("  decompile failed:", source.stderr.decode(errors="replace").strip())
                failed += 1
            for label, path in (("original", original), ("reconstructed", generated)):
                if not path.exists():
                    continue
                output = root / (label + ".gxp")
                result = run("compile", path, "--stage", stage, "-o", output)
                if result.returncode:
                    print(f"  {label} failed ({result.returncode}):",
                          result.stderr.decode(errors="replace").strip())
                    failed += 1
                    continue
                data = output.read_bytes()
                version = f"{data[4]}.{data[5]}"
                digest = hashlib.sha256(data).hexdigest()[:16]
                print(f"  {label}: GXP {version}, {len(data)} bytes, sha256 {digest}")
                check = run("validate", output)
                if check.returncode:
                    print("  validation failed:", check.stderr.decode(errors="replace").strip())
                    failed += 1
                    continue
                compiled = signature(output)
                if args.require_backend_streams:
                    from compare_cg import check_streams
                    if not check_streams(binary, output, "supplied vs backend"):
                        failed += 1
                if args.psp2cgc:
                    from compare_cg import check_streams, compare
                    try:
                        sdk = root / (label + "-sdk.gxp")
                        compare(cli, args.psp2cgc, path, stage, output, sdk)
                        if not check_streams(binary, sdk) and args.require_sdk_streams:
                            failed += 1
                    except (OSError, RuntimeError) as error:
                        print("    SDK comparison failed:", error)
                        failed += 1
                results.append((data, compiled))
                print("    vs supplied GXP: instructions",
                      "match" if compiled[0] == reference[0] else "differ",
                      "and bindings", "match" if compiled[1] == reference[1] else "differ")
                if result.stderr:
                    print(" ", result.stderr.decode(errors="replace").strip())
            if len(results) == 2:
                if args.require_pair_bytes and results[0][0] != results[1][0]:
                    failed += 1
                print("  recompiled pair: bytes", "match" if results[0][0] == results[1][0] else "differ",
                      "and instructions", "match" if results[0][1][0] == results[1][1][0] else "differ")
    return int(failed != 0)


if __name__ == "__main__":
    raise SystemExit(main())
