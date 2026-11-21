#include "../shared/base.h"
#include "sha256.h"

extern u64 fixture_value;
extern u64 fixture_bss[8192];
extern u64 *fixture_pointer;
extern u64 (*fixture_function)(u64);
extern u64 fixture_helper(u64 x);
extern const char *const fixture_strings[2];
extern const u8 fixture_bytes[8192];
extern const u8 *fixture_slice;
extern u64 fixture_aligned;
extern u64 fixture_alt_entry(void);
extern u64 fixture_native_entry(u64 x);
extern u64 fixture_whole(void);
extern u64 *fixture_local_pointer;

int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    if (argc != 2 || !text_equal(argv[1], "relocations")) die("fixture: arguments");
    if (fixture_pointer != &fixture_value || *fixture_pointer != 37 ||
        fixture_function(7) != 156 || fixture_helper(7) != 156 ||
        !text_equal(fixture_strings[1], "second") ||
        fixture_bytes[4097] != 93 || fixture_slice != fixture_bytes+4097 ||
        *fixture_slice != 93 || ((usize)&fixture_aligned&4095) ||
        fixture_aligned != 59 || fixture_alt_entry() != 77 || fixture_native_entry(7) != 60 ||
        fixture_whole() != 113 || *fixture_local_pointer != 91)
        die("fixture: relocated data/code/addends/alignment");
    for (usize i=0;i<8192;i++) if (fixture_bss[i]) die("fixture: BSS not zero");
    fixture_bss[8191]=fixture_function(1);
    if (fixture_bss[8191]!=42) die("fixture: BSS write");
    static const u8 empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    static const u8 abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    u8 hash[32];
    sha256((const u8 *)"",0,hash);
    if (memcmp(hash,empty,32)) die("fixture: SHA256 empty");
    sha256((const u8 *)"abc",3,hash);
    if (memcmp(hash,abc,32)) die("fixture: SHA256 abc");
    static const char message[]="PASS: relocated fixture and SHA256\n";
    write_all(1,message,sizeof message-1);
    return 0;
}
