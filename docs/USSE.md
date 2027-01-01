# Reading a USSE listing

Run `gxputils disasm shader.gxp`. Each nonempty stream starts with a heading and instruction count. The first column is a hexadecimal byte offset from the start of the GXP file. The second is the 64-bit value read in little-endian order.

A synthetic example from the decoder tests looks like this.

```text
(!p0) VADD F32 o0.xy, pa0.xxxx, r4.xyzw
```

The predicate is evaluated before execution. The destination comes first. Its suffix is the encoded write mask. Source suffixes select lanes or constants (`0`, `1`, `2`, `h` for one half). Masks are shown before format-specific expansion. A plus sign between VPCK source registers groups a pair of registers.

| Prefix | Meaning |
| --- | --- |
| r, i | Temporary, internal |
| pa, sa | Primary and secondary attributes |
| o | Output |
| c, global | Constant and global |
| # | Immediate field |

## Coverage

- **Decoded** means the decoder can display the main operands for the selected format. Several mode and selector fields are printed as encoded numbers.
- **Partial** marks incomplete operand decoding or a field combination with conflicting or missing documentation.
- **Unknown** keeps the original word and prints `.word`. Unsupported instructions do not stop the listing.

The listing omits some scheduling and control flags. Counts measure display coverage only. The decoder does not validate instruction legality, reconstruct control flow or produce reassemblable source.

### Opcode map

The major opcode is bits 63 through 59. The table uses decimal values. Each row has test coverage in [tests/usse.c](../tests/usse.c), including cases expected to remain partial or unknown.

| Major | Instructions | Listing details |
| --- | --- | --- |
| 0–2 | VMAD2, V32NMAD, V16NMAD | F32 and F16 multiply-add, multiply, add, fraction, derivatives, min, max and dot |
| 3 | VMAD3/4, VDP3/4 | Internal sources, swizzles, clip plane, repeat mode |
| 4–5 | VDUAL | Both operations for supported layouts. Reserved pairings stay partial |
| 6 | VRCP, VRSQ, VLOG, VEXP | Source component, source and destination formats |
| 7 | VMOV, VMOVC, VMOVCU8 | Conditional source, comparison and both alternatives. Move selector 3 is reserved |
| 8 | VPCK | Source and destination types, register pair for F32, encoded component selectors and scale |
| 9, 15 | VTST, VTSTMSK | ALU operation (the SDK uses add, multiply, subtract, `min` and `max`), sign and zero tests, destination predicate or mask, channel and write enable |
| 10–13 | AND, OR, XOR, SHL, ROL, SHR, ASR | U16/U32, immediate and register operands |
| 14 | RLP | Partial. U16/U32, destination, source, predicate operand and repeat field |
| 16–18 | SOP2, SOP3, SOP2M | Separate color and alpha operations, selector and modifier fields, masked destination |
| 19–21 | I8MAD, I16MAD, I32MAD | Integer multiply-add with format, saturation, source selectors and repeat fields |
| 22–24, 27 | Reserved | Preserved as raw words |
| 25 | I8MAD2 | Partial. U8, source routing, saturation, color and alpha selectors, complement bits and repeats |
| 26 | I32MAD2 | Signedness, source negation, SN selector and repeat count |
| 28 | SMP | 1D, 2D and cube coordinates, sampler, LOD mode, conversion, gather and info modes |
| 29–30 | LDA, LDL, LDT, STA, STL, STT | Width, operands, address mode, fetch count and cache fields |
| 31 | PHAS, NOP, BA, BR, RET, EMIT, SMLSI, SMBO, KILL, LIMM, DEPTHF, PCOEFF, PTOFF | PCOEFF and PTOFF are partial. Waits are listed as SMP_SPEC or WDF. Unrecognized special words retain SPEC selectors |

### Reading the reference differences

