#!/bin/sh
set -eu
build=$1
: "${CC:=clang}"
: "${TIMEOUT:=timeout}"
: "${LTO:=0}"
: "${LTO_LEVEL:=O2}"
tmp=$(mktemp -d "$build/check.XXXXXX")
trap 'rm -f "$tmp/fixture.o" "$tmp/symbols.o" "$tmp/gc.o" "$tmp/whole.o" "$tmp/truncated.o" "$tmp/unsupported.o" "$tmp/program" "$tmp/stage2" "$tmp/stage3" "$tmp/log" "$tmp/rejected" "$tmp/fixture.bc" "$tmp/symbols.bc" "$tmp/fixture.lto.o" "$tmp/fixture.lto.o.tmp" "$tmp/fixture.lto.linked.bc" "$tmp/fixture.lto.internalized.bc" "$tmp/fixture.lto.roots" "$tmp/fixture.lto.optimized.bc" "$tmp/saved.o" "$tmp/before.ll" "$tmp/after.ll"; rmdir "$tmp"' EXIT HUP INT TERM
ulimit -c 0

"$CC" --target=arm64-apple-macos14 -std=c11 -O2 -g -ffreestanding -fno-builtin \
    -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-common \
    -fstack-protector-strong -c src/linker/fixture.c -o "$tmp/fixture.o"
"$CC" --target=arm64-apple-macos14 -std=c11 -O2 -ffreestanding -fno-builtin \
    -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-common \
    -c src/linker/fixture_symbols.c -o "$tmp/symbols.o"
"$CC" --target=arm64-apple-macos14 -c src/linker/unsupported.S -o "$tmp/unsupported.o"
"$CC" --target=arm64-apple-macos14 -c src/linker/gc_fixture.S -o "$tmp/gc.o"
"$CC" --target=arm64-apple-macos14 -c src/linker/gc_whole.S -o "$tmp/whole.o"

if [ "$LTO" = 1 ]; then
    : "${LLVM_OPT:=opt}"
    LTO_NATIVE_OBJECTS="$tmp/gc.o $tmp/whole.o $build/arch.o"
    export LTO_NATIVE_OBJECTS
    "$CC" $LTO_CFLAGS -Isrc/shared -flto=full -c src/linker/fixture.c -o "$tmp/fixture.bc"
    "$CC" $LTO_CFLAGS -Isrc/shared -flto=full -c src/linker/fixture_symbols.c -o "$tmp/symbols.bc"
    sh src/linker/lto.sh "$tmp/fixture.lto.o" "$LTO_LEVEL" "$tmp/fixture.bc" "$tmp/symbols.bc" \
        "$build/sha256.bc" "$build/base.bc" "$build/memory.bc" "$build/os_macos.bc"
    "$LLVM_OPT" -S -passes=verify "$tmp/fixture.bc" -o "$tmp/before.ll"
    "$LLVM_OPT" -S -passes=verify "$tmp/fixture.lto.optimized.bc" -o "$tmp/after.ll"
    grep -Eq '^define internal .*@tool_main\(' "$tmp/after.ll"
    if grep -Eq '^define .*@fixture_unused_function\(' "$tmp/after.ll"; then
        printf 'FAIL: internalization retained unreachable IR definitions\n' >&2
        exit 1
    fi
    grep -Eq 'call.*@fixture_helper\(' "$tmp/before.ll"
    case " $LTO_CFLAGS " in
        *" -O0 "*) ;;
        *)
            if grep -Eq 'call.*@fixture_helper\(' "$tmp/after.ll"; then
                printf 'FAIL: LTO did not fold the cross-translation-unit helper call\n' >&2
                exit 1
            fi ;;
    esac
    cp "$tmp/fixture.lto.o" "$tmp/saved.o"
    if sh src/linker/lto.sh "$tmp/fixture.lto.o" "$LTO_LEVEL" "$tmp/fixture.o" >"$tmp/log" 2>&1 ||
       ! cmp -s "$tmp/fixture.lto.o" "$tmp/saved.o" || [ -e "$tmp/fixture.lto.o.tmp" ]; then
        printf 'FAIL: invalid LTO input was accepted or replaced the published object\n' >&2
        exit 1
    fi
