#!/bin/bash
# AF_VSOCK between a guest and any program of the host's: "ish -v PATH" serves a
# Unix socket as Firecracker does (fs/vsock.h). Python plays the host.
#   run_vsock.sh -i ISH -r ROOT          ROOT: a fakefs root with a shell
#   GCC=aarch64-linux-gnu-gcc            what builds the guest's half
cd "$(dirname "$0")" || exit 1
ish= root= gcc=${GCC:-aarch64-linux-gnu-gcc}
while getopts i:r: o; do case $o in i) ish=$OPTARG ;; r) root=$OPTARG ;; *) exit 2 ;; esac; done
[ -x "$ish" ] && [ -d "$root" ] || { sed -n 2,5p "$0"; exit 2; }
dir=$(mktemp -d "${TMPDIR:-/tmp}/vs.XXXXXX") || exit 1
trap 'rm -f "$dir"/*; rmdir "$dir"' EXIT
$gcc -static -O1 -o "$dir/vsock_guest" vsock_guest.c || exit 1
python3 vsock_host.py "$ish" "$root" "$dir"
