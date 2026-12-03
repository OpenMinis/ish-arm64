#!/bin/sh
# A bind mount's host link must not outlive the mount. The link's target is
# relative, so after the app's container moves (iOS gives an updated or
# reinstalled app a new container path), a link left at the old container's
# guest path reached the NEW container's folder: deleting a file by its old
# path deleted the live one. The Flutter tool does exactly that with the
# outputs its earlier builds recorded, so builds in the iPad's projects
# folder lost build_hooks_result.json mid-build.
#
# Usage: regress_bind_stale.sh <ish binary> <fakefs rootfs>
# The rootfs is copied (cloned on APFS), never changed.
set -u
ISH=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
ROOTFS=$2
base=${REGRESS_TMP:-${TMPDIR:-/tmp}}
T=$(mktemp -d "${base%/}/bind_stale.XXXXXX")
trap 'rm -rf "$T"' EXIT
fail=0
check() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: got '$2', want '$3'"; fail=1; fi; }

mkdir -p "$T/c1/Documents/Projects" "$T/c1/Library"
cp -cR "$ROOTFS" "$T/c1/Library/root" 2>/dev/null || cp -R "$ROOTFS" "$T/c1/Library/root"
echo live > "$T/c1/Documents/Projects/f.txt"
old="$T/c1/Documents/Projects"
new="$T/c2/Documents/Projects"

out=$("$ISH" -f "$T/c1/Library/root" -b "$old" /bin/cat "$old/f.txt" 2>/dev/null)
check "the mount shows the folder" "$out" live

mv "$T/c1" "$T/c2"
out=$("$ISH" -f "$T/c2/Library/root" -b "$new" /bin/sh -c \
    "if [ -e '$old/f.txt' ]; then echo stale; fi; rm -f '$old/f.txt'; echo other > '$new/g.txt'; cat '$new/f.txt'" 2>/dev/null)
check "the old container's path is gone and deleting by it spares the live file" "$out" live
check "the live file is still on the host" "$(cat "$new/f.txt" 2>/dev/null)" live

out=$("$ISH" -f "$T/c2/Library/root" /bin/sh -c "cat '$new/g.txt' 2>/dev/null || echo gone" 2>/dev/null)
check "a folder no longer mounted stops showing" "$out" gone

# A link from before bind_links existed: unrecorded, removed once on upgrade.
if command -v sqlite3 >/dev/null 2>&1; then
    link="$T/c2/Library/root/data$T/c0/Projects"
    mkdir -p "$(dirname "$link")"
    ln -s "$new" "$link"
    sqlite3 "$T/c2/Library/root/meta.db" "drop table if exists bind_links; pragma user_version=4;"
    "$ISH" -f "$T/c2/Library/root" /bin/true 2>/dev/null
    if [ -L "$link" ]; then out=kept; else out=removed; fi
    check "the upgrade removes links it has no record of" "$out" removed
    check "the live file survives the upgrade" "$(cat "$new/f.txt" 2>/dev/null)" live
else
    echo "skip the upgrade case: no sqlite3"
fi

[ $fail = 0 ] && echo "BIND_STALE_PASS" || echo "BIND_STALE_FAIL"
exit $fail
