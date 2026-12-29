#!/bin/bash
# fs/androidfs.c on a provider that behaves like Android's (androidfs_host.c).
#   run_androidfs.sh -i ISH -r ROOT      ROOT: a fakefs root with a shell
#   GCC=aarch64-linux-gnu-gcc            what builds the guest's half
#   OPTIONS=cache=0                      (then it asks more often than "few questions" allows)
cd "$(dirname "$0")" || exit 1
ish= root= gcc=${GCC:-aarch64-linux-gnu-gcc}
while getopts i:r: o; do case $o in i) ish=$OPTARG ;; r) root=$OPTARG ;; *) exit 2 ;; esac; done
[ -x "$ish" ] && [ -d "$root" ] || { sed -n 2,4p "$0"; exit 2; }
dir=$(mktemp -d "${TMPDIR:-/tmp}/af.XXXXXX") || exit 1
trap 'rm -f "$dir"/control/*; rmdir "$dir/control" "$dir/picked" "$dir"' EXIT
mkdir "$dir/control" "$dir/picked"
$gcc -static -O1 -pthread -o "$dir/control/test" regress_androidfs.c || exit 1
ISH_TEST_ANDROIDFS="/mnt/picked=$dir/picked${OPTIONS:+,$OPTIONS}" ISH_TEST_ANDROIDFS_MS=${MS:-1} \
    ISH_TEST_ANDROIDFS_LOG="$dir/control/log" ISH_TEST_ANDROIDFS_FAIL="$dir/control/fail" ISH_TEST_ANDROIDFS_CHANGED="$dir/control/changed" \
    "$ish" -f "$root" /bin/sh -c 'mkdir -p /mnt/h /mnt/c; mount -t real "$0/picked" /mnt/h; mount -t real "$0/control" /mnt/c; exec /mnt/c/test /mnt/picked /mnt/h /mnt/c' "$dir"
