#!/bin/sh
# A folder bind-mounted at two guest paths must answer getcwd by the one the
# process entered through, as each bind mount on Linux is its own mount point.
# An app may mount the iPad's projects folder at its /var/mobile/... path and
# at its /private/var/mobile/... path (iOS's /var links to /private/var), and
# both resolve to one host folder. getpath mapped that folder back through the
# first mount that matched, so after `cd /private/var/...` getcwd answered
# /var/..., and tools comparing the two (the Flutter tool, Dart's package
# resolution) saw a different directory from the one they had entered.
#
# Usage: regress_bind_cwd.sh <ish binary> <fakefs rootfs>
# The rootfs is copied (cloned on APFS), never changed.
set -u
ISH=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
ROOTFS=$2
base=${REGRESS_TMP:-${TMPDIR:-/tmp}}
T=$(mktemp -d "${base%/}/bind_cwd.XXXXXX")
trap 'rm -rf "$T"' EXIT
fail=0
check() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: got '$2', want '$3'"; fail=1; fi; }

mkdir -p "$T/projects/app/lib"
echo live > "$T/projects/app/lib/f.txt"
cp -cR "$ROOTFS" "$T/root" 2>/dev/null || cp -R "$ROOTFS" "$T/root"
"$ISH" -f "$T/root" /bin/mkdir -p /var/mobile /private/var/mobile 2>/dev/null

where() {
    "$ISH" -f "$T/root" -b "$1=$T/projects" -b "$2=$T/projects" /bin/sh -c \
        "cd '$3/app/lib' && exec 3<f.txt && echo \"\$(pwd -P) \$(readlink /proc/self/cwd) \$(readlink /proc/self/fd/3) \$(cat f.txt)\"" 2>/dev/null
}

for order in var-first private-first; do
    case $order in
        var-first) first=/var/mobile/projects; second=/private/var/mobile/projects ;;
        *) first=/private/var/mobile/projects; second=/var/mobile/projects ;;
    esac
    for entered in /var/mobile/projects /private/var/mobile/projects; do
        want="$entered/app/lib $entered/app/lib $entered/app/lib/f.txt live"
        check "$order, entered by $entered: getcwd, /proc/self/cwd and an fd" \
            "$(where "$first" "$second" "$entered")" "$want"
    done
done

[ $fail = 0 ] && echo "BIND_CWD_PASS" || echo "BIND_CWD_FAIL"
exit $fail
