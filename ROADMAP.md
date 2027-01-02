# gxputils roadmap

The portable library powers the desktop CLI and Vita examples. Version numbers group related goals. Work on independent goals can overlap. Unchecked items remain open.

The GLSL and SPIR-V paths reuse linear and structured Cg reconstruction so they can be checked against reference compilers and the textured cube. Full control-flow translation still needs the unresolved USSE and binding work below. Emulator results and physical hardware checks are tracked separately.

## Remaining priorities

1. **Release validation.** Check the native [desktop artifacts](README.md#desktop-packages) on clean systems before tagging a release. Track rendering comparisons separately from file and instruction comparisons.
2. **Compiler and decompiler coverage.** Expand numerical tests and diagnostics, broaden raw SPIR-V coverage beyond the shared source subset, and finish structured control flow and direct IR-to-SPIR-V generation. Keep unsupported inputs explicit.
3. **Evidence needed.** Track partial USSE encodings against independent traces or new fixtures. Extend hardware checks beyond the cube and measure runtime compilation costs. The old triangle renderer remains disabled pending investigation.

The [Prism SDK comparisons](docs/COMPILER.md#ggx-variant-comparisons) cover specific shader layouts. Direct IR-to-SPIR-V generation, unresolved USSE semantics and hardware validation remain open.

These priorities describe the order of work. Each milestone below retains its own completion criteria.

## Next steps for SDK parity

The goal is that `compile --sdk-header` writes the same file as `psp2cgc -O3` for shaders in general. These forms still differ or are refused, in the planned order. The [compiler notes](docs/COMPILER.md#sdk-compatible-cg-compiler) describe what works now.

- [ ] Selections of texel colors that keep an alpha, such as `float4(x>0.5 ? t.rgb : c.rgb, t.a)`, then selections of two lanes in `zw`.
- [ ] Selections whose condition and values are all uniforms. The general compiler refuses them.
- [ ] Complete shaders: blur, sharpening, edge detection, tone mapping, normal mapping, point lights and Fresnel terms. Of hand-written sets with 488 fragment and 96 vertex programs, 421 and 78 are identical.
- [x] Video conversion from two or three textures (YUV, NV12 and NV21) and other vectors that are put together from several lookups. About 80 of 100 random programs are identical.
- [ ] The remaining video conversions: `mul(k, m)` with a vector from several textures, and variables whose lanes change one by one, such as `c.x = a * (c.x - b); c.yz -= 0.5`.
- [ ] Colors whose third lane is a texel lane as it is, such as `float4(y + u, y - v, y, 1)`.
- [x] Everyday effects: factors such as `1 - z * k`, `step` and `sin` beside a tinted color, clamps of a whole color, constants beside a computed alpha, and interpolations with a computed uniform weight.
- [ ] The remaining everyday effects. With one statement behind the lookup about 90 of 100 random programs are identical, with two 59 and with three 35. The order of the texture queries, grayscale from a sum of the lanes and colors that change twice often differ.
- [ ] An `if` behind a changed color. Assignments and products of three lanes work for many colors. Uniform factors in front of and inside the `if`, and functions beside the copied lanes, still differ.
- [ ] Loads of uniform buffers. They are right, but the SDK joins neighbouring uniforms in one load and orders the loads differently, so files with more than one load rarely match.
- [ ] Blocks that change lanes of a half color. All forms that were tried compile. About a third of the small ones and few of those in longer programs are identical.
- [ ] Native colors behind other operations than one blend, products with half matrices in vertex programs, and lookups with fewer than four components, for which the SDK takes fewer registers.
- [ ] Decompile native colors, uniform buffers, raw attributes and half coordinates.
- [ ] Conditions on the product of two lookups. Many are refused, and the others take another schedule.
- [ ] Half texels beside a function, a sign or an upper texel lane, such as `float4(t.xy, sqrt(x), 1)`.
- [ ] Colors made of uniform rows, varyings and constants with several computed lanes.
- [x] `if` and `else` around arithmetic, `&&` and `||` in conditions, and conditions on `bool` and `int` uniforms.
- [x] An alpha that a uniform flag or a threshold selects, such as `float4(t.rgb*u.rgb, s>0 ? t.a : 1)`.
- [x] Lookups inside `if` bodies and in the values of `?:`, with uniform and varying conditions, and early returns of them.
- [ ] Several statements that change one value one after the other. Random programs keep their meaning, but most files still differ from the SDK.
- [ ] Two conditions that need a predicate at the same time. The SDK keeps the second one in `p1`, the general compiler refuses them.
- [ ] Changed blocks whose base is a constant or a uniform, and products of three lanes and of the last one inside a block.
- [x] Conditions that join a `bool` uniform with others, that mix `&&` with `||`, or that negate a group.
- [x] Statements that move some lanes of a color under a condition, such as `if (z > far) c.rgb = fog`, and operations on some lanes behind a selection.
- [ ] The same moves from a texel, and a lane that the condition reads. They compile with another schedule.
- [x] An `if` inside of another one and ladders of `else if` around arithmetic and assignments.
- [ ] The other nested forms: two nested statements on both sides of an `if`, constants and single lanes on one side, lookups with derivatives in inner blocks. About 21 of 100 random nested programs are identical, some are refused.
- [ ] Conditions on an integer beside a `bool` uniform.
- [x] Normal maps with a computed third lane, offsets of texture coordinates such as `uv + float2(x * s, 0)`, dot products of vectors with constants, and fog in front of the alpha of a material.
- [x] The order of lookups with a computed coordinate, alpha tests of texels, and normal maps that are normalized in half precision.
- [x] Two normalized vectors, and clamped light and fog terms that are computed together.
- [x] An exponent or a reciprocal beside another operation, normal maps with several normalized vectors, tinted colors with a scaled alpha, and grayscale.
- [x] Tinted colors behind an alpha test, grayscale beside an alpha, alphas that are copied beside another operation, and normals that are kept over a lookup.
- [x] Clamps that are computed in pairs, rim light, fog factors with the alpha of the fog color, grayscale behind an alpha test, and light maps.
- [ ] Materials with several lights and lookups: about 69 of 100 different random ones are identical. Half vectors, highlights and rim light often take other registers.
- [x] Light maps, glow maps and scaled alphas behind an alpha test, products of halves that are added to a color, and sums beside another last lane.
- [ ] Lookups with a coordinate from uniforms under a condition on a varying, which need derivatives in the main program. They are refused.
- [x] Visit shared values once in every search, so that shaders with long chains of operations compile in milliseconds.
- [ ] Overlay blending and other selections that decide for each lane.
- [x] Functions in the last lane of a color, saturated sums and swizzled products.
- [x] Colors behind a discard: texels that a test has read, the order of texture queries, and `min` or `max` against zero.
- [ ] Colors behind a discard that read a computed value of the test again, and lanes that a constructor puts in another order, such as `float4((c*d).zyx, 1)`.
- [ ] Loops on uniforms, which are listed with the Vita integration items below.
- [x] Vertex programs that select between two values, or do one operation on an attribute under a condition.
- [ ] Other selections in vertex programs: of uniforms, with computed conditions or beside other outputs. About 15 of 100 random ones are identical.
- [x] Vertex programs with several outputs: the order of evaluation, vectors that dot products read, attributes that change in place, joined last lanes, and `sin` and `cos`.
- [x] Numbers beside an alpha, positions that change before `mul(p, m)`, attributes that are copied and read again, and `reflect` with a view vector that is an output.
- [x] Vertex programs with two clamped numbers, such as light and fog, and colors that change in some lanes after all four were computed.
- [ ] The remaining vertex programs with several outputs. About 80 of 100 random ones are identical. Rim light beside a diffuse light, a number that is clamped in three lanes for fog and light together, `sin` beside a rotated normal and the order of a normalized normal and the position often differ.
- [ ] Vertex programs that need a fourth internal register, such as `reflect` with a normalized normal behind `p.xyz *= s`. They compile, with a vector in attribute registers, but mostly differ from SDK files.
- [ ] Branches in vertex programs. They have not been compared systematically.
- [x] Decompile derivatives and lookups with gradients.
- [x] Decompile tests of `bool` and `int` uniforms and conditions that are joined as words.
- [ ] Decompile selections by integer masks in the secondary program, cube lookups, 1D lookups and the remaining dual-issue forms of SDK files.

Look for new gaps with random expressions, check their meaning first and compare files second. Record matching forms with `tools/compare_expressions.py --add` and add a case to `tests/semantics.py` for each wrong result.

## 0.1 — Foundation and inspection

- [x] Initialize Git, C99 static library, CMake presets and C++20 desktop CLI.
- [x] Share one public header (`gxp.h`) across C and C++ consumers and test both languages.
- [x] Add Windows, Linux and macOS CI configuration and CTest coverage.
- [x] Read GXP 1.5 stage, names, parameter records and primary/secondary streams.
- [x] Implement `info`, structural `validate`, help and version. Test synthetic and malformed inputs in CI and four private shader binaries locally.
- [x] Cross-compile the core using VitaSDK in WSL.
- [x] Validate uniform buffer information, texture buffer dependent samplers, 1.5 sampler queries and overlaps between known sections and names.
- [ ] Check undocumented sections and additional GXP versions against more fixtures.
- [x] Add JSON reflection and installation/export targets.

## 0.2 — USSE disassembly

- [x] Expose structured operations for both instruction streams, including dual issue, typed operands and control-flow fields.
- [x] Compare the four unresolved families with the related SGX545 field definitions and [record candidate layouts](docs/USSE.md#unresolved-operand-layouts).
- [x] Implement `disasm` with offsets, raw words, registers, swizzles, masks and predicates for [supported formats](docs/USSE.md).
- [x] List both streams and report decoded, partial and unknown counts for each.
- [x] Decode the sample VDUAL, SMLSI, bitwise and vertex EMIT instructions. Track linear SMLSI offsets per stream.
- [x] Show per-iteration register estimates for VDP, VMAD3/4, VMOV, VPCK and bitwise operations with `disasm --expand-repeats`. Test the C API and CLI with synthetic inputs.
- [x] Expose both VDUAL operations through the C API and test opcode pairs, slot routing, masks and register aliases with synthetic words.
- [x] Expand VCOMP repeats and decode structured PHAS, EMIT and DEPTHF fields.
- [ ] Verify effective register addresses, repeat swizzles and dual execution against hardware or independent traces.
- [x] Inventory all 32 major opcode values, including reserved groups, and exercise each in C tests.
- [x] Add conditional moves, packing, tests, packed and integer arithmetic, texture, memory and control listings. Preserve unknown words.
- [x] Compare synthetic RLP, I8MAD2, PCOEFF and PTOFF against the SDK disassembler. Decode RLP widths, registers and predicate operand plus I8MAD2 routing and modifier fields.
- [ ] Verify RLP repeat behavior, I8MAD2 selector interactions and implicit effects of PCOEFF and PTOFF. Keep the [coverage table](docs/USSE.md) current.
- [ ] Verify remaining partial and conflicting encodings before translating those operations to SPIR-V.
- [x] Replace local sample tests with an original public shader corpus, synthetic instruction streams and optional SDK comparisons.

## 0.3 — SPIR-V and GLSL output

- [x] Build per-stream basic blocks and report branches, call continuations, reachability and cycle headers through `gxp_control_flow` and `cfg`.
- [x] Trace register and predicate dependencies across reachable blocks, joins and loops with `gxp_dependencies` and `cfg --deps`. Retain alternative writers for predicated writes.
- [x] Track logical register components through masks, swizzles and supported repeats. Propagate SMLSI controls across the graph and preserve uncertainty at joins.
- [x] Reflect GXM parameter bindings, sampler words, non-dependent texture queries and stage interfaces through `gxp_visit_bindings` and `bindings`. Count encoded register references in both streams.
- [x] Reconstruct scalar expressions for supported straight-line operations through register reuse, secondary setup, repeats and dual issue. Expose outputs through `values` and `gxp_reconstruct`.
- [x] Check the clear-color, position and texture-query expression structure against local shader pairs.
- [x] Simplify straight-line expressions with `gxp_simplify_values` and display typed vectors, swizzles, dot products and unresolved lanes with `pseudocode`.
- [x] Eliminate common scalar subexpressions, inline short single-use temporaries and recover matrix-vector and square matrix products from F32 dots.
- [x] Recognize F32 normalization, reflection, power and cofactor-based matrix inversion in pseudocode. Generate local names from operations and input labels.
- [x] Combine split vector arithmetic, simplify neutral F32 multiply-add operands and distinguish written vertex color components from reserved register space.
- [ ] Resolve memory-only uniforms, packed varyings and texture-buffer layouts before assigning backend bindings.
- [ ] Resolve return edges, phase transitions, packed register aliases, remaining repeat encodings and correlations between predicate values.
- [x] Lift operations to native typed register IR with CFG traversal, repeat state, predicates and dual issue. Show Vita bindings alongside `gxputils ir` and use lifted operations for value reconstruction.
- [x] Build register SSA with live-in phi nodes, entry and loop edges, predicate definitions, guarded writes and a `gxputils ssa` listing.
- [x] Compute dominators, post-dominators, branch merges, natural loop membership, nesting, latches and exits through `gxp_regions` and `cfg`.
- [x] Use SSA for [structured branch and loop reconstruction](docs/USSE.md#structured-source-generation), including explicit shader output reads at exits, phi copies and guarded writes. Test Cg, GLSL and SPIR-V export.
- [x] Optimize SSA with copy propagation, finite F32 constant folding, redundant phi and select elimination and output-driven liveness. Preserve side effects.
- [x] Recover simple pre-test `while` loops and single induction variable `for` loops. Group vector lanes, swizzles and square matrix products inside structured regions.
- [x] Link primary SSA reads to straight-line secondary exits and reconstruct scalar VTSTMSK decisions consumed by VMOVCU8.
- [x] Reconstruct secondary control flow with live-outs at each terminal block.
- [x] Emit descriptor texture queries, supported dependent 2D reads and disjoint exit paths of top-level natural loops.
- [ ] Handle nested multi-exit loops, overlapping exit paths, other SMP modes and verify structured output on hardware.
- [ ] Emit SPIR-V directly from the typed IR.
- [x] Export the supported straight-line subset through reconstructed Cg, SPIRV-Cross and glslang with SPIRV-Tools validation. See [GLSL and SPIR-V](docs/COMPILER.md#glsl-and-spir-v).
- [x] Compare reconstructed clear color, position expansion, texture lighting and matrix/specular expressions with the paired Cg sources.
- [ ] Verify numerical equivalence of generated shaders against reference outputs, including precision and exceptional inputs.

## 0.4 — Cg output

- [x] Implement `decompile FILE.gxp --target cg` for supported straight-line vertex and fragment shaders. Recover surviving names, stage semantics, uniforms and math expressions.
- [x] Recompile generated Cg with the optional Vita SDK compiler and compare primary and secondary instruction bytes on the public triangle and available local shader pairs.
- [ ] Verify stage linkage and reflected resource layouts on hardware.
- [ ] Compare behavior and interfaces. Optimization can erase macros, functions and local names.

## 0.5–0.6 — Compilation

- [x] Integrate a pinned open-shacccg desktop backend for `compile FILE.cg --stage vertex|fragment -o NEW.gxp`. Document [tested cases and licenses](docs/COMPILER.md).
- [x] Validate GXP 1.4 and 1.5 compiler output and compare original and reconstructed Cg on Windows and Linux.
- [x] Add optional local SDK compiler comparisons for Cg sources, reconstructed pairs and the triangle interface.
- [x] Extend compilation coverage for direct texture arithmetic, multiple varyings and matrix composite operations.
- [x] Include the MIT-licensed open-shacccg desktop sources and remove build-time source rewriting.
- [x] Check backend instruction bytes against psp2cgc and libshacccg for both public triangle stages. Combine adjacent vertex copies and lower four-lane color multiply-adds.
- [x] Generate secondary USSE for uniform vertex calculations and matrix transposes. Allocate contiguous vector registers, recycle dead lanes and emit repeated VDP3 and VDP4 transforms.
- [x] Schedule five primary dual-issue forms, reuse dead primary attributes, and verify identical backend files from original and reconstructed lighting Cg.
- [x] Build the editable open-shacccg core into every desktop CLI and bootstrap pinned dependencies during configuration.
- [x] Match both lighting vertex instruction streams for original and reconstructed Cg against psp2cgc and libshacccg. See [comparison results](docs/COMPILER.md#local-comparison-results).
- [x] Check public cube, sprite and texture compositing shader round trips and match the SDK and runtime instruction streams.
- [x] Compile and export all 20 public Cg fixtures with the bundled backend and psp2cgc. Test conditional transforms, nested branches and loop updates numerically on bundled IR.
- [x] Support computed texture coordinates, multi-row matrix swizzles and dynamic indexing for desktop open-shacccg Cg and GLSL source through shared lowering.
- [x] Add [indexed local writes and scalar integer arithmetic](docs/COMPILER.md#matrix-selection-and-integer-arithmetic) to both source compilers and check the indexed cube in Vita3K.
- [x] Lower supported dynamic indexing and dependent texture reads from validated raw SPIR-V via SPIRV-Cross and shared C99 emission.
- [x] Implement 32-bit signed and unsigned scalar arithmetic, bitwise operations, shifts and casts. Test the high bit, overflow and integer division in the indexed cube capture.
- [ ] Expand integer vector types and raw SPIR-V handling beyond representable source forms.
- [x] Compile a Vulkan GLSL 450 subset via glslang and accept validated SPIR-V 1.0 modules for vertex and fragment stages.
- [ ] Reject unsupported constructs with precise diagnostics. Compile each supplied Cg fixture and compare reflected bindings and numerical output.

## Vita integration

- [x] Build [GXP Prism](examples/vita/prism/) with native 960 x 544 GPU shading, perspective mesh rendering, analog orbit and zoom, projected shadows and six lights.
- [x] Correct F32 sampler metadata and compact forward-branch fragment programs. Check packaged and runtime Cg and GLSL with 60 Vita3K frames.
- [x] Add scalar reciprocal square root, VMAD2 contraction and zero-clamp folding for the Prism shaders. Compare refracted and straight rays in a glass close-up.
- [x] Emit secondary default-buffer loads, paired XY arithmetic, VDP3 and dual-issue VDP with VMOV in the embedded fragment compiler.
- [x] Hoist uniform RGB selection masks into secondary code, reuse packed normals, remove redundant moves and schedule independent reciprocals together.
- [x] Compare 16 identical submissions per compiler path in Vita3K and expose the check in the interactive build.
- [x] Pack live uniform components and predicate masks, combine texture coordinate additions and schedule independent reciprocal and dot products together in GGX.
- [x] Schedule weighted RGB sums as VMAD4 chains with packed weights and direct final writes. Keep the scalar path for observable intermediate colors.
- [x] Vectorize the specular RGB products, share repeated roughness terms and pair the final reciprocal with the first mask load.
- [x] Keep reflection and tone mapping in RGB registers and share waits between independent texture samples.
- [x] Reuse low registers for sampled normal reconstruction and tone mapping, prioritize early uniform coefficients, and lay out nested terminal branches with the lighting block first.
- [x] Overlap DRC0 and DRC1 uniform loads, pair normal scaling with roughness addition and pack the selected color directly from i0.
- [x] Align projection literals and comparison thresholds, pack RGB predicate masks in reverse order and retain sampled alpha through material selection.
- [x] Pair the specular numerator multiply with the roughness sum square and share the visibility factor across lights.
- [x] Fuse the Fresnel metal blend, retain the base color through diffuse accumulation and reuse the packed normal for later light and projection dots.
- [x] Group shared-reflectance specular terms, load the initial color directly, lower eligible clamps to VMOVC and overlap independent masks with lighting loads.
- [x] Lower all Prism clamps to conditional moves, schedule projection XY dots early and gather Z coefficients after the secondary masks.
- [x] Match all 44 secondary instructions and both short GGX returns from `psp2cgc -O3`. Reach 162 primary instructions with eight dual-issue pairs.
- [x] Match the SDK literal table, first 28 and last 34 GGX primary instructions. Reuse the view visibility factor across three lights.
- [x] Match all 162 primary instructions of the public Prism GGX fragment against `psp2cgc -O3`, including specular accumulation, Fresnel ordering and dual-issue combinations.
- [x] Match all 61 primary and three secondary instructions for the Prism glass fragment and compare both fragments in all 15 Vita3K views.
- [x] Reproduce complete SDK 3.5.0 GXP files for the standalone Prism GGX and glass Cg fragments with named input and test both files without the SDK.
- [x] Compare refraction with Fresnel powers two through six and independently tinted blue transmission against the SDK.
- [x] Add repeatable per-pass render timing to Prism with warm-up and display waits outside the measured interval.
- [x] [Compare one through six lights and environment Fresnel powers two through eight](docs/COMPILER.md#ggx-variant-comparisons) against the SDK. Match all 42 secondary words for five lights and all 44 for each six-light power.
- [x] Match all 15 SDK RGB views for the quadratic, cubic and five-light variants in Vita3K.
- [x] Match complete named SDK binaries for five and six lights, three material or uniform variants of each, and six-light environment Fresnel powers two through eight.
- [x] Match complete named SDK binaries for one through four lights. Compare live Cg and GLSL with all 15 SDK RGB views per layout in Vita3K OpenGL.
- [x] Verify swapped ambient and key color bindings for all six light counts against the SDK.
- [x] Schedule uniform RGBA arithmetic and UV products outside the lighting pass. Match the SDK on 94 independent color expressions.
- [x] Match the SDK for all 42 light count and Fresnel power combinations with both original and combined material, environment and binding changes.
- [x] Include all 200 named binaries by default in [the SDK comparison](docs/COMPILER.md#ggx-variant-comparisons).
- [x] Match 77 [standalone SDK binaries](docs/COMPILER.md#standalone-sdk-comparisons) for RGBA arithmetic, early returns, matrix chains, direct texture queries and weighted sums with up to 14 inputs.
- [x] Match 4,467 of 4,895 [generated cases](docs/COMPILER.md#generated-schedule-cases) for operand order, swizzles, constructors, constants, attribute and varying layouts, texture arithmetic, comparisons, nested branches and loops.
- [x] Check the meaning of compiled and decompiled shaders with an [interpreter](tests/semantics.py), including one texture call per sampled coordinate in Cg and GLSL.
- [x] Compile uniform buffers, arrays of matrices with an index from an attribute, `__nativecolor`, `__regformat`, shadow maps and lookups of vertex programs with `--sdk-header`. Record 966 such shaders that match complete SDK files.
- [x] Compile general Cg sources with the selection and schedule of the SDK in a [C99 compiler without heap allocation](docs/COMPILER.md#sdk-compatible-cg-compiler). Record 26,507 expressions that match complete SDK files, including dependent texture reads, texture levels and mixed matrix and vector expressions.
- [x] Reconstruct dependent texture reads and selections of half values from SDK files in Cg and GLSL.
- [ ] Match the remaining [generated cases](docs/COMPILER.md#generated-schedule-cases): vertex programs that pack several attributes, half selections in branches and nested conditions.
- [ ] Extend the general compiler to conditions inside `if` bodies, loops on uniforms, projected lookups, depth outputs, uniform structs and computed indices.
- [ ] Match SDK schedules for normalized lighting, color space conversion and skinning shaders.
- [ ] Check the three-highlight schedule on physical Vita hardware.
- [x] Confirm that 01.50 renders on physical Vita.
- [ ] Investigate intermittent blinking pixels with generated shaders. Compare single-pass and refractive glass with generated and SDK fragments and measure frame rate.

- [x] Cross-build the [C++ inspector](examples/vita/inspect/) as a VPK using the same C API as the desktop CLI.
- [ ] Verify the inspection report on a physical Vita.

- [ ] Add optional `gxp::vita` bindings with aligned storage, GXM validation, patcher lifetime management and error reporting.
- [x] Render the [textured cube](examples/vita/cube/) with reflected bindings and validate both display buffers in Vita3K OpenGL.
- [x] Confirm packaged cube rendering on a physical Vita (user report).
- [x] Compile the cube at runtime with the embedded C99 compiler and compare all eight Cg and GLSL frames in Vita3K OpenGL without libshacccg.
- [x] Compare seven embedded Cg variants byte for byte with desktop open-shacccg.
- [x] Compile all 20 public shaders with the C99 library. Exercise arithmetic, scalar comparisons, nested selections, loops, swizzles, vector constructors and matrix products.
- [x] Compile the GLSL 450 cube sources on Vita through `gxp_compile_glsl` and verify both stages against Cg in Vita3K.
- [x] Compile [all 20 GLSL equivalents](tests/shaders/) and check complete GXP equality with embedded Cg. Compare both languages separately with desktop open-shacccg.
- [x] Support decimal constants, indexed uniform array and vector reads and computed 2D coordinates in embedded Cg and GLSL. Check equivalent shader variants in Vita3K OpenGL.
- [x] Log per-stage and total runtime compiler timings, byte counts and free memory in [GXP Cube](examples/vita/cube/README.md#runtime-compilation-profile).
- [x] Confirm interactive cube rendering with LIVE CG and LIVE GLSL on a physical Vita (user report).
- [x] Prepare [matching GLSL and Cg triangle inputs](examples/vita/triangle/).
- [x] Build the Cg triangle VPK with VitaSDK in WSL, including GXM diagnostics and framebuffer checks.
- [x] Disable the 01.00 renderer after a reported physical Vita black screen requiring reboot. Build a CPU-only diagnostic with separate logging.
- [ ] Confirm the 01.01 display, shader inspection and logging on hardware. Isolate the 01.00 failure before re-enabling GPU submission.
- [ ] Verify the cyan triangle and eight pixel probes on a physical Vita after resolving the failure.
- [x] Package Cg and GLSL cube programs, select a pair at startup and compare two frames pixel for pixel in Vita3K OpenGL.
- [ ] Compare captured Cg and GLSL frames pixel for pixel on physical hardware.
- [x] Build a [runtime Cg compiler](examples/vita/compiler/) and compare libshacccg round trips in Vita3K with supplied programs and the desktop SDK.
- [ ] Measure memory use and compilation time for both live modes on hardware and evaluate caching.
- [ ] Add a separate runtime GLSL example with optional dependencies. Cube and Prism already demonstrate embedded runtime GLSL.
- [x] Record hardware and [emulator results](examples/vita/triangle/README.md#emulator-results) separately from cross-build results.

## 1.0 — Round trips and distribution

- [x] Compare bindings and raw instruction streams for GXP → Cg/GLSL/SPIR-V → GXP on six public shaders.
- [x] Add [`compare` and batch conversion](README.md#compare-and-batch-convert). Distinguish byte equality from rendering equivalence.
- [x] Package tested desktop binaries and library headers. Document supported shaders, attribution and limitations.
- [ ] Smoke-test installed Windows, Linux and macOS release packages on clean systems before tagging.
- [ ] Explore USSE assembly input, HLSL and MSL after core conversions stabilize.

## Technical references

- [Vita3K shader recompiler](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/spirv_recompiler.cpp) for USSE translation and SPIR-V generation.
- [psp2spvc](https://github.com/1whatleytay/psp2spvc) for SPIR-V to GXP compilation.
- [open-shacccg](https://github.com/frangarcj/open-shacccg) for compiler and VitaSDK integration research.
- [VitaSDK GXM declarations](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h) for native interfaces.