fi

link() {
    if [ "$LTO" = 1 ]; then
        "$TIMEOUT" 20 "$build/linker" -o "$1" "$tmp/fixture.lto.o" \
            "$tmp/gc.o" "$tmp/whole.o" "$build/arch.o"
    else
        "$TIMEOUT" 20 "$build/linker" -o "$1" "$tmp/fixture.o" "$tmp/symbols.o" "$tmp/gc.o" "$tmp/whole.o" \
            "$build/sha256.o" "$build/base.o" "$build/memory.o" "$build/os_macos.o" "$build/arch.o"
    fi
}
link "$tmp/program"
for repeat in 1 2 3; do "$TIMEOUT" 10 "$tmp/program" relocations; done
sh src/tools/audit_macos.sh "$tmp/program"
test "$(wc -c < "$tmp/program")" -lt 131072
if grep -aq 'GC_DISCARD_DATA_SENTINEL' "$tmp/program" ||
   grep -aq 'GC_DISCARD_CODE_SENTINEL' "$tmp/program"; then
    printf 'FAIL: unreachable code/data retained\n' >&2
    exit 1
fi
grep -aq 'GC_SYMBOL_KEEP_SENTINEL' "$tmp/program"
grep -aq 'GC_EDGE_KEEP_SENTINEL' "$tmp/program"
otool -l "$tmp/program" | awk '
    $1 == "segname" { data = $2 == "__DATA" }
    data && $1 == "vmsize" { if ($2 + 0 >= 1048576) exit 1; found = 1 }
    END { if (!found) exit 1 }
'

if [ "$LTO" = 1 ]; then
    set -- "$build/lto.o" "$build/arch.o"
else
    set -- "$build/linker.o" "$build/sha256.o" "$build/base.o" \
        "$build/memory.o" "$build/os_macos.o" "$build/arch.o"
fi
for output in stage2 stage3; do
    if [ "$output" = stage2 ]; then linker="$build/linker"; else linker="$tmp/stage2"; fi
    "$TIMEOUT" 20 "$linker" -o "$tmp/$output" "$@"
    "$TIMEOUT" 10 "$tmp/$output" --help >"$tmp/log"
    cmp "$build/linker" "$tmp/$output"
done

reject() {
    diagnostic=$1
    shift
    status=0
    "$TIMEOUT" 10 "$build/linker" -o "$tmp/rejected" "$@" >"$tmp/log" 2>&1 || status=$?
    if [ "$status" -ne 1 ] || ! grep -Fq "$diagnostic" "$tmp/log" || [ -e "$tmp/rejected" ]; then
        printf 'FAIL: expected rejection: %s (status %s)\n' "$diagnostic" "$status" >&2
        cat "$tmp/log" >&2
        exit 1
    fi
}
dd if="$tmp/fixture.o" of="$tmp/truncated.o" bs=1 count=64 2>/dev/null
reject 'truncated object' "$tmp/truncated.o"
reject 'undefined symbol' "$tmp/fixture.o" "$build/arch.o"
reject 'duplicate symbol' "$tmp/symbols.o" "$tmp/symbols.o"
reject 'unsupported ARM64 relocation' "$tmp/unsupported.o" "$tmp/symbols.o"
reject 'unknown option' --unsupported
if [ "$LTO" = 1 ]; then
    reject 'LLVM bitcode requires the LTO build stage' "$tmp/fixture.bc"
    printf 'PASS: full LTO native roots, optimization-level checks, failed-input preservation and bitcode diagnostic\n'
fi
printf 'PASS: linker reachability, keep roots, addends, BSS, signing, rejection and reproducible self-linking\n'
