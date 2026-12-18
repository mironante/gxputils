# gxputils

Inspect PlayStation Vita GXP 1.4 and 1.5 shaders with a C++20 desktop CLI or embed `libgxp` in a C or C++ application. The static library uses C99 and exposes one header, [gxp.h](include/gxp.h).

**Current scope** — read shader metadata, check selected binary structures, disassemble USSE instructions, [decompile supported straight-line shaders to Cg](#decompile-to-cg) and optionally [compile a Cg subset to GXP](#compile-cg-to-gxp). The [opcode map](docs/USSE.md#opcode-map) lists supported formats, partially understood instructions and reserved groups. GLSL and SPIR-V output and native GXM rendering are [planned](ROADMAP.md).

## Build and test

Use CMake 3.24 or newer with C99 and C++20 compilers. From the repository root on Windows, Linux or macOS, run

```sh
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop
```

The desktop preset separates build trees by host so Windows and WSL can share a checkout.

[GitHub Actions](.github/workflows/build.yml) runs these commands on Windows, Linux and macOS for pushes and pull requests. The tests generate synthetic GXP data in the build directory. The optional `samples/` directory is ignored by Git and stays local.

| Default generator | Executable |
| --- | --- |
| Windows, Visual Studio | `build/Windows/Release/gxputils.exe` |
| Linux, Unix Makefiles | `build/Linux/gxputils` |
| macOS, Unix Makefiles | `build/Darwin/gxputils` |

## Inspect a shader

Put the executable directory on your PATH and replace `shader.gxp` with your own file.

```sh
gxputils info shader.gxp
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

Use `--expand-repeats` to see estimated registers and destination masks for each iteration of supported vector, move, pack and bitwise instructions. A `?` marks an unresolved register.

`gxp_disasm` returns [structured operations](docs/USSE.md#structured-operations) alongside each listing. C and C++ callers can inspect opcodes, register banks, immediates, swizzles, predicates and branch offsets directly. Rebuild existing callers with the current `gxp.h` because `GxpInstruction` has grown.

`cfg` prints a [control-flow graph](docs/USSE.md#control-flow-analysis) for each stream. Block ranges use zero-based instruction indices. Add `--deps` to trace [possible register dependencies](docs/USSE.md#register-dependencies) across branches and loops. Unresolved targets are reported in the listing.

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

The experimental Cg backend supports straight-line vertex and fragment expressions, float and half values, uniform arrays, inferred matrices and ordinary non-dependent 2D texture samples. It generates stage interfaces and a `main` entry point. Review inferred widths, matrix layouts, sampler units and fallback attribute semantics before integrating the result. Native Vita compilation and rendering equivalence remain unverified.

An unresolved instruction, missing output or unsupported binding produces exit code 1 and no source. Use `pseudocode` to inspect partial results. See [Cg reconstruction](docs/USSE.md#cg-reconstruction) for supported interfaces and assumptions.

With a local `psp2cgc` installation, [enable SDK round-trip tests](docs/COMPILER.md#optional-sdk-comparison) and run `ctest --preset compiler -R psp2cgc -V` to check both raw instruction streams independently of header metadata.

## Compile Cg to GXP

The optional `compiler` preset builds the [included open-shacccg core](third_party/open-shacccg/) into the desktop CLI. Both public triangle stages match the instruction streams from psp2cgc and libshacccg in local tests. The extended vertex backend supports secondary uniform calculations, repeated matrix dot products and selected dual-issue vertex instructions. More complex programs can still differ from the reference instruction streams. The regular `desktop` and `vita` presets stay independent of the compiler. See [compiler setup and dependency licenses](docs/COMPILER.md) for prerequisites and troubleshooting.

From the repository root, use an x64 Visual Studio developer shell on Windows or a Linux shell with Ninja. The first command downloads pinned sources into `build/upstream` and builds the dependencies locally.

```sh
cmake -E env CMAKE_GENERATOR=Ninja cmake -P cmake/BuildShaderDeps.cmake
cmake --preset compiler
cmake --build --preset compiler
ctest --preset compiler
```

Put the compiler-enabled executable on PATH. Use a new output filename for each invocation.

```sh
gxputils compile shader.cg --stage vertex -o shader.gxp
gxputils compile color.cg --stage fragment -o color.gxp
gxputils validate color.gxp
```

The compiler uses `main`, checks the returned GXP structure and stage, and refuses to overwrite files. Public tests cover simple shaders, direct `tex2D` sampling with color arithmetic, multiple vertex outputs and matrix expressions. See [supported operations and limits](docs/COMPILER.md#extended-lowering). Rendering on Vita remains unverified.

## Embed libgxp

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

Use `-DGXP_BUILD_VITA_COMPILER=ON` to build the [runtime Cg compiler](examples/vita/compiler/). It uses an installed `libshacccg.suprx` and writes GXP files without GPU submission. The optional Vita3K regression compares original and decompiled sources against each other, supplied GXP files and a local desktop SDK.

**Do not run GXP Triangle 01.00.** A physical Vita showed a system-wide black screen until reboot. Version 01.01 replaces the renderer with a CPU-only diagnostic. First build the [compiler preset](docs/COMPILER.md) in WSL. Then run the following in the same shell.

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
