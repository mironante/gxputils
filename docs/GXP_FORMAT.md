# GXP 1.4 and 1.5 reader notes

All offsets below are hexadecimal byte positions. The reader checks a 0x98-byte header for 1.4 and a 0x9c-byte header for 1.5. The extra word before the 1.5 interface is described in the [open-shacccg writer](https://github.com/frangarcj/open-shacccg/blob/26da8ebc44717147d002c60d4a80cd6604aace7f/src/gxp/gxp_writer.cpp#L179-L183). Both versions use the common little-endian fields below. Relative offsets start at the offset field itself. The declared length excludes trailing padding.

| Location | Interpretation |
| --- | --- |
| 00–05 | GXP followed by a zero byte, major 1, minor 4 or 5 |
| 08 | Declared length in bytes (u32) |
| 14 | Bit 0 selects fragment when set and vertex when clear. In SDK 3.5.0 files bit 6 marks a color in the form of its target, bit 13 one that instructions compute, and bit 7 a program that reads the target |
| 18 | Buffer access flags, two bits per buffer |
| 1c–23 | Texture unit access flags, four bits per unit |
| 24 / 28 | Parameter count and relative table offset |
| 2c | Field-relative varying metadata offset, zero if absent |
| 3c / 40 | Primary instruction count and relative start |
| 44 / 48 / 4c | Secondary instruction count, relative start and relative end |
| 70 / 74 | Literal count and relative table offset, eight bytes per record |
| 78 / 7c | Uniform buffer information count and table offset, eight bytes per record |
| 80 / 84 | Dependent sampler word count and table offset, four bytes per record |
| 88 / 8c | Texture buffer dependent sampler count and table offset, four bytes per record |
| 90 / 94 | Parameter container count and table offset, eight bytes per record |
| 98 | GXP 1.5 only, optional sampler query offset, 16 two-byte entries when present |

The auxiliary table sizes follow [Vita3K's GXM structures](https://github.com/Vita3K/Vita3K/blob/master/vita3k/gxm/include/gxm/types.h#L1245-L1314) and the [1.5 writer](../third_party/open-shacccg/src/gxp/gxp_writer.cpp). The reader rejects overlaps between instruction streams, known tables, varying fields and fragment descriptors with `GXP_OVERLAPPING_SECTIONS`. Names may share storage with each other. Their bytes, including the terminator, must stay outside those sections. Only the used varying header prefix is reserved (20 bytes for fragment and 28 for vertex).

Each USSE instruction occupies eight bytes. The reader exposes raw byte spans, including unaligned data. Parameter records occupy 16 bytes each.

| Record offset | Interpretation |
| --- | --- |
| 00 | Relative offset to a zero-terminated name after the table. The records of uniform buffers have an empty name |
| 04 | Category in low nibble, type in high nibble |
| 05 | Component count in low nibble, container in high nibble |
| 06 / 07 | Semantic and semantic index |
| 08 / 0c | Array size and resource index (u32) |

In the synthetic parser fixture, the relative offset at 0x28 is 0x88, so the first parameter begins at 0xb0. The name offset of 0x10 then points to 0xc0. The terminator must lie inside the declared length.

Comparisons with SDK 3.5.0 files of small shaders show the following fields. Hardware has not confirmed them.

- A uniform buffer record holds the buffer in the low half of its first word and the place of its address in the high half. The place counts from the start of container 19. The second word is `0xfffffffc`. Records are sorted by buffer, addresses by the declaration of the first uniform.
- Each used buffer also has a parameter record without a name behind its uniforms. Its type is 9, the array size is the length in bytes and the resource index is the buffer. A computed index sets bit 16 of the flags.
- The words at 9c and a0 mark the `pa` registers that a vertex program reads, a4 and a8 those of attributes that keep the form they have in memory. The record of such an attribute has the type and the number of its components, others count as four floats.
- The sampler query of a shadow map has the bits `0x3000`.

These notes describe the sample layout and the checks implemented in [program.c](../src/program.c). See [Vita3K GXM types](https://github.com/Vita3K/Vita3K/blob/master/vita3k/gxm/include/gxm/types.h) and [VitaSDK GXM enums](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h) for field definitions.

## JSON reflection

`gxputils info shader.gxp --json` writes one object with `version`, `stage`, `bytes`, `primary_instructions`, `secondary_instructions`, `parameter_count` and `bindings`. Bindings follow `gxp_visit_bindings` order. Each has a string kind and numeric fields for register and type codes. Literal bits are preserved. Names map individual bytes to Unicode code points U+0000 through U+00FF. Encode the decoded string as Latin-1 to recover the original bytes.

## Resource bindings

Call `gxp_visit_bindings(&program, visitor, context)` after successful parsing. The visitor receives a temporary `const GxpBinding *` and the context pointer. Copy the record if needed. Parameter names still borrow the original bytes. The reader checks table ranges against the declared program size before visiting any records. A truncated range returns `GXP_INVALID_BINDINGS` during parsing.

The mapping follows [Vita3K's parameter parser](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/gxp_parser.cpp#L96). Binding ranges use 32-bit words. `GXP_BANK_NONE` represents an unresolved or inapplicable base. A zero word count means the span is unknown.

- Vertex attributes start at the primary attribute register (`pa`) given by the resource index. The CLI uses [VitaSDK semantic names](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h#L1186).
- Uniforms use the container ID from the parameter. Container fields at offsets 0, 4 and 6 are the ID, first secondary attribute register (`sa`) and mapped word count, all little-endian u16. Add the uniform resource index to the base and limit the span to the mapped portion. Array elements align to words, with floating vectors aligned to pairs of words. C10 and aggregates have unresolved lengths. Uniform buffer parameters use their resource index as the container ID. Access bits 0 and 1 indicate register and memory access respectively.
- A sampler resource index identifies a texture unit. Access bits 0 and 1 indicate non-dependent and dependent reads. A dependent sampler record contains two u16 fields. The first encodes four layout words per unit. The second locates the word within container 19.
- [Literal records](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/gxp_parser.cpp#L321) contain a u32 word offset and the raw bits of a binary32 value. Use container 16 if present and container 19 otherwise. The visitor emits these records after dependent sampler words and before stage interfaces.
- [Vertex output flags](https://github.com/Vita3K/Vita3K/blob/master/vita3k/gxm/src/gxp.cpp#L129) occupy the varying record at offsets 0x10 and 0x14. The reader estimates consecutive `o` registers in [stage output order](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/spirv_recompiler.cpp#L1596). It leaves clip-plane locations and offsets from the first packed texture coordinate onward unresolved.
- [Fragment descriptors](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/spirv_recompiler.cpp#L389) use a u16 count at 0x0c and a field-relative offset at 0x10 within the varying record. Each 16-byte descriptor can supply an interpolated input, a texture query or both. They consume consecutive PA ranges. [Fragment color](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/spirv_recompiler.cpp#L1476) normally uses PA registers. Native color uses the output bank.

The CLI counts each explicit source and destination base of decoded operations, including both sides of VDUAL. It does not expand repeats, evaluate predicates, filter unreachable instructions or follow values through register reuse. Overlapping ranges can show the same references. These are GXM bindings and estimates. Runtime buffer addresses, texture-buffer descriptors and target API descriptor sets remain unresolved.

## Experimental compiler layout

In SDK 3.5.0 comparisons with one, two and three F32 fragment iterators, bit 25 of the first descriptor word was set only on the final iterator. The extended writer follows this pattern. The earlier writer set it on every iterator. The effect of this difference on physical hardware is unconfirmed.

Uniform matrix elements use the offset `4 * row + column` from the matrix base in container 14. Local arrays use a four-word stride in temporary registers and add no reflected parameters. Dynamic indexed stores branch to a single lane or element after evaluating the right-hand side. Scalar integer locals and constants use 32-bit words. Literal offsets are shared with F32 values having the same raw bits. An integer sign mask of `0x80000000` uses an immediate rotated OR to avoid losing the bit when an emulator canonicalizes negative floating-point zero. I32MAD2 pairs feed the first destination back to stage one. See [native integer operations](COMPILER.md#matrix-selection-and-integer-arithmetic).

The embedded fragment scheduler uses VMAD4 for weighted RGB sums. An XYZ write mask updates the three active lanes in i1. The weight selects a replicated X, Y or Z component of i2. The uniform source uses XYZW for even word offsets and YZWW for odd offsets. The final term can use separate XY and scalar write masks with the accumulator swizzled to select the matching lanes.

The scalar F32 VDUAL pair `FMUL rD.x, i1.x, saU.x || FMUL i1.x, i2.x, i2.x` uses the word `0x20c02c00d009a480 | (D << 21) | U`. Here D and U are individual word indices. The embedded scheduler restricts U to the low 64 words. Both operations read the old internal registers before the second multiply replaces i1.x.

In the packed material path, the F32 VMAD2 operands can use two copies of one scalar in consecutive odd and even SA words. Prism uses SA24 as the negated multiplier and SA23 as the addend. The result in i2.x feeds both the XY and Z writes. For diffuse lighting, VMAD3 adds the bias with the 111 swizzle, then a scalar VADD and a VMAD3 form the scaled RGB base in i2. Separate XY and Z writes consume i1 and i2 without repacking the accumulated lights.

For specular accumulation, VMAD4 can instead use i1 as the RGB multiplicand and i2 as the prior color. The scalar Z write uses replicated Z components from both internal registers. For vector tone mapping, VDUAL writes the reciprocal of i2.x to r0.x and loads the first secondary mask into i1.xyz. VRCP writes the Y and Z reciprocals into r0.y and r2.x. VMAD3 multiplies i0.xyz by r0.xyz with a zero addend. If those temporary words are live, the sequence instead uses r4 through r6. The scalar fallback can pair the Z reciprocal with the mask load instead. The corresponding VMOVC consumes that mask without a separate VMOV.

The embedded C99 compiler normally puts the default uniform block in container 14. For compacted dependent fragments with at least 64 uniform words, complete four-word groups and enough SA space, it emits an indirect default-buffer binding instead. The buffer record maps resource 14 to SA0 with a byte adjustment of -4. Container 19 starts at SA0 with an optional literal at SA1, sampler words at SA2 through SA5 and other literals from SA6. The default SA1 literal is binary32 one. When the projection layout fits, a shared RGB bias occupies SA1 and one moves to the last literal slot. SA6–9 hold shifted and unshifted UV pairs, followed by vertical offsets and even-aligned comparison thresholds. Texture coordinate offsets can use aligned literal pairs. A VPCK can gather U and V from separate register pairs into r4.xy. A subsequent VADD can read a (0, dx) literal with the YX swizzle to shift only U. Two independent SMP requests with distinct destinations may use DRC0 and one trailing SMP_SPEC wait.

The secondary program skips unused float4 groups and loads each remaining group from its original buffer offset through its highest referenced component (one to four words). The first LDA destination is aligned to eight words when space permits. After a full first input, the earliest vector multiply-add coefficient can take priority. In the default layout, an odd-width coefficient is paired with a second odd-width record to preserve alignment. The remaining records follow in descending order of fetch width, with first use breaking ties. The fallback projection layout splits a three-word coefficient into XY and selector loads with disjoint destinations.

Since 02.80, Prism loads offsets 20 through 23 into SA91 through SA94 on DRC0. After the wait, two OR instructions copy Y and X to SA37 and SA36. Later loads reuse SA91, SA92 and SA94. SA93 retains the selector. The lighting direction at offset 4 occupies SA57 through SA59. Short returns fetch all four words into r0 through r3 in the primary program.

In the Prism primary schedule, SA21 and SA27 both contain binary32 −1. The projection has already folded the V offset into the aligned tap pairs. The signed normal remap uses hardware constant c4.x (2) and SA27. The roughness calculation uses SA21. The third SMP reads PA0 after a UV offset and waits on DRC1 before the sampled alpha is used.

For the optimized uniform color path, a single X interpolator uses descriptor word `0x0e00000f` and four PA words. Y or XY uses `0x0e40000f` and two PA words. A mixed UV product with three or more X factors and at least one Y factor needs one temporary word at 0x34. The first square cannot overwrite PA0 while its X lane remains live. The output multiply or multiply-add writes F16 directly.

For one through three lights at the fifth power, the secondary program loads the selector row into scratch space, copies XY after the first wait and reuses the selector after all five mask comparisons. The late four-component direction load starts at SA60, SA66 or SA76 respectively. A DRC0 wait precedes the return pack. The projection Z gather carries the end bit, so there is no trailing NOP. Four lights use SA86 for the return load and finish with a DRC1 wait and NOP. The respective secondary attribute counts at 0x32 are 88, 94, 104 and 112 words. The temporary counts at 0x34 are 40, 39, 48 and 49.

For one through three lights at the eighth power, the view row begins at SA41 between the two projection rows. The final Z gather then reads SA40 and SA46 instead of SA40 and SA43. In the one-light quadratic layout the environment multiplier occupies SA17 and the diffuse bias occupies SA19. The other one-light powers reverse these slots.

| Lights | Temporary words at 0x34 for Fresnel powers 2 through 8 |
| ---: | --- |
| 1 | 39, 40, 40, 40, 40, 40, 40 |
| 2 | 39, 35, 39, 39, 39, 39, 39 |
| 3 | 48, 48, 48, 48, 47, 51, 51 |

The default six-light GGX layout uses r48.x for the shared fourth-power offset. The primary temporary count at 0x34 is 49 words for this layout, matching the SDK. Only the low lane of the last register pair is live. The five-light variant uses 51 words at the fifth power. At powers two through eight it uses 49, 47, 47, 51, 47, 47 and 48 words respectively. For the six-light variants with Fresnel powers two through eight the counts are 47, 51, 51, 49, 50, 48 and 48 respectively. The count includes both lanes of the last half-angle square pair when that pair is highest. Layouts outside this schedule retain their usual even rounding.

### Named GXP 1.5 output

For the two standalone Prism fragments, the SDK 3.5.0 header differs from ordinary embedded output in 12 bytes. The named writer sets the 16-bit tag at 0x06 to `0x0350`, the field-relative empty table pointer at 0x68 to the start of the dependent sampler records and the build field at 0x6c to `13276 << 4`.

Both identifiers use Fletcher-32 over little-endian 16-bit words. The low half holds the running sum and the high half accumulates that sum. Zero-extend the last byte of each odd-length input separately.

- At 0x0c, start with `0xffffffff` and checksum the complete padded GXP with both identifier fields zero.
- At 0x10, start with `0xdeadbabe`. Process the raw Cg bytes, the input path as supplied, seven little-endian 32-bit option words `[0, 1, 0, 0, 0, 0, 3]` and the four ASCII bytes of `main`. Exclude string terminators. This recipe covers the tested standalone default options at `-O3` without includes.

SA40 and SA46 are in the first DRC1 batch. The initial DRC0 and DRC1 batches complete before secondary VPCK copies the Z coefficients into SA118–119. The final DRC1 wait covers other uniforms. The primary stream computes the two XY dot products in r38.xy, multiplies the packed coefficients by the normal Z in r0.xy and adds the results into r4.xy. The pair following the masks counts toward the SA total.

The program issues batches of up to seven loads on alternating counters. It waits before reusing a counter. The mask calculations can overlap the last two batches when the selector has completed and every threshold is in the literal pool. Otherwise both counters drain before the first comparison. In the staged layout the final DRC0 batch supplies only primary inputs. The SDK sequence has no explicit second DRC0 wait before NOP end. The decoder lists each wait as WDF with its counter.

The loaded range and the following selection mask range each round up to an even word count. When space permits, multiple RGB masks use four words each in reverse order. A two-lane move writes XY and a scalar move writes Z. The fourth word is unused. Otherwise each mask occupies one word and the primary code broadcasts it. Both ranges count toward the SA total at 0x32. A wait names the counter of the load or sample. The SDK can follow a DRC0 texture sample and load with one wait. The dependent primary fragment ends with a pack without the END bit, as in the SDK fragment output used for patching.

In a patched fragment program, a terminal path can write its color early, for example by packing F32 i0.xyzw to F16 pa0.xyzw with `0x40810d7e2019bc00`. A relative branch to the word just past the primary stream skips the other paths and reaches the patch point. The control-flow decoder treats it as an exit and still flags other out-of-range jumps.

In the direct layout, the compiler uses container 14. Container 19 follows it in secondary registers. For dependent unit 0 sampling, the first four container 19 words hold the sampler descriptor. Literal records follow in first-use order with offsets relative to container 19. The writer deduplicates equal binary32 bit patterns. A dependent fragment program sets sampler access to 2, reads interpolated TEXCOORD0 from PA0 and PA1 when needed and emits an F32 SMP with coordinates in r4.xy followed by SMP_SPEC. The F32 dependent sample uses sampler parameter flags `0x10402` and query word `0x301`. The packed F16 examples instead use `0x20402` and `0x302`. This distinction was checked against the same UV transform with and without an F32 color multiplier in psp2cgc. Direct queries can use PA0 through PA3 for the sampled color and a separate interpolator starting at PA4.

In the standalone SDK 3.5.0 F32 tests, a texture query followed by an X-only coordinate read uses five PA words. Its second descriptor starts with `0x0e00000f`. Reading Y or XY instead uses a single combined descriptor `(0x0e400900, 0, 0xd0, 0x30)`. The interpolated coordinates occupy PA0 and PA1 and the sample occupies PA2 through PA5. Uniform-only arithmetic needs zero fragment descriptors. Its secondary stream starts at varying offset 20. A secondary program can end directly on a pack or multiply-add with the end bit set, without an additional NOP.

The embedded scalar special-function emitter uses bit 41 to distinguish VRSQ from VRCP in the F32 form. Both use scratch word r4. The compactor preserves that selector when remapping the source and keeps dependent SMP results aligned to four consecutive words.

The [extended backend](COMPILER.md#extended-lowering) emits separate fragment descriptors for F32 texture queries and interpolators. Each occupies four PA words. Vertex outputs reserve four words each for position and enabled colors, followed by unpacked texture coordinates in semantic order. Default uniforms occupy container 14 and scalar constants use container 19. The writer can therefore produce different descriptor counts, literal tables and register assignments from another compiler for the same source.
