#include "terms.h"
#include <string.h>

/* The stages in order. Errors leave through cg_fail. */
static void compile(Cg *cg, const char *name, void *output, size_t capacity, size_t *size) {
    Graph graph = {0};
    Program p = {0};
    p.cg = cg;
    p.graph = &graph;
    cg_tokenize(cg);
    cg_parse(cg);
    cg_lower(cg,&graph,"main");
    cg_terms(&p);
    cg_rewrite(&p);
    cg_fold_matrices(&p);
    cg_trim(&p);
    cg_outputs(&p);
    cg_select(&p);
    cg_layout(&p);
    cg_assign(&p);
    cg_write(&p,name,output,capacity,size);
}

/* The state lies in the workspace, where a longjmp leaves it intact. */
static GxpResult attempt(Cg *cg, const Cg *first, const char *name, void *output, size_t capacity, size_t *size) {
    jmp_buf stop;
    *cg = *first;
    cg->stop = &stop;
    if (setjmp(stop)) return cg->result;
    compile(cg,name,output,capacity,size);
    return GXP_SUCCESS;
}

/* Repeats the attempt with what it has learned. */
static GxpResult attempt_all(Cg *cg, Cg *first, const char *name, void *output, size_t capacity, size_t *size) {
    uint8_t single = first->hints.single;
    GxpResult result = attempt(cg,first,name,output,capacity,size);
    while (cg->hints.changed || (result != GXP_SUCCESS && first->hints.learned && !first->hints.settled)) {
        if (result == GXP_SUCCESS && first->hints.learned < 12) first->hints = cg->hints;
        else {
            int plain = first->hints.floated && !first->hints.plain && !first->hints.settled;
            memset(&first->hints,0,sizeof first->hints);
            if (plain) first->hints.plain = 1; /* once more without the floats that it has learned */
            else first->hints.settled = 1; /* nothing of it helps */
            first->hints.single = single;
        }
        ++first->hints.learned;
        first->hints.changed = 0;
        result = attempt(cg,first,name,output,capacity,size);
    }
    return result;
}

GxpResult gxp_compile_cg_sdk(GxpStage stage, const char *source, size_t length, const char *source_name,
                             void *memory, size_t memory_size, void *output, size_t capacity,
                             size_t *size, size_t *error_offset, const char **message) {
    if (size) *size = 0;
    if (error_offset) *error_offset = 0;
    if (message) *message = NULL;
    if (!source || !length || length > UINT32_MAX/2 || !source_name || !*source_name || !size || !memory || (!output && capacity) ||
        (stage != GXP_STAGE_VERTEX && stage != GXP_STAGE_FRAGMENT)) return GXP_INVALID_ARGUMENT;
    if (memory_size < 2*sizeof(Cg)) return GXP_INSUFFICIENT_MEMORY;
    uint8_t *start = memory;
    size_t skip = (size_t)((16u-((uintptr_t)start & 15u)) & 15u);
    Cg *cg = (Cg *)(void *)(start+skip);
    Cg first;
    memset(&first,0,sizeof first);
    first.memory = start+skip;
    first.capacity = memory_size-skip;
    first.used = sizeof first;
    first.error_offset = SIZE_MAX;
    first.source = source;
    first.length = length;
    first.fragment = stage == GXP_STAGE_FRAGMENT;
    GxpResult result = attempt_all(cg,&first,source_name,output,capacity,size);
    for (uint8_t single = 1; result != GXP_SUCCESS && single <= (first.fragment ? 1 : 2); ++single) {
        memset(&first.hints,0,sizeof first.hints);
        first.hints.single = single;
        result = attempt_all(cg,&first,source_name,output,capacity,size);
    }
    if (result != GXP_SUCCESS) {
        *size = 0;
        if (error_offset) *error_offset = cg->error_offset;
        if (message) *message = cg->message;
        return result;
    }
    return !output || capacity < *size ? GXP_INSUFFICIENT_STORAGE : GXP_SUCCESS;
}
