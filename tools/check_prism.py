"""Validate the Prism material views and runtime compiler profiles."""
import argparse
from pathlib import Path
from check_cube import check_profiles


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="Vita3K storage/ux0/data/gxputils")
    root = parser.parse_args().folder
    check_profiles(root / "prism.txt", "Prism")
    # Probe inside the silhouettes to exclude background and antialiasing.
    def reds(frame, cx, cy):
        return [frame[4 * (960 * (cy+y) + cx+x)]
                for y in range(-78, 79) for x in range(-78, 79)
                if x*x + y*y < 78*78]

    maps = ("height", "normal", "metallic", "roughness", "specular")
    for moment in ("start", *maps, "smooth", "rough", "steel", "end"):
        frame = (root / f"prism-cg-{moment}.rgba").read_bytes()
        if len(frame) != 960 * 544 * 4:
            raise ValueError(f"Invalid {moment} frame size")
        for mode in ("glsl", "runtime", "live-glsl"):
            if (root / f"prism-{mode}-{moment}.rgba").read_bytes() != frame:
                raise ValueError(f"{mode} differs from packaged Cg at {moment}")
        glass = reds(frame, 480, 216)
        if moment == "start":
            reference = frame
            if max(glass) < 45 or min(glass) > 30:
                raise ValueError("Missing contrast in transmitted studio light")
        if moment in maps or moment == "start":
            for x in (164, 796):
                metal = reds(frame, x, 295)
                if max(metal) - min(metal) < 60:
                    raise ValueError(f"Missing metal detail at x={x} in {moment}")
            if moment == "metallic":
                if max(glass) > 5 or max(metal) < 240:
                    raise ValueError("Expected dielectric glass and conductive metal")
            elif max(glass) - min(glass) < 10:
                raise ValueError(f"Missing glass detail in {moment}")
        else:
            changed = sum(abs(a-b) > 10 for a, b in zip(reference[::4], frame[::4]))
            if changed < 5000:
                raise ValueError(f"Only {changed} red values changed in {moment}")
            print(f"{moment}: {changed} red values changed by more than 10")
    print("All ten Prism views match across packaged and live Cg and GLSL")


if __name__ == "__main__":
    main()
