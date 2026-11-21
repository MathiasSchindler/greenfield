/*
 * Narrow Mach-O ARM64 linker. Container, rebase and CodeDirectory layout
 * follow newos/src/compiler/linker_macho.c (CC0); no SDK or system linker.
 */
#include "../shared/memory.h"
#include "../shared/darwin.h"
#include "sha256.h"

#define PAGE ((usize)16384)
#define BASE 0x100000000ull
#define MAX_OBJECTS 64
#define MAX_SECTIONS 256
#define MAX_IMAGE (128 * MiB)

enum { TEXT, CONST, CSTRING, DATA, BSS, GOT, GROUPS, IGNORED = 255 };
enum { PROF_NONE, PROF_COUNTS, PROF_DATA, PROF_NAMES };
typedef struct Object Object;
typedef struct Section Section;
typedef struct Atom {
    Section *section;
    usize start, size, output;
    bool live;
} Atom;
typedef struct Section {
    Object *object;
    Atom *atoms;
    usize atom_count;
    u64 addr, size;
    u32 offset, align, reloff, nreloc, flags, group, profile;
} Section;
struct Object {
    const char *path;
    u8 *bytes;
    usize size;
    Section *sections;
    u32 section_count, symoff, nsyms, stroff, strsize, flags;
};
typedef struct Global {
    const char *name;
    Object *object;
    u32 symbol;
} Global;
typedef struct Group { const char *name; usize start, size, align; u32 flags; } Group;
typedef struct Link {
    Arena *arena;
    Object objects[MAX_OBJECTS];
    u32 count;
    Global *globals;
    usize global_count;
    Group groups[GROUPS];
    usize got_count;
    Atom **queue;
    usize queue_count, relocation_count;
    u8 *image, *rebases;
    usize rebase_used, rebase_capacity;
    usize text_end, data_end, bss_end;
} Link;

