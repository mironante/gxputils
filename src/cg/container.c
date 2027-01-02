#include "terms.h"
#include <string.h>

/* Writes the GXP file, see docs/GXP_FORMAT.md. */

typedef struct {
    uint8_t *data;      /* NULL while the size is measured */
    size_t size;
} Writer;

static void put(Writer *w, size_t at, uint32_t value) {
    if (!w->data) return;
    for (unsigned i = 0; i < 4; ++i) w->data[at+i] = (uint8_t)(value>>8*i);
}
static void add(Writer *w, uint32_t value) {
    put(w,w->size,value);
    w->size += 4;
}
/* The field holds the distance to the end of the data so far. */
static void point(Writer *w, size_t field) { put(w,field,(uint32_t)(w->size-field)); }

static uint32_t fletcher(uint32_t state, const void *data, size_t bytes) {
    const uint8_t *p = data;
    uint32_t a = state & 65535u, b = state>>16;
    while (bytes) {
        uint32_t word = *p++;
        if (--bytes) { word |= (uint32_t)*p++<<8; --bytes; }
        a += word;
        a = (a & 65535u)+(a>>16);
        b += a;
        b = (b & 65535u)+(b>>16);
    }
    return a | b<<16;
}

/* Identifies the source, its name, the options and the entry function. */
static uint32_t source_id(const Cg *cg, const char *name) {
    static const uint8_t options[28] = {[4] = 1, [24] = 3};
    uint32_t id = fletcher(0xdeadbabeu,cg->source,cg->length);
    id = fletcher(id,name,strlen(name));
    id = fletcher(id,options,sizeof options);
    return fletcher(id,"main",4);
}

/* The begin of a phase. */
static int is_phase(uint64_t word) { return word>>48 == 0xfa44; }

static void add_words(Writer *w, const Words *code) {
    for (uint32_t i = 0; i < code->count; ++i) {
        add(w,(uint32_t)code->items[i]);
        add(w,(uint32_t)(code->items[i]>>32));
    }
}