The [SGX543 wiki](https://wiki.henkaku.xyz/vita/SGX543) describes groups 9 and 15 as illegal. [Vita3K's comparison decoder](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/branch_cond.cpp) implements those groups and [open-shacccg's public test vectors](https://github.com/frangarcj/open-shacccg/blob/main/tests/test_usse.cpp) include VTST words. This decoder uses the more specific layouts. Unknown ALU selectors retain their group and operation numbers.

The disassembler uses instruction names from the encoding where a tool might print a simplified operation. For example, a pack with identical types still prints VPCK. A relative BR uses a signed 20-bit instruction offset from the current instruction. The absolute form BA displays the unsigned address. A link save is shown as `savelink`.

For texture and memory operations the printed registers describe encoded slots. A shader's external sampler metadata and execution state determine how these operands are used. For SOP instructions the modifier fields follow the encoded selector order. A numeric selector is not a reconstructed blend expression.

### Unresolved operand layouts

The [SGX543 reference](https://wiki.henkaku.xyz/vita/SGX543) and [nativ's USSE notes](https://github.com/TheLostPantheon/nativ/blob/main/docs/usse-isa.md) leave gaps. In particular, nativ §3.12 describes a match on the five major opcode bits alone for I8MAD2.

The [SGX545 ISA XML at ec4f94e](https://github.com/The1TrueJoe/powervr_sgx/blob/ec4f94e7770d099fea65b79c906449dc98f112b5/mesa/src/sgx/isa/sgx.xml) and the related [Linux SGX validation proposal](https://lkml.indiana.edu/2611.1/17370.html) provide the following leads. Both concern a different GPU. The proposal derives its masks from the ISA specification, so the two sources do not independently confirm Vita behavior.

| Family | Candidate fields on SGX545, low bit numbered 0 | What still needs a Vita trace |
| --- | --- | --- |
| RLP | Major 14, destination 27–21, source 13–7, predicate operand 15–14, partial flag 34 | Check repeat behavior and the role of bit 53. |
| I8MAD2 | Major 25 is called FPMA on SGX545. It shares the integer multiply-add layout and saturation bit 43. | Check interactions between addend substitution, negation and complement. |
| PCOEFF | Three source numbers occupy 20–14, 13–7 and 6–0. Bits 35–37 select inputs. | Check source banks, pairing and selector meanings. |
| PTOFF | Bit 47 distinguishes it from PCOEFF. Source fields are zero and bits 43, 50 and 55 can vary. | Verify which fields must be zero and whether any operands are implicit. |

### Vita SDK disassembly probes

We varied fields of synthetic primary instructions using `psp2shaderperf -disasm` (SDK 3.5.0). These observations establish assembly syntax. They do not verify execution on hardware.

- **RLP** uses destination bits 27–21 and source bits 13–7. Bits 15–14 select a predicate source independent of the execution guard. Bit 34 changes U32 x to U16 xy. Bits 47–44 control the printed repeat count. The SDK can print predicate numbers above three on repeats, so repeated addresses remain unresolved.
- **I8MAD2** prints as `mad.u8`. The default operands after the destination are the slots at 13–7, 6–0 and 20–14, in that order. Bit 35 negates the last slot. Bits 46–44 encode extra iterations and bit 43 saturates. In `details.mad8`, the low two color selector bits preserve bits 52–53 and the next two preserve 37 and 36. Bit 41 selects the alpha addend. Complement masks follow printed source order, using bits 56, 47, 42 for RGB and 39, 40, 38 for alpha. The source list exposes the base slots even when the selectors substitute another addend.
- **PCOEFF and PTOFF** print without operands, including after varying the candidate SGX545 source fields. Bit 47 selects PTOFF. An empty listing cannot establish the absence of implicit reads or writes.

All four retain `GXP_USSE_PARTIAL` and the raw word. The IR keeps their effects opaque. To run the [synthetic comparison](../tests/sdk_disasm.py), configure the desktop preset with `-DGXP_PSP2SHADERPERF=/path/to/psp2shaderperf.exe`, build it and run `ctest --preset desktop -R sdk_disasm`. No SDK files or private shaders are required for the regular decoder tests.

## Structured operations

`gxp_disasm` produces assembly and structured fields in one pass. The C99 API uses fixed storage. Recompile clients against the updated header because the size of `GxpInstruction` changed.

```c
#include <gxp.h>

/* Count explicit internal-register inputs, including both sides of VDUAL. */
int internal_inputs(GxpBytes code, GxpStream stream, size_t index) {
    GxpInstruction inst;
    if (gxp_disasm(code, stream, index, &inst) != GXP_SUCCESS ||
        inst.status != GXP_USSE_DECODED) return -1;
    int count = 0;
    for (unsigned i = 0; i < inst.operation_count; ++i) {
        const GxpOperation *op = &inst.operations[i];
        for (unsigned j = 0; j < op->source_count; ++j)
            if (op->sources[j].bank == GXP_BANK_INTERNAL) ++count;
    }
    return count;
}
```

- Check `status` before consuming operations. Unknown words and unsupported dual layouts have zero operations. A recognized partial instruction can expose an opcode and a subset of fields.
- `condition` applies to the whole word. `predicate_destination` records a predicate written by VTST. A separate data destination is present when write-back is enabled.
- Sources follow operand order. For memory transfers the order is base, offset, then the extra load operand or stored value. For VPCK the first source holds the combined lane selection. Bitwise immediate values include rotation and inversion. Register operands retain these modifiers.
- `GXP_BANK_NONE` marks absent or unresolved operands. `GXP_FMT_NONE` means no explicit format was assigned. A mask of zero can mean an absent mask or no enabled lanes. Repeat counts exclude the first iteration. Use the repeat helpers for register estimates.
- Use `opcode` to select the corresponding `details` member. For example, BR has a signed `branch_target` and `details.branch.save_link`. SMLSI values are raw bytes, interpreted as two-bit selectors or signed steps. Use `details.phase` for PHAS, `details.emit` for EMIT sidebands and partition controls and `details.depth` for DEPTHF. [PHAS](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/special.cpp#L25-L39) uses bit 50 for immediate addressing and bit 51 for end. Rebuild clients when updating the public structures.

This representation describes instruction operands. A later translation pass must resolve control flow, register dependencies, shader bindings and execution semantics.

## Native register IR

`gxputils ir shader.gxp` lists bindings and the control flow of each stream. Each line identifies the instruction and repeat iteration. For example, the fourth iteration below writes the W lane of output register 0 with a four-component dot product.

```text
3.3  o0.w:f32 = dot4 sa12.xyzw:f32, i0.xyzw:f32
```

In C, call `gxp_lift` with a decoded instruction, incoming repeat state and iteration. For a stream, supply the basic blocks and dependency scratch space to `gxp_visit_ir`. It propagates repeat state across edges and visits packets in stream order, including unreachable blocks. Copy the packet during the callback to retain it. Use the block index to look up successors and `gxp_visit_bindings` to relate registers to resources.

A `GxpIrPacket` retains the word, decode status, predicate, iteration and end flag. Operations carry typed operands, lane masks and reduction widths. Both sides of a dual issue (`||`) read the incoming registers before either writes. Unsupported operations and ambiguous repeated addresses stay `GXP_IR_OPAQUE`. Value reconstruction consumes this register IR. The SSA pass below handles register joins separately. Direct SPIR-V emission remains open.

## Register SSA

`gxputils ssa shader.gxp` prints one graph per stream. Each % ID identifies a single definition. Follow IDs in either direction through the listing, since loop edges and input records can refer forward. This example comes from the synthetic loop in `flow.gxp`.

```text
B0 0.0 %1 r0:f32 = mad %2, %2, %2
B0 %2 r0:f32 = phi entry:%5, B0:%3
B0 1.0 %3 r0:f32 = mad %1, %1, %1
B0 2.0 %4 branch
B0 %5 r0:f32 = input
```

Here the first iteration reads %5. Later iterations read %3 from the previous pass. Only reachable blocks participate. A read before a local write creates a provisional phi. After the last writes of all blocks are known, the pass follows incoming edges to resolve the live-in values. It forwards trivial phis and ignores duplicate edges from the same predecessor.

Use `gxp_ssa` with unmodified `gxp_control_flow` blocks and one scratch record per instruction. Set both array pointers and capacities on `GxpSsaGraph`, increasing both capacities and retrying on `GXP_INSUFFICIENT_STORAGE`. Each edge value is a one-based node ID. Skip nodes with nonzero `alias`. Phi predecessors use block indices, with `UINT32_MAX` for stream entry. Operation nodes identify the instruction, iteration, operation slot and logical lane. Use the corresponding IR for constants, swizzles and modifiers. This graph tracks register dependencies, not complete expressions.

- The pass tracks external word addresses, packed halves and bytes, internal lanes and predicate registers. Repeats advance in order. Dual operations read before either write becomes visible.
- Predicate tests define values. A guarded write emits a candidate and a select with guard, candidate and old value. The condition carries inversion. Branch effects also reference their guard. PN is unknown.
- Opaque instructions, calls, texture and memory operations, indexed operands and C10 invalidate the tracked state. Conflicting packing can produce unknowns. The graph does not model predicate correlations, memory SSA or transfers between streams.

Use `gxp_ssa_reads` to request outgoing values even when no later instruction reads them. Each `GxpSsaRead` identifies a reachable block, base register, format and logical lane. Read the returned one-based `value` only on success. The generator requests all reflected output components at every reachable stream exit. This can introduce phis absent from the ordinary `ssa` listing.

## Shader value reconstruction

`gxputils values FILE.gxp` prints a scalar expression graph for the reflected outputs. It starts with parameters, embedded literals, interpolated inputs and non-dependent texture queries. The secondary stream runs first in this model. Its secondary attribute writes survive into the primary stream. Temporary and internal registers start fresh in the primary stream.

Call `gxp_reconstruct(program, NULL, 0, &count)` to size the result. Provide that many `GxpValue` entries on a second call. The caller owns the records. If storage is too small, the API returns `GXP_INSUFFICIENT_STORAGE` and the required count. Discard the incomplete result. The CLI limits the graph to 128 MiB.

- Record `i` has ID `i + 1`. References always point to earlier records. ID zero means unknown. Input and output records use zero-based binding indices in `gxp_visit_bindings` order, array element numbers and component indices. The graph contains no borrowed pointers.
- A move or same-format pack can reuse an existing ID. Arithmetic creates a new ID. For a dot product, the first half of the arguments is the left vector and the second half is the right vector. The CLI omits intermediates that have no path to an output, so numbering can skip IDs.
- Supported operations include floating moves and packs, add, multiply, multiply-add, min/max, dot products, sums of squares, fraction, reciprocal, reciprocal square root, log and exp. An OR with immediate zero can forward an existing full word. Source swizzles and modifiers apply before writes. Each repeat reads the preceding iteration's results. VDUAL evaluates both operations before publishing either destination.
- External F32 lanes advance by one word. F16 components share a word in pairs. Internal registers use four component slots. The pass models [paired half write masks](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_decode_helpers.cpp#L379) for VMAD2 and moves. V16NMAD arithmetic and packs enable each half lane separately. `gxp_constant` reads the 50 [constant registers](https://github.com/TheLostPantheon/nativ/blob/main/docs/usse-isa.md#27-fpconstant-the-constant-rom), each holding two F32 or four F16 values. Registers 0–33 contain F32 zero, one, powers of two, common mathematical constants and series coefficients. Registers 34–49 repeat the common ones in half precision. The compiler also stores pairs of half literals in one secondary word, which the pass splits again.
- A gap records the stream and instruction index. Missing sources invalidate affected calculations. Branches, predication, unknown instructions and unsupported control changes stop the pass and invalidate outputs. A reflected component may also have no writer. The CLI prints `?` for these components. A successful API call can still contain gaps or unknowns.
- The SDK copies a register pair even when only its first register has a value. A plain F32 move from a word that no binding or instruction fills leaves the destination lane unwritten instead of recording a gap. An arithmetic lane that reads an internal lane without a value stays unwritten in the same way, also in either half of a pair: the SDK multiplies all four lanes beside a move when only three of them are used.

The graph describes symbolic dependencies. It does not simulate GPU rounding, arbitrary bit reinterpretation, interpolation, texture filtering or dynamic flow. The separate CFG analysis below can inspect shaders that need control-flow joins.

### Expression simplification

`gxp_simplify_values(values, &count, scratch, capacity)` edits a reconstructed graph in place. Allocate a separate array of at least `count` scratch words of type `uint32_t`. The pass checks argument bounds and definition order before editing. It redirects references, walks backwards from every output and gap, then compacts the live records and updates `count`. Keep a copy if the original IDs matter. Binding indices and instruction locations survive compaction.

The display rules remove same-format multiplication by one and addition of zero, collapse double negation and repeated absolute value, and fold negation and absolute value of constants. An all-F32 `mad(a, b, 0)` becomes multiplication. A factor of one in an all-F32 multiply-add reduces it to addition. Other multiply-adds, products with a zero factor and precision conversions remain explicit. These algebraic rewrites can change signed zero or exceptional floating-point behavior. Use the original graph for work that depends on hardware precision.

`gxputils pseudocode FILE.gxp` groups adjacent independent lanes from the same instruction, renders dot operands as vectors and labels texture queries by sampler when available. Temporary names are generated. The listing preserves gaps even if the output no longer uses the affected register. An unresolved output component appears as `?`. An empty output list means the reader found no reflected outputs.

### Output widths and vector arithmetic

`gxp_visit_bindings` describes physical storage. Each vertex color still occupies four words, so a shorter write does not move subsequent bindings. `gxp_reconstruct` tracks output register writes independently of the reconstructed values. After a gap-free pass it emits only the written prefix of an F32 vertex color when all writes form a nonempty, resolved prefix starting at x. For example, writes to o4 through o6 can yield `out.COLOR0.xyz` while the next binding starts at o8. This describes observed writes and cannot prove the original Cg declaration.

Empty masks, interior holes, unresolved writes and analysis gaps retain the full width. Position, texture coordinates and fragment outputs keep their reflected widths. A zero argument ID remains unresolved. Size the graph through the API before reading records and use each record's binding and component indices.

The formatter uses lane order from outputs, dot operands and recognized math calls to group independent F32 additions, multiplications, multiply-adds, minima and maxima. It follows their inputs to recover nested vector arithmetic. A group can span multiple instructions in one stream when each result has a single use after the final definition. Shared lanes stay available to other consumers. A repeated scalar can appear once in an addition or multiplication, even when one lane reverses its factors.

### Common expressions and matrix products

The C simplifier also reuses constants with identical stored bytes and pure scalar expressions with the same kind, format, opcode and ordered argument IDs. It keeps the first matching definition, including its instruction location. The lookup uses at most 32 probes per record. Collisions can limit reuse but every match is checked. Outputs and gaps remain distinct. Use the raw graph to trace individual instructions.

The desktop formatter recognizes F32 dot products of width three or four. It treats consecutive elements of one reflected uniform array as rows only when their components appear in order. A shared vector and three or four consecutive rows starting at zero form a matrix-vector multiply. A leading submatrix is shown with its dimensions, for example `float3x4(transform)`. A square matrix product requires every row-column pair of two compatible arrays. The dots can appear out of order. A later multiply can use the computed rows directly. Unmatched dots remain explicit. These patterns do not recover source type declarations, general inverses or matrix arithmetic lowered to arbitrary multiply-add sequences.

The listing inlines single-use F32 scalars up to 48 characters, preserving grouping with parentheses. A vector conversion or matrix-vector result can feed an output directly when all lanes have that single use in order. Shared results, longer expressions and half arithmetic retain typed temporaries.

### Math functions

The desktop formatter checks the simplified graph for the following F32 patterns. It retains shared intermediates that are still needed elsewhere. The original scalar graph and the C API are unchanged.

| Display | Required evidence |
| --- | --- |
| `normalize(v)` | All three or four lanes of `v` scaled by `rsqrt(dot(v, v))`. |
| `reflect(i, n)` | Every result lane matches `i - 2 * dot(i, n) * n`, including the sign and lane order. The normal can be the first dot operand. |
| `pow(x, y)` | `exp2(log2(x) * y)`. A multiply-add must have a zero offset. |
| `inverse(m)[r][c]` | The signed cofactor at row `c`, column `r` multiplied by the reciprocal determinant of the same square 3×3 or 4×4 uniform. |

The inverse matcher compares signed products of matrix entries against determinant permutations. It can identify a single surviving inverse element. Expansion is bounded to 24 terms per polynomial, 256 visited nodes per candidate and depth 24. Unsupported or incomplete patterns retain the lower-level arithmetic. These rewrites describe algebraic intent. They do not guarantee GPU rounding or behavior for zero-length vectors, singular matrices or nonpositive logarithm inputs.

Names such as `transformedPosition` and `unitNormal` come from input labels and graph relationships. The formatter reserves parameter names and appends numeric suffixes to resolve collisions. Generated names do not establish the original source identifiers.

## Cg reconstruction

`gxputils decompile FILE.gxp --target cg` uses the simplified C graph and the desktop formatter's vector and math analysis. It buffers the shader until the interface and expressions are complete. Gaps, zero references, non-finite literals, absent stage results and unsupported live bindings fail the conversion. A diagnostic such as `unresolved instruction at primary[0]` identifies the stream and instruction index to check with `disasm`.

- **Vertex inputs** use the attribute semantic and index from the parameter table. Semantic numbers follow `SceGxmParameterSemantic` in the [VitaSDK GXM header](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h). Flat parameters retain absent semantics because explicit `ATTR0` changes reflection. Struct members without semantics get an `ATTR` index based on active attribute order. The highest referenced lane determines the minimum input width. Attribute arrays are unsupported.
- **Vertex outputs** use an `Output` structure with position and supported color, texture coordinate and point size semantics. Fragment shaders return a single `COLOR` value. Color and texture coordinate inputs use the lanes referenced by the compiled shader. Check the two stage interfaces together when linking.
- **Parameters** keep usable names. Attribute field names come from the last part of a dotted path. The formatter sanitizes identifiers, handles common reserved words and resolves collisions. Uniform arrays become matrices when dot products or signed cofactors establish matrix use. A generated helper calculates the inverse from transposed cofactors and a determinant. Original uniform packing and binary offsets are not reproduced.
- **Texture queries** use `tex2D` with the matching sampler unit and the first two lanes of the reflected texture coordinate. This assumes an ordinary 2D lookup. Cube samplers, sampler arrays and missing sampler bindings are rejected. Projected coordinates and specialized filtering modes are outside the supported subset.

The Cg emitter writes position first and orders independent varyings by their last contributing value. It emits flat fragment inputs when there are no samplers or name conflicts. Three consecutive dot4 rows from a 4×4 transform become `float3(mul(m, v))`. A normalized difference using the xyz part of an inverse matrix's final column can recover the transformed origin `mul(inv, float4(0, 0, 0, 1))`.

For a vertex output that scales a complete uniform vector by a scalar uniform and a power, the emitter groups the scalar factors first if the inner F32 product has no other consumers. The pseudocode retains the original grouping. This fast-math rewrite can change rounding or overflow behavior. Use the [SDK regression tests](COMPILER.md#optional-sdk-comparison) to check the actual instruction streams. Verify stage linkage and rendered results separately.

## Control-flow analysis

Run `gxputils cfg shader.gxp` or call `gxp_control_flow` separately for each stream. Provide an array of `code.size / 8` basic blocks as scratch and result storage. The first `count` entries describe the blocks in program order. The library uses no heap allocation or recursive traversal.

Block numbers start at zero in each stream. The inclusive range is in instruction units. For example, the synthetic CLI fixture prints the following line.

```text
  B0 [0..2] loop-header no-exit loop=B0 size=1 latches=1 BR -> B0
```

The branch at instruction 2 has displacement −2. The analyzer adds signed BR offsets to the current instruction index, following [Vita3K's branch analysis](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_program_analyzer.cpp#L314). It treats BA as an absolute index within the stream. A destination outside that range prints `invalid-target` and sets `incomplete`. The graph omits that edge. The CLI still succeeds when it can display an incomplete graph.

- `target` is a block index or `UINT32_MAX`. A `next` edge goes to the following block. Predicated exits allow fallthrough. Calls with a link save include a possible continuation after return. RET has no statically resolved return target.
- KILL and decoded instruction end markers terminate the taken path. The KILL predicate field selects always, `!p0`, `!p1` or `p0`. PHAS describes phase setup and falls through in this model. If its wait field is 1, another phase follows, and an end marker directly before the next PHAS continues there. Unknown words split blocks and conservatively allow the following instruction. Partial words mark their block incomplete.
- Reachability starts at B0. A depth-first edge to an active ancestor marks that ancestor as a cycle header, including self-loops. The traversal does not infer loop bounds, simulate predicates, or distinguish recursion from other cycles.

### Dominators and natural loops

Pass the unmodified block list to `gxp_regions` with one `GxpRegion` and one `GxpRegionScratch` per block. The analysis iterates over the reachable graph until parent links stabilize. The reverse pass joins terminating paths at a virtual exit. `idom` names the closest strict dominator on every entry path. `ipdom` names the closest strict post-dominator on paths to an exit. `UINT32_MAX` represents an absent parent or the virtual root. A reachable block with `can_exit == 0` has no path to an exit.

A branch with distinct successors uses its concrete immediate post-dominator as its merge. When neither successor is the merge, the listing shows `if/else`. Branches ending in separate returns can have only the virtual exit in common.

For a natural loop, the header dominates its back-edge sources (latches). The analysis walks predecessors from all latches, stopping at the header, and records membership in the innermost loop. Follow `loop_parent` from the header for outer loops. The header records the block count, latch count and unique exit destination if present. Multiple destinations set `multiple_exits`. A DFS back edge to a non-dominating ancestor signals an irreducible cycle. Calls and predicated exits still use the static CFG approximations above.

### SSA optimization

Run `gxp_optimize_ssa(&graph, reads, read_count)` after `gxp_ssa_reads`. Supply the same outgoing read requests. The optimizer rewrites edges and requested IDs in place, retaining node indices. The caller may seed finite F32 literal inputs with `known` and `constant`. Rebuild C and C++ clients with the updated `GxpSsaNode` layout.

- Follow the rewritten read IDs and emit nodes with `live` set. Known values are leaves even when their original operand edges remain in the buffer. The pass keeps side effects live, including branches and opaque operations. An empty read list requests only those effects and their dependencies.
- The pass forwards unmodified same-format moves and packs, plus OR with an immediate zero, which also copies a hardware constant as a word. It revisits joins after forwarding and simplifies identical select arms, single-source phis and phis with bit-identical constants.
- Scalar F32 moves, additions and multiplications can fold when all inputs are known. The pass checks that the double result round-trips through float and skips non-finite values and nonzero subnormal results. It leaves half conversions, modified operands and fused operations explicit.
- The CLI runs this pass for structured source generation. `gxputils ssa` remains the original register graph. The separate linear expression pass still uses `gxp_simplify_values`.

### Structured source generation

The [desktop formatter](../src/structured.cpp) uses the typed IR and SSA for supported control-flow gaps in the linear pass. It follows the taken branch on a true predicate and the fallthrough otherwise. Phi inputs become assignments on incoming edges. When assignments depend on each other the generator saves the right-hand sides first, preserving swaps. Guarded writes use conditional expressions.

A two-block pre-test loop with one latch can become `while (condition)`. A single F32 loop value used by the test and advanced by a loop-invariant add or subtract can become a `for` loop. The value stays in scope after the loop. Other supported loop shapes retain `while (true)` with explicit transfers. The generator emits the merge once and rejects overlapping regions.

The formatter groups compatible components of conversions, adds, multiplies, multiply-adds and non-loop phis. A sequence of three or four F32 dots becomes `mul(matrix, vector)` when all rows of one reflected square uniform are used in order with the same vector in the same block. Other dot products stay explicit. See [the conditional projection shader](../tests/shaders/mirror_v.cg) and [loop cases](../tests/shaders/README.md).

For secondary setup, the formatter traverses its own CFG and requests values at every reachable exit for the live secondary attribute words and half lanes used at primary entry. It emits their dependencies before the primary body. Predicates, temporaries and internal registers remain local to each stream. The CLI lists the two SSA graphs separately.

SDK files compare `int` uniforms with `ISUB32` (group 1) and `bool` uniforms with `FPSUB8` (group 2). Conditions that two predicates cannot express are words with 1 or 0, written by `OR` under a predicate and joined by `AND` and `OR`. The formatter shows such words as `bool` and compared integers as `int`. A lane of a free register that nothing has written is shown as `0.0` when a predicated copy replaces it wherever it is read. SDK files copy such a lane together with others.

The supported group-zero VTSTMSK form (mask type zero) supplies packed U8 conditions to VMOVCU8. The formatter recovers equality or inequality against zero and shares a boolean for identical live comparisons in the packet. It rejects divergent live comparisons. Mask type 2 writes 1.0 or 0.0 to each lane of an internal register instead. A comparison of halves writes four half lanes, also to attribute registers. See Vita3K’s [mask translator](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/branch_cond.cpp#L449-L501) and [conditional moves](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/data.cpp#L67-L100). For external F16 VMOV register pairs the encoded x and z word enables cover xy and zw half lanes.

Distinct exits of a top-level natural loop can have separate tails. The formatter follows each tail to the first common post-dominator outside the loop, emits the incoming phi assignments and breaks. Independent terminal tails can return directly. Nested loops with multiple exit destinations and overlapping tails are rejected.

Non-dependent texture queries produce one `tex2D` before the primary body. A dependent sample stays in the block where it executes. The supported SMP form uses implicit LOD, DRC0, float2 coordinates, four contiguous reflected sampler words and F16 or F32 output. Each lane reads both coordinate components. The descriptor is resolved from reflection. This path rejects secondary setup on dependent samples, predicated samples, unsupported masks, gather and other dimensions.

SDK 3.5 waits for a dependent read with the word `f920000000000000`. Bit 32 selects the counter, DRC0 or DRC1, of the preceding sample or load. Bit 43 is NoSched. The listing prints `SMP_SPEC` directly after a sample on the same counter in the primary program and `WDF` elsewhere, for example after LDA. The formatter treats a wait after a sample as part of its sequence and rejects branches into the second word.

### Derivatives behind a branch

VDSX and VDSY compare a value with the neighbouring pixels of its quad. The decompiler prints them as `ddx` and `ddy`, or `dFdx` and `dFdy` in GLSL, and a sample with `lod=grad` as `tex2D` with two gradients or `textureGrad`. The gradients lie in four consecutive registers, X first.

SDK 3.5 sets a bit in the word in front of a derivative that depends on a condition: bit 52 of an arithmetic word or a test, bit 55 of a branch or NOP. It does the same in front of a sample with an implicit level when the pixels of a quad may have taken different ways before. A NOP carries the bit when the word in front is the target of a branch. The meaning is inferred from compiled files and has not been tested on hardware.

SMLSI applies to the words behind it in the stream. When a branch leads to a repeated word that needs other steps, it has to lead to the SMLSI in front of it.

This path accepts float and half shaders with resolved inputs, supported arithmetic, conversions and floating-point VTST predicates of a sum, difference, product, minimum or maximum. It rejects unknown live values, unsupported side effects, unbounded regions with no static exit, irreducible cycles and nonlocal transfers. The formatter bounds instruction count, SSA storage and nesting depth. `values` still shows the linear analysis. `pseudocode` displays structured Cg on success and falls back to the partial listing on failure.

Run `ctest --preset desktop -R "regions|structured" --output-on-failure` after building. The [region tests](../tests/regions.c) independently check dominance by removing each block and recomputing reachability. The [source tests](../tests/structured.py) exercise branch arms, separate exits, predication and loops. With `GXP_PSP2CGC` configured they also compile an original Cg loop, reconstruct it, export GLSL and SPIR-V and recompile the Cg. This checks compiler acceptance and GXP structure. Execution and binary identity require separate checks.

### Register dependencies

`cfg --deps` reports possible writers for reachable register reads. In the synthetic `dependencies.gxp` shader, `0 -> 3 op0.src0 (B0 -> B2) lanes=x` means instruction 0 supplies the x component of the first source read by instruction 3. A label such as `p0` identifies an execution predicate.

The analyzer applies source swizzles to the active output mask. A move to x with a yyyy swizzle reads y. Constant selectors do not read registers. Dot products and sums of squares consume the full selected input vector. For operations without explicit source selections, the analyzer conservatively considers all components.

The backward search stops separately for each component written unconditionally. If a shader writes xy and later overwrites x, the first instruction can still supply y. Predicated writes leave previous writers possible. At a join, the search visits each predecessor once per requested component. The same instruction pair can appear with disjoint lane masks. Both VDUAL operations read before either writes.

For VDP3/4, VMAD3/4, VCOMP, VMOV variants, VPCK and bitwise repeats, `gxp_repeat_operation` estimates one iteration using the decoded register banks and repeat controls. The analyzer propagates the last SMLSI instruction across branches and loops. Conflicting incoming controls, unsupported address changes and call continuations invalidate that state until a new SMLSI. An unresolved repeated destination or unsupported repeated instruction stops the search. The listing uses `iterations=0->1` when iteration zero supplies iteration one. A same-block dependency through a previous loop pass is marked `loop-carried`.

Pass the results of `gxp_control_flow` to `gxp_dependencies` with one `GxpDependencyScratch` entry per instruction. The visitor receives one `GxpDependency` at a time in reader order. Copy it to retain it. Bits 0 through 3 of `lanes` correspond to xyzw. The `writer_iteration` and `reader_iteration` indices start at zero. Rebuild callers when updating the header because the scratch and edge layouts changed.

These estimates use logical components within a decoded register base. Packed formats, aliases between differently numbered bases, indexed addresses, predicate correlations and memory aliases remain unresolved. Unknown and partial instructions stop a search. Calls propagate into their targets, but continuation edges stop the search because callee writes and return targets remain unresolved. A read without a reported writer can indicate an external input or a gap in the analysis.

## Dual issue, bitwise operations and repeats

VDUAL prints two operations separated by `||`. Both share the encoded source slots. Read both sets of operands before considering either destination written. A dual word counts once.

Use `gxp_decode_dual` to inspect a pair without parsing the listing. Pass the same stream used for `gxp_disasm` so secondary register aliases are preserved.

```c
GxpDual pair;
if (gxp_decode_dual(instruction.word, stream, &pair)) {
    for (unsigned i = 0; i < 2; ++i) {
        const GxpDualOperation *op = &pair.operations[i];
        printf("%s writes %s (mask 0x%x)\n", op->mnemonic, op->dst, (unsigned)op->write_mask);
    }
}
```

Each operation has up to three sources. A slot identifies an input path, so two distinct slots can select the same register. The `reg` field gives its displayed name. Mask bits 0 through 3 select x through w. The predicate stays on the parent instruction. A zero return clears the pair and leaves the original word available for inspection.

Synthetic tests cover all 16 × 16 opcode combinations, four source configurations and both destination routes for the three-component encoding. Separate four-component cases check masks, modifiers and register aliasing. These tests check decoding only. Execution on hardware still needs verification.

The bitwise family includes AND, OR, XOR, SHL, ROL, SHR and ASR. Immediate values include the encoded rotation and inversion. For register sources, `~rol(r4,1)` means rotate r4 left by one bit, then invert.

SMLSI sets four address controls in destination, source 0, source 1 and source 2 order. Each control is a signed step or a four-entry swizzle. After SMLSI, compatible repeated instructions show one row of slot offsets per iteration, including the initial operation. For example, `repeat=1` gives two rows. The listing cycles swizzle entries after four iterations, an assumption still to verify on hardware. Offsets precede bank scaling and include unused slots. They are not final register numbers.

## Library API

Call `gxp_disasm(program.primary, GXP_PRIMARY, index, &instruction)` or use `program.secondary` with `GXP_SECONDARY`. Each index selects eight bytes. A successful call returns a word even when its status is `GXP_USSE_UNKNOWN`. Check the return value before using the result.

For the optional repeat annotations, zero-initialize a separate `GxpRepeatState` for each stream and call `gxp_update_repeats` on every decoded word in order. Use only the returned number of rows. Branches, returns, unknown words and SMBO invalidate the tracked SMLSI state.

Call `gxp_repeat_registers` after each update with a buffer of 16 `GxpRepeatRow` entries, even when the update returned zero. This function has its own row count and supports the default unit stride before SMLSI. The CLI exposes these rows with `disasm FILE.gxp --expand-repeats`. Unused slots and immediates are omitted. The original word still supplies the predicate, modifiers and source swizzles.

The estimates follow Vita3K's [repeat rules](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/include/shader/usse_translator.h#L126), [vector arithmetic](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/alu.cpp#L336) and [move and pack multipliers](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/data.cpp#L430). VDP rotates the write mask on a fixed destination. VMAD3/4 and VDP modes 0, 1 and 2 advance external registers, internal registers or both. Mode 3 uses slot controls. Floating-point moves and floating-point pack sources scale external steps by two. Bitwise steps use single words. [VCOMP](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/alu.cpp#L596-L685) advances external destination and source 1 by pairs of words using eight-bit register addresses.

Register estimates use `?` for invalidated slot controls, out-of-range indices and swizzled iterations beyond the four encoded selectors. Indexed operands still need runtime index values. The listing follows file order and does not resolve control-flow joins or simulate execution. Hardware verification remains open.

## References

- The Vita Development Wiki's [SGX543 instruction tables](https://wiki.henkaku.xyz/vita/SGX543) describe predicates, register encodings and dual-operation swizzles.
- Vita3K documents [instruction layouts](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_translator_entry.cpp), [register decoding](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_decode_helpers.cpp), [dual operations](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/alu.cpp), [bitwise operations](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/ialu.cpp) and [SMLSI](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/special.cpp).
- [psp2spvc's instruction encoder](https://github.com/1whatleytay/psp2spvc/blob/master/src/gxp/src/instructions.cpp) supplies the EMIT register, target, task, sideband and partition fields.
- [open-shacccg](https://github.com/frangarcj/open-shacccg/blob/main/src/usse/usse.cpp) provides control classification and comparison encodings.
- Vita3K also describes [texture sampling](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/texture.cpp), [moves, packing and memory](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/data.cpp) and [branch offsets](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_program_analyzer.cpp).

## Compiler encoding notes

The desktop compiler uses two address scales for the internal registers in the tested color multiply-add sequence. VPCK F32 destinations 124-126 and VMUL F32 destinations 60-62 address i0-i2. VMAD2.F16 reads these internal vectors with identity swizzles and writes packed pa0 with mask 0x5. A combined color iterator and non-dependent texture query consumes eight primary words, with the color first and the query result second. See the [compiler comparisons](COMPILER.md#local-comparison-results).

A repeated VMAD3 in mode 0 writes the next internal register in each iteration and reads its internal factor from the same one. For repeated VDP3 and VDP4, bit 53 is clear and bits 6-17 hold the matrix operand swizzle. Mode 0 advances the matrix source by four words per iteration and leaves the internal vector fixed. The write mask rotates by one component per result. A repeat field of 3 produces four results. The compiler uses the xyz1 internal swizzle for homogeneous points and a three-component dot for directions.

The secondary program executes before primary code even though the CLI lists primary first. The compiler reserves the uniform and literal ranges before allocating scratch words. In the secondary program the PA register code addresses the secondary attributes that primary code reads. The R and O codes do not alias them. The last secondary instruction carries the end bit.

The [dual-issue encoder](../src/compiler/dual.hpp) supports five F32 pairs. Both operations read the pre-issue register values. The decoder-based arithmetic test evaluates both results before applying either write.

| Primary operation | Paired operation | Register dependency |
| --- | --- | --- |
| VMOV | VSSQ | Load a uniform vector while reducing the normal in i1 |
| VMUL | VADD | Scale the normal and replace i2 with the difference of two vectors |
| FRSQ | VMOV | Read i0.x before loading a matrix row into i0 |
| VMUL | VMOV | Read i1.x before loading another row into i1 |
| FEXP | VDP | Replace the exponent input in i0 while writing a scalar dot to a reusable primary attribute |

For the overlapping row loads, the vector destination aliases use paired addresses 124 and 125. Ordinary VMUL uses 60 and 61 for the same internal registers. A scalar VDUAL destination in the primary attribute bank uses word addressing.

The inverse-lighting secondary program uses another F32 dual-issue form. VMAD subtracts products to complete a minor in i0 while VMOV preserves two components of the rotated row for the determinant. In this stream, PA encodings address secondary attributes. The view matrix can be transposed in place after its last cofactor use. SMLSI controls repeated moves and packs during the transpose. Literal indices are relative to container 19, including when padding separates the last uniform from the first literal.
