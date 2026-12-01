#!/bin/sh
# A bind mount's host link must not outlive the mount. The link's target is
# relative, so after the app's container moves (iOS gives an updated or
# reinstalled app a new container path), a link left at the old container's
# guest path reached the NEW container's folder: deleting a file by its old
# path deleted the live one. The Flutter tool does exactly that with the
# outputs its earlier builds recorded, so builds in the iPad's projects
# folder lost build_hooks_result.json mid-build.
#
# Several ish processes may share a rootfs, so a link goes only once no other
# process is there to use it.
#
# Usage: regress_bind_stale.sh <ish binary> <fakefs rootfs>
# The rootfs is copied (cloned on APFS), never changed.
set -u
ISH=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
ROOTFS=$2
base=${REGRESS_TMP:-${TMPDIR:-/tmp}}
T=$(mktemp -d "${base%/}/bind_stale.XXXXXX")
T=$(cd "$T" && pwd -P)
holder=
trap 'if [ -n "$holder" ]; then kill "$holder" 2>/dev/null; fi; rm -rf "$T"' EXIT
fail=0
check() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: got '$2', want '$3'"; fail=1; fi; }
state() { if [ -L "$1" ]; then echo kept; else echo removed; fi; }

mkdir -p "$T/c1/Documents/Projects" "$T/c1/Library"
cp -cR "$ROOTFS" "$T/c1/Library/root" 2>/dev/null || cp -R "$ROOTFS" "$T/c1/Library/root"
echo live > "$T/c1/Documents/Projects/f.txt"
old="$T/c1/Documents/Projects"
new="$T/c2/Documents/Projects"
"$ISH" -f "$T/c1/Library/root" /bin/mkdir -p "$T/c1/Documents" "$T/c2/Documents" /mnt 2>/dev/null

out=$("$ISH" -f "$T/c1/Library/root" -b "$old=$old" /bin/cat "$old/f.txt" 2>/dev/null)
check "the mount shows the folder" "$out" live

mv "$T/c1" "$T/c2"
root="$T/c2/Library/root"
out=$("$ISH" -f "$root" -b "$new=$new" /bin/sh -c \
    "if [ -e '$old/f.txt' ]; then echo stale; fi; rm -f '$old/f.txt'; echo other > '$new/g.txt'; cat '$new/f.txt'" 2>/dev/null)
check "the old container's path is gone and deleting by it spares the live file" "$out" live
check "the live file is still on the host" "$(cat "$new/f.txt" 2>/dev/null)" live

out=$("$ISH" -f "$root" /bin/sh -c "cat '$new/g.txt' 2>/dev/null || echo gone" 2>/dev/null)
check "a folder no longer mounted stops showing" "$out" gone

# Two processes on one rootfs: the second must leave the first one's link.
link="$root/data/mnt/held"
rm -f "$new/ready" "$new/go"
"$ISH" -f "$root" -b "/mnt/held=$new" /bin/sh -c \
    'echo > /mnt/held/ready; until [ -e /mnt/held/go ]; do sleep 0.1; done; ls /mnt/held/f.txt > /mnt/held/seen' 2>/dev/null &
holder=$!
n=0
while [ ! -e "$new/ready" ] && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
out=$("$ISH" -f "$root" -b "/mnt/other=$new" /bin/cat /mnt/other/f.txt 2>/dev/null)
check "a second process mounts beside the first" "$out" live
check "it leaves the link the first one uses" "$(state "$link")" kept
echo > "$new/go"
wait "$holder"
holder=
check "the first process still reaches its folder" "$(cat "$new/seen" 2>/dev/null)" /mnt/held/f.txt
"$ISH" -f "$root" /bin/true 2>/dev/null
check "once both are gone, their links go" "$(state "$link") $(state "$root/data/mnt/other")" "removed removed"

# A link from before bind_links existed may belong to an older ish that is
# still running, so the upgrade leaves it (on iOS, where the app is alone, it
# removes them all).
if command -v sqlite3 >/dev/null 2>&1; then
    link="$root/data/mnt/unrecorded"
    ln -s "$new" "$link"
    sqlite3 "$root/meta.db" "drop table if exists bind_links; pragma user_version=4;"
    "$ISH" -f "$root" /bin/true 2>/dev/null
    want=kept
    if [ -n "${REGRESS_SOLE_PROCESS:-}" ]; then want=removed; fi   # built with -DFAKEFS_SOLE_PROCESS=1
    check "the upgrade and a link it has no record of" "$(state "$link")" "$want"
    check "the live file survives the upgrade" "$(cat "$new/f.txt" 2>/dev/null)" live
else
    echo "skip the upgrade case: no sqlite3"
fi

[ $fail = 0 ] && echo "BIND_STALE_PASS" || echo "BIND_STALE_FAIL"
exit $fail
