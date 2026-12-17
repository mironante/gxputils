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
| 9, 15 | VTST, VTSTMSK | ALU operation, sign and zero tests, destination predicate or mask, channel and write enable |
| 10–13 | AND, OR, XOR, SHL, ROL, SHR, ASR | U16/U32, immediate and register operands |
| 14 | RLP | Partial. The wiki gives the U32 mnemonic and predicate only |
| 16–18 | SOP2, SOP3, SOP2M | Separate color and alpha operations, selector and modifier fields, masked destination |
| 19–21 | I8MAD, I16MAD, I32MAD | Integer multiply-add with format, saturation, source selectors and repeat fields |
| 22–24, 27 | Reserved | Preserved as raw words |
| 25 | I8MAD2 | Partial. The wiki identifies U8, saturation and predicate. Vita3K provides no operand layout |
| 26 | I32MAD2 | Signedness, source negation, SN selector and repeat count |
| 28 | SMP | 1D, 2D and cube coordinates, sampler, LOD mode, conversion, gather and info modes |
| 29–30 | LDA, LDL, LDT, STA, STL, STT | Width, operands, address mode, fetch count and cache fields |
| 31 | PHAS, NOP, BA, BR, RET, EMIT, SMLSI, SMBO, KILL, LIMM, DEPTHF, PCOEFF, PTOFF | PCOEFF and PTOFF are partial. Unrecognized special words retain SPEC selectors |

### Reading the reference differences

The [SGX543 wiki](https://wiki.henkaku.xyz/vita/SGX543) describes groups 9 and 15 as illegal. [Vita3K's comparison decoder](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/branch_cond.cpp) implements those groups and [open-shacccg's public test vectors](https://github.com/frangarcj/open-shacccg/blob/main/tests/test_usse.cpp) include VTST words. This decoder uses the more specific layouts. Unknown ALU selectors retain their group and operation numbers.

The disassembler uses instruction names from the encoding where a tool might print a simplified operation. For example, a pack with identical types still prints VPCK. A relative BR uses a signed 20-bit instruction offset from the current instruction. The absolute form BA displays the unsigned address. A link save is shown as `savelink`.

For texture and memory operations the printed registers describe encoded slots. A shader's external sampler metadata and execution state determine how these operands are used. For SOP instructions the modifier fields follow the encoded selector order. A numeric selector is not a reconstructed blend expression.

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

The estimates follow Vita3K's [repeat rules](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/include/shader/usse_translator.h#L126), [vector arithmetic](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/alu.cpp#L336) and [move and pack multipliers](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/data.cpp#L430). VDP rotates the write mask on a fixed destination. VMAD3/4 and VDP modes 0, 1 and 2 advance external registers, internal registers or both. Mode 3 uses slot controls. Floating-point moves and floating-point pack sources scale external steps by two. Bitwise steps use single words.

Register estimates use `?` for invalidated slot controls, out-of-range indices and swizzled iterations beyond the four encoded selectors. Indexed operands still need runtime index values. The listing follows file order and does not resolve control-flow joins or simulate execution. Hardware verification remains open.

## References

- The Vita Development Wiki's [SGX543 instruction tables](https://wiki.henkaku.xyz/vita/SGX543) describe predicates, register encodings and dual-operation swizzles.
- Vita3K documents [instruction layouts](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_translator_entry.cpp), [register decoding](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_decode_helpers.cpp), [dual operations](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/alu.cpp), [bitwise operations](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/ialu.cpp) and [SMLSI](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/special.cpp).
- [psp2spvc's instruction encoder](https://github.com/1whatleytay/psp2spvc/blob/master/src/gxp/src/instructions.cpp) supplies the EMIT register, target, task, sideband and partition fields.
- [open-shacccg](https://github.com/frangarcj/open-shacccg/blob/main/src/usse/usse.cpp) provides control classification and comparison encodings.
- Vita3K also describes [texture sampling](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/texture.cpp), [moves, packing and memory](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/data.cpp) and [branch offsets](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_program_analyzer.cpp).
