# Public shader cases

These small Cg programs isolate operations for regression testing. Files ending in `_v.cg` are vertex shaders and `_f.cg` are fragment shaders. The tests keep generated binaries outside this folder.

```sh
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop -R "shader_corpus|embedded_corpus|embedded_compare" -V
```

[The corpus runner](../corpus.py) compiles all 20 cases with both the desktop backend and the embedded C99 compiler, validates GXP layout, inspects CFG, IR and SSA, then exports Cg, GLSL and SPIR-V. With `GXP_PSP2CGC` configured it repeats these checks on SDK binaries, including secondary predicates in `nested_f`, `step_f` and `threshold_f`. [Synthetic tests](../structured.py) exercise these instructions without the SDK.

A small interpreter checks bundled IR on four finite inputs for each of nine shaders covering channel order, exposure, multiply-add, conditional transforms, thresholds, nested decisions and loops. The embedded tests also check vector assignments, scalar broadcast, reciprocal multiplication, row-vector products and chained matrix transforms. These tests use exactly representable inputs and exclude hardware rounding and scheduling.

The loop shaders are compilation fixtures. For a finite iteration count, choose finite inputs with a positive decrement large enough to change the running value on every iteration.
