#include <gxp.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(int argc, char **argv) {
    unsigned char output[1024];
    size_t n, pos;
    GxpProgram program;
    if (argc == 3) {
        char source[4096];
        FILE *f = fopen(argv[1],"rb");
        CHECK(f);
        size_t length = fread(source,1,sizeof source,f);
        CHECK(feof(f) && !ferror(f));
        fclose(f);
        GxpStage stage = strcmp(argv[2],"vertex") ? GXP_STAGE_FRAGMENT : GXP_STAGE_VERTEX;
        CHECK(gxp_compile_cg(stage,source,length,output,sizeof output,&n,&pos) == GXP_SUCCESS);
        CHECK(gxp_parse(&program,output,n) == GXP_SUCCESS);
        for (size_t i = 0; i < n; ++i) printf("%02x",output[i]);
        return 0;
    }
    const char *source = "/* renamed */ float4 main(float4 point:POSITION):POSITION{return point;}";
    size_t length = strlen(source);
    CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,source,length,NULL,0,&n,NULL) == GXP_INSUFFICIENT_STORAGE);
    CHECK(n > 0 && n <= sizeof output);
    memset(output,0xaa,sizeof output);
    CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,source,length,output,n-1,&n,NULL) == GXP_INSUFFICIENT_STORAGE);
    CHECK(output[0] == 0xaa);
    CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,source,length,output,n,&n,NULL) == GXP_SUCCESS);
    CHECK(gxp_parse(&program,output,n) == GXP_SUCCESS && program.primary.size == 24);
    GxpParameter p;
    CHECK(gxp_get_parameter(&program,0,&p) == GXP_SUCCESS && !strcmp(p.name,"point"));
    for (size_t i = 0; i < length; ++i) {
        CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,source,i,output,sizeof output,&n,&pos) == GXP_UNSUPPORTED_SOURCE);
        CHECK(!n && pos <= i);
    }
    CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,source,length+1,output,sizeof output,&n,&pos) == GXP_UNSUPPORTED_SOURCE);
    CHECK(pos == length);
    CHECK(gxp_compile_cg(GXP_STAGE_FRAGMENT,source,length,output,sizeof output,&n,&pos) == GXP_UNSUPPORTED_SOURCE);
    CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,NULL,0,output,sizeof output,&n,&pos) == GXP_INVALID_ARGUMENT);
    const char *bad = "float4 main(float4 a:POSITION):POSITION{return other;}";
    CHECK(gxp_compile_cg(GXP_STAGE_VERTEX,bad,strlen(bad),output,sizeof output,&n,&pos) == GXP_UNSUPPORTED_SOURCE);
    CHECK(!strncmp(bad+pos,"other",5));
    return 0;
}
