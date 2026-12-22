"""Rebuild Prism lighting variants and compare full files and USSE with a local SDK."""
import argparse
from pathlib import Path
import tempfile

from compare_cg import compile_sdk, instruction_streams, run


def variants(folder):
    root = Path(__file__).resolve().parents[1] / "examples/vita/prism"
    source = (root / "prism_f.cg").read_text()
    matched = []
    for lights in range(1, 6):
        pos = source.index(f"tint[{2*lights + 7}].x")
        cut = source.rindex("            {", 0, pos)
        path = folder / f"lights{lights}.cg"
        path.write_text(source[:cut] + source[source.index("            radiance += diffuse"):])
        yield path
        matched.append((lights, path.read_text()))
    matched.append((6, source))
    for count, text in matched:
        for label, changed in (
            ("material", text.replace("0.045", "0.065").replace("0.31831", "0.29")),
            ("environment", text.replace("6.0", "5.2").replace("0.39", "0.38")),
            ("colors", text.replace("tint[6]", "ambient_row")
                .replace("tint[7]", "tint[6]").replace("ambient_row", "tint[7]")),
            ("half_vectors", text.replace("tint[19]", "half_vector")
                .replace("tint[20]", "tint[19]").replace("half_vector", "tint[20]")),
        ):
            if label == "half_vectors" and count < 4:
                continue
            path = folder / f"{label}{count}.cg"
            path.write_text(changed)
            yield path
    yield root / "prism_f.cg"
    for power in (2, 3, 4, 6, 7, 8):
        path = folder / f"power{power}.cg"
        path.write_text(source.replace("x*x*x*x*x", "*".join(["x"] * power)))
        yield path
    yield root / "glass_f.cg"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gxputils")
    parser.add_argument("psp2cgc")
    args = parser.parse_args()
    failed = []
    print("Variant          Primary    Secondary  File    (generated/SDK counts, = identical)")
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        for path in variants(folder):
            ours = folder / (path.stem + ".gxp")
            sdk = folder / (path.stem + ".sdk.gxp")
            compile_sdk(args.psp2cgc, path, "fragment", sdk)
            run(args.gxputils, "compile", path, "--stage", "fragment", "-o", ours, "--sdk-header")
            for binary in (ours, sdk):
                run(args.gxputils, "validate", binary)
            a, b = instruction_streams(ours), instruction_streams(sdk)
            same = ours.read_bytes() == sdk.read_bytes()
            fields = []
            for stream in ("primary", "secondary"):
                marker = "=" if a[stream] == b[stream] else "!"
                fields.append(f"{len(a[stream])//8}/{len(b[stream])//8}{marker}")
            print(f"{path.stem:16} {fields[0]:10} {fields[1]:10} {'exact' if same else 'diff'}")
            if not same:
                failed.append(path.stem)
    if failed:
        raise SystemExit("Lost SDK parity for " + ", ".join(failed))


if __name__ == "__main__":
    main()
