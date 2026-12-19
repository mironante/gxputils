"""Compare packaged Cg, runtime Cg and GLSL RGBA8 captures from GXP Cube Capture in Vita3K."""
from pathlib import Path
import argparse


def read_frame(folder, name):
    path = folder / f"cube-{name}.rgba"
    data = path.read_bytes()
    if len(data) != 960 * 544 * 4:
        raise ValueError(f"Invalid frame size in {path}")
    return data


def probe(frame, x, y, expected):
    offset = (960 * y + x) * 4
    actual = tuple(frame[offset:offset + 4])
    if max(abs(a - b) for a, b in zip(actual, (*expected, 255))) > 20:
        raise ValueError(f"Pixel ({x}, {y}) expected RGB near {expected}, got {actual}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="Vita3K storage/ux0/data/gxputils")
    parser.add_argument("--profiles", action="store_true", help="verify timing and sizes for the latest capture")
    args = parser.parse_args()
    if args.profiles:
        check_profiles(args.folder / "cube.txt")
    first = read_frame(args.folder, "cg-start")
    last = read_frame(args.folder, "cg-end")
    for variant in ("glsl", "runtime", "live-glsl"):
        compare(args.folder, variant, first, last)
    print("Packaged and runtime Cg and GLSL match at every pixel in both frames")
    check_motion(first, last)


def check_profiles(path, name="Cube"):
    log = path.read_text(errors="replace")
    _, marker, run = log.rpartition(f"GXP {name} CPU check")
    if not marker or f"{name} complete" not in run:
        raise ValueError("Latest capture did not finish")
    records = {}
    for line in run.splitlines():
        if not line.startswith("profile "):
            continue
        _, language, stage, *fields = line.split()
        records[language, stage] = {k: int(v) for k, v in (item.split("=") for item in fields)}
    for language in ("Cg", "GLSL"):
        pair = records[language, "pair"]
        elapsed = size = 0
        for stage in ("vertex", "fragment"):
            row = records[language, stage]
            if (row["status"] or row["compile_us"] < 0 or row["gxp_bytes"] <= 0 or
                    not 0 < row["source_bytes"] <= pair["source_capacity"]):
                raise ValueError(f"Invalid {language} {stage} profile")
            elapsed += row["compile_us"]
            size += row["gxp_bytes"]
        if elapsed != pair["compile_us"] or size > pair["gxp_capacity"]:
            raise ValueError(f"Inconsistent {language} totals")
        print(f"{language} pair compiled in {elapsed} us, {size} bytes of GXP")


def compare(folder, variant, first, last):
    for name, expected in (("start", first), ("end", last)):
        actual = read_frame(folder, f"{variant}-{name}")
        if actual != expected:
            index = next(i for i, (a, b) in enumerate(zip(expected, actual)) if a != b) // 4
            raise ValueError(f"{name}: first Cg/{variant} mismatch at ({index % 960}, {index // 960})")


def check_motion(first, last):
    for frame in (first, last):
        probe(frame, 30, 30, (16, 23, 44))
        probe(frame, 480, 195, (215, 152, 35))
        probe(frame, 400, 340, (24, 170, 160))
    probe(first, 565, 330, (220, 215, 195))  # pip
    probe(first, 525, 310, (205, 65, 65))
    probe(last, 525, 310, (25, 180, 170))
    changed = sum(a != b for a, b in zip(first[::4], last[::4]))
    if not 50000 < changed < 180000:
        raise ValueError(f"Unexpected motion or background change ({changed} red values changed)")
    print(f"Cube probes passed, {changed} pixels changed in the red channel")


if __name__ == "__main__":
    main()
