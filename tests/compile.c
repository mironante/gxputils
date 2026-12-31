#include <gxp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

/* The general compiler works in a caller's buffer that it may not leave or rely on. */
static int check_workspace(void) {
    static const char source[] =
        "uniform sampler2D map; uniform float4 tint; uniform float level;\n"
        "float4 main(float4 c:COLOR0, float2 uv:TEXCOORD0, float x:TEXCOORD1):COLOR {\n"
        "    float4 t = tex2D(map,uv); float4 g = t*c; if (x > level) g.xyz *= tint.xyz;\n"
        "    return float4(g.xyz*(1-x)+0.3, x > level ? t.w : 0); }";
    const size_t length = sizeof source - 1, room = (size_t)1 << 22;
    unsigned char *memory = malloc(room), first[4096], again[4096];
    size_t size, other, pos;
    const char *message;
    GxpProgram program;
    CHECK(memory);
    #define COMPILE(text, n, name, space, out, capacity, result) \
        gxp_compile_cg_sdk(GXP_STAGE_FRAGMENT,text,n,name,memory,space,out,capacity,result,&pos,&message)
    CHECK(COMPILE(NULL,0,"a.cg",room,first,sizeof first,&size) == GXP_INVALID_ARGUMENT);
    CHECK(COMPILE(source,length,NULL,room,first,sizeof first,&size) == GXP_INVALID_ARGUMENT);
    CHECK(COMPILE(source,length,"",room,first,sizeof first,&size) == GXP_INVALID_ARGUMENT);
    CHECK(COMPILE(source,length,"a.cg",room,NULL,1,&size) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_compile_cg_sdk(GXP_STAGE_FRAGMENT,source,length,"a.cg",NULL,0,first,sizeof first,&size,&pos,&message) == GXP_INVALID_ARGUMENT);
    memset(memory,0xa5,room);
    CHECK(COMPILE(source,length,"a.cg",room,NULL,0,&size) == GXP_INSUFFICIENT_STORAGE && size && size <= sizeof first);
    memset(first,0xaa,sizeof first);
    CHECK(COMPILE(source,length,"a.cg",room,first,size-1,&other) == GXP_INSUFFICIENT_STORAGE && other == size && first[0] == 0xaa);
    CHECK(COMPILE(source,length,"a.cg",room,first,size,&other) == GXP_SUCCESS && other == size && !message);
    CHECK(gxp_parse(&program,first,size) == GXP_SUCCESS && program.stage == GXP_STAGE_FRAGMENT);
    /* The same bytes whatever the buffer held and however it is aligned. */
    memset(memory,0,room);
    CHECK(gxp_compile_cg_sdk(GXP_STAGE_FRAGMENT,source,length,"a.cg",memory+3,room-3,again,sizeof again,&other,NULL,NULL) == GXP_SUCCESS);
    CHECK(other == size && !memcmp(first,again,size));
    CHECK(COMPILE(source,length,"b.cg",room,again,sizeof again,&other) == GXP_SUCCESS && other == size && memcmp(first,again,size));
    /* Every size either suffices or is reported, and nothing behind it is touched. */
    size_t enough = 0;
    for (size_t space = 0; space < room && !enough; space += space/16+61) {
        memset(memory+space,0x5c,16);
        GxpResult result = COMPILE(source,length,"a.cg",space,again,sizeof again,&other);
        for (unsigned i = 0; i < 16; ++i) CHECK(memory[space+i] == 0x5c);
        CHECK(result == GXP_SUCCESS || (result == GXP_INSUFFICIENT_MEMORY && !other));
        if (result == GXP_SUCCESS) enough = space;
    }
    CHECK(enough && other == size && !memcmp(first,again,size));
    /* A source that ends early names a place in it, or none. */
    for (size_t n = 1; n < length; ++n) {
        CHECK(COMPILE(source,n,"a.cg",room,again,sizeof again,&other) == GXP_UNSUPPORTED_SOURCE);
        CHECK(!other && message && *message && (pos <= n || pos == SIZE_MAX));
    }
    static const char unknown[] = "float4 main(float4 c:COLOR0):COLOR { return c*other; }";
    CHECK(COMPILE(unknown,sizeof unknown-1,"a.cg",room,again,sizeof again,&other) == GXP_UNSUPPORTED_SOURCE);
    CHECK(pos < sizeof unknown && !strncmp(unknown+pos,"other",5));
    #undef COMPILE
    free(memory);
    return 0;
}

