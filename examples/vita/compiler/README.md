# Runtime Cg compiler

**GXP Cg Compiler** (`GXPC00001`) is a headless VitaSDK application. It loads an existing `ur0:/data/libshacccg.suprx`, compiles a vertex and a fragment shader, checks each GXP with the C library, writes the results and exits. It has no GXM imports and does not render. The VPK includes the public [triangle Cg sources](../triangle/). This application compiles only Cg. For GLSL, `gxp_compile_glsl` in the same library is used by the [cube](../cube/) and [Prism](../prism/) examples.

## Build and run

From the repository root in WSL with VitaSDK installed, run

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset vita -DGXP_BUILD_VITA_COMPILER=ON
cmake --build --preset vita
```

Install `build/vita/examples/vita/compiler/gxp-compiler.vpk` in Vita3K. The emulator's active storage must already have a compatible compiler module at `ur0/data/libshacccg.suprx`. This project does not supply it. The app uses VitaSDK's [shacccg declarations](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/shacccg.h) and link stubs.

Launch the app once and inspect `ux0:data/gxputils/shacccg/report.txt` after it exits. A successful report ends in `PASS`. The default run writes `triangle_v.gxp` and `triangle_f.gxp` beside the report. Each launch replaces the report. Use outputs only after a successful run. A brief blank window is expected.

The app compiles self-contained Cg with entry point `main`, optimization level 3 and the compiler's default math options. It accepts at most 1 MiB per source and rejects embedded NUL bytes and includes. It validates and saves the output before releasing it.

## Compare in Vita3K

Close other sessions using the same emulator storage first. The following PowerShell example assumes that `VITA3K` points to the executable, `VITA3K_STORAGE` to its active storage directory containing `ux0` and `ur0`, and `PSP2CGC` to the optional desktop SDK compiler.

```powershell
$cli = "build/Windows/Release/gxputils.exe"
python tools/check_shacccg.py $cli --vita3k $env:VITA3K --storage $env:VITA3K_STORAGE --psp2cgc $env:PSP2CGC --require-layout --require-runtime-bytes
```

The standalone script works with the ordinary desktop CLI. Omit `--psp2cgc` and its path to run without the desktop SDK. With no GXP arguments it compiles the public triangle, cube, sprite and compositing sources, decompiles the runtime results, then compiles those reconstructions in a second session. Append up to 64 local GXP paths with matching sibling Cg files to test those pairs instead. For paired files the script decompiles the supplied GXP and also compares its instructions with the runtime compilation of the original Cg.

Each comparison checks the primary and secondary instruction bytes. `--require-layout` adds reflected parameter and binding checks. `--require-runtime-bytes` requires the two runtime outputs to match in every byte. Different compiler versions may produce different version and identifier fields even with identical instructions.

The script creates a temporary `ux0/data/gxputils/shacccg/batch` directory. A file named `stages` contains one byte per job (`v` or `f`). Inputs and outputs are numbered from `00.cg` and `00.gxp`. The script removes its job files on exit and refuses to reuse an existing batch. After an interruption inspect any leftover batch before moving it aside. Use local storage for private inputs.

To enable the public shader comparison in the [desktop preset](../../../docs/COMPILER.md), run

```powershell
cmake --preset desktop "-DGXP_VITA3K=$env:VITA3K" "-DGXP_VITA3K_STORAGE=$env:VITA3K_STORAGE"
cmake --build --preset desktop
ctest --preset desktop -R compare_shacccg -V
```

This test also uses `GXP_PSP2CGC` when configured. Clear the emulator settings with `cmake --preset desktop -UGXP_VITA3K -UGXP_VITA3K_STORAGE`.

## Diagnostics and coverage

- A module load error reports the kernel result. Check the active storage path and the module under `ur0/data`.
- A compiler error includes the job number, diagnostic code and available source line. Missing or invalid input also fails the job.
- For missing outputs, check that the installed app has title ID `GXPC00001` and that the script and emulator point to the same writable storage. The script waits up to 120 seconds per launch.
- Tested with Vita3K 0.2.1 build 4551-03f2ee95, runtime SDK 3.0.0 r13225 and desktop SDK 3.5.0 build 13276. Physical hardware execution and GPU behavior remain unverified.