static u32 r32(const u8 *p) {
    return (u32)p[0] | (u32)p[1]<<8 | (u32)p[2]<<16 | (u32)p[3]<<24;
}
static u64 r64(const u8 *p) { return r32(p) | (u64)r32(p + 4)<<32; }
static void w32(u8 *p, u32 n) {
    for (u32 i=0; i<4; i++) p[i]=(u8)(n>>(8*i));
}
static void w64(u8 *p, u64 n) { w32(p,(u32)n); w32(p+4,(u32)(n>>32)); }
static void big32(u8 *p, u32 n) {
    for (u32 i=0; i<4; i++) p[i]=(u8)(n>>(24-8*i));
}
static _Noreturn void invalid(const char *reason, const char *detail) {
    Out o = {0};
    out_text(&o, "linker: "); out_text(&o, reason);
    out_text(&o, ": "); out_text(&o, detail); out_char(&o,'\n'); out_flush(&o,2);
    process_exit(1);
}
static usize aligned(usize n, usize align) {
    usize result;
    if (!round_size(n, align, &result) || result > MAX_IMAGE)
        die("linker: image limit exceeded (128 MiB)");
    return result;
}
static bool fits(usize offset, usize size, usize total) {
    return offset <= total && size <= total-offset;
}
static void range(Object *o, usize offset, usize n) {
    if (!fits(offset,n,o->size)) invalid("truncated object",o->path);
}
static bool name_is(const u8 *p, const char *s) {
    usize i=0;
    for (; i<16 && s[i]; i++) if (p[i] != (u8)s[i]) return false;
    return i==16 || p[i]==0;
}
static void fixed_name(u8 *p, const char *s) {
    for (usize i=0;i<16 && s[i];i++) p[i]=(u8)s[i];
}
static u8 *symbol(Object *o,u32 i) {
    if (i>=o->nsyms) invalid("symbol index out of bounds",o->path);
    return o->bytes+o->symoff+(usize)i*16;
}
static const char *symbol_name(Object *o,const u8 *s) {
    u32 index=r32(s);
    if (index>=o->strsize) invalid("string index out of bounds",o->path);
    const u8 *text=o->bytes+o->stroff+index;
    for (usize i=0;i<o->strsize-index;i++)
        if (!text[i]) return (const char *)text;
    invalid("unterminated symbol name",o->path);
}
static Section *section(Object *o,u32 ordinal) {
    if (!ordinal || ordinal>o->section_count) invalid("section ordinal out of bounds",o->path);
    return &o->sections[ordinal-1];
}
static Atom *atom_at(Section *s,usize offset) {
    if (offset>s->size) invalid("reference outside section",s->object->path);
    for (usize i=s->atom_count;i;i--)
        if (offset>=s->atoms[i-1].start) return &s->atoms[i-1];
    invalid("section has no atoms",s->object->path);
}
typedef struct Reference { Atom *atom; usize offset; } Reference;
static Reference defined_reference(Object *o,u32 i,u64 addend) {
    u8 *s=symbol(o,i);
    if ((s[4]&0x0e)!=0x0e) invalid("unsupported symbol kind",symbol_name(o,s));
    Section *sec=section(o,s[5]);
    u64 value=r64(s+8);
    if (sec->group==IGNORED || value<sec->addr || value-sec->addr>sec->size)
        invalid("invalid defined symbol",symbol_name(o,s));
    usize offset=(usize)(value-sec->addr);
    Atom *a=atom_at(sec,offset);
    u64 target=(u64)offset+addend;
    if (target>sec->size) invalid("symbol addend outside section",symbol_name(o,s));
    if (target<a->start || target-a->start>a->size) a=atom_at(sec,(usize)target);
    return (Reference){a,(usize)target-a->start};
}
static Reference resolved_reference(Link *l,Object *o,u32 i,u64 addend) {
    u8 *s=symbol(o,i);
    if ((s[4]&0x0e)==0x0e) return defined_reference(o,i,addend);
    if ((s[4]&0x0e)!=0 || r64(s+8)) invalid("unsupported symbol kind",symbol_name(o,s));
    const char *name=symbol_name(o,s);
    static const char bounds[][21]={
        "_rt_pgo_counts_begin","_rt_pgo_counts_end",
        "_rt_pgo_data_begin","_rt_pgo_data_end",
        "_rt_pgo_names_begin","_rt_pgo_names_end"
    };
    for (u32 b=0;b<6;b++) {
        if (!text_equal(name,bounds[b])) continue;
        Section *found=0;
        for (u32 oi=0;oi<l->count;oi++)
            for (u32 si=0;si<l->objects[oi].section_count;si++) {
                Section *sec=&l->objects[oi].sections[si];
                if (sec->profile!=1+b/2) continue;
                if (found) invalid("PGO requires one merged section of each kind",name);
                found=sec;
            }
        if (!found || !found->size) invalid("missing PGO section",name);
        return (Reference){found->atoms,(b&1)?found->size:0};
    }
    for (usize j=0;j<l->global_count;j++)
        if (text_equal(name,l->globals[j].name))
            return defined_reference(l->globals[j].object,l->globals[j].symbol,addend);
    invalid("undefined symbol",name);
}
static u64 reference_value(Reference ref) {
    if (!ref.atom->live) die("linker: reference to a discarded atom");
    return BASE+ref.atom->output+ref.offset;
}
static u64 defined_value(Object *o,u32 i) {
    return reference_value(defined_reference(o,i,0));
}

