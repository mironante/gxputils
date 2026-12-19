"""Validate the eight Prism Capture frames and runtime compiler profiles."""
import argparse
from pathlib import Path
from check_cube import check_profiles


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="Vita3K storage/ux0/data/gxputils")
    root = parser.parse_args().folder
    check_profiles(root / "prism.txt", "Prism")
    frames = []
    for moment in ("start", "end"):
        def read(mode):
            return (root / f"prism-{mode}-{moment}.rgba").read_bytes()

        frame = read("cg")
        if len(frame) != 960 * 544 * 4:
            raise ValueError(f"Invalid {moment} frame size")
        for mode in ("glsl", "runtime", "live-glsl"):
            if read(mode) != frame:
                raise ValueError(f"{mode} differs from packaged Cg at {moment}")
        # Require a bright crystal and distinct spectral bands to the right.
        center = 4 * (960 * 225 + 480)
        if max(frame[center:center+3]) < 100:
            raise ValueError("Dark prism center")
        bands = [frame[i:i+3] for i in range(4 * (960 * 65 + 850), 4 * (960 * 340 + 850), 960 * 4)]
        for channel in range(3):
            if max(pixel[channel] for pixel in bands) < 145:
                raise ValueError(f"Missing spectral channel {channel}")
        frames.append(frame)
    changed = sum(abs(a-b) > 10 for a, b in zip(frames[0][::4], frames[1][::4]))
    if changed < 20000:
        raise ValueError(f"Insufficient motion, only {changed} red values changed")
    print(f"All eight Prism frames matched across modes, {changed} red values changed between frames")


if __name__ == "__main__":
    main()
