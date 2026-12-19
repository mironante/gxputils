# GXP Prism

GXP Prism is a C++20 VitaSDK example using `gxp::core` without `libshacccg.suprx`. It renders a rippled glass sphere between machined copper and steel. Watch the moving highlight cross the grooves, then pause the light and toggle the bump map to compare the surfaces.

## Build and run

From the repository root in WSL or Linux with VitaSDK installed, run

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset desktop
cmake --build --preset desktop
cmake --preset vita -DGXP_BUILD_VITA_PRISM=ON -DGXP_PRISM_CAPTURE=OFF
cmake --build --preset vita
```

Install `build/vita/examples/vita/prism/gxp-prism.vpk` as **GXP Prism 01.10** (`GXPP00001`). The menu validates both packaged shader pairs before enabling GPU work. Release the buttons, then choose Cross for packaged Cg, Circle for packaged GLSL, Square for live Cg or Triangle for live GLSL. Relaunch to switch language.

| During the scene | Action |
| --- | --- |
| Cross | Pause or resume the key light |
| Left / Right | Move the light, even when paused |
| Circle | Switch between smooth and full bump strength |
| L / R | Decrease or increase bump strength |
| Up / Down | Raise roughness or lower it back to the original map |
| Square | Cycle through height, normal, metallic, roughness, specular and shaded views |
| Triangle | Switch the center sphere between glass and steel |
| Start | Exit |

## How the materials work

The [shared renderer](../cube/main.cpp) uses the cube's matrix and UV vertex shaders and asset filenames. It checks the fragment uniform array before uploading eight float4 values per draw. The spheres are textured quads with a fixed orthographic view.

At startup [scene.hpp](scene.hpp) generates a 1024 x 2048 RGBA atlas. The material tiles hold metallic, roughness, specular and height in RGBA order. Differences between neighboring heights give a gradient that is projected onto the sphere's tangent plane. The shader blends the smooth and perturbed normals using the bump control. Bumps change lighting and reflections while preserving the silhouette.

The [Cg](prism_f.cg) and [GLSL](prism.frag) fragment shaders evaluate a moving directional light per pixel using GGX, Smith-Schlick masking and Schlick Fresnel. Roughness blends sharp and filtered studio reflections. The glass lookup uses refraction through two interfaces at an index of 1.52 and colored absorption. The CPU precomputes these optical paths for the fixed camera. Floor reflections, moving shadows and focused light under the glass are approximations.

## Capture and diagnostics

For the automated Vita3K OpenGL check use a separate build and the **Prism Capture** application (`GXPP00002`). This test submits GPU work automatically.

```sh
cmake --preset vita -B build/prism-capture -DGXP_BUILD_VITA_PRISM=ON -DGXP_PRISM_CAPTURE=ON
cmake --build build/prism-capture
```

Install `build/prism-capture/examples/vita/prism/gxp-prism.vpk` in Vita3K, launch it and wait for `Prism complete` in `ux0:data/gxputils/prism.txt`. Verify that all 40 `prism-*.rgba` files are fresh and run

```sh
python3 tools/check_prism.py /path/to/storage/ux0/data/gxputils
```

The checker compares ten views across all four modes, verifies compiler profiles and probes material variation. The five map views and the smooth, rough and steel comparisons keep the initial light angle. The final view advances the light by 89 animation steps. Vita3K OpenGL passed these checks. Physical hardware timing and controls remain unverified.

For a CPU or live compilation failure, inspect the most recent log entries for a missing file, source offset or binding mismatch. A graphics failure logs the last GXM operation and error code when available. If the menu fails, check the package ID and rebuild both the desktop compiler and the VPK.
