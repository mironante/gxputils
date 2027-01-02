# Experimental shader compiler

Use the [desktop preset](../README.md#compile-cg-to-gxp) for desktop Cg compilation. The C99 core has no new dependencies. The backend is a host build of open-shacccg with its glslang HLSL/Cg frontend, SPIRV-Tools optimization and validation, SPIRV-Cross reflection and Vita USSE/GXP writer enabled.

## Embedded Cg compiler

[`gxp_compile_cg`](../include/gxp.h) is a separate, allocation-free C99 compiler in [the core](../src/compile.c). It parses length-delimited source, resolves names, selects USSE operations and writes little-endian GXP metadata, parameter strings and instruction streams. It needs no filesystem, C++ runtime, desktop compiler libraries or Sony runtime module. The [cube](../examples/vita/cube/) calls it on Vita. The separate [reference app](../examples/vita/compiler/) still uses Sony’s compiler for comparisons.

```c
#include <gxp.h>

GxpResult compile_position(void *buffer, size_t capacity, size_t *size) {
    static const char source[] =
        "uniform float4x4 projection;"
        "float4 main(float4 point : POSITION) : POSITION {"
        "    return mul(projection, point);"
        "}";
    size_t offset;
    return gxp_compile_cg(GXP_STAGE_VERTEX, source, sizeof source - 1,
                          buffer, capacity, size, &offset);
}
```

Call with a null output and zero capacity to obtain the padded size with `GXP_INSUFFICIENT_STORAGE`. Supply distinct output storage, aligned for GXM on Vita, and keep it alive while parsed views or GXM use it. Input is limited to 1 MiB with identifiers up to 127 bytes. Pass the length excluding any trailing NUL. Unsupported syntax returns `GXP_UNSUPPORTED_SOURCE` and an optional byte offset. There is no fallback to packaged shader bytes. Large fragment shaders such as Prism need about 112 KiB of stack, so call the compiler from a thread with at least 128 KiB.

The embedded compiler accepts a subset of Cg with a single `main` function. Its [public test cases](../tests/shaders/) show supported forms.

- Vertex shaders accept a float2, float3 or float4 position. They can write POSITION with COLOR0, COLOR1 and TEXCOORD outputs of any width. Return several outputs in a struct. `out` parameters of `void main` are not supported.
- Declare a sampler with `: TEXUNIT0`. The SDK also accepts one without it.
- Fragment shaders can use float4 uniforms and `tex2D` on TEXUNIT0. A direct TEXCOORD0 read uses a texture query. Computed float2 coordinates use implicit-LOD F32 sampling. See [composite_f.cg](../tests/shaders/composite_f.cg) and [texture_f.cg](../tests/shaders/texture_f.cg).
- Expressions include float vectors, constructors, swizzles, scalar broadcast, parentheses, addition, subtraction, multiplication and division. Floating-point division uses a reciprocal followed by multiplication. Decimal literals support a minus sign, decimal point, scientific exponent and optional f suffix. Use at most 15 mantissa digits, an exponent magnitude up to 64 and zero or a normal binary32 value. Initialized local vectors and floats can be `const`. The general path computes in F32 and packs fragment output to half precision. Intermediate half rounding is not modeled.
- A float4x4 uniform can multiply a vector on either side. `mul(a, mul(b, point))` applies two transforms. Direct position transforms retain the repeated dot-product path.
- Initialized locals, assignments, nested `if` and `else`, `while` and `for` use the scalar comparisons `<`, `>`, `<=`, `>=`, `==` and `!=`. Integers support the four ordered forms. A `for` initializer can also declare an integer counter. Assignment, compound assignment and integer increment or decrement work in the update. Loop termination depends on the shader inputs.
- Read vector lanes and uniform float4 arrays with a zero-based constant or a dynamic scalar converted using `int(expr)`. For example, `int i = int(uv.x * 4.0);` followed by `palette[i]` selects a color. Mutable local vector lanes and whole elements of initialized local arrays accept indexed assignment and compound updates. Local arrays support scalar int, float and float vectors. Initialize every element with braces in Cg or the matching array constructor in GLSL. Uniforms remain read-only. Sampler arrays and writes through multiple nested indices are unsupported. Static out-of-range subscripts fail compilation. For finite dynamic inputs, comparisons select the first element below zero and the last beyond the array. This fallback is specific to the shared source compiler. Keep indices in range for portability.
- The general emitter is bounded to 768 instruction words before compaction, 120 temporary words and 120 secondary words. Uniform arrays use four secondary words per element, dependent sampling uses four and distinct stored literals use one each. Dynamic selection generates a linear chain of comparisons and branches. Large arrays can exhaust the instruction budget. Includes and arbitrary functions remain unsupported.

### Matrix selection and integer arithmetic

The [Cg matrix example](../tests/extended/matrix_v.cg) reads four different rows with `m._m01_m12_m23_m30`. The one-based spelling is `m._12_23_34_41`. Select one to four entries using one convention per selector. Cg indexes `m[row][column]` and [GLSL](../tests/extended/matrix.vert) indexes `m[column][row]`. Both map to the same row-major uniform data. Selectors read uniform float4x4 matrices.

Scalar `int` and `uint` locals support decimal and hexadecimal literals, `u` suffixes, `+`, `-`, `*`, `/`, `%`, unary minus, compound updates, standalone `++` and `--`, and ordered comparisons. Use `~`, `&`, `^`, `|`, `<<` and `>>` for bit manipulation. Arithmetic and logical right shifts follow the left operand's signedness. Use shift counts from 0 through 31 and nonzero divisors. Keep signed division results representable. The compiler does not guard undefined source operations.

The [integer emitter](../src/compiler/integer.h) uses pairs of I32MAD2 instructions for addition, subtraction and multiplication, retaining the low 32 bits. Division and remainder run a 32-step restoring division loop using integer shifts, a borrow test and subtraction. Only the fixed iteration counter uses F32. Signed division truncates toward zero. The remainder has the dividend's sign. Casts between float and integer split or combine two 16-bit halves using VPCK. Use finite, in-range inputs for float-to-integer casts. Conversion to F32 can round large integers. Integer vectors, integer shader interfaces and general bitfield intrinsics remain unsupported.

The embedded compiler accepts scalar Cg `rsqrt` and GLSL `inversesqrt`. For supported forward-only fragments with dependent texture samples, the [compaction pass](../src/compiler/compact.h) propagates copies, lowers zero clamps to VMOVC or VMAX, contracts multiply-adds to VMAD2 and reuses dead temporary words. Multiply-add contraction can change rounding. Unsupported instruction layouts and loops retain the original emission.

To measure the Prism material shader, run these commands with a local SDK on PATH and unused output filenames.

```sh
gxputils compile examples/vita/prism/prism_f.cg --stage fragment -o local.gxp --sdk-header
psp2cgc -profile sce_fp_psp2 -O3 -o sdk.gxp examples/vita/prism/prism_f.cg
gxputils compare local.gxp sdk.gxp
```

### Scheduling uniform color expressions

The [color scheduler](../src/compiler/color.h) follows the four fragment outputs through moves and register reuse. It checks for a contiguous uniform vector and a scalar shared by all four lanes. It supports scaling, addition, subtraction in both directions, multiply-add and UV products. For example, `gain * uv.x + uv.y` uses five instructions and no temporary words. The earlier scalar output needed fourteen instructions and sixteen temporary words. The last operation writes the half-precision color directly.

For a chain of UV products, the scheduler groups X before Y and uses F32 until the output operation. It uses an available PA pair for the first product or reserves one temporary word when X must survive and only two PA words are allocated. Reassociation and multiply-add fusion can change floating-point rounding. Other expressions pass to the [pair scheduler](#generated-schedule-cases) or retain the ordinary compiler path.

### Standalone SDK comparisons

Run `python tools/compare_independent.py gxputils psp2cgc` with the local SDK 3.5.0 compiler. The [generator](../tools/compare_independent.py) writes original Cg sources to a temporary directory. Both compilers receive the same source path. The tool validates each output and checks both instruction streams and the entire GXP file, including identifiers and padding.

| Group | Cases | Coverage |
| --- | ---: | --- |
| Arithmetic | 22 | Uniform addition, subtraction, multiplication, UV scaling and multiply-add |
| Branches | 12 | Early returns selecting two colors using UV, uniform or literal comparisons |
| Matrices | 8 | Row and column products, distinct matrices in both orders and a matrix square |
| Texture sampling | 16 | One direct texture query, with optional UV arithmetic, gain and bias |
| Repeated inputs | 7 | Repeated weighted terms and shared vector factors |
| Register pressure | 12 | Three through fourteen float4 inputs with alternating X and Y weights |

The C99 compiler follows the four output lanes through scalar moves before choosing a vector schedule. Uniform products and sums can run in the secondary program. For matrix products, the order of writes depends on which input rows are still live. Reassociation and fused arithmetic can change floating-point rounding. The tested early returns use one predicate and a conditional pack. The [generated cases](#generated-schedule-cases) add nested branches and loops. These cases cover specific expression families and do not establish parity for arbitrary Cg programs.

The `independent_sdk_parity` test compiles from the temporary directory using only the source basename and ASCII bytes without a trailing newline. It checks complete files against [SHA-256 digests](../tests/independent.sha256) recorded from `psp2cgc -O3` using the corresponding vertex or fragment profile. The SDK and reference binaries stay local.

### Generated schedule cases

`python tools/compare_pairs.py gxputils psp2cgc` compiles 4,895 [generated sources](../tools/pair_cases.py) with both compilers and compares complete files. Each family varies one decision of the SDK compiler.

| Family | Identical | Coverage |
| --- | ---: | --- |
| `arithmetic` | 147/147 | Two operands from vectors, single lanes and constants |
| `multiply_add` | 194/197 | Operand order, literals and swizzles in `a*b+c` |
| `constants` | 225/225 | Hardware constants and pooled literals |
| `swizzles` | 977/980 | All 256 lane selections as copies and factors |
| `constructors` | 96/100 | `float4` from lanes and constants |
| `chains` | 19/19 | Uniform subexpressions moved to the secondary program |
| `flat_positions` | 40/41 | float2 positions, with and without a matrix |
| `interfaces` | 146/180 | Vertex attributes and outputs in different orders |
| `varyings` | 72/72 | COLOR and TEXCOORD inputs of all widths |
| `samples` | 113/113 | One texture query with arithmetic or a varying |
| `branches` | 72/80 | Early returns, selected values and nested conditions |
| `loops` | 97/99 | `while` loops updating one lane or a vector |
| `vertex_outputs` | 661/726 | A position with two of coordinates, normals, colors and fog, in both orders |
| `vertex_forms` | 248/270 | Numbers beside an alpha, changed positions, copied attributes, reflections and fog |
| `vertex_views` | 135/139 | View vectors from a world position, changed positions beside a normal, lit colors with a scaled alpha |
| `vertex_colors` | 234/262 | Lit and plain colors with an alpha of their own, in different places of the program |
| `vertex_normals` | 150/186 | Plain, rotated and normalized normals beside view vectors and changed positions |
| `vertex_clamps` | 131/180 | Two clamped numbers in one program, such as light and fog |
| `vertex_changes` | 127/224 | Colors of which some lanes change after all four were computed |
| `vertex_rims` | 137/144 | Lit colors with a rim light, for several normals and view vectors |
| `vertex_starts` | 157/169 | Outputs that begin in the second register of a pair, and others that read them |
| `vertex_waves` | 81/92 | Positions that move with a sine, beside normals, view vectors and fog |
| `vertex_worlds` | 75/96 | World positions that a view vector and fog read, beside several normals |
| `vertex_readers` | 133/154 | Attributes of which some lanes change, and uniforms that are read before and behind the position |

Use `--list` to print the differing sources. Most of them are vertex programs that pack several float2 and float3 attributes into their outputs. These compile to a correct program with another order of instructions.

The [pair scheduler](../src/compiler/pairs.h) rebuilds output expressions from the scalar program and emits one instruction per register pair. [Interpolated inputs](../src/compiler/inputs.h) and [branches and loops](../src/compiler/branches.h) use the same operand rules. If any output has no known schedule, the scalar program stays unchanged. The [named encoders](../src/compiler/encode.h) document the instruction fields.

With `--sdk-header`, unused uniforms and samplers are left out of the parameter table, as in SDK files. The ordinary mode keeps them. Both modes share the schedules.

The `pairs` test checks the identical files against [recorded digests](../tests/pairs.sha256). It also decompiles every case to Cg and GLSL and evaluates the result against the source with random inputs. After changing a family, run the comparison tool with `--record`. The `semantics` test does the same for the public shaders and random expressions. Pass a count for a longer run, for example `python tests/semantics.py gxputils 4000`. The [interpreter](../tests/shader_eval.py) evaluates source text in double precision. It does not model USSE rounding or replace a hardware test.

### GGX variant comparisons

With SDK 3.5.0 and both executables on PATH, run the [comparison tool](../tools/compare_prism.py) from the repository root.

```sh
python tools/compare_prism.py gxputils psp2cgc
```

The tool generates variants in a temporary directory. It validates both GXP files, compares the raw streams and checks complete file equality with named Cg input. It fails if any of the 200 cases loses full-file parity. This includes 94 color expressions independent of Prism, 105 GGX variants and glass. An exclamation mark means the stream differs even when the lengths agree.

| Lights | Primary generated / SDK | Secondary generated / SDK | Exact streams |
| ---: | ---: | ---: | --- |
| 1 | 122 / 122 | 32 / 32 | Both |
| 2 | 124 / 124 | 34 / 34 | Both |
| 3 | 140 / 140 | 37 / 37 | Both |
| 4 | 151 / 151 | 41 / 41 | Both |
| 5 | 158 / 158 | 42 / 42 | Both |
| 6 | 162 / 162 | 44 / 44 | Both |

Removing trailing lights preserves the uniform interface. All six light counts match the complete named SDK file at the default fifth power. Each also matches after changing the material weights, changing the environment scale and tone bias, or swapping the key and ambient colors. Four through six lights also match after swapping the two fill half-vectors. The combined variants change all four material and environment constants and exchange the ambient and key bindings together.

The default run checks all 42 combinations of one through six lights and environment Fresnel powers two through eight, with original and combined changes for each. The older `--all-powers` flag still works. The table below gives primary instruction counts for the shorter layouts. Their secondary counts remain 32, 34 and 37 respectively.

| Lights | Power 2 | 3 | 4 | 5 | 6 | 7 | 8 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 118 | 120 | 121 | 122 | 123 | 124 | 124 |
| 2 | 119 | 122 | 123 | 124 | 125 | 126 | 125 |
| 3 | 135 | 137 | 138 | 140 | 141 | 143 | 144 |

For one and two lights, the quadratic schedule delays the view complement until after diffuse accumulation. The eighth-power schedule issues the view dot alongside a copy of the normal. For three lights, the two longest chains store the normal in r12 through r14 before the paint sample. This frees i0 for the fill half-angle dot. The scheduler then restores the normal for the key dot.

For powers six and seven, one and two lights load the view row ahead of the half vector. This lets the view dot and clamp precede the roughness calculation. With three lights, the fourth power pairs the diffuse product and reflectance move, saving another instruction. The quadratic four- and five-light variants issue the Fresnel square alongside a vector move and retain both visibility products until after sampling.

The [short lighting pass](../src/compiler/short_lighting.h) checks the scalar data flow from the texture taps through both return paths and the five diagnostic selects. One and two lights spill the normal across the paint tap. Three lights pair the first glossy fill's half-angle dot with the masking square. For four lights, the base color stays in i1 through the diffuse calculation. Changing a predicate or introducing a different factor in the Schlick product prevents the specialized schedule.

With five lights, the first load batch after the prefix holds both glossy directions. The scheduler tracks the direction used by the short returns separately from the displaced color. It keeps a clamped incidence in i1 for the next diffuse multiply-add, eliminates a move and shortens the branch over the lighting path by one instruction.

For six lights, environment Fresnel powers two through eight all match the complete SDK files. The [lighting pass](../src/compiler/lighting.h) uses register layouts for the recognized dependency patterns. The quadratic path delays the view complement to pair its square with a vector move and projects both texture taps through PA0. Higher powers preserve the multiply chain. A product with a different factor keeps the fallback path. These results do not imply parity for arbitrary combinations of lights and material expressions.

The Windows and WSL Linux builds each matched 200 of 200 SDK files. The Linux comparison used the same base filenames and source bytes as the Windows SDK run. SDK-free tests compare the payload after the two identifiers and require the embedded Cg and GLSL compilers to agree.

In Vita3K OpenGL, the combined changes matched SDK reference RGB in all 15 views for both runtime Cg and GLSL on the nine newly covered layouts. These were powers 2 and 8 with one light, 2, 3 and 8 with two lights, and 2, 3, 7 and 8 with three lights. That gives 270 matching comparisons at 960 x 544. Physical Vita rendering of these variants remains unverified.

### Six-light schedule

The 03.20 GGX shader has 162 primary and 44 secondary instructions in 2,172 bytes. It uses 49 temporary words and 120 secondary words. The secondary program issues 21 loads in batches of 2, 7, 7 and 5. Both short paths load the full four-component direction locally. The lighting path reads only XYZ. A separate use of W prevents this layout.

For a sequence of weighted uniform RGB additions, the scheduler checks whether it can delay the additions until the last weight is ready. The weights must survive in free registers, and no intervening instruction may observe an intermediate sum. The compiler renames clamped weights and their arithmetic uses, then packs the weights in i2 and keeps the accumulator in i1. Each VMAD4 uses the original light order. Normally the last term writes the consumer's XY pair and Z component directly. If the checks fail, the original arithmetic remains in place.

When the Fresnel blend and diffuse product use the same metalness, the scheduler can keep the base color in r0–r2 or r4–r6. It computes the dielectric contribution as `f - metalness * f` in i2.x and adds it to the scaled base color with two VMAD2 instructions. The first weighted light seeds i1, the remaining lights accumulate in source order and the bias follows the last light. The final product multiplies this sum by the base color scaled by `1 - metalness`. These changes can affect floating-point rounding. A live copy of the base color, a different diffuse weight or a conflicting register use prevents the rewrite.

In the initial specular schedule, the scheduler checks the producer of each lane and verifies that intermediate products are dead after the accumulation. It keeps the interpolated RGB or vector product in i1 and loads the prior radiance into i2. The last VMAD4 pair writes XY and Z directly. The three light evaluations share the roughness offset and scaled distribution numerator when unused physical words can hold them without a spill.

The reflection path interpolates sharp and soft samples as RGB, squares the result and multiplies by Fresnel. The scalar power retains its original multiplication order. For tone mapping, the compiler keeps radiance in i0 and adds the uniform bias into i2. It pairs the X reciprocal with the first selection mask load and multiplies all three channels by their reciprocals together. A later use of any discarded temporary prevents this transformation.

When the initial radiance comes from a contiguous uniform vector and no other operation uses the copy, VPCK reads the uniform directly. For two later lights with the same base reflectance, the scheduler saves one scalar weight, adds the weighted light colors and then multiplies by their shared reflectance. This regrouping can change rounding. A read or write of the running color between contributions prevents it.

All ten Prism clamps use VMOVC for `if (x < 0) x = 0`. For a Y destination, the condition and false source both broadcast the X lane. A dot with no other consumers can feed this comparison directly from i1.x. Two adjacent clamped dots reuse i1 in sequence, removing a uniform pack. Other source layouts can still use VMAX.

For compatible projection rows, the scheduler issues both XY dots after the first clamped view dot and keeps their results in a free pair through lighting. The secondary program gathers both Z coefficients into one pair. Just before sampling, a paired multiply and add finish both coordinates. This regrouping can change rounding. The full three-component dot path remains available when the rows, register lifetimes or secondary space do not permit splitting.

The six GGX texture samples use four waits. When the sampled alpha lanes survive to the last material selection, the scheduler reads r3 and r7 directly and removes two copies. For two projected taps sharing a scale, it writes the dot products into r4.xy and computes each coordinate pair with one VMAD2. The shifted offset must be exactly representable as F32. Moving the offset into the multiply-add can still change rounding. The two normal sources share a wait, as do the two reflection reads. The compiler verifies separate aligned destinations and independent coordinate calculations before combining waits.

The normal reconstruction path keeps the encoded color for the diagnostic view, remaps it to a signed vector in i0 and computes its squared length with VDP3. The correction factor uses i1.x. For an adjacent roughness interpolation `x + (1 - x) * t`, the scheduler uses the SDK grouping `(t - x * t) + x`. This can change floating-point rounding. A dual-issue instruction combines the last add with normal scaling. Ordinary reuse covers up to 20 protected instructions. With split projection the compiler can keep the normal in i0 through the final Z calculation. It checks for non-dot uses, live components after projection, branches and intervening internal register writes before removing two moves and four reloads in Prism. The scheduler also checks for reuse before a paired reciprocal and dot product and after diffuse accumulation. Each source and destination must match the original data dependencies. Mixed products and additional live intermediate values prevent this optimization.

For nested terminal conditionals with two short arms and a shared final pack, the scheduler can put the longer lighting path first. It reverses the two predicates and recalculates the four branch offsets. When the final selected color is already in i0, the lighting block writes alpha to i0.w and packs all four lanes directly to PA0. When both short returns qualify for local loads, the sampled return shares one DRC0 wait across SMP and LDA, packs the inputs into i0 and i1 and writes a half-precision product directly to PA0. The plain return packs its load directly to PA0. Other layouts can retain the shared pack. This changes which path takes an unconditional jump. Actual performance depends on the scene and GPU.

The allocator retains common binary expressions across short-lived uses and keeps RGB components together at control-flow joins. The scheduler combines texture coordinate offsets into vector additions and can move an independent dot product alongside a reciprocal. Both GGX builds use eight dual-issue instructions. The general schedule pairs a visibility product with an independent square. The three-highlight schedule instead pairs dot products with scalar products and overlaps reciprocals with lighting and reflection work.

For the first GGX light, the compiler keeps the fourth power of roughness in i1.x and the sum of roughness and one in i2.x. It scales the fourth power and squares the sum in the same instruction. A VMAD3 then writes the scaled square directly to the word used for k. The complement 1 − k feeds the visibility calculations across three lights. Additional live consumers of the fourth power prevent this reuse. A new definition of k or a control-flow boundary ends the search for common factors.

The [late surface schedule](../src/compiler/surface.h) applies to a split projection with a resident normal, two short returns and compatible register lifetimes. It computes the signed normal before the third sample. That sample uses the last UV coordinates in PA0 and writes r8–r11 on DRC1. Roughness occupies r19, its cube occupies PA0.x and the fourth power minus one uses a fused multiply-add. This grouping can change rounding. The base color moves to r4–r6 and the reflectance vector to r26–r28. This pass initially keeps the shared view factor in r20.x. The two saved instructions pay for the split remap and pack. A different visibility input or a later use of the spilled normal keeps the earlier schedule.

The [vector scheduler](../src/compiler/vector.h) packs adjacent XY lanes when neither depends on a new result, selects direct PA texture coordinates and VTST sources, and lowers three-term dot products. Two consecutive dots sharing a normal can issue a VDP alongside a VMOV of the second uniform vector. The compiler also redirects single-use arithmetic results to their final destinations, batches up to three independent reciprocals and reuses an internal XYZ register across short sequences with scheduling protection. A write to any source component or an incoming branch prevents reuse. Branch offsets are patched after scheduling.

For a terminal chain of uniform greater-than tests assigning RGB, the compiler can emit VTSTMSK in secondary code and consume the masks through VMOVC in the primary stream. The accumulator stays in i0. The mask and candidate can exchange i1 and i2 for replicated scalar candidates. This requires sufficient secondary space, independent RGB sources and no outside jump into the chain. Other cases keep the original branches.

The [lighting pass](../src/compiler/lighting.h) recognizes a key highlight and two fill highlights with a shared distribution, masking term and base reflectance. It checks the scheduled operations and their register dependencies before reordering the block. PA0.x keeps the view factor while r20.x holds 1 − k. Both fill half-angle squares occupy r46.xy. The diffuse sum uses i1 and both Fresnel calculations reuse 1 − F0. After sampling the environment, the fill denominators run together in XY. Their reciprocals overlap a vector multiply and a scalar multiply. The final accumulation adds the environment, diffuse term and key highlight to the ambient and fill contributions in that order. These changes can affect rounding. An unsupported Fresnel expression or different visibility input falls back to the earlier schedule.

For a full-file comparison, use `gxp_compile_cg_named` or `--sdk-header` with exactly the same input path spelling and source bytes as the SDK. Repeat the example with `glass_f.cg` and fresh output names. Changing a path prefix, separator or line ending changes the source identifier. Ordinary compilation keeps the header independent of the source path. See the [identifier layout](GXP_FORMAT.md#named-gxp-15-output).

With SDK 3.5.0 build 13276 and `-profile sce_fp_psp2 -O3`, both 03.10 Cg fragments matched the complete reference files on Windows and Linux. The [embedded tests](../tests/embedded.py) recreate the input names and line endings and check both files against digests without requiring the SDK.

| Fragment | Primary | Secondary | Temporary words | GXP bytes |
| --- | ---: | ---: | ---: | ---: |
| GGX | 162 | 44 | 49 | 2,172 |
| Glass before 03.10 | 101 | 0 | 26 | 1,244 |
| Glass in 03.10 | 61 | 3 | 12 | 964 |

The [refraction pass](../src/compiler/refraction.h) checks the two ray projections, clamps, texture reads, Fresnel blend and output packing before replacing the scalar schedule. Two uniform products move to the secondary program. The primary program uses five dual-issue pairs and waits once for both samples. The compiler counts repeated Fresnel factors, reuses the square from the dual-issue pair and routes the final product to the blend. A mixed factor falls back to scalar compilation. Prism 03.20 tests cover powers two through six and a separate blue transmission coefficient. Each variant matched the complete SDK file for named Cg input. The same Cg and GLSL variants produce identical path-independent output. Shared RGB coefficients that change literal packing can still trigger fallback. Other shader layouts may produce different binaries.

The [Prism capture check](../tools/check_prism.py) includes frozen-frame comparisons. All 15 views matched the SDK pair pixel for pixel in Vita3K OpenGL, including the glass close-up. Hardware rendering and GPU time for this version remain unverified.

The [indexed fragment pair](../tests/extended/) checks the high bit of a wrapping 32-bit product along with signed arithmetic, array stores, loop updates and dependent sampling. The [Prism example](../examples/vita/prism/) uses a 21-element float4 uniform array and dependent texture reads for GGX shading. The embedded compiler replicates zero and one across both XY swizzle selectors for scalar VMUL writes so a Y-only destination also reads the correct constant in Vita3K OpenGL.

The [fragment compactor](../src/compiler/compact.h) forwards copies within basic blocks, threads unconditional branch chains, eliminates unused scalar writes and assigns noninterfering temporaries to common storage. Texture samples retain aligned four-word destinations. It runs on the supported F32 dependent-sampling subset. Unknown operations, integer conversion sequences, back edges or a larger resulting register footprint keep the original allocation.

## SDK-compatible Cg compiler

`gxp_compile_cg_sdk` is a second C99 compiler in [`src/cg`](../src/cg/). It handles Cg in general instead of a fixed set of shader forms, and it aims at the exact files of `psp2cgc` 3.5.0 at `-O3`. The rules come from comparing SDK output for small generated sources.

```c
static unsigned char memory[4u << 20], output[65536];
const char *message;
size_t size, at;
GxpResult result = gxp_compile_cg_sdk(GXP_STAGE_FRAGMENT, source, length, "color.cg",
                                      memory, sizeof memory, output, sizeof output,
                                      &size, &at, &message);
```

All intermediate data lies in the memory of the caller, so the core still makes no heap allocation. Small shaders take below 1 MiB. `GXP_INSUFFICIENT_MEMORY` asks for more. For rejected sources, `message` explains the reason and `at` is the byte offset, or `SIZE_MAX` when no single place is to blame.

| Area | Supported | Rejected |
| --- | --- | --- |
| Language | Preprocessor, functions with `out` parameters, structs, arrays, `float`, `half`, `int` and `bool`, library functions, uniform buffers with `BUFFER[n]` | Uniform structs, other computed indices than those of an attribute into a `float` array of a buffer in vertex programs, integer results in colors |
| Control flow | Loops with constant counts, selections, `if` and `else` around arithmetic and lookups, `&&` and `\|\|` in conditions, conditions on `bool` and `int` uniforms, early `return`, `discard`, `clip` | Loops on uniforms, some forms of an `if` inside of another one, two conditions that need a predicate at the same time |
| Lookups | `tex2D` and `texCUBE` with interpolated coordinates, `tex2D`, `tex2Dproj`, `tex2Dlod` and `tex2Dbias` with computed coordinates in fragment programs, shadow compares such as `tex2D<float>(map, float3)`, `tex2Dlod` and `tex2D` in vertex programs. Behind a varying condition only plain `tex2D` | `tex2D` with explicit gradients |
| Interface | `POSITION`, `COLOR`, `TEXCOORD`, `PSIZE` and `WPOS`, `__nativecolor` with `half4` colors and `FRAGCOLOR`, attributes with `__regformat`. `__msaa` is accepted | `DEPTH` outputs, other formats of native colors |

A rejected source returns an error and never a partly written file. The CLI combines the compilers:

- With `--sdk-header`, `gxp_compile_cg_sdk` runs first. The embedded compiler above handles what it rejects.
- Without the option, open-shacccg runs first, then the embedded compiler, then `gxp_compile_cg_sdk`.

These rules of the SDK can surprise. The compiler follows them.

- A global `const` without `static` is a uniform. Its value in the source is ignored.
- Library functions take their type from the first argument that decides it. `max(0.0, color)` returns one value and not a vector.
- An untyped literal takes the precision of the other operand.

A variable that is read before it is written holds zero. The SDK reads whatever the register contains.

The stages follow the file names: `lexer.c` and `parser.c` read the source, `lower.c` and `intrinsics.c` build one graph of single lanes, `rewrite.c` applies the fast-math rewrites, `select.c` and `encode.c` choose instructions and their order, `assign.c` assigns registers and `container.c` writes the file.

### Selections and branches

The SDK has three ways to choose between values, and the compiler picks them by the same rules:

- `VMOVC` selects between two values that are both there.
- When one value takes a single operation, that operation runs over the other value with a predicate. `if (x > s) g += u*k` is one predicated multiply-add, even if `u*k` could be computed once in the secondary program.
- A value that takes two operations or more is computed behind a branch. Values that both sides read come before it, and values that only one side needs move into it.

`a && b` becomes two tests, the second one with the predicate of the first. `a || b` uses the inverted predicate. A test comes first when that frees the varying it reads. If a later operation loads the same variable into an internal register, the test reads that copy.

Two tests cannot express every condition. When `&&` and `||` are mixed, when a group is negated, or when a plain `bool` uniform is a part, every comparison writes a word with 1 or 0 through its predicate. `AND` and `OR` join these words, and the last word is compared with zero. The words come in the order of the source. Parts of one operator are joined from the simplest to the most nested one. If a part made of uniforms would come before one that reads a varying, the varying parts are joined last.

A statement that moves lanes under a condition depends on the first lane:

- `if (x > s) c.w = d.w` leaves the first lane alone. A predicated copy writes the lane into the registers of `c`.
- `if (x > s) c.rgb = d.rgb` replaces it. The new color is put together over `d`, with a predicated copy of the old alpha, and then one of both colors is selected. A `float3` uniform is copied to registers of its own first.
- `if (x > s) c.rgb = s` gives several lanes one value. That takes a branch.

Behind a selection, an operation on some lanes such as `c.a *= s` changes only these lanes in the register of the selected value.

The results of a statement and of the one around it share their registers:

- `if (x > s) { if (r > 0) c *= d; }` changes `c` where it is. The branch leads around the inner test and its predicated operation.
- When the block still reads the variable, or when the inner statement starts from another variable, the result gets other registers. The other side of the outer statement then copies its value there.
- In `if (a) c *= d; else if (b) c *= u;` the first product is computed in front of the branch, in registers of its own, and its side only copies it.
- A branch that leads to another branch goes to the target of that one.

Vectors are put together where their first lanes are:

- In `c.w = dot(c.xyz, l);` the dot product is written into the register that has the other lanes, when an operation has computed them. The third lane of a normal map takes the same way.
- `uv + float2(a * b, 0)` is `float2(a, 0) * float2(b, 0) + uv`. The secondary program puts the uniform beside its constant. In `float2(0, a * b)` the constant is copied and the product computed beside it.
- A dot product of two vectors with constants copies the second one.

Values that several operations read are computed before the final operation. The one that needs more registers comes first, then the one with the longer way to the end of the program. A product and a multiply-add come in the order in which the final operation needs them. A lookup with a computed coordinate follows the same order, except that a value which reads a uniform together with other operations comes behind it. A normal in half precision that several operations read is unpacked in front of it. A product such as `texture * tint`, of which only the alpha stays in the color, is not computed ahead when the last operation reads it.

The program reads its textures in the order in which it evaluates their texels. A texel of floats that an operation reads where it lies counts at the place of that operand.

When a color and its alpha are both products, they become one operation on four lanes before uniforms are collected: `c.rgb *= light * d; c.a *= alpha` is `c * float4(light * d, alpha)` for a computed `c`.

Behind a discard:

- A lane of a computed lookup is copied to an internal register for the test, one of a lookup on a varying to a unified register.
- The alpha of the color is converted right behind the test when another operation or lookup follows. It takes the register that the other values leave.
- The counters of lookups start again from zero.
- A product such as `texture * tint` of which the test reads the alpha is computed as a whole in front of the test. No later sum takes it in, and no later uniform is multiplied into it.
- Its alpha is computed in the register that it has in the color, and the last operation on the other lanes writes them around it, in unified registers. When an operation needs these lanes in an internal register, the whole product is loaded and the color stays internal.
- The alpha of a texel is a value of its own. It is copied into the vector of the color, while the other operations read the texel where it lies.
- A constant of three lanes, such as the weights of a grayscale, lies in the last three words of the first register pairs. An operation that reads two of its lanes takes it to the usual place.
- A lookup of halves, such as a light map, is an operand like others: the side that needs more registers is evaluated first. Lookups of floats still come before everything else.
- The first instruction writes unified registers when it can. Otherwise an empty instruction stands in front of it. A lookup does not move up to that place, and nothing moves up over it.
- In `c.rgb *= light; c.a *= alpha` the alpha of the color goes with the first factor of the product and the uniform with the second one. This alpha is copied behind the operation that writes the other lanes.
- A color to which a product of halves is added, as in `c.rgb += tex2D(glow, uv).rgb * 2`, is loaded whole, and the sum is written over its first lanes.

A color whose first three lanes are one number, such as a grayscale, keeps that number in the first lane of the register that holds the alpha. The last operation reads the lanes `xxxw`.

The copy of an alpha to an internal register is issued together with one of the five instructions before its place, when it stays in lane `w`. Beside a product or a reciprocal root it writes all lanes as long as the others are free. Beside another function it writes the last lane, and a product of three lanes is computed with four.

A vector that is kept over a lookup shares the unified registers with the new texel. The one that meets fewer other values while all of its lanes are needed gets the lower registers, and the texel when both meet the same number. Vectors of which only three lanes are still needed come before a texel of three lanes, in the order of the program. So does a color of which only the alpha is there.

Two clamps of single numbers, such as those of a light and a highlight, are one operation on two lanes when the second one needs at most four of the operations between them and at most three others are there. The numbers are still evaluated one by one, and everything that does not depend on the pair goes in front of it. When a program finds no registers this way, the compiler starts again and computes the clamps one by one.

When all internal registers are taken, a loaded varying gives its register back and is loaded again later. A color such as `texture * tint` keeps its register before that, because its alpha would need another copy. A single number, or a product that only one operation reads, moves to unified registers instead. A number that all of its readers can take from there gives way to any vector that would be computed in halves otherwise. When the color has to leave in the end anyway, the compiler starts again and lets it leave at once.

A normalized vector that is moved out this way is written to unified registers in two instructions, and the last one is never issued together with another instruction. Until other values need its register, no single number takes it. The lanes of a reciprocal, as in `color / (color + 1)`, count as a vector here: a single number gives way to them first, then a loaded variable that can be read where it lies.

The first reciprocal is issued together with a load, or with a product that reads only internal registers. All three lie in unified registers then. The last one is issued only with a load that fills the register of its operand.

When all three registers hold computed vectors, a color whose alpha is still needed stays and the vector that is needed longest leaves. A register is kept for that vector until the value for which it has left is there. When a number is in the way of the color, the number lies in unified registers and its readers load it. If no program results from this, the compiler starts again and treats the color like other vectors.

The length of a loaded varying always lies in an internal register. When all of them are taken, the copy of the varying gives way to it, and what is left to read the varying reads its input register.

Values that several operations share are evaluated in the order of the registers that they need. Among equals, those that read a uniform vector which others read as well come last, since this uniform is loaded for all of them. Then the value with the longest way to the end of the program comes first. In `dot(n, l)` beside `dot(n, normalize(l + normalize(v)))` a normalized `n` is therefore computed before the sum when `l` is a uniform, and behind it when `l` is a varying.

A number times a constant that is added to a vector, such as `highlight * 0.5 + glow`, stays a product of single numbers: the constant lies in the literal pool, and the sum needs a register for the number and one for the vector.

Some pairs need a vector in the last internal register. The length of a vector beside an operation that reads a uniform is one of them, as in rim light with a normalized light vector. When a pair cannot be encoded for this reason, the compiler starts again and puts the vector there.

Unified registers are given to the products and sums of pairs first, the last one in the program before the others, and to the lengths that are issued with a reciprocal root. A product beside a dot product comes behind them, and a sum beside one among the values that are not part of a pair.

A number that only multiplies the other lanes of a color lies in the first lane of the register that holds the alpha, unless the color is multiplied again after that.

In `float4(a * b + c, w)` the sum is computed in unified registers when it reads three variables where they lie, and in an internal one otherwise. A variable that it reads twice counts once. One that the last lane reads as well does not count, because both take it from the same copy. In `c - a * b` the first factor always counts: it has the sign, which an operation applies only to an operand in unified registers. The alpha of a uniform is copied behind such a sum as an integer.

The order of the factors depends on the addend. A texel beside a varying is the first factor of the first two lanes and the second one of the third lane when something negative, a literal or a single number is added. Beside a product of uniforms the vector comes before the number that scales it. In `color * f * v` with an alpha that stays in its register, `v` is the first factor.

In `c.rgb *= light; c.a *= alpha` both products are one operation on four lanes. One factor is the color with the uniform alpha, the other one the light with the alpha of the color. The color is put together first, except when the last operation of the light needs a register for every operand. When both copies of the color are at most four operations apart, it is loaded once and the other factor takes its lanes from there. A light such as `ambient + color * d` needs three registers, so the first factor waits in unified registers and is loaded again for the product. When a discard has read the alpha, the color stays whole instead, see above.

The length of a vector takes the register of a number that is read again later than the vector. Two clamped numbers that are kept over a dependent lookup have their registers before the texel. The constants of both are numbered as if the first number had been finished before the second one was clamped.

A light map in `color *= tex2D(lightmap, uv).rgb * 2` is scaled as a half:

- The product with the color works on halves too when the color is computed. It adds a constant as floats.
- It becomes one of floats when the next instructions contain a load that can be issued with it, also when it is part of a sum, or when a function of one number in front of it can move down to it.
- When the alpha of the color already lies in unified registers, the product is one of floats as well and the color is put together there.
- A color that gets its alpha from the texture on its own reads this texture first, even when the light map is scaled before that.
- It waits for the lookup of the color when this one has a computed coordinate. So do other operations on halves below one on floats.
- A product of uniforms that the light map takes in is computed in an internal register of the secondary program and doubled there as a half.

A product of halves that is added to floats can be written to an internal register only:

- A color that keeps its alpha is one sum of four lanes. Both factors get a zero in the last lane, a literal such as 2 in the secondary program.
- Beside another last lane, as in `float4(tex2D(s, uv).rgb * 2 + n, x)`, the sum has three lanes and the color is put together in its register.
- In `c = texture * color; c.rgb += tex2D(glow, uv).rgb * 2` the product of floats joins the sum instead. The one of halves is computed first, and the alpha on its own.

Values in half precision lie in unified registers, unless their operation is issued together with a load. A load moves up by five instructions at most, so `normalize(tex2D(n, uv).xyz * 2 - 1)` lies in an internal register or not depending on the number of operations up to the next use of a loaded variable. The compiler notes such operations when it pairs instructions and starts again with them as floats. The same holds for the dot product with such a vector, for the reciprocal of its length beside a product of the color, and for the product with that reciprocal beside the one of the next vector. When the internal registers are not enough for that, the values stay halves.

A normal from a texture also stays a half when its dot product reads the light from a register that another sum has loaded it into, as in `dot(n, l)` beside `normalize(l + normalize(v))`. It is computed first then. Such a vector gives its internal register away before a loaded varying does. The result of a dot product of halves lies in an internal register when an operation on floats reads it.

The sign of a product or a reciprocal goes into its first operand when only the color or one operation reads it. A vector of reciprocals has one sign in each of them. When another operation reads the value without the sign, and for other functions, the reader has the sign. A constant behind such lanes keeps its value.

Literals of nested sums become one constant, except when the inner sum contains a product that is distributed, such as `(x - 0.5) * contrast + 0.5`, and something else reads it.

Two clamps with the same bound, such as `max(a, 0)` and `max(b, 0)`, become one operation on two lanes when at most four other operations stand between them in the order of evaluation and at most three more need the first one. The pair stands where the second one did. A varying beside a computed number is copied into the first lane. The two numbers lie in unified registers, or in an internal one when a dot product of halves gives one of them, or when one dot product is issued together with a load.

When the three internal registers are not enough, a copy of a variable gives its register back and later operations read the variable. The copy of a varying gives way even to the length of a vector. A computed number is copied to a unified register. If that does not help, the vector that is needed longest lies in unified registers in the next attempt.

The compiler follows every path through the branches at the end. It refuses a program when an operation would read a register that another one has replaced, a value that is computed later, or a predicate that belongs to another condition. When predicated operations are the reason, it first compiles the program once more without them.

A lookup that the source makes only for one value stays behind the branch:

- With a uniform condition all pixels of a quad take the same way, and the program reads the texture as usual.
- With a varying condition the hardware cannot derive the level from neighbouring pixels. The program computes `ddy` and `ddx` of the coordinate and reads the texture with these gradients. As in SDK files, the branch around such a block is written twice, the first one leading to the second, and [bit 52 or 55](USSE.md#derivatives-behind-a-branch) is set in the word before each derivative.
- A coordinate made of varyings and constants alone is computed once in front of the branch. One that reads a uniform is computed in every block that needs it.

When several statements change one value, a later one works in the registers of the earlier block. It works on a copy when something behind it still reads the variable that was there, or when an operation loads the result.

Statements without a branch work in the registers of the variable when that takes no more instructions than a copy in an internal register: a statement on one lane counts one and on a vector two, a copy counts one and then one for every statement. In front of a block they always work in the registers that the block changes. A selection that a block changes is computed in an internal register and moved out.

`a > b` is also `-b + a > 0`. The SDK uses this form when it leaves an operand in the place that it had in the test before, unless there is a branch between them.

### Vertex programs

The outputs of a vertex program are evaluated in the order of their last assignments, and the members of a returned struct in the order of their declaration. An output whose halves come from one operation is evaluated before the position, one with separate parts in its turn. Plain copies of attributes come first and follow the output registers. An output that begins at an odd register is copied in the register pairs of the file: the first lane alone, then two lanes together. The last lane of one output and the first lane of the next one that share a pair are one copy, which stands where the later one would. A uniform number is copied with the register behind it. At an odd register that takes two copies, and the second one reads the first uniform register.

- A vector that a dot product reads beside a uniform or an attribute stays in an internal register. It is copied to its output behind the last operation that reads it there. A sum such as `eye - p.xyz` is written to its output at once when the other factor lies in an internal register, as in `reflect`. An operation that adds two lanes of it which do not begin with an even register reads a copy of them. A normalized view vector goes to its output at once as well when several operations read the normal beside it.
- In a dot product of two computed vectors, one of them lies in unified registers. A vector that goes to an output is written there at once and read from there, the one that is computed first if both do. Otherwise it is the rotated normal in `dot(mul(q, n), normalize(view))`. It stays in an internal register only when the dot product can be issued together with another operation. A sign, as in `reflect(-view, normal)`, belongs to the vector in unified registers, and a normalized vector that is only read with a sign is multiplied with it.
- `eye - p.xyz` in front of the position shares the loaded position with the matrix product when three registers are enough for everything between them. Otherwise `eye` is loaded and the position is read where it lies. Until another value needs it, the register counts as taken, so the values between them get the same registers in both cases. The rows of a rotated normal and the normal itself hold theirs in the same way.
- Three lanes that cannot be computed together go to an output that begins at an odd register in the order y, x, z. A copy to such an output that would be issued with another operation takes the first two lanes to a free register pair, from which they are copied one by one.
- Two lanes of such an output lie in different register pairs. The first source of a product or a sum can read them, and so can a product with a sum when its other operands are in internal registers. For any other operand they are copied to a free pair, which later operations read too.
- Two lanes of an operation for such an output may be issued beside a function. Their result goes to a free register pair and from there to the output lane by lane.
- A function such as `rsq` or `log` may be issued together with the first row of the position. That row moves behind the function when this fills a pair. Beside the square of another vector, a function reads its operand from a unified register unless the operand has a higher internal register than the vector. The squares of a length may be issued beside a sum of two or three lanes. A single lane of an output that is multiplied or added is never half of a pair.
- An addition or a product that changes some lanes of an attribute, such as `p.xyz += n * s`, works in the loaded attribute when nothing else reads it. Before `mul(p, m)` a product or a sum becomes one operation on all four lanes. An output that takes the changed lanes copies them from there.
- When a rotated or normalized normal and such a position are read several times, the position comes first. It waits for the normal when more operations follow the normal than the position, and at least four. A color whose alpha is a constant or comes from a uniform counts as one operation more. Something else that reads the uniform `s` as well also makes it wait, unless rows of the normal's matrix are read elsewhere.
- All readers of a partly changed position, such as a matrix product and `eye - p.xyz`, read one vector. For `mul(m, float4(p.xyz, 1))` this is a vector of three lanes, and the rows of the matrix take the one from the hardware. A product that changes only some lanes, such as `p.xy *= s`, is not part of a sum when others read it too. Three rows of a product are read from the vector of all four when something reads that one, for example `w.xyz` beside `mul(vp, w)`.
- A vector that is subtracted from a uniform or reflected is put together before the difference, and the sign belongs to the first factor. A view vector from matrix rows follows the rotated normal.
- One number in three lanes beside an alpha is computed once for each register pair. Beside the last lane of a variable, as in `k.rgb = d; k.a = c.a`, it is computed in the third lane and copied from there, except for a dot product. Beside a scaled alpha only the last operation fills the three lanes.
- A color and an alpha that both are products, or both are sums, are one operation on four lanes, also when only uniforms give the alpha. In `k.rgb = c.rgb * d; k.a = c.a * s` the variable stays whole and the number `d` goes with `s`. In `(c * d).rgb` the number goes with the last lane instead: it is computed in the first lane of a register group whose last lane is `c.a`, and read as `xx` and `xw`. A factor of the alpha that the program has read before goes to the other side. In `(c * u * d).rgb` the variables are multiplied first.
- `float4(u.rgb, s)` and products of uniform colors are put together in the secondary program. When a product of two uniform colors shares an operation with a scaled alpha, its factors change places. Beside the last lane of an attribute the color is copied to the registers of that attribute, beside a uniform the secondary program adds the last lane. The second half of such a color is copied behind everything else when attributes are copied too.
- A color beside the plain last lane of a uniform, as in `k.a = u.a`, waits for its turn when nothing else reads that uniform. In all other outputs a computed uniform vector needs a register like an attribute, which decides the order of the outputs.
- The secondary program computes its values in the order in which the outputs that read them are evaluated, each one in the lane that its reader needs. A value that is added to an attribute for the position comes before all others, in front of `mul(m, p)` only when nothing else reads it. The compiler knows that order after the first attempt and uses it in a second one.
- Lanes of an attribute that change their place are copied from the loaded attribute when there is one.
- `float4(a.xyz * b.xyz, c.w * d)` is one operation when its operands can be put side by side. Uniforms are put together in the secondary program for that.
- The product with a constant last lane, such as `float4(c.rgb * k, 1)`, is one operation on four lanes when the vector is a whole variable.
- A normalized normal that several operations read comes before a world position that is read more than once. When all internal registers are taken and no variable can be loaded again, the rows of a rotated normal are written to unified registers, or else those of the world position. A view vector reads them there and loads its uniform. A position that has changed in its first three lanes takes the last one behind the others, and a loaded number leaves for it.
- For fog behind `mul(p, m)` the uniform factor is copied to an internal register, or the lane of the position when the program has read the uniform before.
- Two numbers that are clamped to the same bound, such as the light of two lamps, become one operation on two lanes. The second one may need at most four of the operations between them, and at most three others may stand there. A clamped number that goes to an output, such as fog, stays an operation of its own beside one that is used again. Both read one register pair then, the output first. Their operands are computed one after the other, the first lane first. The compiler knows the order of all operations after the first attempt and joins the clamps in the second one.
- A color that changes in some lanes after all four were computed, as in `k = c * d; k.rgb += u.rgb * r`, is computed by parts: the first two lanes in a register pair, the last one in the output, the third one in an internal register. The last lane is an operation of its own in front of the others when it reads nothing but variables, or when the sum takes the product in.
- The cube of a rim light gets its internal register after all other numbers. Something that needs a joined clamp which several operations read is evaluated behind everything else.
- In `c * b * d` the attribute is multiplied with the first color, and the result with the second one. Uniform colors are only multiplied with each other when the order of the operations is known, so the product counts as one value in that order.
- A variable that several uniform operations read counts as a value of its own when the order of the outputs is found. Constant lanes beside a shared uniform count as one more.
- A plain vector or number that changes some lanes of a computed color, as in `k.rgb += u.rgb` or `k.a *= s`, gets a zero or a one in the other lanes, so that one operation changes all four.
- A color that is one clamped or scaled number has two equal halves. In `k = max(d, 0); k.rgb += u.rgb * r` the last two lanes are computed in the output, and the sum reads the number from there.
- Register pairs are given out before the registers of single lanes, the pair of a color that is computed by parts behind the others. Single numbers get their internal registers when all vectors have theirs.
- The shared parts of `sin` and `cos` are computed in front of the position, even when the program assigns their output behind it. The argument and both results take an internal register that none of their operands leaves, and the square of the argument stays outside. The argument reads the attribute where it lies. A normal comes before the position, unless the same matrix rotates both. The dot product that joins the parts follows the order of the outputs. The copy of one part may be issued together with the first row of the matrix product.
- When the internal registers are not enough, a loaded attribute gives its register back if only a copy of its last lane still needs it. The copy reads the attribute instead. A variable that can be loaded again gives way before a computed vector does, unless the operation itself reads it. The rows of a rotated normal can be written to unified registers at no cost and leave when nothing is needed later than they are. If that is not enough, the vector that is needed longest is computed in the registers of attributes that nothing reads any more. If nothing helps, further attempts compute the last lanes of outputs on their own, and then write vectors to their outputs at once.

A sample of 1,000 random vertex programs, which were not used to find these rules, contains 925 that match complete SDK files. The compiler refuses none of them. In another sample of 1,000 lit programs, whose alphas and light colors also come from uniforms, 849 match. The others have another order of instructions or other registers and were evaluated against the source.

### Effects and simple materials

These rules come from everyday fragment programs that change a texel in a few statements, such as tints, fades, fog, vignettes and waves.

- A single number that only scales the first three lanes of a color, such as `1 - z * k`, comes behind the color when both need the same number of registers. A plain product or sum comes in front of it. Selections such as `step` wait for the color as well. In a sine, the two halves of its series come first, then the color, then the steps that join them.
- A copy beside an operation on four lanes fills its whole register. A zero that several clamps share gets its register together with the numbers that it clamps. When no internal register is left, clamps of one lane read the constant itself and the last clamp loads it. Behind a discard or a branch a clamp of a color that is not computed there names its constants.
- When the internal registers are not enough, the variable that was loaded last gives way, and its register counts as taken until the next one is loaded.
- A product of two texels of halves that is read again is not computed a second time as part of a sum. In an internal register it is a vector of floats for the operations and comparisons that read it.
- A component that is taken from a lookup itself, such as `tex2D(s, uv).r`, is a value of its own. It is the first factor of `lerp(a, b, t)`, while a component of a variable is the second one. In `1 - a * t` the component of a texel comes first.
- A uniform number that weighs both values of an interpolation, such as `lerp(c, u, 1 - k)`, is computed for all lanes in the secondary program. So is a constant that scales a color beside a computed alpha.
- `if (uv.x > k) c *= s` copies the color in front of the comparison when something else reads the compared variable in its first lane, for example the texture coordinate. Otherwise the comparison comes first.
- In a program with a branch on a varying, every lookup that needs derivatives waits for the other pixels of its quad, also in front of the branch.
- An `if` that changes a color which was computed before it does not move that computation behind a branch. When it assigns three lanes, both colors are there and a mask selects one of them. When it multiplies three lanes, the color is copied and the product is written over the copy under a predicate. A lane that the `if` keeps is read from the color, not from where the color got it. Only values that nothing but the body of the `if` reads are computed there.

Three samples of 1,000 random programs, which were not used to find these rules, contain 900 matching files with one statement, 592 with two and 358 with three. Of the others, 39 are rejected, and the rest were evaluated against the source.

### Vectors from several textures

These rules come from video conversion programs, which read luma and chroma from two or three textures, and from other programs that put a vector together from several lookups.

- A vector of floats that is constructed only from texels of halves is converted as a whole. When the lanes of the first two textures each lie in one 32-bit word, one word is copied next to the other, and a single instruction converts both. Otherwise every texture is converted straight into its lanes. The copy stands directly in front of the instruction that reads it, behind other loads.
- A conversion of three lanes leaves them where they are, and the operation that reads them selects them, such as `i0.xzw`. Two lanes may move.
- Neighbouring lanes of a vector that do the same with two textures, or with two lanes of one value, are computed together, as in `float3(y, u - 0.5, v - 0.5)`. The uniform is the first operand when the other lanes are in order. Different constants for two textures keep them apart.
- A number that is computed from one half texel and constants is a float in an internal register. Operations on single floats read it there.
- Two such values that several operations read are evaluated in the order of the source, and their textures are numbered in that order. A float texture comes first when the operations that read it are only needed by those that read the other one.
- Constants in the pool are ordered by the number of operations that read them. A joined operation counts as two.
- Dot products into successive lanes name the register of the first one only when their rows begin in even registers.
- A zero in a vector that is subtracted stays a positive zero, as in `c - float3(0, 0.5, 0.5)`. A unary minus gives a negative one.

Two samples of 300 random video conversion programs, which were not used to find these rules, contain 248 and 239 matching files. The compiler refuses none of them. The others were evaluated against the source.

### Blocks on halves

An `if` on a `half4` color follows other rules than one on a `float4`.

- The parts of `a < b || c < d` set the predicate one after the other. A comparison reads the lanes x and y of its first operand. For the other lanes the word is copied to the front of a register, or the secondary program copies a lane of the uniform.
- A statement that changes some lanes of a computed color does its last operation over these lanes under the predicate. Behind a texel it is a block of its own. Three computed lanes lie between two branches, and the other way writes the texel over itself.
- When the first lanes come from a uniform, as in `if (c.a < k) c.rgb = u.rgb`, the whole row is loaded first, then the lanes that stay, and the old color over it when the condition does not hold.
- `abs(x - a) < b || abs(x - c) < d` takes both absolute values in one instruction.
- A product of halves that is there for other operations is not computed again inside of a sum.

Blocks in this form are mostly right, but not the same as those of the SDK yet.

### Colors in the form of the target

A function with `__nativecolor` writes `out __regformat half4` to the output registers, and `__regformat half4 x : FRAGCOLOR` reads there what was in the target before. The header says so in the word at 0x14.

- The color is computed in the output register when nothing else lies there. When an operation still reads the old color after the first lane of the new one has been written, the color is computed in other registers and copied at the end.
- Lookups do not write output registers.

### Uniform buffers

`uniform float4 a : BUFFER[1]` lies in memory. The secondary program loads it in front of the first operation that reads it, and the main program reads it like any uniform. The address of each buffer is a word in front of the samplers, behind the word of a discard. Uniforms have the same alignment as in the default block. The SDK joins loads of neighbouring uniforms, which this compiler does not do yet.

A vertex program can read `bones[index.x]` from a `float3x4`, `float4x4` or `float4` array in a buffer. The index is a lane of a `short4` attribute with `__regformat`, or of a `float4` attribute that is converted to `int4`. The main program computes the address and loads a whole element to temporary registers before anything else.

### Halves and raw attributes in vertex programs

Vertex programs compute `half` as `float`. The secondary program converts uniforms of halves. An attribute with `__regformat` keeps the form it has in memory: two halves or shorts or four bytes in a register. The program unpacks it. When the only use of an integer attribute is a product with a constant, as in `uv / 1024.0`, it is unpacked as a part of the largest integer, and the constant makes up for that. `color / 255.0` needs no product at all.

### Shadow maps

A third coordinate compares the four texels around a place with it, and a dot product applies the weights that the lookup writes behind them. The result is a `float`. `tex2Dproj<float>(map, float4)` divides all coordinates first.

### Recorded expressions

The `expressions` test compiles 26,507 expressions with recorded digests of SDK files. It needs no SDK. It also evaluates each file, its decompiled Cg and the output of the ordinary mode against the source. `python tools/compare_expressions.py gxputils psp2cgc` repeats the comparison with the SDK. Add `--add FILE` to record the matching expressions of a text file with one expression per line.

The `sources` test does the same for 966 whole shaders with other interfaces: halves, native colors, buffers, raw attributes and shadow maps. `python tools/compare_sources.py gxputils psp2cgc` compares them with the SDK and also takes `--add FILE`.

This is not a coverage figure, because only matching expressions are recorded. In random programs of two or three operations on varyings, uniforms and texels, about 97 of 100 files are identical. With a discard in front of the color it is about 84. With an `if` that changes a color it is about 58, and with selections between vectors about half. With a lookup inside of the `if` it is about 85 for uniform conditions and 74 for varying ones. When two or three such statements follow each other it is only about 18, and with statements inside of others about 21. In different random materials with light, fog and several lookups it is about 69, and more than 99 compile. The others compile to correct code with a different schedule or are rejected.

## Embedded GLSL

`gxp_compile_glsl` uses the same signature and buffer contract as `gxp_compile_cg`. The GLSL 450 frontend and Cg frontend share expression lowering, branches, loop updates, register allocation and GXP writing. The GLSL path checks that every output is assigned before a return and on every path reaching the end of `main`. The [public shaders](../tests/shaders/) show the supported syntax.

- Supply a single `void main()` with explicit layouts. Location 0 carries the vec2, vec3 or vec4 position attribute, location 1 the optional UV attribute. Write `gl_Position` and optionally a vec4 color at location 0 or pass through UV at location 2.
- Fragment shaders write a vec4 at location 0. Use `texture(sampler, uv)` with a sampler2D at binding 0 and UV at location 2. A computed vec2 such as `uv * 0.5 + vec2(0.25, -1e-2)` also works. If any coordinate is computed, all samples in the program use the dependent path.
- Declare vec4 uniforms and fixed-size vec4 arrays in one block, with or without an instance name, at binding 16 for vertices or 17 for fragments. A fragment block can use binding 0 when there is no sampler. Use `row_major` for mat4. The parser accepts explicit set 0 and `std140`. Use `matrix * vector`, `vector * matrix` or nested products with parentheses.
- The same expression and storage limits as embedded Cg apply. The compiler accepts a limited grammar and does not perform full GLSL validation.

Both frontends share the optimized USSE emitter and GXP writer. The desktop CLI uses glslang and open-shacccg for broader language coverage.

[Embedded comparison tests](../tests/embedded.py) compare complete binaries for seven Cg variants and both GLSL cube stages. [Corpus tests](../tests/corpus.py) validate all 20 embedded Cg outputs and export Cg, GLSL and SPIR-V. The [pair regression](../tests/shader_pairs.py) compares the entire GXP and both instruction streams for each Cg/GLSL pair. The Vita3K capture checks both runtime languages against packaged cube shaders.

## Build

Install Git, CMake 3.24 or newer, Python 3 and a C++20 toolchain. Use Visual Studio x64 on Windows or a native compiler on Linux or macOS. Windows and Linux in WSL were tested locally.

```sh
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop
```

The first configure runs the [dependency bootstrap](../cmake/BuildShaderDeps.cmake) automatically. It requires network access. To set the initial parallel job count or rebuild after a pin change, run `cmake -Djobs=4 -P cmake/BuildShaderDeps.cmake` before configuring. The previous `compiler` preset remains available for existing build directories and cached SDK paths. Both presets build the same CLI.

Checkouts reside in `build/upstream` and can be shared between Windows and WSL. Each host has its own `build/compiler-<host>/install` directory. The script stops at an existing checkout with a different revision. Move that checkout aside before retrying. No system install or network access is required for subsequent gxputils builds. The script adds a null check to the pinned glslang HLSL parser, which otherwise crashes on `u++` for a uniform inside a call. Use the RelWithDebInfo configuration to debug the CLI on Windows, as the dependencies are only built in Release.

| Host and generator | Executable |
| --- | --- |
| Windows, Visual Studio | `build/Windows/Release/gxputils.exe` |
| Windows, Ninja | `build/Windows/gxputils.exe` |
| Linux, Ninja or Make | `build/Linux/gxputils` |

## GLSL and SPIR-V

The desktop exporter feeds fully reconstructed Cg into the bundled frontend, optimizes its intermediate SPIR-V and uses SPIRV-Cross to emit Vulkan GLSL 450. It maps the position output to `gl_Position` and assigns matching locations across stages. glslang compiles that source again so the binary export has the same interface as the printed GLSL. SPIRV-Tools validates the final module against Vulkan 1.0 before either format is written. Unresolved instructions, missing outputs and unsupported interfaces stop export.

Use a single `main` entry point with explicit locations and descriptor bindings. The [cube shaders](../examples/vita/cube/) illustrate the supported interface.

- Varying locations 0 and 1 carry COLOR0 and COLOR1. Locations 2 through 11 carry TEXCOORD0 through TEXCOORD9. Fragment output uses location 0.
- The extended vertex path binds attributes in location order. It treats location 0 as position, subsequent two-component attributes as texture coordinates, a three-component attribute at location 2 as normal and remaining locations 1 and 2 as colors. Review reflection with `bindings` when adapting other layouts.
- Export uses set 0, bindings 16 and 17 for the vertex and fragment uniform blocks respectively. Texture units occupy bindings 0 through 15. GXM packs uniforms separately. Use reflected parameter indices instead of copying a Vulkan block into a GXM buffer.
- The cube uploads four matrix rows. Its handwritten GLSL uses a row-major matrix times a column vector. The exported GLSL uses a row vector times a column-major transpose, preserving the dot products.
- Inputs must fit the GXP compiler's supported operations and resource profiles. A valid Vulkan module can still fail GXP compilation. Exact original source names, half precision behavior and general control flow remain outside the guarantee.

`shader_roundtrip` compares the six public shaders through all three formats and also builds the handwritten GLSL pairs. It checks reflected parameters, descriptors and raw instructions. GLSL exports of four private inputs were also checked locally. On reimport, the clear vertex acquired a position semantic and the lighting vertex had flattened attribute names and a different schedule. Their rendering equivalence is unverified.

## Try a round trip

CTest creates public vertex and fragment fixtures. From the root in a Linux shell, run the following with a new output path.

```sh
dir=build/Linux
"$dir/gxputils" decompile "$dir/values.gxp" --target cg > "$dir/color.cg"
"$dir/gxputils" compile "$dir/color.cg" --stage fragment -o "$dir/color.gxp"
"$dir/gxputils" info "$dir/color.gxp"
```

A successful run reports a fragment shader with the `testTint` uniform. The `compile_cg` test also checks vertex passthrough, invalid source rejection and existing-file protection.

To check your own paired files use Python 3. Each input GXP needs a sibling with the same basename and a `.cg` extension.

```sh
python3 tools/check_cg.py build/Linux/gxputils path/to/a.gxp path/to/b.gxp
```

The script reads the stage, decompiles each binary and compiles both the supplied and reconstructed sources in a temporary directory beside the executable. It prints byte counts, SHA-256 prefixes, instruction and binding comparisons with the supplied binary, and equality of the two recompiled files. Instruction comparison ignores file offsets. Binding comparison includes names and register references. The script returns nonzero if a conversion or structural check fails. Differences alone are informational. It does not execute shaders or compare pixels.

## Optional SDK comparison

If you have a local `psp2cgc.exe`, set `PSP2CGC` in your PowerShell environment to its full path. To include the public shader comparison in CTest, run

```powershell
cmake --preset desktop "-DGXP_PSP2CGC=$env:PSP2CGC"
cmake --build --preset desktop
ctest --preset desktop -R psp2cgc -V
```

The setting is cached locally. Clear it with `cmake --preset desktop -UGXP_PSP2CGC`. The SDK compiler is optional and stays outside the repository. The tests use the Vita vertex or fragment profile at optimization level 3.

- `compare_psp2cgc` checks reflected parameters, binding locations, fragment descriptors and raw backend instruction streams for all six public shaders across compilers. It also decompiles each SDK binary, recompiles it with the SDK and requires identical primary and secondary instruction bytes.
- CTest does not use private shaders. Check a local Cg/GXP pair with `tools/check_cg.py` as shown above. It compares the SDK and gxputils builds of **both** the original and reconstructed Cg with the supplied GXP instruction streams, which also detects another compiler revision or optimization level.

The strict comparison uses the declared count and field-relative offset of each stream. It reports the first differing zero-based instruction or a length mismatch. Header identifiers, padding and physical offsets are excluded. The separate gxputils compiler can emit different machine code.

For other sources or original/decompiled pairs, use the following PowerShell commands with your own paths.

```powershell
$cli = "build/Windows/Release/gxputils.exe"
python tools/compare_cg.py $cli --psp2cgc $env:PSP2CGC --vertex path/to/vertex.cg --fragment path/to/fragment.cg
python tools/check_cg.py $cli --psp2cgc $env:PSP2CGC --require-sdk-streams path/to/program.gxp
```

With no source arguments, `compare_cg.py` uses the triangle, textured cube, sprite vertex and texture compositing fragment shaders. The SDK-free `shader_roundtrip` test covers these six sources. Add `--require-layout` to fail on interface differences or `--require-sdk-streams` for the SDK round trip. Add `--require-backend-streams` to compare gxputils output with psp2cgc in `compare_cg.py`, the supplied GXP in `check_cg.py`, or libshacccg in `check_shacccg.py`. Both pair checkers test the original and reconstructed sources. The scripts use temporary SDK outputs. Register allocations can differ for equivalent shaders. See the [emulator results](../examples/vita/triangle/README.md#emulator-results) for a separate rendering comparison.

## Runtime compiler comparison

The [compiler-only Vita example](../examples/vita/compiler/) runs an installed libshacccg in Vita3K. Its optional `compare_shacccg` test compares original and reconstructed Cg with both the runtime compiler and gxputils, and optionally with psp2cgc. It never submits the shaders to GXM. The compiler module, local SDK and generated outputs are excluded from the repository.

## Limits and diagnostics

The compiler uses the upstream command-line defaults for optimization level 3, fast math and fast integers. It accepts text with a `main` entry point. The stage must be given explicitly. Use the stage matching the original program. Inputs must be trusted because the experimental native compiler runs in the CLI process.

| Diagnostic | Interpretation at the pinned revision |
| --- | --- |
| `0x10xx` | Frontend input, Cg/HLSL parse, link or SPIR-V generation problem |
| `0x2102` | SPIRV-Tools validation or optimization failure |
| `0x2103` | SPIRV-Cross validation failure |
| `0x2210` / `0x2220` | Unsupported vertex / fragment lowering |

## Extended lowering

The desktop preset builds the [editable desktop core](../third_party/open-shacccg/) directly. The frontend preserves explicit `TEXUNIT` numbers and turns same-row matrix swizzles such as `m._23_21_24` into a row lookup and a vector swizzle. This keeps integer selectors out of floating-point SPIR-V constructors. SPIRV-Tools validation stays enabled.

The [Vita triangle](../examples/vita/triangle/) exercises a second color varying. The upstream location-based profile can encode fragment `COLOR1` as `TEXCOORD1`. The adapter sends that case to semantic-aware lowering. The host test checks both stage interfaces and evaluates the triangle and background colors.

The bundled backend compiles all [20 public Cg and GLSL pairs](../tests/shaders/). The multi-block path handles ordered scalar F32 less-than and greater-than tests, structured selections and loops with a shared output block. When each predecessor writes the output separately, the backend joins those writes at the final block. Incoming edges copy scalar and vector phi values through scratch words before overwriting destinations. The path reserves distinct temporaries for computed lanes and rejects allocations beyond 120 words. Uniform-only fragments need no varying iterator. The corpus checks GXP structure and Cg, GLSL and SPIR-V export with both the bundled compiler and the optional SDK. See [binary comparison results](../tests/shaders/README.md#binary-comparison) for compiler differences. Rendering across the entire corpus remains unverified.

The vendored open-shacccg exposes `vsc_compile` for Cg and `vsc_compile_glsl` for GLSL. For supported source containing subscripts, matrix selectors, integer locals or casts, integer division or dependent texture reads, both can use the same C99 lowering as Vita. Desktop GLSL still passes through glslang and SPIR-V validation. Other shaders keep the existing desktop pipeline. Raw SPIR-V input goes through `vsc_compile_spirv`. The [binary module path](../src/compiler/translate.cpp) validates Vulkan 1.0 modules, checks the requested stage and single main entry point and uses SPIRV-Cross to reconstruct Vulkan GLSL. This allows the same C99 emitter to handle compatible dynamic vector reads and writes, matrix columns, uniform arrays, dependent sampling and integer expressions without the original source. The [binary tests](../tests/module.py) generate modules in memory and pass only the resulting .spv files to the CLI.

The shared path requires a representable source form and layout, including at most one tightly laid out vec4 or row-major mat4 uniform block at the stage's standard binding. It does not cover every semantically equivalent SPIR-V program. Unsupported forms continue through the existing desktop SPIR-V pipeline.

When the upstream SPIRV-Cross path cannot compile a shader, the extension handles a straight-line F32 subset. It tracks scalar lanes through composite construction, constant extraction, shuffles, transposes, matrix products, determinants, dot products, normalize, reflect and pow. It emits USSE through the upstream encoders and GXP 1.5 writer.

- Vertex outputs use `POSITION`, `COLOR0`, `COLOR1` and two- to four-component `TEXCOORD0` through `TEXCOORD9`.
- Fragment arithmetic can combine direct `tex2D` samples on float2 texture coordinates with interpolated colors and default uniforms. The extension uses one float4 color output packed to half precision.
- Computed sampling coordinates, dynamic indexing, arbitrary branches and swizzles across matrix rows are outside this SPIR-V lowering subset. Register pressure can also prevent compilation.

The vector path emits repeated VMOV for contiguous varying copies and uses VMUL swizzles for constant position lanes. A final four-lane multiply-add can load contiguous inputs or expand RGB with alpha one, then write packed color with VMAD2.F16. For a texture sample multiplied by a uniform gain plus a uniform bias, the vector path loads both uniforms before the sample and routes the three internal registers to VMAD2 in expression order. The scalar path can fuse single-use products into VMAD2.F32 when register banks permit. Fused operations can round differently from separate operations.

### Local comparison results

Both source forms were checked against psp2cgc 3.5 and libshacccg 3.0 in Vita3K. Counts are primary / secondary instructions.

| Case | gxputils | Reference | Instruction bytes |
| --- | --- | --- | --- |
| Public triangle vertex | 5 / 0 | 5 / 0 | Identical |
| Public triangle fragment | 6 / 0 | 6 / 0 | Identical |
| Public cube vertex and fragment | 5 / 0 and 5 / 0 | 5 / 0 and 5 / 0 | Identical |
| Public sprite vertex | 3 / 0 | 3 / 0 | Identical |
| Public texture composite fragment | 6 / 0 | 6 / 0 | Identical |
| Local clear vertex and fragment | 4 / 0 and 2 / 0 | 4 / 0 and 2 / 0 | Identical |
| Local textured fragment | 6 / 0 | 6 / 0 | Identical |
| Local lighting vertex | 74 / 53 | 74 / 53 | Identical |

For each of the ten shaders, the runtime compiler produced identical files from original and reconstructed Cg. Backend comparisons require matching instructions and layouts. File flags and padding can differ. The desktop SDK can differ in version and identifier fields. The lighting vertex shader uses 12 primary attribute words, 75 secondary attribute words and 16 temporary words. CTest checks backend streams for all public shaders with either configured reference.

### Vertex scheduling

The extended vertex path retains groups of matrix results until allocation. VPCK loads vector inputs into internal registers. Repeated VDP3 or VDP4 instructions use a four-word matrix stride. Computed values occupy aligned contiguous lanes until their final use. Terminal expressions can write straight to the output bank. If allocation fails the compiler retries scalar lowering.

For compatible vertex inputs, two independent normalizations share internal registers and reuse primary attributes after their last read. A terminal matrix projection can overlap two uniform loads with a reciprocal square root and a multiply. A separate power calculation can pair its exponent with a diffuse dot. The compiler checks the dependency graph and retains the existing scalar path when the required register lifetimes or input shapes do not fit. See the [dual-issue encoding notes](USSE.md#compiler-encoding-notes).

Uniform-only arithmetic runs in the secondary stream. A shared transpose uses eight VPCK instructions to prepare one 4x4 operand for primary matrix products. Under fast math the compiler drops zero-weight columns and expands 4x4 determinants along the last column to share cofactors with inverse translations. This can change rounding, signed zeros and results involving non-finite inputs.

The [inverse-lighting schedule](../src/compiler/lighting.hpp) handles a specific combination of non-dependent vertex transforms, inverse-view camera direction, diffuse and specular lighting. The compiler checks the expression graph, output widths and register layout before choosing it. Secondary code shares cofactors and stores three transposed columns in scratch registers. Primary code computes the eye vector first and gathers the last column after shading. A public test varies input and matrix order and checks that changing the camera subtraction bypasses this schedule. This coverage does not imply general instruction parity.

Run `ctest --preset desktop -R compiler_math` to evaluate decoded instructions on synthetic inputs. This checks lane selection, arithmetic and bindings using host math. It does not simulate GPU precision, interpolation, texture filtering or scheduling. All four local original/decompiled pairs compiled on Windows and WSL. The complex vertex pair produces identical gxputils files on each tested host. To repeat the check for a local pair, run `tools/check_cg.py` with `--require-pair-bytes` and `--require-backend-streams`. It compares files between compilations and instructions with the supplied reference and needs no SDK. Hardware rendering remains unverified.

## Pinned source and licensing

The [included compiler core](../third_party/open-shacccg/) records its upstream revision, license and local changes. The [bootstrap script](../cmake/BuildShaderDeps.cmake) pins the remaining dependencies. The desktop preset links static libraries. Preserve applicable copyright, license, attribution and notice files when distributing a desktop build, including the component-specific notices in the linked files.

| Project and contributors | Revision and license |
| --- | --- |
| open-shacccg contributors | [26da8eb, MIT](https://github.com/frangarcj/open-shacccg/blob/26da8ebc44717147d002c60d4a80cd6604aace7f/LICENSE) |
| Khronos glslang | [a57276b, BSD, MIT and additional component terms](https://github.com/KhronosGroup/glslang/blob/a57276bf558f5cf94d3a9854ebdf5a2236849a5a/LICENSE.txt) |
| Khronos SPIRV-Tools | [7f2d9ee, Apache 2.0](https://github.com/KhronosGroup/SPIRV-Tools/blob/7f2d9ee926f98fc77a3ed1e1e0f113b8c9c49458/LICENSE) |
| Khronos SPIRV-Headers | [01e0577, permissive license with per-file terms](https://github.com/KhronosGroup/SPIRV-Headers/blob/01e0577914a75a2569c846778c2f93aa8e6feddd/LICENSE) |
| Khronos SPIRV-Cross | [41c2648, Apache 2.0](https://github.com/KhronosGroup/SPIRV-Cross/blob/41c2648c7d1d45b9c97922af2f6ad75e26802c29/LICENSE) |

The SPIRV-Tools and Headers pins match glslang's known-good revisions. The SPIRV-Cross pin provides `Compiler::get_ir()` required by the adapter. The included core supplies the missing standard `<array>` include directly in the shader profiles source.
