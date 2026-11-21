#!/bin/sh
set -eu
: "${OTOOL:=otool}"
commands=$(mktemp)
trap 'rm -f "$commands"' EXIT HUP INT TERM
for binary do
    "$OTOOL" -hv "$binary" | grep -Eq 'ARM64.*EXECUTE.*NOUNDEFS.*DYLDLINK.*TWOLEVEL.*PIE'
    "$OTOOL" -l "$binary" >"$commands"
    awk '
        BEGIN {
            prot["__PAGEZERO"]="0x00000000"; prot["__TEXT"]="0x00000005";
            prot["__DATA"]="0x00000003"; prot["__LINKEDIT"]="0x00000001";
        }
        $1=="cmd" {
            count[$2]++;
            if ($2 !~ /^(LC_SEGMENT_64|LC_DYLD_INFO_ONLY|LC_LOAD_DYLINKER|LC_BUILD_VERSION|LC_MAIN|LC_CODE_SIGNATURE)$/)
                bad=1;
        }
        $1=="segname" { segment=$2 }
        $1=="maxprot" || $1=="initprot" { if (!(segment in prot) || $2!=prot[segment]) bad=1 }
        $1=="bind_size" || $1=="weak_bind_size" || $1=="lazy_bind_size" || $1=="export_size" {
            if ($2!=0) bad=1; empty++;
        }
        $1=="name" { if ($2!="/usr/lib/dyld") bad=1; loader++ }
        $1=="entryoff" { if ($2==0) bad=1; entry++ }
        $1=="rebase_size" { if ($2<1) bad=1; rebase++ }
        END {
            if (count["LC_SEGMENT_64"]!=4 || count["LC_DYLD_INFO_ONLY"]!=1 ||
                count["LC_LOAD_DYLINKER"]!=1 || count["LC_BUILD_VERSION"]!=1 ||
                count["LC_MAIN"]!=1 || count["LC_CODE_SIGNATURE"]!=1 ||
                empty!=4 || loader!=1 || entry!=1 || rebase!=1) bad=1;
            exit bad;
        }
    ' "$commands" || { printf 'FAIL: Mach-O load-command audit: %s\n' "$binary" >&2; exit 1; }
    codesign --verify --strict "$binary"
    printf 'PASS: signed ARM64 PIE, W^X, no explicit dylib imports/binds: %s\n' "$binary"
done