/* Returns the size of the file, which is only written with out. */
static size_t write_file(Program *p, const Words *early, const Words *main, const char *name, uint8_t *out) {
    Writer state = {out,0}, *w = &state;
    /* These words cannot carry the end of the program. */
    uint32_t last = p->cg->fragment ? main->count : main->count-1, open = 0;
    if (last) {
        unsigned code = (unsigned)(main->items[last-1]>>59);
        open = code <= 2 || (code == 31 && last > 1);
    }
    for (unsigned i = 0; i < 0x9c/4; ++i) add(w,0);
    put(w,0x00,0x505847);
    put(w,0x04,0x03500501);
    unsigned branches = 0;
    for (uint32_t i = 0, equal = 0; i < main->count; ++i) { /* those that differ between the pixels of a draw */
        uint64_t word = main->items[i];
        if (word>>59 == 9 || word>>59 == 15) equal = (uint32_t)(word>>53) & 1;
        if (word>>59 == 31 && (word>>38 & 0x3ffff) == 1 && word>>56 & 7 && !equal) branches = 1;
    }
    put(w,0x14,p->flags | 0x180000 | open<<2 | branches<<1);
    uint32_t access = p->uniform_words ? 1u<<28 : 0;
    for (uint32_t i = 0; i < p->buffers.count; ++i) access |= 2u<<2*p->buffers.items[i].slot;
    put(w,0x18,access);
    put(w,0x1c,p->texture_flags[0]);
    put(w,0x20,p->texture_flags[1]);
    unsigned extra = p->sampler_words+p->pool.count, secondary = p->uniform_words+extra;
    if (p->secondary_used > secondary) secondary = p->secondary_used;
    put(w,0x30,p->primary_words | secondary<<16);
    put(w,0x34,p->temporaries);
    uint32_t phases = 0;
    for (uint32_t i = 0; i < main->count; ++i) phases += is_phase(main->items[i]);
    put(w,0x38,phases<<16);
    put(w,0x64,p->uniform_words);
    put(w,0x6c,13276u<<4);
    point(w,0x2c);
    if (p->cg->fragment) {
        add(w,0);
        add(w,0);
        add(w,(p->color && !p->cg->native ? p->color->index : 0u) | 0x04010000); /* four halves */
        add(w,p->descriptors.count | p->query_count<<16);
        add(w,4);
        for (uint32_t i = 0; i < p->descriptors.count; ++i) for (unsigned k = 0; k < 4; ++k) add(w,p->descriptors.items[i].word[k]);
    } else for (unsigned i = 0; i < 8; ++i) add(w,p->interface_words[i]);
    put(w,0x44,early->count);
    point(w,0x48);
    add_words(w,early);
    point(w,0x4c);
    for (uint32_t i = 0; i < main->count; ++i) if (is_phase(main->items[i])) add(w,i);
    put(w,0x3c,main->count);
    point(w,0x40);
    add_words(w,main);
    put(w,0x70,p->pool.count-p->buffers.count);
    point(w,0x74);
    for (uint32_t i = 0; i < p->pool.count; ++i) {
        int kills = p->fixed_words > p->buffers.count;
        uint32_t k = kills ? (i+1)%p->pool.count : i; /* the word of a discard comes last in the list */
        if (k >= (uint32_t)kills && k < p->fixed_words) continue; /* the addresses of buffers */
        add(w,k < p->reserved_words ? k : p->sampler_words+k);
        add(w,p->pool.items[k]);
    }
    point(w,0x68);
    put(w,0x80,p->sampler_words);
    point(w,0x84);
    for (uint32_t i = 0; i < p->samplers.count; ++i) for (unsigned k = 0; k < 4; ++k) add(w,(4u*p->samplers.items[i]+k) | (p->reserved_words+4*i+k)<<16);
    put(w,0x5c,extra);
    put(w,0x90,(p->uniform_words != 0)+(extra != 0));
    point(w,0x94);
    point(w,0x8c);
    if (p->uniform_words) { add(w,14); add(w,p->uniform_words<<16); }
    if (extra) { add(w,19); add(w,p->uniform_words | extra<<16); }
    point(w,0x7c);
    put(w,0x78,p->buffers.count);
    for (uint32_t slot = 0; slot < 14; ++slot) for (uint32_t i = 0; i < p->buffers.count; ++i) if (p->buffers.items[i].slot == slot) { add(w,slot | (p->fixed_words-p->buffers.count+i)<<16); add(w,0xfffffffcu); }
    put(w,0x24,p->records.count);
    point(w,0x28);
    size_t table = w->size;
    for (uint32_t i = 0; i < p->records.count; ++i) {
        const Record *r = p->records.items+i;
        add(w,0);
        add(w,r->flags);
        add(w,r->count);
        add(w,(uint32_t)r->resource);
    }
    if (p->texture_flags[0] | p->texture_flags[1]) {
        point(w,0x98);
        for (unsigned i = 0; i < 16; i += 2) add(w,p->query_table[i] | (uint32_t)p->query_table[i+1]<<16);
    }
    size_t names = w->size;
    for (uint32_t i = 0; i < p->records.count; ++i) {
        const Name *n = p->records.items[i].name;
        size_t at = table+16*i;
        if (!n->length) continue; /* the record of a buffer */
        put(w,at,(uint32_t)(names-at));
        names += n->length+1;
    }
    size_t total = (names+3) & ~(size_t)3;
    if (!out) return total;
    memset(out+w->size,0,total-w->size);
    size_t at = w->size;
    for (uint32_t i = 0; i < p->records.count; ++i) {
        const Name *n = p->records.items[i].name;
        if (!n->length) continue;
        memcpy(out+at,n->text,n->length);
        at += n->length+1;
    }
    put(w,0x08,(uint32_t)names);
    put(w,0x0c,fletcher(0xffffffffu,out,total));
    put(w,0x10,source_id(p->cg,name));
    return total;
}

void cg_write(Program *p, const char *name, uint8_t *out, size_t capacity, size_t *size) {
    Words main = {0}, early = {0};
    if (p->early_code.count) cg_encode(p->cg,&p->early_code,1,&early);
    for (uint32_t i = 0; i < p->main_code.count; ++i) if (p->main_code.items[i].op == MOP_KILL) p->main_code.items[i].src->index = (uint16_t)p->uniform_words; /* the word of the discard */
    cg_encode(p->cg,&p->main_code,0,&main);
    *size = write_file(p,&early,&main,name,NULL);
    if (out && *size <= capacity) write_file(p,&early,&main,name,out);
}
