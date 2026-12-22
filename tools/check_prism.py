"""Validate the Prism material views and runtime compiler profiles."""
import argparse
from pathlib import Path
from check_cube import check_profiles


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="Vita3K storage/ux0/data/gxputils")
    root = parser.parse_args().folder
    check_profiles(root / "prism.txt", "Prism")
    run = (root / "prism.txt").read_text(errors="replace").rpartition("GXP Prism CPU check")[2]
    stable = [line for line in run.splitlines() if line.startswith("stability frames=")]
    if len(stable) != 4 or any("frames=16 max_changed_rgb_pixels=0 " not in line for line in stable):
        raise ValueError(f"Missing or unstable repeated frames: {stable}")
    print("16 identical frozen frames per compiler path")
    timings = [line for line in run.splitlines() if line.startswith("timing frames=")]
    if len(timings) != 4:
        raise ValueError(f"Expected four render timing reports, got {len(timings)}")
    for line in timings:
        values = dict(item.split("=") for item in line.split()[1:])
        first, second, mean, peak = (int(values[key]) for key in
                                      ("first_us", "composite_us", "mean_us", "peak_us"))
        if (values["frames"] != "32" or values["glass"] != "1" or min(first, second) <= 0
                or mean - first - second not in (0, 1) or peak < mean):
            raise ValueError(f"Invalid render timings: {line}")
    print("32 timed two-pass frames per compiler path")
    views = ("start", "height", "normal", "metallic", "roughness", "specular",
             "smooth", "rough", "steel", "end", "orbit", "reverse", "glass", "straight", "single")

    def rgb(frame, x, y):
        i = (960*y+x)*4
        return tuple(frame[i:i+3])

    for moment in views:
        frame = (root / f"prism-cg-{moment}.rgba").read_bytes()
        if len(frame) != 960 * 544 * 4:
            raise ValueError(f"Invalid {moment} frame size")
        for mode in ("glsl", "runtime", "live-glsl"):
            if (root / f"prism-{mode}-{moment}.rgba").read_bytes() != frame:
                raise ValueError(f"{mode} differs from packaged Cg at {moment}")
        r, g, b = rgb(frame, 480, 235)
        if moment == "start":
            reference = frame
            if r < 65 or r < 2*g or r < 2*b:
                raise ValueError("Missing red metal sphere")
            brick = rgb(frame, 130, 330)
            knot = rgb(frame, 300, 285)
            if brick[0] <= brick[2] or knot[2] <= knot[0]:
                raise ValueError("Missing brick or blue knot")
            continue
        if moment == "glass":
            refracted = frame
        if moment == "single":
            changed = sum(abs(a-b)>10 for a,b in zip(refracted[1::4],frame[1::4]))
            if not 2000 < changed < 50000:
                raise ValueError(f"Unexpected single-pass glass difference ({changed} pixels)")
        if moment == "straight":
            # Same camera, lighting, normals and Fresnel. Only eta changes.
            moved = 0
            for i in range(0, len(frame), 4):
                if frame[i:i+3] == refracted[i:i+3]:
                    continue
                y, x = divmod(i//4, 960)
                if not (315 <= x <= 645 and 105 <= y <= 435):
                    raise ValueError("Refraction modified the background outside the lens")
                moved += max(abs(frame[i+c]-refracted[i+c]) for c in range(3)) > 15
            if moved < 3000:
                raise ValueError(f"Insufficient refraction in glass close-up ({moved} pixels)")
            print(f"Glass refraction changed {moved} pixels by more than 15")
        if moment == "metallic":
            if r < 245 or rgb(frame, 389, 455)[0] > 10 or rgb(frame, 195, 420)[0] < 160:
                raise ValueError("Metalness differs on the hero, stucco or crate")
        if moment == "roughness" and rgb(frame, 389, 455)[0] < r+100:
            raise ValueError("Stucco should be rougher than the red sphere")
        if moment == "reverse" and rgb(frame, 300, 285)[1] < 100:
            raise ValueError("Missing green material after half orbit")
        if moment == "steel" and r > b:
            raise ValueError("Hero material did not switch to steel")
        if moment in ("height", "normal", "roughness"):
            patch = [rgb(frame, x, y)[0] for x in range(380, 440) for y in range(405, 465)]
            if max(patch)-min(patch) < 25:
                raise ValueError(f"Insufficient stucco variation in {moment}")
        changed = sum(abs(a-b) > 10 for a, b in zip(reference[1::4], frame[1::4]))
        if changed < (150 if moment == "steel" else 2500):
            raise ValueError(f"Only {changed} green samples changed in {moment}")
        print(f"{moment}: {changed} green samples changed by more than 10")
    print(f"All {len(views)} Prism views match across packaged and live Cg and GLSL")


if __name__ == "__main__":
    main()
