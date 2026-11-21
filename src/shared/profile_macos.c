#include "memory.h"
#include "darwin.h"

/* LLVM 23, 64-bit raw format v11; counter/branch profiles only. */
extern const u64 __llvm_profile_raw_version;
int __llvm_profile_runtime;
extern u64 rt_pgo_counts_begin[], rt_pgo_counts_end[];
extern u8 rt_pgo_data_begin[], rt_pgo_data_end[];
extern u8 rt_pgo_names_begin[], rt_pgo_names_end[];

static bool profile_write(i64 fd, const void *bytes, usize size) {
    const u8 *p=bytes;
    while (size) {
        i64 n=darwin_call(D_WRITE,(u64)fd,(usize)p,size,0,0,0);
        if (n==-4) continue;
        if (n<=0) return false;
        p+=(usize)n;
        size-=(usize)n;
    }
    return true;
}

void profile_dump(char **env) {
    const char *path=0;
    for (;*env;env++) {
        const char *prefix="RT_PROFILE_FILE=", *p=*env;
        while (*prefix && *prefix==*p) { prefix++; p++; }
        if (!*prefix) { path=p; break; }
    }
    if (!path || !*path) die("PGO: set RT_PROFILE_FILE to a new output file");
    const u64 version=(1ull<<56)|11;
    if (__llvm_profile_raw_version!=version)
        die("PGO: unsupported LLVM raw profile version (requires IR v11)");
    usize data_size=(usize)rt_pgo_data_end-(usize)rt_pgo_data_begin;
    usize counts_size=(usize)rt_pgo_counts_end-(usize)rt_pgo_counts_begin;
    usize names_size=(usize)rt_pgo_names_end-(usize)rt_pgo_names_begin;
    if (!data_size || data_size%72 || !counts_size || counts_size%8 || !names_size)
        die("PGO: invalid profile section sizes");
    for (usize i=0;i<data_size;i+=72) {
        const u64 *record=(const u64 *)(rt_pgo_data_begin+i);
        const u32 *words=(const u32 *)record;
        usize first=(usize)record+(usize)record[2], n=words[14];
        if (record[3] || record[4] || record[6] || words[15] || words[16] || words[17] ||
            !n || first<(usize)rt_pgo_counts_begin || first>(usize)rt_pgo_counts_end ||
            (first&7) || n>((usize)rt_pgo_counts_end-first)/8)
            die("PGO: unsupported profile record or counter range");
    }
    usize reserved;
    if (!round_size(counts_size,VM_GRANULE,&reserved)) die("PGO: counter size overflow");
    u64 *snapshot=vm_reserve(reserved);
    if (!snapshot) die("PGO: cannot reserve counter snapshot");
    if (!vm_commit(snapshot,reserved)) die("PGO: cannot commit counter snapshot");
    for (usize i=0;i<counts_size/8;i++)
        snapshot[i]=__atomic_load_n(rt_pgo_counts_begin+i,__ATOMIC_RELAXED);
    u64 header[19]={
        0xff6c70726f667281ull,version,0,data_size/72,0,counts_size/8,0,
        0,0,0,0,0,names_size,
        (usize)rt_pgo_counts_begin-(usize)rt_pgo_data_begin,0,
        (usize)rt_pgo_names_begin,0,0,2
    };
    i64 fd=darwin_call(D_OPEN,(usize)path,0xa01,0600,0,0,0);
    if (fd<0) die_os("PGO exclusive profile open",(u32)-fd);
    u64 zeros=0;
    bool ok=profile_write(fd,header,sizeof header) &&
        profile_write(fd,rt_pgo_data_begin,data_size) &&
        profile_write(fd,snapshot,counts_size) &&
        profile_write(fd,rt_pgo_names_begin,names_size) &&
        profile_write(fd,&zeros,(-names_size)&7);
    if (darwin_call(D_CLOSE,(u64)fd,0,0,0,0,0)<0) ok=false;
    if (!ok) {
        if (darwin_call(D_UNLINK,(usize)path,0,0,0,0,0)<0)
            die("PGO: profile write failed; could not remove incomplete output");
        die("PGO: profile write failed; incomplete output removed");
    }
    vm_release(snapshot,reserved);
}
