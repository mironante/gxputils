#include <gxp.h>

int main(void) {
    GxpProgram program;
    return gxp_parse(&program, NULL, 0) == GXP_TRUNCATED_HEADER ? 0 : 1;
}
