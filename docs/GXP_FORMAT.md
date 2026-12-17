# GXP 1.5 reader notes

All offsets below are hexadecimal byte positions. The current reader uses a 0x9c-byte header and little-endian fields. Relative offsets start at the offset field itself. The declared length excludes trailing padding.

| Location | Interpretation |
| --- | --- |
| 00–05 | GXP followed by a zero byte, major 1, minor 5 |
| 08 | Declared length in bytes (u32) |
| 14 | Bit 0 selects fragment when set and vertex when clear |
| 24 / 28 | Parameter count and relative table offset |
| 3c / 40 | Primary instruction count and relative start |
| 44 / 48 / 4c | Secondary instruction count, relative start and relative end |

Each USSE instruction occupies eight bytes. The reader exposes raw byte spans, including unaligned data. Parameter records occupy 16 bytes each.

| Record offset | Interpretation |
| --- | --- |
| 00 | Relative offset to a zero-terminated name after the table |
| 04 | Category in low nibble, type in high nibble |
| 05 | Component count in low nibble, container in high nibble |
| 06 / 07 | Semantic and semantic index |
| 08 / 0c | Array size and resource index (u32) |

For example, clear_f.gxp stores 0xa4 at 0x28. The first record begins at 0xcc, and its name begins 0x10 bytes later at 0xdc. The name terminator falls inside the declared 234 bytes. The file has two extra padding bytes.

These notes describe the sample layout and the checks implemented in [program.cpp](../src/program.cpp). See [Vita3K GXM types](https://github.com/Vita3K/Vita3K/blob/master/vita3k/gxm/include/gxm/types.h) and [VitaSDK GXM enums](https://github.com/vitasdk/vita-headers/blob/master/include/psp2/gxm.h) for field definitions.
