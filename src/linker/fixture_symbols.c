#include "../shared/base.h"

u64 fixture_value=37;
u64 fixture_bss[8192];
u64 *fixture_pointer=&fixture_value;
u64 fixture_helper(u64 x) { return x*19+23; }
u64 fixture_native_value=13;
u64 fixture_native_helper(u64 x) { return x*3; }
u64 (*fixture_function)(u64)=fixture_helper;
const char *const fixture_strings[2]={"first","second"};
const u8 fixture_bytes[8192]={[4097]=93};
const u8 *fixture_slice=fixture_bytes+4097;
_Alignas(4096) u64 fixture_aligned=59;

const u8 fixture_unused_data[256*1024]="GC_DISCARD_DATA_SENTINEL";
u64 fixture_unused_bss[256*1024];
extern u64 fixture_dead_undefined(void);
u64 fixture_unused_function(void) { return fixture_dead_undefined(); }
