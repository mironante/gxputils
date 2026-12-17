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

- **Decoded** means the decoder can display the main operands for the selected format. This includes immediate PHAS, NOP, vector arithmetic, dot products, unconditional moves, and packs from F32.
- **Partial** marks incomplete operand decoding. Examples include VDUAL, SMLSI, SMBO, BR, SMP, selected bitwise operations, conditional moves and additional pack formats.
- **Unknown** keeps the original word and prints `.word`. Unsupported instructions do not stop the listing.

The listing displays encoded repeat counts and modes without applying state changes to later instructions. It omits some scheduling and control flags. Counts measure display coverage only. The decoder does not validate instruction legality, reconstruct control flow or produce reassemblable source.

## Library API

Call `gxp_disasm(program.primary, GXP_PRIMARY, index, &instruction)` or use `program.secondary` with `GXP_SECONDARY`. Each index selects eight bytes. A successful call returns a word even when its status is `GXP_USSE_UNKNOWN`. Check the return value before using the result.

Field and register references include Vita3K's [instruction layouts](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_translator_entry.cpp), [register decoding](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/usse_decode_helpers.cpp) and [vector operations](https://github.com/Vita3K/Vita3K/blob/master/vita3k/shader/src/translator/alu.cpp).
