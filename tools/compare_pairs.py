"""Compare the generated vector schedule cases with a local SDK compiler.

Exits with an error if a case recorded in tests/pairs.sha256 differs. --record
rewrites that file with the cases that are identical now. The digests contain
no SDK data.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from compare_cg import run
from pair_cases import cases

RECORD = Path(__file__).resolve().parents[1] / "tests/pairs.sha256"


def tool(path):
    return shutil.which(path) or str(Path(path).resolve())


def compare(compiler, sdk_compiler, cases):
    """The name, source and digest of each case. The digest is empty for files that differ from
    those of the SDK, and None for sources that either compiler rejects."""
    cases = list(cases)

    def compile_sdk(case):
        name, stage, _ = case
        # The binary stores a hash of the source path, so pass a plain name.
        subprocess.run([sdk_compiler, "-profile", f"sce_{stage[0]}p_psp2", "-O3", "-o", f"../sdk/{name}.gxp", f"{name}.cg"],
                       cwd=folder / stage, capture_output=True)

    def check(case):
        name, stage, source = case
        ours, sdk = folder / f"{stage}-out" / f"{name}.cg.gxp", folder / "sdk" / f"{name}.gxp"
        if not ours.exists() or not sdk.exists():
            return name, source, None
        data = ours.read_bytes()
        if data != sdk.read_bytes():
            run(compiler, "validate", ours)
            return name, source, ""
        return name, source, hashlib.sha256(data).hexdigest()[:16]

    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        (folder / "sdk").mkdir()
        for name, stage, source in cases:
            (folder / stage).mkdir(exist_ok=True)
            (folder / stage / f"{name}.cg").write_text(source, newline="\n")
        with ThreadPoolExecutor(min(16, os.cpu_count() or 1)) as pool:
            sdk = pool.map(compile_sdk, cases)
            for stage in {stage for _, stage, _ in cases}:
                # This exits with an error if one source is rejected.
                subprocess.run([compiler, "batch", "compile", stage, "--stage", stage, "-o", f"{stage}-out", "--sdk-header"],
                               cwd=folder, capture_output=True)
            list(sdk)
            return list(pool.map(check, cases))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gxputils", type=tool)
    parser.add_argument("psp2cgc", type=tool)
    parser.add_argument("--record", action="store_true", help="rewrite tests/pairs.sha256")
    parser.add_argument("--list", action="store_true", help="print the source of every difference")
    args = parser.parse_args()
    results = compare(args.gxputils, args.psp2cgc, cases())

    exact, total = Counter(), Counter()
    for name, source, digest in results:
        family = re.sub(r"\d+$", "", name)
        total[family] += 1
        exact[family] += bool(digest)
        if args.list and not digest:
            print(f"{name}{' (unsupported)' if digest is None else ''}: {source}")
    for family in total:
        print(f"{family:16} {exact[family]}/{total[family]}")
    print(f"{sum(exact.values())}/{sum(total.values())} identical GXP files")

    same = {name: digest for name, _, digest in results if digest}
    if args.record:
        RECORD.write_text("".join(f"{digest} {name}\n" for name, digest in same.items()))
        return
    recorded = [line.split()[1] for line in RECORD.read_text().splitlines()]
    if missing := [name for name in recorded if name not in same]:
        raise SystemExit("SDK differences for " + ", ".join(missing))


if __name__ == "__main__":
    main()
