# GXP Cube

This C++20 VitaSDK example uses the same C99 library as the desktop CLI. The host compiles [vertex](cube_v.cg) and [fragment](cube_f.cg) Cg and their [GLSL vertex](cube.vert) and [fragment](cube.frag) equivalents with gxputils. All four GXP files are validated before packaging. Two live modes read Cg or GLSL sources from the VPK, compile them in memory on Vita and render the resulting GXP.

**Use Vita3K first.** A tester reported that the packaged and live Cg and GLSL modes work on a physical Vita. The pixel comparisons below were run in Vita3K. The earlier triangle renderer caused a device-wide black screen. Its CPU-only replacement is unchanged. The interactive cube starts without GXM and requires a fresh Cross, Circle, Square or Triangle press to submit GPU work.

## Build in WSL or Linux

From the repository root with [VitaSDK](https://vitasdk.org/) and the [desktop dependencies](../../../docs/COMPILER.md) installed, run

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop -R shader_roundtrip
cmake --preset vita -DGXP_BUILD_VITA_CUBE=ON -DGXP_CUBE_CAPTURE=OFF
cmake --build --preset vita
```

Install `build/vita/examples/vita/cube/gxp-cube.vpk` as **GXP Cube 01.05** (`GXPC00002`) in Vita3K. If the native CLI lives elsewhere, set `-DGXP_HOST_CLI=/absolute/path/to/gxputils` during Vita configuration.

1. Look for **CPU PASS**. The app calls `gxp_parse` and `gxp_get_parameter` on both stages. The aligned byte arrays stay alive while the library and GXM borrow them.
2. Press **Start** to exit, **Cross** for packaged Cg, **Circle** for packaged GLSL, **Square** for **LIVE CG** or **Triangle** for **LIVE GLSL**. Relaunch to choose again. The app uses reflected attribute indices and the sampler unit to bind a textured die. GXM patches both programs. Each frame draws the background and the visible faces of a convex cube using a perspective matrix and per-face tint.
3. Expect a rotating die with ivory pips over a dark grid. **Cross** pauses or resumes. **Start** exits.

**LIVE CG** passes `app0:cube_v.cg` and `app0:cube_f.cg` to `gxp_compile_cg`. **LIVE GLSL** passes `app0:cube.vert` and `app0:cube.frag` to `gxp_compile_glsl`. Both use the [C99 core](../../../docs/COMPILER.md#embedded-cg-compiler). The app reads each file into a temporary source buffer and emits GXP directly into persistent program buffers. It checks each stage and binding before starting GXM. No `libshacccg.suprx` or compiler plugin is required. On **LIVE CG FAIL** or **LIVE GLSL FAIL**, check the log for the file and source byte offset. Each input and output is limited to 16 KiB in this example. With a working log you can still use Cross or Circle. Release the button before retrying.

The app appends checkpoints to `ux0:data/gxputils/cube.txt`. On **CPU FAIL**, check for missing or stale packaged programs, an interface mismatch or a storage error. For a rendering failure, save the last checkpoint and any GXM error code. If the system becomes unresponsive, avoid launching the renderer again.

## Runtime compilation profile

Press Square for Cg or Triangle for GLSL. After the cube appears, exit with Start. Relaunch for the other language. Read the latest `profile` lines in `ux0:data/gxputils/cube.txt`. Each stage reports the elapsed microseconds around the C API call, source and GXP bytes, free user memory in bytes before and after the call and the result code. Zero indicates success. A memory value of -1 means the system query failed.

The pair time sums both compiler calls and excludes file reads, logging, validation, reflection and GXM patching. The pair reports one reusable 16 KiB source buffer and two 16 KiB GXP buffers. Free memory snapshots cannot measure peak stack use. Compare repeated launches on the same device. Emulator timings include emulation overhead. Packaged modes skip compilation.

## Automated Vita3K check

Use a separate build directory. **GXP Cube Capture** (`GXPC00003`) automatically starts GXM after compilation and CPU validation. Use this variant only in the emulator with OpenGL and surface synchronization enabled.

```sh
cmake --preset vita -B build/cube-capture -DGXP_BUILD_VITA_CUBE=ON -DGXP_CUBE_CAPTURE=ON
cmake --build build/cube-capture
```

Install `build/cube-capture/examples/vita/cube/gxp-cube.vpk` and launch once without controller input. Check that the latest run ends with `Cube complete` and produced eight fresh files named `cube-{cg,glsl,runtime,live-glsl}-{start,end}.rgba`. They contain frames 0 and 89 from opposite buffers, each 960 × 544 RGBA8 without pitch padding. Run the following with your emulator storage path.

```sh
python3 tools/check_cube.py /path/to/storage/ux0/data/gxputils --profiles
```

### Indexed shader regression

To exercise [the indexed shaders](../../../tests/extended/) with the same reference frames, build a separate emulator capture package. Install it in place of the ordinary capture package and repeat the capture and profile check above.

```sh
cmake --preset vita -B build/indexed-capture -DGXP_BUILD_VITA_CUBE=ON -DGXP_CUBE_CAPTURE=ON -DGXP_CUBE_INDEXED=ON
cmake --build build/indexed-capture
```

Only the two live fragment sources change. The live shaders extract bit 31 of a wrapping unsigned product and use it in the divisor. Signed division and remainder produce -2 and -1. Two indexed updates reduce their product to 1, so the texture scale and tint should match the packaged cube. The interactive VPK keeps the usual live shaders.

### Emulator observations

Vita3K 0.2.1 build 4551-03f2ee95 on Windows passed the background, texture, pip and motion checks with OpenGL. A fresh storage directory without Sony’s compiler passed the capture test. The runtime Cg, runtime GLSL, packaged Cg and packaged GLSL outputs matched at every one of the 522,240 pixels in each frame. The WSL build also produced identical GXP files for each corresponding stage. Vulkan readback returned zeroes, leaving the displayed image unverified. The interactive package separately reached the CPU menu without starting GXM.

The display queue and GXM API sequence were informed by [xerpi's textured cube](https://github.com/xerpi/samples/tree/d9f53a9731d64e86c4fc9f51a006f6437bca4c4f/gxm/textured_cube). The implementation uses this project's own renderer utilities and a procedural texture. No code or assets were imported from that repository.
