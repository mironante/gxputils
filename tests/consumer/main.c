#include <gxp.h>

/* Also links what the compiler takes from the C library. */
int main(void) {
    static const char source[] = "float4 main(float4 c : COLOR0) : COLOR { return sin(c); }";
    static unsigned char memory[1 << 21], file[4096];
    GxpProgram program;
    size_t size;
    if (gxp_parse(&program, NULL, 0) != GXP_TRUNCATED_HEADER) return 1;
    if (gxp_compile_cg_sdk(GXP_STAGE_FRAGMENT, source, sizeof source - 1, "sine.cg", memory, sizeof memory,
                           file, sizeof file, &size, NULL, NULL) != GXP_SUCCESS) return 2;
    return gxp_parse(&program, file, size) == GXP_SUCCESS ? 0 : 3;
}
