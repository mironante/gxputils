# Vita triangle test

**Do not launch GXP Triangle 01.00.** A physical Vita showed a black screen that persisted after minimizing the app and required a reboot. The original log was empty. The failure point is unknown. The old renderer in `main.cpp` is excluded from the build.

**GXP CPU Check 01.01** uses the same title ID to replace the affected build. It runs [diagnostic.cpp](diagnostic.cpp) without linking GXM. It checks the desktop-compiled GXP files using the C library and writes a CPU framebuffer. The matching GLSL sources document the same math for a future GLSL frontend.

| Stage | GLSL | Cg |
| --- | --- | --- |
| Vertex | [triangle.vert](triangle.vert) | [triangle_v.cg](triangle_v.cg) |
| Fragment | [triangle.frag](triangle.frag) | [triangle_f.cg](triangle_f.cg) |

The vertex shader expands a float2 position and passes two colors. The fragment shader computes `color * tint + bias`. The foreground uses green and blue, a green multiplier of 0.5 and a green bias of 0.25. Losing either color varying changes the result. The background uses black with opaque alpha.

## Build in WSL

Install VitaSDK and follow the [compiler bootstrap](../../../docs/COMPILER.md#build) once in WSL. From the repository root, run

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset compiler
cmake --build --preset compiler
ctest --preset compiler -R compiler_math
cmake --preset vita -DGXP_BUILD_VITA_TRIANGLE=ON
cmake --build --preset vita
```

The cross-build runs the Linux CLI to compile and validate both Cg inputs. To use a different native executable, set `-DGXP_HOST_CLI=/absolute/path/to/gxputils` on the Vita configure command. Rebuild the compiler after backend changes. Changes to the CLI or Cg inputs regenerate the corresponding packaged shaders.

## Run on hardware

1. Install the newly built `build/vita/examples/vita/triangle/gxp-triangle.vpk` with VitaShell. Confirm the installed title is **GXP CPU Check** (`GXPT00001`, version **01.01**) before launching.
2. Expect a blue screen marked **CPU 01.01**. **VS** and **FS** report vertex and fragment inspection. **LOG** reports whether all checkpoints were written, synced and closed. There is no triangle in this build.
3. Press **Start** to exit early or wait about 15 seconds. The diagnostic appends to `ux0:data/gxputils/triangle-cpu.txt` and leaves `triangle.txt` intact.

## Diagnose failures

Record the last visible status and the last saved checkpoint. An empty file cannot identify the failing call. Each shader check covers file access, parsing, stage, two four-component color bindings and primary instruction decoding. Passing these checks does not establish GPU compatibility. The 01.00 renderer waited for GPU completion and teardown before presenting its first frame, so the black screen alone cannot distinguish those steps from earlier failures.

## Emulator results

The CPU diagnostic exited successfully in Vita3K 0.2.1 build 4551-03f2ee95. A separate local emulator harness used the original drawing code with automatic exit and captured the 960 × 544 framebuffer before the CPU status overlay. It compared the same Cg sources compiled by gxputils and a local SDK 3.5.0 compiler.

| Renderer | CPU readback |
| --- | --- |
| OpenGL with surface sync enabled | Both pairs passed all eight probes. All 522,240 RGBA pixels matched, including 146,880 cyan pixels and 375,360 black pixels. |
| Vulkan | Both pairs returned the original magenta fill at every probe. The readback did not establish what was rendered. |

The OpenGL result was identical before and after the fragment iterator correction. This test did not reproduce the physical Vita lockup. The device VPK remains CPU-only.