static void read_object(Link *l,const char *path) {
    if (l->count==MAX_OBJECTS) die("linker: at most 64 objects");
    Object *o=&l->objects[l->count++];
    o->path=path;
    i64 fd=darwin_call(D_OPEN,(usize)path,0,0,0,0,0);
    if (fd<0) invalid("cannot open",path);
    i64 size=darwin_call(D_LSEEK,(u64)fd,0,2,0,0,0);
    if (size<32 || size>(i64)(64*MiB)) invalid("invalid object size",path);
    if (darwin_call(D_LSEEK,(u64)fd,0,0,0,0,0)<0) invalid("cannot seek",path);
    o->size=(usize)size;
    o->bytes=arena_alloc(l->arena,o->size,16);
    for (usize off=0;off<o->size;) {
        i64 n=darwin_call(D_READ,(u64)fd,(usize)(o->bytes+off),o->size-off,0,0,0);
        if (n==-4) continue;
        if (n<=0) invalid("cannot read complete object",path);
        off+=(usize)n;
    }
    if (darwin_call(D_CLOSE,(u64)fd,0,0,0,0,0)<0) invalid("cannot close",path);
    u8 *b=o->bytes;
    if (r32(b)==0xdec04342 || r32(b)==0x0b17c0de)
        invalid("LLVM bitcode requires the LTO build stage (make LTO=1)",path);
    if (r32(b)!=0xfeedfacf || r32(b+4)!=0x0100000c || r32(b+8)!=0 || r32(b+12)!=1)
        invalid("requires a thin Mach-O ARM64 relocatable object",path);
    u32 commands=r32(b+16), command_bytes=r32(b+20);
    o->flags=r32(b+24);
    range(o,32,command_bytes);
    o->sections=new_array(l->arena,Section,MAX_SECTIONS);
    usize off=32;
    for (u32 i=0;i<commands;i++) {
        if (!fits(off,8,32+(usize)command_bytes)) invalid("bad load commands",path);
        u32 type=r32(b+off), n=r32(b+off+4);
        if (n<8 || (n&7) || !fits(off,n,32+(usize)command_bytes))
            invalid("bad load command size",path);
        if (type==0x19) {
            if (n<72) invalid("bad segment command",path);
            u32 count=r32(b+off+64);
            if (count>MAX_SECTIONS-o->section_count || (u64)count*80>n-72)
                invalid("too many or truncated sections",path);
            for (u32 j=0;j<count;j++) {
                u8 *s=b+off+72+(usize)j*80;
                Section *sec=&o->sections[o->section_count++];
                sec->object=o;
                sec->addr=r64(s+32); sec->size=r64(s+40); sec->offset=r32(s+48);
                sec->align=r32(s+52); sec->reloff=r32(s+56);
                sec->nreloc=r32(s+60); sec->flags=r32(s+64); sec->group=IGNORED;
                if (sec->size>MAX_IMAGE || sec->align>16 || sec->addr>USIZE_MAX-sec->size)
                    invalid("unsupported section size/alignment",path);
                if (name_is(s+16,"__DWARF") ||
                    (name_is(s+16,"__LD") && name_is(s,"__compact_unwind")) ||
                    (name_is(s+16,"__LLVM") && name_is(s,"__cg_profile"))) continue;
                if (name_is(s+16,"__TEXT")) {
                    if (name_is(s,"__text")) sec->group=TEXT;
                    if (name_is(s,"__const") || name_is(s,"__literal4") ||
                        name_is(s,"__literal8") || name_is(s,"__literal16")) sec->group=CONST;
                    if (name_is(s,"__cstring")) sec->group=CSTRING;
                } else if (name_is(s+16,"__DATA")) {
                    if (name_is(s,"__data") || name_is(s,"__const")) sec->group=DATA;
                    if (name_is(s,"__bss") || name_is(s,"__common")) sec->group=BSS;
                    if (name_is(s,"__llvm_prf_cnts")) sec->profile=PROF_COUNTS;
                    if (name_is(s,"__llvm_prf_data")) sec->profile=PROF_DATA;
                    if (name_is(s,"__llvm_prf_names")) sec->profile=PROF_NAMES;
                    if (sec->profile) sec->group=DATA;
                }
                if ((sec->flags&0x08000000) && sec->profile!=PROF_DATA)
                    invalid("live-support sections are unsupported",path);
                if (sec->group==IGNORED && sec->size) invalid("unsupported payload section",path);
                if (sec->group==IGNORED) {
                    if (sec->nreloc) invalid("relocations in an empty payload",path);
                    continue;
                }
                if ((sec->flags&0xff)!=(sec->group==BSS ? 1u : sec->group==CSTRING ? 2u : 0u) &&
                    !(sec->group==CONST && ((sec->flags&0xff)==3 ||
                      (sec->flags&0xff)==4 || (sec->flags&0xff)==14)))
                    invalid("unsupported section type",path);
                if (sec->group!=BSS) range(o,sec->offset,(usize)sec->size);
                else if (sec->nreloc) invalid("relocations in zero-fill section",path);
                range(o,sec->reloff,(usize)sec->nreloc*8);
            }
        } else if (type==2) {
            if (n!=24 || o->symoff) invalid("bad or duplicate symbol table",path);
            o->symoff=r32(b+off+8); o->nsyms=r32(b+off+12);
            o->stroff=r32(b+off+16); o->strsize=r32(b+off+20);
            range(o,o->symoff,(usize)o->nsyms*16); range(o,o->stroff,o->strsize);
        } else if (type!=0x32 && type!=0xb && type!=0x24 && type!=0x29 && type!=0x2e)
            invalid("unsupported object load command",path);
        off+=n;
    }
    if (off!=32+(usize)command_bytes || !o->symoff) invalid("missing symbols or bad command extent",path);
}

