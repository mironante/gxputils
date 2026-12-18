"""Compile Cg with a local Vita3K installation and compare exact USSE streams."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from compare_cg import check_streams, compile_sdk, inspect, run


def compile_batch(emulator, storage, jobs):
    """Run the installed compiler once. Never reuse a previous batch or its outputs."""
    folder = storage / "ux0/data/gxputils/shacccg"
    batch = folder / "batch"
    folder.mkdir(parents=True, exist_ok=True)
    batch.mkdir()
    manifest = batch / "stages"
    try:
        for i, (source, stage, _) in enumerate(jobs):
            shutil.copyfile(source, batch / f"{i:02}.cg")
        manifest.write_bytes("".join(stage[0] for _, stage, _ in jobs).encode("ascii"))
        result = subprocess.run([emulator, "--frontend", "sdl", "-w", "-r", "GXPC00001"],
                                cwd=emulator.parent, capture_output=True, timeout=120)
        report = folder / "report.txt"
        log = report.read_text(errors="replace") if report.is_file() else ""
        if result.returncode or not log.rstrip().endswith("PASS"):
            tail = (result.stdout + result.stderr).decode(errors="replace")[-1200:]
            raise RuntimeError(f"Vita3K exit {result.returncode}\n{log}\n{tail}")
        for i, (_, _, destination) in enumerate(jobs):
            shutil.copyfile(batch / f"{i:02}.gxp", destination)
        return next((line for line in log.splitlines() if line.startswith("libshacccg")), "")
    finally:
        manifest.unlink(missing_ok=True)
        for i in range(len(jobs)):
            for extension in ("cg", "gxp"):
                (batch / f"{i:02}.{extension}").unlink(missing_ok=True)
        batch.rmdir()


def compare(cli, stage, label, expected, actual, require_layout, require_bytes=False):
    before = inspect(cli, expected, stage)
    after = inspect(cli, actual, stage)
    layout = before[1:3] == after[1:3]
    identical = before[0] == after[0]
    def payload(data):
        # Exclude only the SDK version, GUIDs and compiler version.
        return data[:6] + data[8:12] + data[20:108] + data[112:]

    difference = "file identical" if identical else "file different"
    if not identical and payload(before[0]) == payload(after[0]):
        difference = "only version/ID fields differ"
    print(f"  {label}: layout {'match' if layout else 'different'}, {difference}")
    same = check_streams(expected, actual, "USSE")
    return same and (layout or not require_layout) and (identical or not require_bytes)


def check(args, root):
    storage = args.storage.resolve()
    emulator = args.vita3k.resolve()
    for path in (emulator, storage / "ux0/app/GXPC00001/eboot.bin",
                 storage / "ur0/data/libshacccg.suprx"):
        if not path.is_file():
            raise RuntimeError(f"Missing {path}")
    cli = args.cli.resolve()
    cases = []
    for binary in args.pairs:
        stage = run(cli, "info", binary).splitlines()[0].split()[-1]
        cases.append((binary.with_suffix(".cg"), stage, binary))
    if not cases:
        triangle = Path(__file__).resolve().parents[1] / "examples/vita/triangle"
        for stage in ("vertex", "fragment"):
            cases.append((triangle / f"triangle_{stage[0]}.cg", stage, None))

    originals = [(source, stage, root / f"{i}-original.gxp")
                 for i, (source, stage, _) in enumerate(cases)]
    version = compile_batch(emulator, storage, originals)
    print(version)
    rebuilt = []
    for i, (_, stage, binary) in enumerate(cases):
        source = root / f"{i}-reconstructed.cg"
        source.write_text(run(cli, "decompile", binary or originals[i][2], "--target", "cg"),
                          encoding="utf-8")
        rebuilt.append((source, stage, root / f"{i}-reconstructed.gxp"))
    if compile_batch(emulator, storage, rebuilt) != version:
        raise RuntimeError("Runtime compiler version changed between runs")

    passed = True
    for i, (source, stage, binary) in enumerate(cases):
        print(f"{source.name} ({stage})")
        original = originals[i][2]
        passed &= compare(cli, stage, "runtime original vs reconstructed", original,
                          rebuilt[i][2], args.require_layout, args.require_runtime_bytes)
        if binary:
            passed &= compare(cli, stage, "supplied vs runtime original", binary,
                              original, args.require_layout)
        if args.require_backend_streams:
            for label, job in (("original", originals[i]), ("reconstructed", rebuilt[i])):
                backend = root / f"{i}-{label}-backend.gxp"
                run(cli, "compile", job[0], "--stage", stage, "-o", backend)
                passed &= compare(cli, stage, f"runtime vs backend {label}", job[2],
                                  backend, args.require_layout)
        if args.psp2cgc:
            for label, job in (("original", originals[i]), ("reconstructed", rebuilt[i])):
                sdk = root / f"{i}-{label}-sdk.gxp"
                compile_sdk(args.psp2cgc, job[0], stage, sdk)
                passed &= compare(cli, stage, f"psp2cgc vs runtime {label}", sdk,
                                  job[2], args.require_layout)
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--vita3k", type=Path, required=True, help="Vita3K executable")
    parser.add_argument("--storage", type=Path, required=True, help="active Vita3K storage root")
    parser.add_argument("--psp2cgc", type=Path, help="also compare with the local desktop SDK")
    parser.add_argument("--require-backend-streams", action="store_true",
                        help="also require identical raw instructions from gxputils compile")
    parser.add_argument("--require-layout", action="store_true", help="also fail on binding differences")
    parser.add_argument("--require-runtime-bytes", action="store_true",
                        help="require byte-identical original and reconstructed libshacccg outputs")
    parser.add_argument("pairs", nargs="*", type=Path, help="GXP files with sibling .cg sources")
    args = parser.parse_intermixed_args()
    if len(args.pairs) > 64:
        parser.error("at most 64 pairs per run")
    try:
        with tempfile.TemporaryDirectory() as tmp:
            return int(not check(args, Path(tmp)))
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
