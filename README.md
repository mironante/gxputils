# gxputils

Inspect PlayStation Vita GXP 1.4 and 1.5 shaders with a C++20 desktop CLI or embed `libgxp` in a C or C++ application. The static library uses C99 and exposes one header, [gxp.h](include/gxp.h).

**Current scope** — read shader metadata, check selected binary structures, disassemble USSE instructions, [decompile supported linear and structured shaders to Cg](#decompile-to-cg) and [compile a Cg subset to GXP](#compile-cg-to-gxp). The [opcode map](docs/USSE.md#opcode-map) lists supported formats, partially understood instructions and reserved groups. The CLI also [exports and imports GLSL and SPIR-V](#glsl-and-spir-v). The [Vita cube](examples/vita/cube/) renders packaged shaders and can compile Cg or GLSL at runtime.

## Build and test

Install Git, CMake 3.24 or newer, Python 3, and a toolchain supporting C99 and C++20. The first desktop configure downloads and builds the pinned Khronos dependencies. Allow time for this one-time build. From the repository root on Windows, Linux or macOS, run

```sh
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop
```

The desktop preset separates build trees by host so Windows and WSL can share a checkout.

[GitHub Actions](.github/workflows/build.yml) runs these commands on Windows, Linux and macOS for pushes and pull requests. The [public shader corpus](tests/shaders/) exercises vertex and fragment shaders without private assets. Tests generate GXP files in temporary or build directories. Run `ctest --preset desktop -R shader_corpus -V` for per-shader coverage. The optional `samples/` directory remains ignored. For a single test, compile and inspect an original vertex shader from the project root after adding the desktop executable to your path.

```sh
gxputils compile tests/shaders/project_v.cg --stage vertex -o build/projection.gxp
gxputils decompile build/projection.gxp --target cg
```

| Default generator | Executable |
| --- | --- |
| Windows, Visual Studio | `build/Windows/Release/gxputils.exe` |
| Linux, Unix Makefiles | `build/Linux/gxputils` |
| macOS, Unix Makefiles | `build/Darwin/gxputils` |

## Compare and batch convert

From the repository root, with the built CLI on PATH and fresh output directories, try

```sh
gxputils batch compile tests/shaders -o build/compiled
gxputils compare build/compiled/scale_v.cg.gxp build/compiled/scale_v.vert.gxp --match streams --json
gxputils batch decompile build/compiled --target glsl -o build/glsl
```

`compare` checks stage, all file bytes (including padding), primary and secondary USSE streams and ordered reflected bindings. Choose `--match file` (default), `streams` (both streams) or `bindings` (including names and literals). Stage must match in every mode. The first difference uses a zero-based byte, instruction or binding index. Exit codes are 0 for a match, 1 for a difference and 2 for usage or input errors. These checks cannot establish rendering equivalence.

Batch mode requires a new output directory. Add `--recursive` to preserve nested paths. Compilation accepts lowercase `.cg`, `.vert`, `.frag`, `.glsl` and `.spv` files. Use `--from cg|glsl|spirv` to filter. The stage comes from `.vert`, `.frag`, `_v` or `_f` in the filename. Supply `--stage vertex|fragment` for ambiguous names. Output names retain the original extension and append `.gxp`. Decompilation accepts `.gxp` and requires `--target cg|glsl|spirv`. It appends a stage suffix and, for Cg or SPIR-V, `.cg` or `.spv`. Successful files remain available if others fail. Exit code 1 indicates failures or no matching files and 2 indicates invalid arguments.

## Desktop packages

After the desktop build and tests, run `cmake -P cmake/Package.cmake`. Find the native archive and SHA-256 file under `build/<host>/packages/`. Windows uses ZIP and Linux and macOS use tar.gz. [Desktop builds](https://github.com/mironante/gxputils/actions) uploads each tested archive and checksum together as a workflow artifact. Sign in to GitHub to download it.

Extract the archive and run `bin/gxputils --version`. Windows builds may require the matching Microsoft Visual C++ runtime. The archive includes the static C library, `include/gxp.h`, CMake exports, documentation, public shader pairs and dependency notices. Point `CMAKE_PREFIX_PATH` at the extracted root to use `find_package(gxp CONFIG REQUIRED)` and link `gxp::core`. Packaging checks the checksum, extracts the archive, compiles and compares a Cg/GLSL pair and builds and runs a separate C consumer.

## Inspect a shader

Put the executable directory on your PATH and replace `shader.gxp` with your own file.

```sh
gxputils info shader.gxp
gxputils info shader.gxp --json
gxputils ir shader.gxp
gxputils ssa shader.gxp
gxputils bindings shader.gxp
gxputils values shader.gxp
gxputils pseudocode shader.gxp
gxputils decompile shader.gxp --target cg
gxputils validate shader.gxp
gxputils disasm shader.gxp
gxputils disasm shader.gxp --expand-repeats
gxputils cfg shader.gxp
gxputils cfg shader.gxp --deps
```

`info` lists the shader stage, instruction counts and parameters. A matrix can appear as `float4[4]` and a padded attribute can have more components than its source declaration.

`bindings` maps named parameters and stage interfaces to GXM register ranges and texture units. Use it on both shaders to compare vertex outputs with fragment inputs. For example, `texture query unit=0 via TEXCOORD0 -> pa4..pa7` means the GPU makes a sample available in primary attribute registers before the fragment instructions run.

The `primary(r=...,w=...)` and `secondary(...)` counts describe encoded register references. Registers can be reused, and a swizzle can access a word beyond the encoded base. A missing count does not establish that a resource is unused. See [binding details and limits](docs/GXP_FORMAT.md#resource-bindings) for the C API.

`disasm` prints file offsets, raw 64-bit words and assembly for each nonempty instruction stream. It counts partial and unknown words separately. Redirect stdout to save a listing with `gxputils disasm shader.gxp > shader.asm`. See [USSE coverage](docs/USSE.md) for limitations.

Use `info --json` for [machine-readable reflection](docs/GXP_FORMAT.md#json-reflection). The `ir` command prints [typed register operations](docs/USSE.md#native-register-ir) grouped by basic block. Unsupported operations remain opaque.

Use `gxputils ssa shader.gxp` to [trace register versions](docs/USSE.md#register-ssa) through branches and loops. A `phi` lists the reaching values by predecessor block. A predicated write produces a `select` with the predicate, proposed value and previous value. For supported branches and loops the source generator requests additional SSA reads at shader exits, so it can recover output values even when no instruction reads them.

Use `--expand-repeats` to see estimated registers and destination masks for each iteration of supported vector, VCOMP, move, pack and bitwise instructions. A `?` marks an unresolved register.

`gxp_disasm` returns [structured operations](docs/USSE.md#structured-operations) alongside each listing. C and C++ callers can inspect opcodes, register banks, immediates, swizzles, predicates and branch offsets directly. Rebuild existing callers with the current `gxp.h` because `GxpInstruction` has grown.

`cfg` prints a [control-flow graph](docs/USSE.md#control-flow-analysis) for each stream. Block ranges use zero-based instruction indices. The listing includes immediate dominators (`idom`), immediate post-dominators (`ipdom`), branch merges, natural loop headers, latches and exits. Add `--deps` to trace [possible register dependencies](docs/USSE.md#register-dependencies) across branches and loops. Unresolved targets are reported in the listing.

After running the desktop tests on Windows, try `build/Windows/Release/gxputils.exe cfg build/Windows/dependencies.gxp --deps`. The generated shader jumps over block B1. The line `0 -> 3 op0.src0 (B0 -> B2) lanes=x` shows that instruction 3 reads the x component written by instruction 0. Supported repeats also show the iteration indices when either index is nonzero.

Rebuild library clients with the updated header. The dependency analysis adds component masks and iteration indices to `GxpDependency` and changes the size of `GxpDependencyScratch`.

`values` reconstructs [symbolic output expressions](docs/USSE.md#shader-value-reconstruction) for supported straight-line shaders. After running the desktop tests, try `build/Windows/Release/gxputils.exe values build/Windows/values.gxp`. The fixture converts a uniform color to half precision. Its first component produces these two lines in the listing.

```text
%5 = half(testTint.x) : f16
out.COLOR0.x = %5
```

Each numbered value can feed several expressions. A `?` means the value could not be established. The CLI reports gaps and continues to display any known outputs. The C API now includes `gxp_reconstruct` and extends `GxpBinding` with storage type and literal data. Rebuild clients and use the current binding order when matching value IDs to resources.

`validate` checks the signature, version, declared length, parameter table, names, instruction ranges and the binding tables used by the reader. It does not check every GXP section, decode opcodes or establish GPU compatibility. The CLI accepts files up to 64 MiB. Exit codes are 0 for success, 1 for input errors and 2 for usage errors.

### Read shader pseudocode

Run `build/Windows/Release/gxputils.exe pseudocode build/Windows/values.gxp` after the Windows tests. The same fixture now reads as a vector assignment.

```text
fragment {
    out.COLOR0 = half4(testTint);
}
```

The listing groups lanes, shows swizzles and dot products, and keeps precision conversions visible. A `?` marks an unresolved component. Use `values` to inspect the original scalar graph and `cfg` to investigate branches. This is [symbolic pseudocode](docs/USSE.md#expression-simplification), unsuitable for compiling as Cg or GLSL.

For vertex shaders, the formatter can recover matrix products from groups of dot products, even when their instructions are interleaved. For example, a position transform can read as follows.

```text
float4x4 matrixProduct = mul(projection, view);
out.POSITION = mul(matrixProduct, position);
```

The simplifier reuses identical calculations. The formatter inlines short single-use expressions and retains temporaries for shared results. Matrix dimensions describe the observed calculations. The original declaration can differ.

The formatter also recognizes [common math functions](docs/USSE.md#math-functions) such as `normalize`, `reflect`, `pow` and `inverse`. It generates local names from operations and available parameter names. For example, a transformed input named `normal` can produce `float3 unitNormal = normalize(transformedNormal);`. These names and function calls are inferred. Use `values` to check the arithmetic behind them.

The formatter can combine separate `xy` and `z` instructions into one vector expression such as `out.COLOR0.xyz = scale * color;`. Vertex colors reserve four register words. A shorter mask shows which components the program writes. Both `values` and `pseudocode` omit an untouched suffix only after a complete straight-line analysis with a resolved prefix. The physical ranges in `bindings` stay unchanged. See [output widths and vector arithmetic](docs/USSE.md#output-widths-and-vector-arithmetic) for the limits.

## Decompile to Cg

Run the desktop tests first to generate two public examples. On Windows, try these commands in PowerShell.

```powershell
build/Windows/Release/gxputils.exe decompile build/Windows/passthrough.gxp --target cg
build/Windows/Release/gxputils.exe decompile build/Windows/values.gxp --target cg
```

The second command prints a complete fragment shader.

```c
// Reconstructed fragment shader
uniform float4 testTint;

half4 main() : COLOR
{
    return half4(testTint);
}
```

The CLI writes source to stdout and diagnostics to stderr. To save a shader from a POSIX shell, run `gxputils decompile shader.gxp --target cg > shader.cg`. In Windows PowerShell, use `gxputils decompile shader.gxp --target cg | Set-Content -Encoding ascii shader.cg`. Choose a new filename because shell redirection can truncate existing files even on failure.

For [structured control flow](docs/USSE.md#structured-source-generation), the decompiler can emit `if/else`, conditional assignments, `while` and `for` loops, and separate loop exit paths. [SSA optimization](docs/USSE.md#ssa-optimization) propagates copies, folds constants, simplifies joins and drops unused calculations. The formatter combines compatible lanes and recognizes square matrix products inside branches. The `ssa` listing keeps the original register definitions for debugging. This path supports floating-point arithmetic, secondary branches and loops, scalar mask tests, conditional moves and selected 2D texture reads. Calls, nested multi-exit loops and irreducible regions remain outside this subset. Run `gxputils cfg shader.gxp` to inspect branch destinations, then `gxputils pseudocode shader.gxp` to see the reconstruction. A partial listing can still be useful when decompilation fails.

The experimental Cg backend also supports half values, uniform arrays, inferred matrices and 2D texture reads with direct or computed coordinates. It generates stage interfaces and a `main` entry point. Review inferred widths, matrix layouts, sampler units and fallback attribute semantics before integrating the result. The [cube example](examples/vita/cube/) exercises runtime Cg and GLSL compilation in Vita3K. Rendering equivalence across the full shader corpus remains unverified.

An unresolved instruction, missing output or unsupported binding produces exit code 1 and no source. Use `pseudocode` to inspect partial results. See [Cg reconstruction](docs/USSE.md#cg-reconstruction) for supported interfaces and assumptions.

With a local `psp2cgc` installation, [enable SDK round-trip tests](docs/COMPILER.md#optional-sdk-comparison) and run `ctest --preset desktop -R psp2cgc -V` to check both raw instruction streams independently of header metadata.

## GLSL and SPIR-V

Try the public textured cube from the repository root with the desktop executable on your PATH. Every output path must be new.

```sh
gxputils compile examples/vita/cube/cube.vert --stage vertex -o cube.gxp
gxputils decompile cube.gxp --target glsl
gxputils decompile cube.gxp --target spirv -o cube.spv
gxputils compile cube.spv --stage vertex -o rebuilt.gxp
gxputils compile examples/vita/cube/cube.frag --stage fragment -o color.gxp
gxputils decompile color.gxp --target glsl -o rebuilt.frag
```

GLSL output uses Vulkan GLSL 450. Both export paths require complete linear or structured Cg reconstruction and validate the resulting SPIR-V with SPIRV-Tools. Binary output requires `-o`. The compiler recognizes `.vert`, `.frag`, `.glsl` and `.spv` by extension. Other filenames follow the Cg path. See [interface conventions and limits](docs/COMPILER.md#glsl-and-spir-v).

## Compile Cg to GXP

The [embedded C99 compiler](docs/COMPILER.md#embedded-cg-compiler) in `gxp::core` runs on Vita without heap allocation. `gxp_compile_cg` and `gxp_compile_glsl` produce identical GXP files for all 20 [public Cg and GLSL pairs](tests/shaders/), including arithmetic, branches, loops and matrix transforms. See the [desktop and embedded comparison](tests/shaders/README.md#binary-comparison) for differences between backends. Both APIs are available to C and C++ callers. The C99 library and desktop open-shacccg share support for [multi-row matrix selectors, indexed writes, scalar integer arithmetic](docs/COMPILER.md#matrix-selection-and-integer-arithmetic) and computed 2D texture coordinates. Scalar `int` and `uint` math and bitwise operations now use 32-bit USSE registers. Validated raw SPIR-V modules can use the same lowering for supported dynamic access patterns. See [embedded limits](docs/COMPILER.md#embedded-cg-compiler).

Every desktop CLI includes the [editable open-shacccg core](third_party/open-shacccg/). The [compiler tests](docs/COMPILER.md#local-comparison-results) compare both instruction streams with psp2cgc and libshacccg. All six tested shaders match. Other shaders may use different schedules or unsupported features. The C99 library and Vita builds remain independent of the desktop compiler dependencies.

Put the desktop executable on PATH. Use a new output filename for each invocation.

```sh
gxputils compile shader.cg --stage vertex -o shader.gxp
gxputils compile color.cg --stage fragment -o color.gxp
gxputils validate color.gxp
```

The compiler uses `main`, checks the returned GXP structure and stage, and refuses to overwrite files. Public tests cover simple shaders, direct `tex2D` sampling with color arithmetic, multiple vertex outputs and matrix expressions. See [supported operations and limits](docs/COMPILER.md#extended-lowering). If the desktop backend rejects a Cg or GLSL source, the CLI tries the embedded compiler. Hardware testing covers the cube and [Prism 01.50](examples/vita/prism/), where intermittent blinking pixels are still open. Other shaders still need rendering checks.

To reproduce the [SDK comparison](docs/COMPILER.md) for the Prism fragments, use the named Cg compiler from the repository root with fresh output paths.

```sh
gxputils compile examples/vita/prism/prism_f.cg --stage fragment -o ggx.gxp --sdk-header
gxputils compile examples/vita/prism/glass_f.cg --stage fragment -o glass.gxp --sdk-header
```

This option requires embedded GXP 1.5 support. Both files match `psp2cgc` 3.5.0 at `-profile sce_fp_psp2 -O3` when the source bytes and input path spelling match. Ordinary builds remain path-independent. For a folder of Cg sources, `gxputils batch compile DIR --sdk-header -o NEW_DIR` uses each path relative to `DIR`, as if `psp2cgc` ran inside it.

With both executables on PATH, run `python tools/compare_prism.py gxputils psp2cgc` to compare [200 complete GXP files](docs/COMPILER.md#ggx-variant-comparisons). The suite includes all 42 combinations of one to six lights and Fresnel powers two to eight, with original and modified material settings.

Run `python tools/compare_independent.py gxputils psp2cgc` for [77 standalone shaders](docs/COMPILER.md#standalone-sdk-comparisons) covering arithmetic, branches, matrices, texture sampling and register pressure. Without the SDK, `ctest --preset desktop -R independent_sdk_parity` checks the complete files against recorded digests.

Run `python tools/compare_pairs.py gxputils psp2cgc` for 2,253 [generated single-expression shaders](docs/COMPILER.md#generated-schedule-cases). Currently 2,193 produce the same file as the SDK. Add `--list` to print the others. `ctest --preset desktop -R pairs` checks the matching files against digests and the meaning of every case without the SDK. A source outside these forms still compiles, but its schedule can differ from the SDK.

`--sdk-header` first tries [`gxp_compile_cg_sdk`](docs/COMPILER.md#sdk-compatible-cg-compiler), a general C99 compiler that follows the instruction selection and schedule of the SDK. It covers functions, structs, constant loops, selections, `if` and `else` around arithmetic, half precision and most library functions. Lookups inside `if` bodies and in the values of `?:` work, also with the derivatives that a varying condition needs. Conditions inside other conditions and `else if` work in part. Loops on uniforms, projected lookups and depth outputs are still rejected or left to the embedded compiler. `ctest --preset desktop -R expressions` checks 13,826 expressions against digests of SDK files, and `python tools/compare_expressions.py gxputils psp2cgc` repeats the comparison with the SDK.

## Embed libgxp

After building the desktop preset, install the library, public header, CMake package and CLI into a local prefix. Replace `Windows` with `Linux` or `Darwin` on those hosts.

```sh
cmake --install build/Windows --config Release --prefix build/installed
```

Configure your project with `-DCMAKE_PREFIX_PATH=/absolute/path/to/build/installed` and use the installed target as in the [C-only consumer](tests/consumer/).

```cmake
find_package(gxp CONFIG REQUIRED)
target_link_libraries(mygame PRIVATE gxp::core)
```

To build the library from a checkout inside your project, use the same target name.

```cmake
add_subdirectory(external/gxputils)
target_link_libraries(mygame PRIVATE gxp::core)
```

Both C and C++ applications use the same API. When embedded with `add_subdirectory`, the library builds by default without the CLI or tests. For a standalone C-only build, configure with `-DGXP_BUILD_CLI=OFF -DGXP_BUILD_TESTS=OFF`.

```c
#include <gxp.h>
#include <stdio.h>

void inspect(const void *data, size_t size) {
    GxpProgram shader;
    GxpResult result = gxp_parse(&shader, data, size);
    if (result != GXP_SUCCESS) {
        puts(gxp_result_string(result));
        return;
    }
    for (size_t i = 0; i < shader.parameter_count; ++i) {
        GxpParameter param;
        if (gxp_get_parameter(&shader, i, &param) == GXP_SUCCESS)
            puts(param.name);
    }
}
```

The program, parameter names and instruction streams borrow the input buffer. Keep it alive and unchanged while using them. The core performs no file I/O or heap allocation. Users of the original preview should replace `<gxp/program.hpp>` and `gxp::Program` with `<gxp.h>` and `GxpProgram`.

## Cross-compile for Vita

Inside WSL or Linux with [VitaSDK](https://vitasdk.org/) installed, adjust the SDK path if needed.

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset vita
cmake --build --preset vita
```

This produces `build/vita/libgxp.a` for ARM. Add `-DGXP_BUILD_VITA_SAMPLE=ON` to the configure command to package the [C++ inspector](examples/vita/inspect/) as a VPK.

Build the native desktop preset in WSL first, then configure Vita with `-DGXP_BUILD_VITA_CUBE=ON` for the [C++ textured cube](examples/vita/cube/). It reads shader bindings through `libgxp` and waits for Cross (packaged Cg), Circle (packaged GLSL) or either live mode. Square compiles Cg and Triangle compiles GLSL from packaged source with the [embedded C99 compiler](docs/COMPILER.md#embedded-cg-compiler). The [runtime profiler](examples/vita/cube/README.md#runtime-compilation-profile) writes stage timings, buffer sizes and free memory to `ux0:data/gxputils/cube.txt`. The cube has no dependency on `libshacccg.suprx`. A physical Vita tester reported that all four cube modes work. Automated frame comparisons used Vita3K OpenGL.

For [GXP Prism](examples/vita/prism/), configure Vita with `-DGXP_BUILD_VITA_PRISM=ON`. The native 960 x 544 scene uses indexed meshes, per-pixel GGX shading, six lights, projected shadows and procedural material maps. Use the left stick to orbit, the right stick to zoom and Select to switch to the glass close-up or return to the default view. In the close-up, Triangle toggles screen-space refraction. Packaged and live Cg and GLSL modes run on GXM. The [capture check](tools/check_prism.py) compares fifteen views per mode in Vita3K OpenGL. On hardware, 01.40 had a black screen or flashing tiles. Version 01.50 renders on hardware with occasional blinking pixels in the generated shaders. The SDK reference is stable. In 03.20, hold R and tap Select during rendering to check 16 frozen frames for blinking pixels. Hold L and tap Select to use single-pass glass. Hold Cross and tap Select to measure 32 frames of rendering time by pass. Hardware results for 03.20 are pending.

Use `-DGXP_BUILD_VITA_COMPILER=ON` to build the separate [reference Cg compiler](examples/vita/compiler/). It uses an installed `libshacccg.suprx` and writes GXP files without GPU submission. The optional Vita3K regression compares original and decompiled sources against each other, supplied GXP files and a local desktop SDK.

**Do not run GXP Triangle 01.00.** A physical Vita showed a system-wide black screen until reboot. Version 01.01 replaces the renderer with a CPU-only diagnostic. First build the [desktop preset](docs/COMPILER.md) in WSL. Then run the following in the same shell.

```sh
cmake --preset vita -DGXP_BUILD_VITA_TRIANGLE=ON
cmake --build --preset vita
```

Check that `build/vita/examples/vita/triangle/gxp-triangle.vpk` identifies itself as **GXP CPU Check 01.01**. The [diagnostic](examples/vita/triangle/) inspects the packaged shaders without submitting GPU work and appends to `ux0:data/gxputils/triangle-cpu.txt`. The cause of the 01.00 failure is unresolved.

See the [binary format notes](docs/GXP_FORMAT.md) and [roadmap](ROADMAP.md) for coverage and references.

## Commit messages

Use Conventional Commits for new changes. Write `type(scope): summary` with a short imperative summary in lowercase and no trailing period. Choose the area most affected, such as `core`, `usse`, `cli`, `vita`, `build` or `repo`.

- `feat(cli): add JSON reflection output`
- `fix(usse): correct dual instruction source selection`
- `test(core): cover truncated parameter tables`

Use `docs`, `refactor`, `perf`, `build`, `ci` or `chore` for other changes. For a breaking change, add `!` before the colon and explain the migration in the commit body.

## Acknowledgments

Thanks to the authors and contributors of these projects for their work on Vita shaders and tooling.

- [Vita Development Wiki](https://wiki.henkaku.xyz/vita/SGX543) — SGX543 instructions, registers and swizzle tables.

- [Vita3K](https://github.com/Vita3K/Vita3K) — GXP structures, USSE decoding and the [SPIR-V recompiler](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/spirv_recompiler.cpp).
- [psp2spvc](https://github.com/1whatleytay/psp2spvc) — experimental SPIR-V to GXP compilation.
- [open-shacccg](https://github.com/frangarcj/open-shacccg) — open shader compiler and runtime compilation research.
- [VitaSDK](https://github.com/vitasdk) — Vita cross-compilation tools and [GXM API declarations](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h).
