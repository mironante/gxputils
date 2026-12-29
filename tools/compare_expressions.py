"""Compare the expressions of tests/expressions.sha256 with a local SDK compiler.

Exits with an error if one of them differs. --add FILE also tries the expressions
in a text file, one per line, and records those with identical files. The digests
contain no SDK data.
"""
import argparse
from pathlib import Path

from compare_pairs import compare, tool
from expression_cases import RECORD, case, recorded


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gxputils", type=tool)
    parser.add_argument("psp2cgc", type=tool)
    parser.add_argument("--add", type=Path, help="text file with further expressions to record")
    parser.add_argument("--list", action="store_true", help="print every expression that differs")
    args = parser.parse_args()

    known = recorded()
    added = [line.strip() for line in args.add.read_text().splitlines() if line.strip()] if args.add else []
    texts = list(dict.fromkeys([*known, *added]))
    results = compare(args.gxputils, args.psp2cgc, map(case, texts))
    same = {text: digest for text, (_, _, digest) in zip(texts, results) if digest}
    if args.list:
        for text, (_, _, digest) in zip(texts, results):
            if not digest:
                print(f"{'unsupported' if digest is None else 'different'}: {text}")
    print(f"{len(same)}/{len(texts)} identical GXP files")
    if missing := [text for text in known if text not in same]:
        raise SystemExit("SDK differences for\n" + "\n".join(missing))
    if added:
        RECORD.write_text("".join(f"{digest} {text}\n" for text, digest in same.items()), newline="\n")


if __name__ == "__main__":
    main()
