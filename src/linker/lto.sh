#!/bin/sh
set -eu
if [ "$#" -lt 3 ]; then
    printf 'usage: lto.sh OUTPUT.o O0|O2|Os|Oz INPUT.bc...\n' >&2
    exit 2
fi
output=$1
level=$2
shift 2
case "$level" in O0|O2|Os|Oz) ;; *) printf 'lto.sh: expected O0, O2, Os or Oz\n' >&2; exit 2 ;; esac
: "${CC:=clang}"
: "${LLVM_LINK:=llvm-link}"
: "${LLVM_OPT:=opt}"
: "${LLVM_NM:=llvm-nm}"
: "${LTO_NATIVE_OBJECTS:?set LTO_NATIVE_OBJECTS to every native object linked with the result}"
: "${LTO_CFLAGS:?set LTO_CFLAGS to the matching compiler target/hardening flags}"
: "${PGO:=off}"
stem=${output%.o}
trap 'rm -f "$output.tmp" "$stem.native-symbols.tmp" "$stem.roots.tmp"' EXIT HUP INT TERM

"$LLVM_LINK" "$@" -o "$stem.linked.bc"
printf '%s\n' __stack_chk_guard __stack_chk_fail > "$stem.roots.tmp"
for object in $LTO_NATIVE_OBJECTS; do
    "$LLVM_NM" -u -j "$object" > "$stem.native-symbols.tmp"
    sed 's/^_//' "$stem.native-symbols.tmp" >> "$stem.roots.tmp"
done
LC_ALL=C sort -u "$stem.roots.tmp" > "$stem.roots"
"$LLVM_OPT" -passes=internalize "-internalize-public-api-file=$stem.roots" \
    "$stem.linked.bc" -o "$stem.internalized.bc"
input=$stem.internalized.bc
case "$PGO" in
    generate)
        "$LLVM_OPT" -passes='pgo-instr-gen,instrprof' -disable-vp \
            -instrprof-atomic-counter-update-all "$input" -o "$stem.profiled.bc"
        input=$stem.profiled.bc
        ;;
    use)
        : "${PGO_PROFILE:?set PGO_PROFILE to the indexed profile for this executable}"
        if ! "$LLVM_OPT" -passes=pgo-instr-use -disable-vp "-pgo-test-profile-file=$PGO_PROFILE" \
            -pgo-warn-missing-function "$input" -o "$stem.profiled.bc" 2>"$stem.pgo.log"; then
            cat "$stem.pgo.log" >&2
            exit 1
        fi
        if ! awk '
            /^warning: .*: no profile data available for function runtime_entry Hash = [0-9]+ up to 0 count discarded$/ { next }
            { print > "/dev/stderr"; bad=1 }
            END { exit bad }
        ' "$stem.pgo.log"; then
            printf 'LTO: profile diagnostics are fatal; retrain this executable.\n' >&2
            exit 1
        fi
        input=$stem.profiled.bc
        ;;
    off) ;;
    *) printf 'LTO: PGO must be off, generate or use\n' >&2; exit 2 ;;
esac
pipeline=$level
case "$level" in Os|Oz) pipeline=O2 ;; esac
"$LLVM_OPT" "-passes=lto<$pipeline>" "$input" -o "$stem.optimized.bc"
# Reuse compiler flags and code generation, without running a second IR optimizer.
"$CC" $LTO_CFLAGS "-$level" -x ir -Xclang -disable-llvm-passes \
    -c "$stem.optimized.bc" -o "$output.tmp"
mv -f "$output.tmp" "$output"
