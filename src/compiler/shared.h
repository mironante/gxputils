/* Internal interface for the vendored desktop compiler. */
#pragma once
#include <gxp.h>

#ifdef __cplusplus
extern "C" {
#endif
GxpResult gxp_compile_extended_source(int glsl, GxpStage stage, const char *source, size_t length,
                                      void *output, size_t capacity, size_t *size);
#ifdef __cplusplus
}
#endif
