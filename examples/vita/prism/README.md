# GXP Prism

Prism 03.20 is a native 960 x 544 GXM material showcase. A red metallic sphere sits above a pedestal surrounded by a chrome cube, copper icosahedron, blue torus knot, white capsule, refractive glass octahedron and emissive dodecahedron. Orbit the camera to see the objects behind the sphere. The foreground shows a brick wall, riveted steel crate and stucco sphere.

## Build and run

From the repository root in WSL or Linux with VitaSDK installed, run

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset desktop
cmake --build --preset desktop
cmake --preset vita -DGXP_BUILD_VITA_PRISM=ON -DGXP_PRISM_CAPTURE=OFF -DGXP_PRISM_REFERENCE_GXP= -DGXP_PRISM_REFERENCE_GLASS=
cmake --build --preset vita
```

Install `build/vita/examples/vita/prism/gxp-prism.vpk` as **GXP Prism** (`GXPP00001`). The menu checks the packaged programs before submitting GPU work. Choose Cross for packaged Cg, Circle for packaged GLSL, Square for runtime Cg or Triangle for runtime GLSL. Relaunch to change modes. The live modes use the C99 compiler in `gxp::core` without `libshacccg.suprx`.

| During the scene | Action |
| --- | --- |
| Left stick | Orbit horizontally and vertically |
| Right stick up / down | Zoom in / out |
| Select | Switch between the glass close-up and the default camera |
| Cross | Pause or resume animation |
| Left / Right | Step through animation, including while paused |
| Circle | Toggle bump mapping |
| L / R | Decrease or increase bump strength |
| Up / Down | Raise roughness or lower it back to the original map |
| Square | Cycle through height, object-space normal, metallic, roughness, specular reflectance and shaded views |
| Triangle | Toggle refraction in the glass close-up or switch between red and steel in the overview |
| Cross + Select | Time 32 frames at the current camera position |
| R + Select | Freeze the scene and check 16 frames for changing RGB pixels |
| L + Select | Switch between the two-pass renderer and single-pass translucent glass |
| Start | Exit |

## Measure rendering time

Tap Select for the glass close-up. Hold Cross, tap Select, then release both. The camera and animation freeze. The app skips four warm-up frames, measures 32 frames and writes a `timing frames=32` line to `ux0:data/gxputils/prism.txt`. Cross resumes animation. Start can interrupt the run. For a single-pass comparison, toggle L + Select and repeat at the same camera position. To compare against the SDK, relaunch with R and use the same view.

The fields `first_us` and `composite_us` are mean microseconds for the first scene and the copy plus glass pass. The latter is zero when `glass=0`. The fields `mean_us` and `peak_us` cover both passes together. Timing starts after draining pending display work and ends after GXM completes the last pass, before presentation. These serialized measurements include CPU submission and GPU work. They exclude the display wait and cannot predict normal frame rate. Compare runs on the same hardware.

## Renderer

[Scene code](scene.hpp) builds indexed meshes and a 2048 x 2048 texture atlas at startup. Separate atlas regions hold smooth and perturbed normals, height, base color, metalness and roughness. The shared [renderer](../cube/main.cpp) uses perspective projection, a 50 degree vertical field of view, a tiled depth/stencil surface and the native color buffer. The display pitch includes padding to 1024 pixels. No CPU shading fallback is active.

The [Cg](prism_f.cg) and [GLSL](prism.frag) fragment programs evaluate GGX for the directional key and two moving point lights. A cool fill and two colored spotlights contribute diffuse lighting. Directions, attenuation and cone weights are evaluated at each object's center. GXM evaluates normal-dependent lighting per fragment. Key shadows use projected mesh silhouettes with a stencil to avoid repeated darkening. The remaining soft floor shadows and light pools use textured decals.

Press Cross to pause, then Select to see the green object split across the glass facets. Triangle switches between refracted and straight rays with the same reflection and tint. Select returns to the overview. Diagnostic map views bypass transmission.

The first GXM pass stores the opaque scene and marks visible glass pixels in alpha using the scene depth test. The [glass fragment shader](glass_f.cg) reconstructs the incident ray per pixel and applies Snell's law with a glass index of 1.5. It projects a fixed travel distance into the current image and blends the sampled color with a Fresnel reflection. This approximation cannot recover offscreen objects or trace a second exit surface. The renderer skips the second pass when the central sphere fully hides the glass. The extra 960 x 544 RGBA8 surface uses the same width and stride as the sampled texture. A GXM finish separates rendering from sampling. A dedicated [copy shader](../cube/cube_f.cg) draws the full screen, and only visible facets run the glass program. Synchronization can cost GPU time.

On physical Vita, 01.40 showed a black screen with the generated GGX program. The reference GGX displayed correctly until the shared glass pass produced flashing tiles. Version 01.50 renders on hardware. The SDK reference is stable while some pixels blink with the generated shaders. To isolate the second pass, hold L and tap Select in the overview. Confirm `Single pass glass` in the log. Orbit or tap Select to inspect the glass without sampling a render target. Repeat L + Select to restore refraction. Exit with Start if the picture flashes.

## Pixel stability on hardware

In 03.20, position the camera where pixels blink. Hold R and tap Select, then release both buttons. The camera and animation stay fixed for 16 submissions. The renderer waits for each completed display buffer, compares its visible RGB pixels against the first frame and writes a line like this to `ux0:data/gxputils/prism.txt`.

```text
stability frames=16 max_changed_rgb_pixels=0 glass=1
```

The number is the largest count of differing pixels in any one frame. Zero means the submitted images were stable during this check. Changes during animation or when the GPU runs without forced waits can still occur. The glass field reports whether transmission is enabled. Cross resumes animation. Run the same check under the SDK option when available. Diagnostic frames include readback overhead and should be excluded from performance comparisons.

## Optional local SDK comparison

To isolate compiler behavior, compile `prism_f.cg` with your local `psp2cgc` using the `sce_fp_psp2` profile and `-O3`. Set `-DGXP_PRISM_REFERENCE_GXP=/absolute/path/to/reference.gxp` when configuring the interactive build and rebuild. That VPK adds **R** to the menu. To replace the glass shader too, compile `glass_f.cg` with the same settings and add `-DGXP_PRISM_REFERENCE_GLASS=/absolute/path/to/reference_glass.gxp`. The log reports which reference programs were selected. Without that option R replaces only GGX. The camera, scene, vertex shader and GXM setup are shared. Recompile each reference when its source changes. Clear both options before distributing a build.

## Capture and diagnostics

Build the automated **Prism Capture** application (`GXPP00002`) separately for Vita3K OpenGL.

```sh
cmake --preset vita -B build/prism-capture -DGXP_BUILD_VITA_PRISM=ON -DGXP_PRISM_CAPTURE=ON
cmake --build build/prism-capture
```

Install `build/prism-capture/examples/vita/prism/gxp-prism.vpk`, launch it and wait for `Prism complete` in `ux0:data/gxputils/prism.txt`. The 60 raw RGBA8 frames require about 120 MiB. Check that all files are fresh and run

```sh
python3 tools/check_prism.py /path/to/storage/ux0/data/gxputils
```

The checker verifies a 16-frame stability run and a 32-frame two-pass timing report per mode and compares fifteen views across all four compiler paths, checks native frame size, material variation, motion, camera orbit, localized refraction, single-pass glass and compiler profiles. A successful emulator capture does not establish physical Vita performance.

For hardware testing, compare Cross with R if available. Record the menu choice and last lines of `ux0:data/gxputils/prism.txt`. A failure before the scene may indicate a missing file, compiler error or binding mismatch. GXM failures log the failed operation and error code. The interactive build displays the error until Start when scanout is available. Memory mapping failures include the requested and mapped byte counts. Frame checkpoints at 1, 60 and 300 record cumulative time, average FPS in tenths and two framebuffer pixels. The first frame includes startup synchronization.
