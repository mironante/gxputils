# open-shacccg desktop core

Based on [frangarcj/open-shacccg at 26da8ebc44717147d002c60d4a80cd6604aace7f](https://github.com/frangarcj/open-shacccg/tree/26da8ebc44717147d002c60d4a80cd6604aace7f), copyright 2026 open-shacccg contributors. See the [MIT license](LICENSE).

This snapshot contains the compiler API header and library sources. The ABI wrapper, standalone tools, tests, fixtures and Vita targets are omitted. CMake builds only the desktop core within the gxputils desktop preset. Trailing whitespace has been normalized.

Local changes include the missing `<array>` include in shader profiles, frontend selector handling, guards for COLOR1 and GLSL texture iterator locations, and a call to [extended lowering](../../src/compiler/lower.cpp) before the portable fallback. The local compiler API also exposes `vsc_compile_glsl` and shares [C99 source lowering](../../src/compile.c) with the Vita library for selected language features. The raw module entry point can recover GLSL from validated SPIR-V through the existing SPIRV-Cross dependency and use the same extended lowering. On upstream updates, review these changes against the pinned revision and rerun the [compiler tests](../../docs/COMPILER.md).
