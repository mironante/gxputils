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
    args = parser.parse_args()
    first = read_frame(args.folder, "cg-start")
    last = read_frame(args.folder, "cg-end")
    for variant in ("glsl", "runtime", "live-glsl"):
        compare(args.folder, variant, first, last)
    print("Packaged and runtime Cg and GLSL match at every pixel in both frames")
    check_motion(first, last)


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
