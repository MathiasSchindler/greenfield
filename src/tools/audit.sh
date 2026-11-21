#!/bin/sh
set -eu
: "${NM:=llvm-nm}"
: "${READELF:=llvm-readelf}"

for binary do
    undefined=$("$NM" --undefined-only "$binary")
    if [ -n "$undefined" ]; then
        printf 'FAIL: undefined symbols in %s\n%s\n' "$binary" "$undefined" >&2
        exit 1
    fi
    headers=$("$READELF" --file-header --program-headers --wide "$binary")
    dynamic=$("$READELF" --dynamic-table "$binary")
    relocs=$("$READELF" --relocs "$binary")
    if ! printf '%s\n' "$headers" | grep -Eq 'Type:[[:space:]]+DYN'; then
        printf 'FAIL: %s is not position independent\n' "$binary" >&2
        exit 1
    fi
    if printf '%s\n' "$headers" | grep -q 'INTERP' ||
       printf '%s\n' "$dynamic" | grep -Eq 'NEEDED|TEXTREL|\(RELR\)|\(REL\)'; then
        printf 'FAIL: %s needs a loader, library or unsupported relocation format\n' "$binary" >&2
        exit 1
    fi
    if ! printf '%s\n' "$relocs" | awk '/R_[A-Z0-9_]+/ {
        if ($3 !~ /^R_(X86_64|AARCH64)_RELATIVE$/ || $2 !~ /^0*(8|403)$/) exit 1
    }'; then
        printf 'FAIL: %s contains a non-relative relocation\n' "$binary" >&2
        exit 1
    fi
    if printf '%s\n' "$headers" | grep 'LOAD' | grep -Eq 'W.*E' ||
       printf '%s\n' "$headers" | grep 'GNU_STACK' | grep -q 'E'; then
        printf 'FAIL: %s has writable/executable memory\n' "$binary" >&2
        exit 1
    fi
    bytes=$(wc -c < "$binary" | tr -d ' ')
    if ! printf '%s\n' "$headers" | grep -q 'GNU_RELRO'; then
        printf 'FAIL: %s has no RELRO range\n' "$binary" >&2
        exit 1
    fi
    printf 'PASS: %s: %s bytes, static PIE, no imports, relative-only relocations, RELRO/NX\n' "$binary" "$bytes"
done
