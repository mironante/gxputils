"""Check the generated cases of tools/pair_cases.py without the SDK.

pairs.sha256 lists the cases whose complete file equals SDK 3.5.0 -O3 output,
with the first 16 digits of its digest. Every case, listed or not, must also
keep its meaning through the compiler and the decompiler. The tolerance allows
for literals that the SDK rounds to half precision.
"""
from pathlib import Path

import semantics
from pair_cases import cases

EXPECTED = {}
for line in Path(__file__).with_suffix(".sha256").read_text().splitlines():
    digest, name = line.split()
    EXPECTED[name] = digest
UNSUPPORTED = {"default": set(),
               "header": {"branches66", "branches67", "branches68", "branches69"}}


def check(group):
    return semantics.check(group, UNSUPPORTED, tolerance=1e-3, samples=4, digests=EXPECTED)


if __name__ == "__main__":
    total = semantics.check_all(cases(), check)
    print(", ".join(f"{total[key]} {key}" for key in ("exact", "default", "header", "unsupported")))
    if total["exact"] != len(EXPECTED):
        raise RuntimeError(f"Only {total['exact']} of {len(EXPECTED)} recorded cases were generated")