/* Conditions on bool and int uniforms: the products that run for given values, with the decoded tests of the program. */
typedef struct { const char *name; uint32_t value; } Setting;
typedef struct {
    const Setting *settings;
    uint32_t value[256];
    uint8_t known[256];
    unsigned lanes;
    int p0, bad;
} Switches;
static void bind_switch(const GxpBinding *b, void *context) {
    Switches *s = context;
    if (b->bank != GXP_BANK_SECONDARY || b->first >= 256) return;
    if (b->kind == GXP_BIND_LITERAL) { s->value[b->first] = b->literal_bits; s->known[b->first] = 1; }
    for (const Setting *x = s->settings; b->kind == GXP_BIND_PARAMETER && x->name; ++x)
        if (!strcmp(b->parameter.name,x->name)) { s->value[b->first] = x->value; s->known[b->first] = 1; }
}
static void run_switch(uint32_t block, uint32_t pc, const GxpIrPacket *ir, void *context) {
    Switches *s = context;
    (void)block; (void)pc;
    int allowed = ir->condition == GXP_PRED_ALWAYS || (ir->condition == GXP_PRED_P0 && s->p0) || (ir->condition == GXP_PRED_NOT_P0 && !s->p0);
    if (ir->condition != GXP_PRED_ALWAYS && ir->condition != GXP_PRED_P0 && ir->condition != GXP_PRED_NOT_P0) s->bad = 1;
    for (unsigned k = 0; k < ir->operation_count && allowed; ++k) {
        const GxpIrOperation *op = ir->operations+k;
        if (op->kind == GXP_IR_BRANCH) s->bad = 1;
        for (unsigned l = 0; l < 4; ++l) s->lanes += op->kind == GXP_IR_MUL && op->write_mask>>l & 1; /* a product is computed at once or by halves */
        if (op->kind != GXP_IR_TEST) continue;
        const GxpOperand *a = op->sources, *b = op->sources+1;
        if (a->bank != GXP_BANK_SECONDARY || b->bank != GXP_BANK_SECONDARY || a->value >= 256 || b->value >= 256 || !s->known[a->value] || !s->known[b->value]) { s->bad = 1; return; }
        int equal = s->value[a->value] == s->value[b->value];
        if (op->details.test.sign || (op->details.test.zero != 1 && op->details.test.zero != 2)) s->bad = 1; /* equal or not */
        s->p0 = op->details.test.zero == 1 ? equal : !equal;
    }
}
static int count_products(const char *body, uint32_t on, uint32_t alt, uint32_t mode) {
    const Setting settings[] = {{"on",on},{"alt",alt},{"mode",mode},{NULL,0}};
    char source[512];
    unsigned char program_bytes[4096];
    size_t size, room = (size_t)1 << 22, count;
    void *memory = malloc(room);
    GxpBasicBlock blocks[64];
    GxpDependencyScratch scratch[64];
    GxpProgram program;
    Switches s = {0};
    s.settings = settings;
    snprintf(source,sizeof source,"float4 main(float4 c:COLOR0, uniform float4 u, uniform bool on, uniform bool alt, uniform int mode):COLOR { float4 g=c; %s return g; }",body);
    int good = memory && gxp_compile_cg_sdk(GXP_STAGE_FRAGMENT,source,strlen(source),"a.cg",memory,room,program_bytes,sizeof program_bytes,&size,NULL,NULL) == GXP_SUCCESS &&
        gxp_parse(&program,program_bytes,size) == GXP_SUCCESS && gxp_visit_bindings(&program,bind_switch,&s) == GXP_SUCCESS &&
        gxp_control_flow(program.primary,GXP_PRIMARY,blocks,64,&count) == GXP_SUCCESS &&
        gxp_visit_ir(program.primary,GXP_PRIMARY,blocks,count,scratch,64,run_switch,&s) == GXP_SUCCESS && !s.bad;
    free(memory);
    return good && !(s.lanes%4) ? (int)s.lanes/4 : -1;
}
static int check_switches(void) {
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t on = i & 1, alt = i>>1 & 1, mode = i>>2;
        CHECK(count_products("if (on) g=g*u; if (mode==2) g=g*u;",on,alt,mode) == (int)(on+(mode == 2)));
        CHECK(count_products("if (!on) g=g*u; if (mode!=0) g=g*u;",on,alt,mode) == (int)(!on+(mode != 0)));
        CHECK(count_products("if (mode==1 || mode==3) g=g*u;",on,alt,mode) == (int)(mode == 1 || mode == 3));
        CHECK(count_products("if (mode!=0 && mode!=2) g=g*u; if (alt) g=g*u;",on,alt,mode) == (int)((mode != 0 && mode != 2)+alt));
    }
    return 0;
}

