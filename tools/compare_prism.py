"""Compare Prism variants and independent color expressions with a local SDK."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import tempfile

from compare_cg import compile_sdk, instruction_streams, run


def color_expressions():
    for lane in ("uv.x", "uv.y"):
        for op in ("*", "+", "-"):
            yield f"gain {op} {lane}"
        yield f"{lane} - gain"
        for other in ("uv.x", "uv.y"):
            yield f"{lane} * gain + {other}"
            yield f"gain + {lane} * {other}"
            yield f"gain * ({lane} + {other})"
            yield f"gain * ({lane} - {other})"
        for exponent in range(2, 9):
            yield "gain * (" + "*".join([lane] * exponent) + ")"
    # Exercise every X/Y split and a second source order.
    for n in range(2, 9):
        for split in range(1, n):
            factors = ["uv.x"] * split + ["uv.y"] * (n - split)
            for order in (factors, reversed(factors)):
                yield "gain * (" + "*".join(order) + ")"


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
    for count, text in matched:
        changed = (text.replace("0.045", "0.065").replace("0.31831", "0.29")
                   .replace("6.0", "5.2").replace("0.39", "0.38")
                   .replace("tint[6]", "ambient_row").replace("tint[7]", "tint[6]")
                   .replace("ambient_row", "tint[7]"))
        for power in range(2, 9):
            for label, shader in (("power", text), ("mixed", changed)):
                if power == 5 and label == "power":
                    continue
                path = folder / f"{label}{count}_{power}.cg"
                path.write_text(shader.replace("x*x*x*x*x", "*".join(["x"] * power)))
                yield path
    yield root / "glass_f.cg"
    for i, expr in enumerate(color_expressions()):
        path = folder / f"color_math{i}.cg"
        path.write_text("float4 main(float2 uv : TEXCOORD0, uniform float4 gain) : COLOR {"
                        f" return {expr}; }}")
        yield path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gxputils")
    parser.add_argument("psp2cgc")
    parser.add_argument("--all-powers", action="store_true",
                        help="accepted for compatibility, all powers are tested by default")
    args = parser.parse_args()
    compare(args, lambda folder: ((path, "fragment") for path in variants(folder)))


def compare(args, shaders):
    failed = []
    total = 0

    def check(item):
        path, stage = item
        ours = folder / (path.stem + ".gxp")
        sdk = folder / (path.stem + ".sdk.gxp")
        compile_sdk(args.psp2cgc, path, stage, sdk)
        run(args.gxputils, "compile", path, "--stage", stage, "-o", ours, "--sdk-header")
        for binary in (ours, sdk):
            run(args.gxputils, "validate", binary)
        a, b = instruction_streams(ours), instruction_streams(sdk)
        fields = []
        for stream in ("primary", "secondary"):
            marker = "=" if a[stream] == b[stream] else "!"
            fields.append(f"{len(a[stream])//8}/{len(b[stream])//8}{marker}")
        return path.stem, fields, ours.read_bytes() == sdk.read_bytes()

    print("Variant          Primary    Secondary  File    (generated/SDK counts, = identical)")
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        # Each case has its own files. Only the external compilers run in parallel.
        with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
            for stem, fields, same in pool.map(check, list(shaders(folder))):
                total += 1
                print(f"{stem:16} {fields[0]:10} {fields[1]:10} {'exact' if same else 'diff'}")
                if not same:
                    failed.append(stem)
    print(f"{total-len(failed)}/{total} identical GXP files")
    if failed:
        raise SystemExit("SDK differences for " + ", ".join(failed))


if __name__ == "__main__":
    main()
