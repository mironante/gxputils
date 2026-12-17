# gxputils

Inspect PlayStation Vita GXP 1.5 shaders from the command line or from C++20. The project includes a desktop executable, `gxputils`, and a dependency-free static library, `libgxp`.

**Current scope** — read shader metadata, check selected binary structures and access raw USSE instruction streams. Compilation, decompilation and native GXM rendering are [planned](ROADMAP.md).

## Build and test

Use CMake 3.24 or newer and a C++20 compiler. From the repository root on Windows, Linux or macOS, run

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
gxputils validate shader.gxp
```

`info` lists the shader stage, instruction counts and parameters. A matrix can appear as `float4[4]` and a padded attribute can have more components than its source declaration.

`validate` checks the signature, version, declared length, parameter table, names and instruction ranges. It does not check every GXP section, decode opcodes or establish GPU compatibility. The CLI accepts files up to 64 MiB. Exit codes are 0 for success, 1 for input errors and 2 for usage errors.

## Embed libgxp

```cmake
add_subdirectory(external/gxputils)
target_link_libraries(mygame PRIVATE gxp::core)
```

```cpp
#include <gxp/program.hpp>
#include <cstdio>

void inspect(gxp::Bytes bytes) {
    gxp::Program shader;
    if (auto error = shader.parse(bytes); !error.empty()) {
        std::printf("%.*s\n", int(error.size()), error.data());
        return;
    }
    std::printf("%zu parameters\n", shader.parameter_count());
}
```

Pass a span of immutable bytes. The caller owns the storage and must keep it alive and unchanged while using the program, names or instruction spans. The core performs no file I/O or heap allocation.

## Cross-compile for Vita

Inside WSL or Linux with [VitaSDK](https://vitasdk.org/) installed, adjust the SDK path if needed.

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset vita
cmake --build --preset vita
```

This produces `build/vita/libgxp.a` for ARM. The [triangle example](examples/vita/triangle/) contains matching GLSL and Cg inputs and the planned device test. There is no runnable VPK yet.

See the [binary format notes](docs/GXP_FORMAT.md) and [roadmap](ROADMAP.md) for coverage and references.

## Acknowledgments

Thanks to the authors and contributors of these projects for their work on Vita shaders and tooling.

- [Vita3K](https://github.com/Vita3K/Vita3K) — GXP structures, USSE decoding and the [SPIR-V recompiler](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/spirv_recompiler.cpp).
- [psp2spvc](https://github.com/1whatleytay/psp2spvc) — experimental SPIR-V to GXP compilation.
- [open-shacccg](https://github.com/frangarcj/open-shacccg) — open shader compiler and runtime compilation research.
- [VitaSDK](https://github.com/vitasdk) — Vita cross-compilation tools and [GXM API declarations](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h).