static void collect_globals(Link *l) {
    usize cap=0;
    for (u32 i=0;i<l->count;i++) cap+=l->objects[i].nsyms;
    l->globals=new_array(l->arena,Global,cap);
    for (u32 i=0;i<l->count;i++) {
        Object *o=&l->objects[i];
        for (u32 j=0;j<o->nsyms;j++) {
            u8 *s=symbol(o,j);
            if (s[4]&0xe0) continue;
            const char *name=symbol_name(o,s);
            if ((s[4]&0x0e)==0 && r64(s+8)) invalid("common symbols require -fno-common",name);
            if ((s[4]&0x0e)!=0x0e || !(s[4]&1)) continue;
            for (usize k=0;k<l->global_count;k++)
                if (text_equal(name,l->globals[k].name)) invalid("duplicate symbol",name);
            l->globals[l->global_count++]=(Global){name,o,j};
        }
    }
}

static void make_atoms(Link *l) {
    usize total=0;
    for (u32 oi=0;oi<l->count;oi++) {
        Object *o=&l->objects[oi];
        for (u32 si=0;si<o->section_count;si++) {
            Section *s=&o->sections[si];
            if (s->group==IGNORED) continue;
            usize cap=1;
            for (u32 i=0;i<o->nsyms;i++) {
                u8 *sym=symbol(o,i);
                if (!(sym[4]&0xe0) && (sym[4]&0x0e)==0x0e && sym[5]==si+1) cap++;
            }
            s->atoms=new_array(l->arena,Atom,cap);
            s->atom_count=1;
            if ((o->flags&0x2000) && !s->profile) {
                for (u32 i=0;i<o->nsyms;i++) {
                    u8 *sym=symbol(o,i);
                    if ((sym[4]&0xe0) || (sym[4]&0x0e)!=0x0e || sym[5]!=si+1) continue;
                    u64 value=r64(sym+8);
                    if (value<s->addr || value-s->addr>s->size)
                        invalid("invalid defined symbol",symbol_name(o,sym));
                    usize offset=(usize)(value-s->addr);
                    if ((sym[7]&2) || offset==s->size) continue; /* N_ALT_ENTRY */
                    usize k=0;
                    while (k<s->atom_count && s->atoms[k].start<offset) k++;
                    if (k<s->atom_count && s->atoms[k].start==offset) continue;
                    memmove(s->atoms+k+1,s->atoms+k,(s->atom_count-k)*sizeof(Atom));
                    s->atoms[k]=(Atom){.start=offset};
                    s->atom_count++;
                }
            }
            for (usize i=0;i<s->atom_count;i++) {
                Atom *a=&s->atoms[i];
                a->section=s;
                usize end=i+1<s->atom_count?s->atoms[i+1].start:(usize)s->size;
                a->size=end-a->start;
            }
            total+=s->atom_count;
        }
    }
    l->queue=new_array(l->arena,Atom *,total);
}

static void mark(Link *l,Atom *a) {
    if (!a->live) {
        a->live=true;
        l->queue[l->queue_count++]=a;
    }
}

static usize layout_group(Link *l,u32 group,usize cursor) {
    Group *g=&l->groups[group];
    g->align=1;
    for (u32 i=0;i<l->count;i++)
        for (u32 j=0;j<l->objects[i].section_count;j++) {
            Section *s=&l->objects[i].sections[j];
            if (s->group==group)
                for (usize k=0;k<s->atom_count;k++)
                    if (s->atoms[k].live) g->align=max_size(g->align,(usize)1<<s->align);
        }
    cursor=aligned(cursor,g->align);
    g->start=cursor;
    for (u32 i=0;i<l->count;i++)
        for (u32 j=0;j<l->objects[i].section_count;j++) {
            Section *s=&l->objects[i].sections[j];
            if (s->group!=group) continue;
            for (usize k=0;k<s->atom_count;k++) {
                Atom *a=&s->atoms[k];
                if (!a->live) continue;
                usize align=(usize)1<<s->align;
                u64 address=s->addr+a->start;
                if (address) align=min_size(align,(usize)1<<__builtin_ctzll(address));
                cursor=aligned(cursor,align);
                a->output=cursor;
                if (a->size>MAX_IMAGE-cursor) die("linker: image exceeds 128 MiB");
                cursor+=a->size;
            }
        }
    g->size=cursor-g->start;
    return cursor;
}
static void rebase_byte(Link *l,u8 value) {
    if (l->rebase_used==l->rebase_capacity) die("linker: rebase buffer exhausted");
    l->rebases[l->rebase_used++]=value;
}
static void add_rebase(Link *l,usize location) {
    if (location<l->text_end || location>l->data_end-8 || (location&7))
        die("linker: pointer rebases must be aligned and in writable data");
    rebase_byte(l,0x22);
    usize offset=location-l->text_end;
    do { u8 b=(u8)(offset&127); offset>>=7; rebase_byte(l,(u8)(b|(offset?128:0))); } while(offset);
    rebase_byte(l,0x51);
}
static i64 sext(u64 value,u32 bits) {
    u64 sign=(u64)1<<(bits-1);
    return (i64)((value^sign)-sign);
}

