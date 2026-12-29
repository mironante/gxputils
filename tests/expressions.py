"""Check expressions whose files equal SDK 3.5.0 -O3 output, without the SDK.

expressions.sha256 holds the first 16 digits of the digest of each complete
--sdk-header file. All expressions must also keep their meaning through both
modes of the compiler and through the decompiler.
tools/compare_expressions.py records new ones.
"""
import semantics
from expression_cases import case, recorded

EXPECTED = {case(text)[0]: digest for text, digest in recorded().items()}


def check(group):
    return semantics.check(group, {"default": set(), "header": set()}, tolerance=1e-3, samples=3,
                           digests=EXPECTED, undefined=True)


if __name__ == "__main__":
    total = semantics.check_all(map(case, recorded()), check)
    print(", ".join(f"{total[key]} {key}" for key in ("exact", "default", "header")))
    if not EXPECTED or total["exact"] != len(EXPECTED):
        raise RuntimeError(f"Only {total['exact']} of {len(EXPECTED)} recorded expressions were checked")