int main(int argc, char **argv) {
    unsigned char output[8192];
    size_t n, pos;
    GxpProgram program;
    if (argc == 3 || argc == 4) {
        char source[8192];
        FILE *f = fopen(argv[1],"rb");
        CHECK(f);
        size_t length = fread(source,1,sizeof source,f);
        CHECK(feof(f) && !ferror(f));
        fclose(f);
        GxpStage stage = strcmp(argv[2],"vertex") ? GXP_STAGE_FRAGMENT : GXP_STAGE_VERTEX;
        CHECK((argc == 4 ? gxp_compile_glsl : gxp_compile_cg)(stage,source,length,output,sizeof output,&n,&pos) == GXP_SUCCESS);
        CHECK(gxp_parse(&program,output,n) == GXP_SUCCESS);
        for (size_t i = 0; i < n; ++i) printf("%02x",output[i]);
        return 0;
    }
    CHECK(!check_workspace());
    CHECK(!check_switches());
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
    /* The source name selects the SDK header, which stores a hash of it. */
    unsigned char named[8192];
    size_t named_size;
    CHECK(gxp_compile_cg_named(GXP_STAGE_VERTEX,source,length,NULL,named,sizeof named,&named_size,&pos) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_compile_cg_named(GXP_STAGE_VERTEX,source,length,"",named,sizeof named,&named_size,&pos) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_compile_cg_named(GXP_STAGE_VERTEX,source,length,"a.cg",output,sizeof output,&n,&pos) == GXP_SUCCESS);
    CHECK(gxp_compile_cg_named(GXP_STAGE_VERTEX,source,length,"b.cg",named,sizeof named,&named_size,&pos) == GXP_SUCCESS);
    CHECK(n == named_size && memcmp(output,named,n));
    CHECK(gxp_compile_cg_named(GXP_STAGE_VERTEX,source,length,"a.cg",named,sizeof named,&named_size,&pos) == GXP_SUCCESS);
    CHECK(n == named_size && !memcmp(output,named,n));
    const char *invalid[] = {
        "uniform float4x4 m; half4 main():COLOR{return m._m00_m14_m22_m33;}",
        "uniform float4x4 m; half4 main():COLOR{return m._11_22_m23_44;}",
        "uniform float4x4 m; half4 main():COLOR{return m._11_22_33_44_11;}",
        "uniform float4 a; half4 main():COLOR{float4 v=a;v[-1]=1;return v;}",
        "uniform float4 a; half4 main():COLOR{float4 v=a;v[31]=1;return v;}",
        "uniform float4 a; half4 main():COLOR{float4 v=a;v[4]=1;return v;}",
        "uniform float4 a; half4 main():COLOR{a[int(a.x)]=1;return a;}",
        "half4 main():COLOR{int a[2]={1};return float4(a[0]);}",
        "half4 main():COLOR{uint x=0x100000000u;return float4(x);}",
        "half4 main():COLOR{float4 x=float4(1.0);return float4(x[4u]);}",
        "half4 main():COLOR{float a=1.0&2;return float4(a);}",
        "half4 main():COLOR{int a=4294967296;return float4(a);}",
        "half4 main():COLOR{float a=1.0%2.0;return float4(a);}",
        "half4 main():COLOR{for(int i=0;i<1;++i){} return float4(i);}",
        "uniform float4 a[0]; half4 main():COLOR{return a[0];}",
        "uniform float4 a[31]; half4 main():COLOR{return a[0];}",
        "uniform float4 a[2]; half4 main():COLOR{return a[2];}",
        "uniform float4 a[30]; half4 main():COLOR{return a[0]*0.25;}",
        "uniform float4 a; half4 main():COLOR{return a*a[4];}",
        "uniform float4 a; half4 main():COLOR{return a*a[int(a.xy)];}",
        "uniform float4 a; half4 main():COLOR{int i=int(a.x); i=1.25; return a*i;}",
        "half4 main():COLOR{const float k=2.5; k=3.0; return float4(k);}",
        "half4 main():COLOR{return float4(2.0e);}",
        "half4 main():COLOR{return float4(1e39);}",
        "half4 main():COLOR{return float4(1e-50);}",
        "half4 main():COLOR{return float4(1.2.3);}",
        "uniform sampler2D s:TEXUNIT0; half4 main():COLOR{return tex2D(s,0.5);}",
        "uniform float4 a; half4 main():COLOR{float4 v=a; v.xx=a.xy; return v;}",
        "uniform float4 a; half4 main():COLOR{if(a.x>a.y) return a;}",
        "uniform float4 a; half4 main():COLOR{a.x=a.y; return a;}",
        "uniform float4 a; half4 main():COLOR{float v=a.x; return v.xyzw;}",
        "uniform float4 a; half4 main():COLOR{for(;a.x>a.y;){} return a;}",
        "uniform float4 a; half4 main():COLOR{return a+a.xy;}",
        "uniform float4 a; half4 main():COLOR{return a;} /*"
    };
    for (size_t i = 0; i < sizeof invalid/sizeof *invalid; ++i) {
        size_t len = strlen(invalid[i]);
        CHECK(gxp_compile_cg(GXP_STAGE_FRAGMENT,invalid[i],len,output,sizeof output,&n,&pos) == GXP_UNSUPPORTED_SOURCE);
        CHECK(!n && pos <= len);
    }
    const char *invalid_glsl[] = {
        "#version 450\nlayout(location=0) out vec4 c; void main(){}",
        "#version 450\nlayout(location=0) out vec4 c; void main(){if(1.0>0.0)c=vec4(1.0);}",
        "#version 450\nlayout(location=0) out vec4 c; void main(){return;}",
        "#version 450\nlayout(location=0) out vec4 c; void main(){c=vec2(1.0);}",
        "#version 450\nlayout(location=0) out vec4 c; void main(){c=float4(1.0);}",
        "#version 450\nlayout(location=0) out vec4 c; layout(location=0) out vec4 b;"
        "void main(){c=vec4(1.0);}",
        "#version 450\nlayout(binding=17) uniform U{mat4 m;}; layout(location=0) out vec4 c;"
        "void main(){c=m*vec4(1.0);}",
        "#version 450\nlayout(set=1,binding=17) uniform U{vec4 v;}; layout(location=0) out vec4 c;"
        "void main(){c=v;}"
    };
    for (size_t i = 0; i < sizeof invalid_glsl/sizeof *invalid_glsl; ++i) {
        size_t len = strlen(invalid_glsl[i]);
        CHECK(gxp_compile_glsl(GXP_STAGE_FRAGMENT,invalid_glsl[i],len,output,sizeof output,&n,&pos)
              == GXP_UNSUPPORTED_SOURCE);
        CHECK(!n && pos <= len);
    }
    const char *glsl = "#version 450\nlayout(location=0) out vec4 c;"
                       "layout(std140,set=0,binding=17) uniform Block{vec4 value;};"
                       "void main(){c=value;}";
    CHECK(gxp_compile_glsl(GXP_STAGE_FRAGMENT,glsl,strlen(glsl),NULL,0,&n,&pos) == GXP_INSUFFICIENT_STORAGE);
    CHECK(n && n <= sizeof output);
    CHECK(gxp_compile_glsl(GXP_STAGE_FRAGMENT,glsl,strlen(glsl),output,n,&n,&pos) == GXP_SUCCESS);
    CHECK(gxp_parse(&program,output,n) == GXP_SUCCESS && program.stage == GXP_STAGE_FRAGMENT);
    return 0;
}
