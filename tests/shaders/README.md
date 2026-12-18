# Public shader cases

Each Cg program has a GLSL 450 equivalent with the same stem. Vertex pairs use `_v.cg` and `_v.vert`. Fragment pairs use `_f.cg` and `_f.frag`. The tests keep generated binaries outside this folder.

```sh
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop -R "shader_corpus|embedded_corpus|embedded_compare|shader_pairs" -V
```

[The corpus runner](../corpus.py) compiles all 20 cases with both the desktop backend and the embedded C99 compiler, validates GXP layout, inspects CFG, IR and SSA, then exports Cg, GLSL and SPIR-V. With `GXP_PSP2CGC` configured it repeats these checks on SDK binaries, including secondary predicates in `nested_f`, `step_f` and `threshold_f`. [Synthetic tests](../structured.py) exercise these instructions without the SDK.

A small interpreter checks bundled IR on four finite inputs for each of nine shaders covering channel order, exposure, multiply-add, conditional transforms, thresholds, nested decisions and loops. The embedded tests also check vector assignments, scalar broadcast, reciprocal multiplication, row-vector products and chained matrix transforms. These tests use exactly representable inputs and exclude hardware rounding and scheduling.

The loop shaders are compilation fixtures. For a finite iteration count, choose finite inputs with a positive decrement large enough to change the running value on every iteration.

## Binary comparison

Run `ctest --preset desktop -R shader_pairs -V` to print one CSV row per pair. [The test](../shader_pairs.py) compiles each language with the embedded C99 library and with the desktop CLI. It compares full files first, then the raw primary and secondary instruction bytes. The two cross-backend columns compare embedded and desktop output for the same source language.

| Cg versus GLSL | Identical files | Identical instruction streams |
|---|---:|---:|
| Embedded C99 | 20/20 | 20/20 |
| Desktop open-shacccg | 17/20 | 19/20 |

On desktop, `quad_v` differs in the position semantic byte. `sprite_v` uses GXP 1.4 for Cg and 1.5 for GLSL. The same version difference occurs in `project_v`, where Cg also emits a scheduling NOP after PHAS. The test rejects unexpected file differences and verifies the exact extra instruction in the projection case.

Matching embedded outputs show that both frontends generated the same binary. They share an emitter, so this comparison cannot independently prove numerical correctness. The desktop and embedded compilers can use different register allocations, schedules and metadata. Only the cube has a separate four-mode rendering comparison.
