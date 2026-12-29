#!/bin/bash
# Builds every regress_*.c (static, for the guest) and runs them side by side on one ish binary.
# Usage: run_all.sh ISH ROOTFS [JOBS [TEST...]]    ROOTFS: a plain root folder (-r). One line per test.
set -u
ish="$(realpath "$1")"; root="$(realpath "$2")"; jobs="${3:-4}"
here="$(cd "$(dirname "$0")" && pwd)"; cc="${CC_GUEST:-aarch64-linux-gnu-gcc}"
out="$(mktemp -d)"; mkdir -p "$root/tmp"
one() {
    local name="$1" extra=""
    [ -f "$here/$name.S" ] && extra="$here/$name.S"
    if ! "$cc" -static -O1 -pthread -w -o "$root/tmp/$name" "$here/$name.c" $extra > "$out/$name" 2>&1; then
        echo "BUILD  $name"; return
    fi
    timeout -k 2 "${LIMIT:-60}" "$ish" -r "$root" "/tmp/$name" > "$out/$name" 2>&1
    local rc=$?; [ $rc = 0 ] && ! grep -aqE "[^0-9][1-9][0-9]* failed" "$out/$name" && echo "ok     $name  $(grep -aoE '[0-9]+ passed[^)]*' "$out/$name" | tail -1)" ||
        echo "FAIL   $name rc=$rc  $(grep -aE '[0-9]+ passed|FAIL|fail' "$out/$name" | tail -1 | cut -c1-110)"
    rm -f "$root/tmp/$name"
}
export -f one; export ish root here cc out
{ [ $# -gt 3 ] && printf '%s\n' "${@:4}" || ls "$here"/regress_*.c | xargs -n1 basename | sed 's/\.c$//'; } | xargs -P "$jobs" -I{} bash -c 'one {}' | sort -k2
echo "logs: $out"
