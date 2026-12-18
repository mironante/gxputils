# Public shader cases

These small Cg programs isolate operations for regression testing. Files ending in `_v.cg` are vertex shaders and `_f.cg` are fragment shaders. The tests keep generated binaries outside this folder.

```sh
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop -R shader_corpus -V
```

[The corpus runner](../corpus.py) compiles 11 cases with the bundled compiler, validates their GXP layout, inspects CFG, IR and SSA, then exports Cg, GLSL and SPIR-V. They cover vector arithmetic, swizzles, projection, multiple outputs, texture sampling and packing.

With `GXP_PSP2CGC` configured, the same test compiles all 20 sources with the local SDK. The extra cases cover channel order, exposure, multiply-add, conditional transforms, thresholds, nested decisions and loops. On SDK 3.5 the runner checks Cg, GLSL and SPIR-V export for 17 shaders. The three inspection-only cases are `nested_f`, `step_f` and `threshold_f`, which use secondary predicate instructions. The loop and projection checks cover `while`, `for` and `mul` recovery. [Synthetic tests](../structured.py) exercise control flow without the SDK.

The loop shaders are compilation fixtures. For a finite iteration count, choose finite inputs with a positive decrement large enough to change the running value on every iteration.