static void visit_relocations(Link *l,Section *s,Atom *only,bool apply,usize *got) {
    Object *o=s->object;
    i64 addend=0;
    bool pending=false;
    u32 addend_offset=0;
    for (u32 ri=0;ri<s->nreloc;ri++) {
        u8 *rel=o->bytes+s->reloff+(usize)ri*8;
        u32 offset=r32(rel), info=r32(rel+4), type=info>>28;
        u32 length=(info>>25)&3, index=info&0xffffff;
        bool external=(info&(1u<<27))!=0, pc=(info&(1u<<24))!=0;
        usize width=(usize)1<<length;
        if (!fits(offset,width,(usize)s->size)) invalid("relocation outside section",o->path);
        if (type==10) {
            if (pending || pc || external || length!=2) invalid("invalid addend relocation",o->path);
            addend=sext(index,24); pending=true; addend_offset=offset; continue;
        }
        if (pending && (offset!=addend_offset || (type!=3 && type!=4)))
            invalid("unpaired addend relocation",o->path);
        u64 extra=(u64)addend;
        pending=false; addend=0;
        Atom *owner=atom_at(s,offset);
        if (width>owner->size-(offset-owner->start))
            invalid("relocation crosses an atom boundary",o->path);
        if (!owner->live || (only && owner!=only)) continue;
        const u8 *input=o->bytes+s->offset+offset;
        u32 instruction=r32(input), scale=0;
        if (type==1 && s->profile==PROF_DATA) {
            if (pc || !external || length!=3 || extra || ri+1>=s->nreloc)
                invalid("invalid PGO counter subtraction",o->path);
            u8 *next=rel+8;
            u32 paired=r32(next+4);
            if (r32(next)!=offset || (paired&0xff000000)!=0x0e000000)
                invalid("invalid PGO counter subtraction pair",o->path);
            Reference sub=resolved_reference(l,o,index,0);
            Reference add=resolved_reference(l,o,paired&0xffffff,r64(input));
            if (!apply) {
                mark(l,sub.atom); mark(l,add.atom); l->relocation_count+=2;
            } else {
                usize location=owner->output+offset-owner->start;
                w64(l->image+location,reference_value(add)-reference_value(sub));
            }
            ri++;
            continue;
        }
        if (type==0) {
            if (pc || length!=3) invalid("only absolute 64-bit pointers supported",o->path);
            extra+=r64(input);
        } else if (type==2) {
            if (!external) invalid("local branch relocations are unsupported",o->path);
            if (!pc || length!=2 || (instruction&0x7c000000)!=0x14000000)
                invalid("invalid branch relocation",o->path);
            extra+=(u64)(sext(instruction&0x3ffffff,26)*4);
        } else if (type>=3 && type<=7) {
            if (length!=2 || pc!=(type==3 || type==5 || type==7))
                invalid("invalid page/GOT relocation",o->path);
            if (!external) invalid("local page/GOT relocations are unsupported",o->path);
            if (type==3 || type==5) {
                if ((instruction&0x9f000000)!=0x90000000) invalid("PAGE21 expects ADRP",o->path);
                if (type==3)
                    extra+=(u64)(sext(((instruction>>29)&3)|((instruction>>3)&0x1ffffc),21)*4096);
            } else if (type==4 || type==6) {
                if ((instruction&0x7f000000)==0x11000000) {
                    if (instruction&(1u<<22)) invalid("shifted ADD page relocation",o->path);
                } else if ((instruction&0x3b000000)==0x39000000) {
                    scale=instruction>>30;
                    if ((instruction&0x04800000)==0x04800000) scale=4;
                } else invalid("unsupported pageoff instruction",o->path);
                if (type==4) extra+=(u64)((instruction>>10)&4095)<<scale;
            }
        } else invalid("unsupported ARM64 relocation",o->path);
        Reference ref;
        if (external) ref=resolved_reference(l,o,index,extra);
        else {
            Section *local=section(o,index);
            if (local->group==IGNORED) invalid("relocation into discarded metadata",o->path);
            if (extra<local->addr || extra-local->addr>local->size)
                invalid("local pointer outside target section",o->path);
            usize target_offset=(usize)(extra-local->addr);
            Atom *a=atom_at(local,target_offset);
            ref=(Reference){a,target_offset-a->start};
        }
        if (!apply) {
            mark(l,ref.atom);
            l->relocation_count++;
            if (type>=5) l->got_count++;
            continue;
        }
        u64 target=reference_value(ref);
        usize location=owner->output+offset-owner->start;
        u64 place=BASE+location;
        u8 *patch=l->image+location;
        if (type>=5) {
            usize index_got=0;
            while (index_got<*got &&
                   r64(l->image+l->groups[GOT].start+index_got*8)!=target) index_got++;
            usize slot=l->groups[GOT].start+index_got*8;
            if (index_got==*got) {
                (*got)++;
                w64(l->image+slot,target); add_rebase(l,slot);
            }
            target=BASE+slot;
        }
        if (type==0) {
            w64(patch,target);
            add_rebase(l,location);
        } else if (type==2) {
            i64 delta=(i64)target-(i64)place;
            if ((delta&3) || delta<-(1ll<<27) || delta>=(1ll<<27))
                invalid("branch out of range",o->path);
            w32(patch,(instruction&0xfc000000)|((u32)(delta/4)&0x3ffffff));
        } else if (type==7) {
            i64 delta=(i64)target-(i64)place+(i32)instruction;
            if (delta<-(1ll<<31) || delta>=(1ll<<31)) invalid("GOT pointer out of range",o->path);
            w32(patch,(u32)delta);
        } else if (type==3 || type==5) {
            if (type==5)
                target+=(u64)(sext(((instruction>>29)&3)|((instruction>>3)&0x1ffffc),21)*4096);
            i64 pages=((i64)(target&~4095ull)-(i64)(place&~4095ull))/4096;
            if (pages<-(1ll<<20) || pages>=(1ll<<20)) invalid("ADRP out of range",o->path);
            w32(patch,(instruction&~0x60ffffe0u)|(((u32)pages&3)<<29)|(((u32)pages&0x1ffffc)<<3));
        } else {
            if (type==6) target+=(u64)((instruction>>10)&4095)<<scale;
            u32 low=(u32)(target&4095);
            if (low&((1u<<scale)-1)) invalid("unaligned pageoff",o->path);
            w32(patch,(instruction&~0x003ffc00u)|((low>>scale)<<10));
        }
    }
    if (pending) invalid("unpaired addend relocation",o->path);
}

