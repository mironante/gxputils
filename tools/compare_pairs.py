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
    def check(case):
        name, stage, source = case
        (folder / (name + ".cg")).write_text(source, newline="\n")
        ours, sdk = folder / (name + ".gxp"), folder / (name + ".sdk.gxp")
        # The binary stores a hash of the source path, so pass a plain name.
        done = subprocess.run([sdk_compiler, "-profile", f"sce_{stage[0]}p_psp2", "-O3", "-o", sdk.name, name + ".cg"],
                              cwd=folder, capture_output=True)
        if done.returncode:
            return name, source, None
        done = subprocess.run([compiler, "compile", name + ".cg", "--stage", stage, "-o", ours.name, "--sdk-header"],
                              cwd=folder, capture_output=True)
        if done.returncode:
            return name, source, None
        run(compiler, "validate", ours)
        data = ours.read_bytes()
        return name, source, hashlib.sha256(data).hexdigest()[:16] if data == sdk.read_bytes() else ""

    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        with ThreadPoolExecutor(min(16, os.cpu_count() or 1)) as pool:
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
