# GXP Prism

GXP Prism is a C++20 VitaSDK example using `gxp::core` without `libshacccg.suprx`. A rotating hexagonal crystal floats over a lake. A white beam enters the crystal and fans out into seven colors. The spectral dispersion is a stylized effect.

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

Install `build/vita/examples/vita/prism/gxp-prism.vpk` as **GXP Prism 01.00** (`GXPP00001`). The menu validates both packaged shader pairs before enabling GPU work. Release the buttons, then choose Cross for packaged Cg, Circle for packaged GLSL, Square for live Cg or Triangle for live GLSL. Relaunch to switch language.

| During the scene | Action |
| --- | --- |
| Cross | Pause or resume rotation |
| Left / Right | Turn the crystal, including while paused |
| Square | Toggle the spectral fan and colored light on the water |
| Triangle | Toggle the projected and soft shadows |
| Start | Exit |

The [shared renderer](../cube/main.cpp) manages the display queue, shader reflection, patching, profiling and cleanup. The VPK uses the renderer's existing cube asset filenames. [Scene code](scene.hpp) constructs the texture atlas, rotates and projects the 24 facets, rejects back faces and computes directional lighting and specular highlights. Light-facing triangles project onto the water along the light direction. A second, compressed projection uses a rippled texture for the reflection. Alpha-blended tiles draw the beam, glow, glints and orbiting particles. The [Cg](prism_f.cg) and [GLSL](prism.frag) programs unpack two bytes from `tint.w` and use them to control opacity and highlights. The vertex shaders reuse the cube's matrix and UV interface.

## Capture and diagnostics

For the automated Vita3K OpenGL check use a separate build and the **Prism Capture** application (`GXPP00002`). This test submits GPU work automatically.

```sh
cmake --preset vita -B build/prism-capture -DGXP_BUILD_VITA_PRISM=ON -DGXP_PRISM_CAPTURE=ON
cmake --build build/prism-capture
```

Install `build/prism-capture/examples/vita/prism/gxp-prism.vpk` in Vita3K, launch it and wait for `Prism complete` in `ux0:data/gxputils/prism.txt`. Verify that all eight `prism-*.rgba` files are fresh and run

```sh
python3 tools/check_prism.py /path/to/storage/ux0/data/gxputils
```

The checker compares frames 0 and 89 across all four modes, checks motion and spectral bands and verifies compiler profiles. Vita3K OpenGL passed these checks. Physical hardware timing and controls remain unverified.

For a CPU or live compilation failure, inspect the most recent log entries for a missing file, source offset or binding mismatch. A graphics failure logs the last GXM operation and error code when available. If the menu fails, check the package ID and rebuild both the desktop compiler and the VPK.