static void mark_reachable(Link *l) {
    bool entry=false;
    for (usize i=0;i<l->global_count;i++) {
        Global *g=&l->globals[i];
        if (!text_equal(g->name,"__start")) continue;
        Reference ref=defined_reference(g->object,g->symbol,0);
        if (ref.atom->section->group!=TEXT || !ref.atom->size)
            die("linker: missing __start in executable text");
        mark(l,ref.atom);
        entry=true;
    }
    if (!entry) die("linker: missing __start in executable text");
    for (u32 oi=0;oi<l->count;oi++) {
        Object *o=&l->objects[oi];
        for (u32 si=0;si<o->section_count;si++) {
            Section *s=&o->sections[si];
            if ((s->flags&0x10000000) || s->profile)
                for (usize i=0;i<s->atom_count;i++) mark(l,&s->atoms[i]);
        }
        for (u32 i=0;i<o->nsyms;i++) {
            u8 *sym=symbol(o,i);
            if (!(sym[4]&0xe0) && (sym[4]&0x0e)==0x0e && (sym[6]&0x30))
                mark(l,defined_reference(o,i,0).atom);
        }
    }
    for (usize i=0;i<l->queue_count;i++) {
        Atom *a=l->queue[i];
        visit_relocations(l,a->section,a,false,0);
    }
}

static void relocate(Link *l) {
    usize got=0;
    for (u32 oi=0;oi<l->count;oi++) {
        Object *o=&l->objects[oi];
        for (u32 si=0;si<o->section_count;si++) {
            Section *s=&o->sections[si];
            if (s->group==IGNORED || s->group==BSS) continue;
            for (usize i=0;i<s->atom_count;i++) {
                Atom *a=&s->atoms[i];
                if (a->live) memcpy(l->image+a->output,o->bytes+s->offset+a->start,a->size);
            }
            visit_relocations(l,s,0,true,&got);
        }
    }
}

