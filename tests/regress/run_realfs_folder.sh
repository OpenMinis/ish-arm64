#!/bin/bash
# realfs of a folder that the host has open (realfs_mount_folder): the guest uses it,
# the host moves it to another place meanwhile, and the guest goes on.
#   run_realfs_folder.sh -i ISH -r ROOT     ROOT: a fakefs root with a shell
ish= root=
while getopts i:r: o; do case $o in i) ish=$OPTARG ;; r) root=$OPTARG ;; *) exit 2 ;; esac; done
[ -x "$ish" ] && [ -d "$root" ] || { sed -n 2,4p "$0"; exit 2; }
dir=$(mktemp -d "${TMPDIR:-/tmp}/rf.XXXXXX") || exit 1
dir=$(cd "$dir" && pwd -P)
trap 'rm -rf "${dir:?}/one" "${dir:?}/two"; rm -f "$dir/out" "$dir/secret"; rmdir "$dir"' EXIT
mkdir "$dir/one"; echo "of the host" > "$dir/one/a"; echo secret > "$dir/secret"; ln -s ../secret "$dir/one/out"
ISH_TEST_FOLDER="/mnt/picked=$dir/one" timeout 60 "$ish" -f "$root" /bin/sh -c '
    cd /mnt/picked && cat a && mkdir -p d/e && cd d/e && pwd && echo guest > f && cp /bin/busybox busybox
    mount | grep picked; cat /mnt/picked/out; ./busybox true && echo runs
    echo go > /mnt/picked/go; while [ -e /mnt/picked/go ]; do sleep 0.1; done
    pwd; echo moved > g; ls /mnt/picked/d/e; cat ../../a; cd / && umount /mnt/picked && ls /mnt/picked | wc -l
' > "$dir/out" 2>&1 < /dev/null &
for _ in $(seq 200); do [ -e "$dir/one/go" ] && break; sleep 0.1; done
mv "$dir/one" "$dir/two"; rm -f "$dir/two/go"; wait
status=0
check() { if [ "$2" = "$3" ]; then echo "PASS: $1"; else echo "FAIL: $1: $2 (not $3)"; status=1; fi; }
check "the guest's side" "$(tr '\n' ' ' < "$dir/out" | sed 's/  */ /g; s/(rw[^)]*)/(rw)/')" \
    "of the host /mnt/picked/d/e picked on /mnt/picked type real (rw) cat: can't open '/mnt/picked/out': No such file or directory runs /mnt/picked/d/e busybox f g of the host 0 "
check "the host's side" "$(cat "$dir/two/d/e/f" "$dir/two/d/e/g" | tr '\n' ' ')" "guest moved "
exit $status