static u8 *segment(u8 *p,const char *name,u64 vm,u64 mem,u64 file,u64 bytes,u32 protection,u32 sections) {
    w32(p,0x19); w32(p+4,72+80*sections); fixed_name(p+8,name);
    w64(p+24,vm); w64(p+32,mem); w64(p+40,file); w64(p+48,bytes);
    w32(p+56,protection); w32(p+60,protection); w32(p+64,sections);
    return p+72+80*sections;
}
static void output_section(u8 *p,Group *g,const char *segment_name) {
    fixed_name(p,g->name); fixed_name(p+16,segment_name);
    w64(p+32,BASE+g->start); w64(p+40,g->size);
    w32(p+48,g->flags==1?0:(u32)g->start);
    w32(p+52,(u32)__builtin_ctzll(g->align)); w32(p+64,g->flags);
}
static void sign_image(u8 *image,usize code_limit,usize text_end) {
    usize slots=(code_limit+PAGE-1)/PAGE;
    u32 hash_offset=104, directory_size=hash_offset+(u32)slots*32;
    u8 *sig=image+code_limit, *cd=sig+20;
    big32(sig,0xfade0cc0); big32(sig+4,20+directory_size); big32(sig+8,1);
    big32(sig+12,0); big32(sig+16,20);
    big32(cd,0xfade0c02); big32(cd+4,directory_size); big32(cd+8,0x20400);
    big32(cd+12,0x20002); big32(cd+16,hash_offset); big32(cd+20,88);
    big32(cd+28,(u32)slots); big32(cd+32,(u32)code_limit);
    cd[36]=32; cd[37]=2; cd[39]=14;
    w64(cd+64,0); /* Big-endian zero is also little-endian zero. */
    for (u32 i=0;i<8;i++) cd[72+i]=(u8)((u64)text_end>>(56-8*i));
    cd[87]=1;
    memcpy(cd+88,"greenfield",11);
    for (usize i=0;i<slots;i++)
        sha256(image+i*PAGE,min_size(PAGE,code_limit-i*PAGE),cd+hash_offset+i*32);
}

static usize emit(Link *l) {
    collect_globals(l);
    make_atoms(l);
    mark_reachable(l);
    l->groups[TEXT]=(Group){.name="__text",.flags=0x80000400};
    l->groups[CONST]=(Group){.name="__const"};
    l->groups[CSTRING]=(Group){.name="__cstring",.flags=2};
    l->groups[DATA]=(Group){.name="__data"};
    l->groups[BSS]=(Group){.name="__bss",.flags=1};
    l->groups[GOT]=(Group){.name="__got",.align=8};
    /* Fixed section set makes header offsets independent of input contents. */
    usize headers=32+72+(72+3*80)+(72+3*80)+72+48+32+24+24+16;
    usize cursor=aligned(headers,16);
    for (u32 g=TEXT;g<=CSTRING;g++) cursor=layout_group(l,g,cursor);
    l->text_end=aligned(cursor,PAGE);
    cursor=layout_group(l,DATA,l->text_end);
    Group *got=&l->groups[GOT];
    got->start=aligned(cursor,8); got->size=l->got_count*8;
    cursor=got->start+got->size;
    l->data_end=aligned(cursor,PAGE);
    cursor=layout_group(l,BSS,l->data_end);
    l->bss_end=aligned(cursor,PAGE);
    l->rebase_capacity=16+l->relocation_count*24;
    l->rebases=arena_alloc(l->arena,l->rebase_capacity,1);
    rebase_byte(l,0x11);
    usize capacity=aligned(l->data_end+l->rebase_capacity+MiB,PAGE);
    l->image=arena_alloc_array_zero(l->arena,capacity,1,16);
    relocate(l);
    rebase_byte(l,0);
    usize code_limit=aligned(l->data_end+l->rebase_used,16);
    usize sig_size=20+104+((code_limit+PAGE-1)/PAGE)*32;
    if (code_limit+sig_size>capacity) die("linker: signature exceeds image buffer");
    memcpy(l->image+l->data_end,l->rebases,l->rebase_used);
    u64 entry=0;
    for (usize i=0;i<l->global_count;i++)
        if (text_equal(l->globals[i].name,"__start"))
            entry=defined_value(l->globals[i].object,l->globals[i].symbol)-BASE;
    if (!entry || entry<l->groups[TEXT].start || entry>=l->groups[TEXT].start+l->groups[TEXT].size)
        die("linker: missing __start in executable text");
    u8 *p=l->image;
    w32(p,0xfeedfacf); w32(p+4,0x0100000c); w32(p+12,2);
    w32(p+16,9); w32(p+20,(u32)headers-32); w32(p+24,0x200085);
    p+=32;
    p=segment(p,"__PAGEZERO",0,BASE,0,0,0,0);
    u8 *text=p;
    p=segment(p,"__TEXT",BASE,l->text_end,0,l->text_end,5,3);
    for (u32 g=TEXT;g<=CSTRING;g++) output_section(text+72+80*g,&l->groups[g],"__TEXT");
    u8 *data=p;
    p=segment(p,"__DATA",BASE+l->text_end,l->bss_end-l->text_end,
              l->text_end,l->data_end-l->text_end,3,3);
    output_section(data+72,&l->groups[DATA],"__DATA");
    output_section(data+152,&l->groups[GOT],"__DATA");
    output_section(data+232,&l->groups[BSS],"__DATA");
    p=segment(p,"__LINKEDIT",BASE+l->bss_end,aligned(code_limit+sig_size-l->data_end,PAGE),
              l->data_end,code_limit+sig_size-l->data_end,1,0);
    w32(p,0x80000022); w32(p+4,48); w32(p+8,(u32)l->data_end); w32(p+12,(u32)l->rebase_used); p+=48;
    w32(p,0xe); w32(p+4,32); w32(p+8,12); memcpy(p+12,"/usr/lib/dyld",14); p+=32;
    w32(p,0x32); w32(p+4,24); w32(p+8,1); w32(p+12,0xe0000); w32(p+16,0xe0000); p+=24;
    w32(p,0x80000028); w32(p+4,24); w64(p+8,entry); p+=24;
    w32(p,0x1d); w32(p+4,16); w32(p+8,(u32)code_limit); w32(p+12,(u32)sig_size); p+=16;
    if ((usize)(p-l->image)!=headers) die("linker: inconsistent load commands");
    sign_image(l->image,code_limit,l->text_end);
    return code_limit+sig_size;
}

static void write_output(const char *path,const u8 *bytes,usize size) {
    Out temp={0};
    out_text(&temp,path); out_text(&temp,".tmp.");
    i64 pid=darwin_call(D_GETPID,0,0,0,0,0,0);
    if (pid<0) die("linker: getpid failed");
    out_u64(&temp,(u64)pid); out_char(&temp,0);
    const char *name=temp.data;
    i64 fd=darwin_call(D_OPEN,(usize)name,0xa01,0600,0,0,0);
    if (fd<0) invalid("cannot create temporary output",name);
    bool ok=true;
    for (usize off=0;off<size;) {
        i64 n=darwin_call(D_WRITE,(u64)fd,(usize)(bytes+off),size-off,0,0,0);
        if (n==-4) continue;
        if (n<=0) { ok=false; break; }
        off+=(usize)n;
    }
    if (ok && darwin_call(D_FCHMOD,(u64)fd,0755,0,0,0,0)<0) ok=false;
    if (ok && darwin_call(D_FSYNC,(u64)fd,0,0,0,0,0)<0) ok=false;
    if (darwin_call(D_CLOSE,(u64)fd,0,0,0,0,0)<0) ok=false;
    if (ok && darwin_call(D_RENAME,(usize)name,(usize)path,0,0,0,0)>=0) return;
    darwin_call(D_UNLINK,(usize)name,0,0,0,0,0);
    invalid("failed to publish executable",path);
}

int tool_main(Ctx *c,int argc,char **argv) {
    (void)c;
    if (argc==2 && text_equal(argv[1],"--help")) {
        static const char help[]="usage: linker -o OUTPUT OBJECT.o...\nMach-O ARM64 objects only; no archives, dylibs or implicit libraries.\nLLVM bitcode builds: make LTO=1.\n";
        write_all(1,help,sizeof help-1); return 0;
    }
    if (argc<4 || !text_equal(argv[1],"-o") || argv[2][0]=='-')
        die("usage: linker -o OUTPUT OBJECT.o...");
    Arena *arena=arena_create(2*GiB,0);
    if (!arena) die("linker: cannot reserve workspace");
    Link *l=new(arena,Link); l->arena=arena;
    for (int i=3;i<argc;i++) {
        if (argv[i][0]=='-') invalid("unknown option",argv[i]);
        if (text_equal(argv[2],argv[i])) die("linker: output cannot be an input");
        read_object(l,argv[i]);
    }
    usize size=emit(l);
    write_output(argv[2],l->image,size);
    return 0;
}
