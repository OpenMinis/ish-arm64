#!/bin/bash
# Build and run the fs/wait syscall regression tests inside iSH.
#
# These pin the behaviour of five fixes so a regression fails here rather than
# in a user's shell:
#   #30  O_DIRECTORY flag value + O_NOFOLLOW honored at path resolution
#   #31  fakefs stat/fstat st_dev (nlink, blksize) agreement
#   #29  waitpid not reporting its internal 1s timeout as EINTR
#        waitid si_status/si_code decoding
#        waitid si_uid
#
# Usage:
#   tests/regress/run.sh [-i <ish binary>] [-r <rootfs>] [-f <fakefs path>]
#
#   -i  iSH binary to test. Default: the first of build-arm64-release/ish,
#       build/ish that exists.
#   -r  rootfs to run against, passed to iSH as -r. Default alpine-arm64-321.
#   -f  a file under a fakefs mount point (e.g. /var/minis/shared/doc.txt) to
#       additionally check stat/fstat agreement on. Only meaningful when the
#       rootfs is mounted with -f and a path-translate hook is installed, so it
#       is optional; without it the #31 assertions still run against the rootfs.
#
# The guest test binary is built with a cross-compiler (aarch64-linux-musl-gcc
# by default, override with $CC_GUEST). If none is available the script skips
# rather than failing, since the toolchain is not part of the repo.

set -u
cd "$(dirname "$0")/../.."

ISH=""
ROOTFS="alpine-arm64-321"
FAKEFS_PATH=""
MOUNT_FLAG="-r"

while getopts "i:r:f:m:h" opt; do
    case $opt in
        i) ISH="$OPTARG" ;;
        r) ROOTFS="$OPTARG" ;;
        f) FAKEFS_PATH="$OPTARG" ;;
        m) MOUNT_FLAG="$OPTARG" ;;
        h) sed -n '2,26p' "$0"; exit 0 ;;
        *) exit 2 ;;
    esac
done

if [ -z "$ISH" ]; then
    for cand in build-arm64-release/ish build/ish; do
        if [ -x "$cand" ]; then ISH="$cand"; break; fi
    done
fi
if [ -z "$ISH" ] || [ ! -x "$ISH" ]; then
    echo "no iSH binary found; build one or pass -i <path>" >&2
    exit 2
fi
if [ ! -d "$ROOTFS" ]; then
    echo "rootfs $ROOTFS not found; pass -r <path>" >&2
    exit 2
fi

# Host-side, so it needs no guest compiler: bind-mount links after a restart.
bind_status=0
if [ "$MOUNT_FLAG" = "-f" ]; then
    echo "########## bind-mount links ##########"
    sh tests/regress/regress_bind_stale.sh "$ISH" "$ROOTFS" || bind_status=1
    echo
    echo "########## one folder at two bind mounts ##########"
    sh tests/regress/regress_bind_cwd.sh "$ISH" "$ROOTFS" || bind_status=1
    echo
fi

CC_GUEST="${CC_GUEST:-aarch64-linux-musl-gcc}"
if ! command -v "$CC_GUEST" >/dev/null 2>&1; then
    echo "SKIP: no guest cross-compiler ($CC_GUEST) available." >&2
    echo "      Install one or set CC_GUEST to build tests/regress/regress_syscall.c." >&2
    exit $bind_status
fi

SRC=tests/regress/regress_syscall.c
# With -f the guest's / lives under <rootfs>/data; with -r it is <rootfs> itself.
GUEST_ROOT="$ROOTFS"
if [ "$MOUNT_FLAG" = "-f" ]; then
    GUEST_ROOT="$ROOTFS/data"
fi
BIN="$GUEST_ROOT/tmp/regress_syscall"
mkdir -p "$GUEST_ROOT/tmp"
echo "building $SRC with $CC_GUEST"
if ! "$CC_GUEST" -static -O0 -Wall -o "$BIN" "$SRC"; then
    echo "failed to build $SRC" >&2
    exit 1
fi
cp tests/regress/regress_cp.sh "$GUEST_ROOT/tmp/regress_cp.sh"

# A fakefs keeps its own metadata in meta.db, so files dropped straight into
# data/ are invisible to the guest. Register them by copying through the guest
# itself; the shell script is small enough for this to be cheap, but the test
# binary is not, so -f mode runs only the cp cases and expects the syscall
# binary to be run separately under -r (where every one of these assertions is
# equally valid -- none of them depend on the mount type).
if [ "$MOUNT_FLAG" = "-f" ]; then
    rm -f "$BIN"
    b64_sh=$(base64 < tests/regress/regress_cp.sh | tr -d '\n')
    rm -f "$GUEST_ROOT/tmp/regress_cp.sh"
    if ! "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/sh -c \
        "printf %s '$b64_sh' | base64 -d > /tmp/regress_cp.sh"; then
        echo "failed to stage regress_cp.sh into the fakefs" >&2
        exit 1
    fi
fi

status=$bind_status

if [ "$MOUNT_FLAG" = "-f" ]; then
    echo
    echo "########## syscall regressions ##########"
    echo "  SKIP  staging a static binary into a fakefs is impractical;"
    echo "        run these with -r <rootfs> (assertions are mount-independent)."
else
    echo
    echo "########## syscall regressions ($ISH $MOUNT_FLAG $ROOTFS) ##########"
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_syscall ${FAKEFS_PATH:+"$FAKEFS_PATH"} || status=1

    echo
    echo "########## FMOV immediate decode ##########"
    if "$CC_GUEST" -static -O0 -Wall -o "$GUEST_ROOT/tmp/regress_fmov_imm" \
            tests/regress/regress_fmov_imm.c tests/regress/regress_fmov_imm.S; then
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fmov_imm || status=1
        rm -f "$GUEST_ROOT/tmp/regress_fmov_imm"
    else
        echo "failed to build regress_fmov_imm" >&2
        status=1
    fi

    # Dart SDK start-up syscalls.
    echo
    echo "########## Dart SDK start-up syscalls ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_dart_syscalls" \
            tests/regress/regress_dart_syscalls.c; then
        out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_dart_syscalls 2>/dev/null)
        echo "$out"
        echo "$out" | tail -1 | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_dart_syscalls"
    else
        echo "failed to build regress_dart_syscalls" >&2
        status=1
    fi

    # AF_NETLINK stub: no read blocks without bound; links and addresses are
    # the host's; everything else is refused at once. The second run pins
    # the ISH_NETLINK_ROUTE=empty switch (read from the host environment).
    echo
    echo "########## netlink stub ##########"
    if "$CC_GUEST" -static -O0 -Wall -o "$GUEST_ROOT/tmp/regress_netlink_stub" \
            tests/regress/regress_netlink_stub.c; then
        out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_netlink_stub 2>/dev/null)
        echo "$out"
        echo "$out" | grep -Eq '^[0-9]+ passed, 0 failed$|^SKIP' || status=1
        out=$(ISH_NETLINK_ROUTE=empty "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_netlink_stub route-empty "(d)" 2>/dev/null)
        echo "$out"
        echo "$out" | grep -Eq '^[0-9]+ passed, 0 failed$|^SKIP' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_netlink_stub"
    else
        echo "failed to build regress_netlink_stub" >&2
        status=1
    fi

    # A shared file mapping longer than the file: pages the file is grown to
    # and written through a descriptor show in the mapping (bbolt / etcd).
    echo
    echo "########## shared mapping past the end of the file ##########"
    if "$CC_GUEST" -static -O0 -Wall -o "$GUEST_ROOT/tmp/regress_mmap_shared_grow" \
            tests/regress/regress_mmap_shared_grow.c; then
        out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_mmap_shared_grow 2>/dev/null)
        echo "$out"
        echo "$out" | grep -Eq '^[0-9]+ passed, 0 failed$' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_mmap_shared_grow"
    else
        echo "failed to build regress_mmap_shared_grow" >&2
        status=1
    fi

    # Thousands of 1MB anonymous mappings beyond the low 4GB: the high
    # address space is handed out at page granularity, not a 512GB subtree
    # per mapping (cc1 on a big parser.c got ENOMEM after 512 of them).
    echo
    echo "########## many small mappings above 4GB ##########"
    if "$CC_GUEST" -static -O0 -Wall -o "$GUEST_ROOT/tmp/regress_mmap_many" \
            tests/regress/regress_mmap_many.c; then
        out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_mmap_many 2>/dev/null)
        echo "$out"
        echo "$out" | grep -Eq '^[0-9]+ passed, 0 failed$' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_mmap_many"
    else
        echo "failed to build regress_mmap_many" >&2
        status=1
    fi

    # Directory listings: getdents with buffers too small for an entry, the
    # d_off cookies, telldir/seekdir, rewinddir and lseek on a directory fd.
    # getdents keeps an entry that did not fit for the next call instead of
    # seeking the host directory back (telldir an entry twice).
    echo
    echo "########## directory listing semantics ##########"
    if "$CC_GUEST" -static -O0 -Wall -o "$GUEST_ROOT/tmp/regress_dirents" \
            tests/regress/regress_dirents.c; then
        out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_dirents 2>/dev/null)
        echo "$out"
        echo "$out" | grep -q '^PASSED: 0 failures$' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_dirents"
    else
        echo "failed to build regress_dirents" >&2
        status=1
    fi

    # A process exiting while its other threads wait in epoll_wait must leave
    # the kernel able to fork. On a fast idle host the safety valve rarely
    # leaks anything, so this passing here is necessary, not sufficient; the
    # leak path itself is exercised on a loaded device (see README).
    # A SIGSEGV handled by the guest at the same pc must keep being delivered
    # (HotSpot null checks): 258+ used to kill the process.
    echo
    echo "########## SIGSEGV handled at the same site ##########"
    if "$CC_GUEST" -static -O1 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_segv_handler_loop" \
            tests/regress/regress_segv_handler_loop.c; then
        for mode in "" "onstack" "x thread"; do
            out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_segv_handler_loop 10000 $mode 2>/dev/null | tail -1)
            echo "[$mode] $out"
            echo "$out" | grep -q ' OK$' || status=1
        done
        rm -f "$GUEST_ROOT/tmp/regress_segv_handler_loop"
    else
        echo "failed to build regress_segv_handler_loop" >&2
        status=1
    fi

    # exit reported by the leader.
    echo
    echo "########## exit reported by the leader ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_exit_by_leader" \
            tests/regress/regress_exit_by_leader.c; then
        out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_exit_by_leader 2>/dev/null)
        echo "$out"
        echo "$out" | tail -1 | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_exit_by_leader"
    else
        echo "failed to build regress_exit_by_leader" >&2
        status=1
    fi

    echo
    echo "########## leaked thread exit ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_leaked_thread_exit" \
            tests/regress/regress_leaked_thread_exit.c; then
        out=$(timeout 300 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_leaked_thread_exit 10 8 16 2>/dev/null | tail -1)
        echo "$out"
        echo "$out" | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_leaked_thread_exit"
    else
        echo "failed to build regress_leaked_thread_exit" >&2
        status=1
    fi

    # timerfd_settime while it fires.
    echo
    echo "########## timerfd_settime while it fires ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_timerfd_settime_race" \
            tests/regress/regress_timerfd_settime_race.c; then
        out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_timerfd_settime_race 2>/dev/null)
        echo "$out"
        echo "$out" | tail -1 | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_timerfd_settime_race"
    else
        echo "failed to build regress_timerfd_settime_race" >&2
        status=1
    fi

    # timerfd set again fires.
    echo
    echo "########## timerfd set again fires ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_timerfd_rearm" \
            tests/regress/regress_timerfd_rearm.c; then
        out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_timerfd_rearm 2>/dev/null)
        echo "$out"
        echo "$out" | tail -1 | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_timerfd_rearm"
    else
        echo "failed to build regress_timerfd_rearm" >&2
        status=1
    fi

    # ppoll below a millisecond, select's count.
    echo
    echo "########## ppoll below a millisecond, select's count ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_ppoll_select" \
            tests/regress/regress_ppoll_select.c; then
        out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_ppoll_select 2>/dev/null)
        echo "$out"
        echo "$out" | tail -1 | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_ppoll_select"
    else
        echo "failed to build regress_ppoll_select" >&2
        status=1
    fi

    # poll() / select() racing close() of the same fds must not crash the
    # emulator (FIX-261109-13: the fd reference used to be taken after
    # files->lock was dropped).
    echo
    echo "########## poll / select vs close ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_poll_close_race" \
            tests/regress/regress_poll_close_race.c; then
        out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_poll_close_race 5 4 2>/dev/null | tail -1)
        echo "$out"
        echo "$out" | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_poll_close_race"
    else
        echo "failed to build regress_poll_close_race" >&2
        status=1
    fi

    # A thread in epoll_wait while another changes the set: the sockrestart
    # listen-wait count stayed above 0 and left a freed task on a global list
    # (codex on a Linux host: SIGSEGV; before the fix this hangs at exit).
    echo
    echo "########## epoll set changed under a waiter ##########"
    if "$CC_GUEST" -static -O0 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_poll_set_change" \
            tests/regress/regress_poll_set_change.c; then
        out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_poll_set_change 2>/dev/null; echo "rc=$?")
        echo "$out" | grep -v '^rc='
        echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
        rm -f "$GUEST_ROOT/tmp/regress_poll_set_change"
    else
        echo "failed to build regress_poll_set_change" >&2
        status=1
    fi

    # System V shared memory (kernel/shm.c): PostgreSQL's postmaster interlock.
    echo
    echo "########## fifo: poll sees data and hangup, open waits, ENXIO/EPIPE ##########"
    if "$CC_GUEST" -static -O1 -Wall -o "$GUEST_ROOT/tmp/regress_fifo" tests/regress/regress_fifo.c; then
        out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fifo 2>&1; echo "rc=$?")
        echo "$out" | grep -v '^rc='
        echo "$out" | grep -q '^fifo ok' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
        rm -f "$GUEST_ROOT/tmp/regress_fifo"
    else
        echo "failed to build regress_fifo" >&2
        status=1
    fi

    echo "########## sysv shm: shmget/shmat/shmdt/shmctl ##########"
    if "$CC_GUEST" -static -O1 -Wall -o "$GUEST_ROOT/tmp/regress_shm" tests/regress/regress_shm.c; then
        out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_shm 2>&1; echo "rc=$?")
        echo "$out" | grep -v '^rc='
        echo "$out" | grep -q '^shm ok' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
        rm -f "$GUEST_ROOT/tmp/regress_shm"
    else
        echo "failed to build regress_shm" >&2
        status=1
    fi

    # A crash is a crash, whatever the process printed first: stderr and the
    # signal reach the parent.
    echo
    echo "########## crash status ##########"
    if "$CC_GUEST" -static -O1 -Wall -o "$GUEST_ROOT/tmp/regress_crash_status" \
            tests/regress/regress_crash_status.c; then
        out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_crash_status 2>/dev/null)
        echo "$out"
        echo "$out" | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_crash_status"
    else
        echo "failed to build regress_crash_status" >&2
        status=1
    fi

    # /proc and /sys entries reached by several paths. A mode each, as only the
    # first look in the life of an ish sets an entry's parent.
    echo
    echo "########## /proc entries reached by several paths ##########"
    if "$CC_GUEST" -static -O1 -Wall -pthread -o "$GUEST_ROOT/tmp/regress_proc_tree" \
            tests/regress/regress_proc_tree.c; then
        for mode in root-first pid-first concurrent tree; do
            out=$(timeout 120 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_proc_tree $mode 2>/dev/null)
            echo "${out:-FAIL $mode: ish ended}" | tail -20
            echo "$out" | grep -q "^PASS $mode$" || status=1
        done
        rm -f "$GUEST_ROOT/tmp/regress_proc_tree"
    else
        echo "failed to build regress_proc_tree" >&2
        status=1
    fi

    # st_dev and st_ino of pipes, sockets, eventfds: diff <(a) <(b) reads
    # nothing when two files have the same pair.
    echo
    echo "########## stat of descriptors without a path ##########"
    if "$CC_GUEST" -static -O1 -Wall -o "$GUEST_ROOT/tmp/regress_anon_inode" \
            tests/regress/regress_anon_inode.c; then
        out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_anon_inode 2>/dev/null)
        echo "$out" | tail -20
        echo "$out" | grep -Eq '^[0-9]+ passed, 0 failed$' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_anon_inode"
    else
        echo "failed to build regress_anon_inode" >&2
        status=1
    fi

    # Waits of over a minute without a tty: nobody ends them. Takes that long.
    echo
    echo "########## idle for over a minute ##########"
    if "$CC_GUEST" -static -O0 -Wall -o "$GUEST_ROOT/tmp/regress_poll_idle" \
            tests/regress/regress_poll_idle.c; then
        out=$(timeout 150 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_poll_idle 75 2>/dev/null | tail -1)
        echo "$out"
        echo "$out" | grep -q '^PASS' || status=1
        rm -f "$GUEST_ROOT/tmp/regress_poll_idle"
    else
        echo "failed to build regress_poll_idle" >&2
        status=1
    fi

fi

# Whom a program runs as.
echo
echo "########## whom a program runs as ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_exec_ids" tests/regress/regress_exec_ids.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_exec_ids 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_exec_ids"
else
    echo "failed to build regress_exec_ids" >&2
    status=1
fi

# Signals against blocking calls: the output must equal the expected file,
# which is what a real arm64 Alpine prints. Staged through the guest so it
# works on a fakefs as well; the ^C-on-a-pty cases (5*) need a /dev/ptmx,
# which only a fakefs (-m -f) has, so -r leaves them out. 9f runs again
# in-process while the host bombards iSH with SIGUSR1 (iSH's guest-signal
# wake-up), so its blocking read takes host EINTRs with no guest signal
# behind them and must retry without the caller noticing.
#
# Both guest-signal tests run twice: as is, and with SIGUSR1 blocked in iSH's
# initial mask (host_block_sigusr1), which is how an app that starts guest
# processes from a GCD worker runs them. A guest thread must be woken either
# way, or kill -9 cannot end a thread blocked in a host read or write.
host_mask=$(mktemp "${TMPDIR:-/tmp}/host_block_sigusr1.XXXXXX")
if ! cc -O1 -o "$host_mask" tests/regress/host_block_sigusr1.c; then
    echo "failed to build host_block_sigusr1" >&2
    status=1
fi
echo
echo "########## signals vs blocking calls ##########"
sig_bin=$(mktemp "${TMPDIR:-/tmp}/regress_signal_eintr.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -pthread -o "$sig_bin" tests/regress/regress_signal_eintr.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_signal_eintr status=none < "$sig_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_signal_eintr; then
    expected=$(cat tests/regress/regress_signal_eintr.expected)
    if [ "$MOUNT_FLAG" != "-f" ]; then
        echo "  SKIP  5a-5d (^C on a pty): no /dev/ptmx without a fakefs (-m -f)"
        expected=$(echo "$expected" | grep -v '^5')
    fi
    for mask in "" "$host_mask"; do
        out=$(timeout 900 $mask "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_signal_eintr 2>/dev/null)
        [ "$MOUNT_FLAG" != "-f" ] && out=$(echo "$out" | grep -v '^5')
        label=${mask:+" (SIGUSR1 blocked in iSH)"}
        if [ "$out" = "$expected" ]; then
            echo "PASS: every case matches arm64 Linux$label"
        else
            echo "FAIL: differs from arm64 Linux$label:"
            diff <(echo "$expected") <(echo "$out")
            status=1
        fi
    done
    sig_out=$(mktemp "${TMPDIR:-/tmp}/regress_9f.XXXXXX")
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_signal_eintr -n 9f > "$sig_out" 2>/dev/null &
    ish_pid=$!
    # only once the case runs: before iSH installs its handler SIGUSR1 kills it
    while kill -0 $ish_pid 2>/dev/null && ! grep -q 9f "$sig_out"; do sleep 0.05; done
    while kill -0 $ish_pid 2>/dev/null; do kill -USR1 $ish_pid 2>/dev/null; sleep 0.005; done
    wait $ish_pid
    if grep -q 'read=4 ok data, took >=1900ms yes' "$sig_out"; then
        echo "PASS: 9f under host SIGUSR1"
    else
        echo "FAIL: 9f under host SIGUSR1: $(cat "$sig_out")"
        status=1
    fi
    rm -f "$sig_out"
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_signal_eintr
else
    echo "failed to build or stage regress_signal_eintr" >&2
    status=1
fi
rm -f "$sig_bin"

# Threads blocked in a host write, read, accept or flock must not survive
# kill -9 or a sibling's _exit, with or without SIGUSR1 in iSH's mask.
echo
echo "########## kill threads blocked in host calls ##########"
kill_bin=$(mktemp "${TMPDIR:-/tmp}/regress_kill_blocked.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -pthread -o "$kill_bin" tests/regress/regress_kill_blocked.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_kill_blocked status=none < "$kill_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_kill_blocked; then
    expected=$(cat tests/regress/regress_kill_blocked.expected)
    for mask in "" "$host_mask"; do
        out=$(timeout 300 $mask "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_kill_blocked 2>/dev/null)
        label=${mask:+" (SIGUSR1 blocked in iSH)"}
        if [ "$out" = "$expected" ]; then
            echo "PASS: every case matches arm64 Linux$label"
        else
            echo "FAIL: differs from arm64 Linux$label:"
            diff <(echo "$expected") <(echo "$out")
            status=1
        fi
    done
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_kill_blocked
else
    echo "failed to build or stage regress_kill_blocked" >&2
    status=1
fi
rm -f "$kill_bin" "$host_mask"

# mmap/mprotect/munmap must get the address-space lock while other threads
# spin in guest code.
echo
echo "########## address-space writer vs spinning threads ##########"
starve_bin=$(mktemp "${TMPDIR:-/tmp}/regress_writer_starve.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -pthread -o "$starve_bin" tests/regress/regress_writer_starve.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_writer_starve status=none < "$starve_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_writer_starve; then
    timeout 300 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_writer_starve || status=1
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_writer_starve
else
    echo "failed to build or stage regress_writer_starve" >&2
    status=1
fi
rm -f "$starve_bin"

# A compare, a load that takes the JIT's slow path, then a flag read: the
# flags must come through the slow path's own compare. iSH exits 0 whatever
# the guest does, so the verdict is read from what the test prints.
echo
echo "########## flags across a load's slow path ##########"
flags_bin=$(mktemp "${TMPDIR:-/tmp}/regress_flags_slow_path.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -o "$flags_bin" tests/regress/regress_flags_slow_path.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_flags_slow_path status=none < "$flags_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_flags_slow_path; then
    out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_flags_slow_path)
    echo "$out"
    case "$out" in ok*) echo "PASS: flags survive the slow path" ;; *) echo "FAIL: flags across the slow path"; status=1 ;; esac
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_flags_slow_path
else
    echo "failed to build or stage regress_flags_slow_path" >&2
    status=1
fi
rm -f "$flags_bin"

# Stores to PROT_NONE and read-only pages that share a 16KB host page with
# writable ones fault, in hot code too (fastmem protects host pages).
echo
echo "########## page rights within a host page ##########"
rights_bin=$(mktemp "${TMPDIR:-/tmp}/regress_fastmem_rights.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -o "$rights_bin" tests/regress/regress_fastmem_rights.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_fastmem_rights status=none < "$rights_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_fastmem_rights; then
    out=$("$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fastmem_rights)
    echo "$out"
    case "$out" in ok*) echo "PASS: page rights within a host page" ;; *) echo "FAIL: page rights within a host page"; status=1 ;; esac
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_fastmem_rights
else
    echo "failed to build or stage regress_fastmem_rights" >&2
    status=1
fi
# Process groups.
echo
echo "########## process groups ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_pgroup" tests/regress/regress_pgroup.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_pgroup 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_pgroup"
else
    echo "failed to build regress_pgroup" >&2
    status=1
fi
rm -f "$rights_bin"

# What Go's asynchronous preemption does: a signal handler that pushes a
# call at whatever instruction it interrupted, as fast as another thread can
# send it; registers, flags and the interrupted system calls must survive.
echo
echo "########## a call pushed by a signal handler ##########"
push_bin=$(mktemp "${TMPDIR:-/tmp}/regress_signal_pushcall.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -pthread -o "$push_bin" tests/regress/regress_signal_pushcall.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_signal_pushcall status=none < "$push_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_signal_pushcall; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_signal_pushcall 3)
    echo "$out"
    case "$out" in ok*) echo "PASS: pushed calls" ;; *) echo "FAIL: pushed calls"; status=1 ;; esac
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_signal_pushcall
else
    echo "failed to build or stage regress_signal_pushcall" >&2
    status=1
fi
# What a program would get that an embedding app starts: nothing of the emulator's.
echo
echo "########## host descriptors are close-on-exec ##########"
fds_dir=$(mktemp -d)
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_host_cloexec" tests/regress/regress_host_cloexec.c &&
        cc -O1 -o "$fds_dir/host_open_fds" tests/regress/host_open_fds.c; then
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_host_cloexec 5 > "$fds_dir/said" 2>/dev/null & fds_pid=$!
    for _ in $(seq 100); do grep -q open "$fds_dir/said" && break; sleep 0.1; done
    # 666 is the command line's own, for its log.
    grep -q open "$fds_dir/said" && "$fds_dir/host_open_fds" "$fds_pid" 666 || { echo "FAIL: see above"; status=1; }
    wait "$fds_pid"
    rm -f "$GUEST_ROOT/tmp/regress_host_cloexec"
else
    echo "failed to build regress_host_cloexec" >&2
    status=1
fi
rm -rf "$fds_dir"

rm -f "$push_bin"

# UDP multicast over the loopback: joining and leaving groups, IP_PKTINFO
# and IPV6_PKTINFO, a shared port, SO_BINDTODEVICE. iSH exits 0 whatever the
# guest does, so the verdict is read from what the test prints.
echo
echo "########## UDP multicast ##########"
mcast_bin=$(mktemp "${TMPDIR:-/tmp}/regress_multicast.XXXXXX")
if "$CC_GUEST" -static -O1 -Wall -o "$mcast_bin" tests/regress/regress_multicast.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_multicast status=none < "$mcast_bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_multicast; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_multicast 2>/dev/null)
    echo "$out" | grep -v '^PASS'
    if echo "$out" | grep -q '^FAIL' || ! echo "$out" | grep -q '^PASS SO_BINDTODEVICE with no name unbinds$'; then
        status=1
    else
        echo "PASS: $(echo "$out" | grep -c '^PASS') multicast cases match arm64 Linux"
    fi
    # The destination policy (fs/netpolicy.h) with the table MinisApp ships:
    # every multicast path, UDP 5353, the LocalDevVPN range and the device
    # services are EPERM, the rest keeps working, one log line per process.
    # The verdicts are on stdout, iSH's log on stderr: kept apart so a log
    # line can never split a verdict.
    policy_log=$(mktemp "${TMPDIR:-/tmp}/regress_netpolicy_log.XXXXXX")
    out=$(ISH_NETPOLICY_RULES=tests/regress/regress_netpolicy.rules timeout 120 \
            "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_multicast policy 2>"$policy_log")
    echo "$out" | grep -v '^PASS'
    if echo "$out" | grep -q '^FAIL' || [ "$(grep -c '\[Net\]\[Policy\] denied' "$policy_log")" != 1 ] ||
            ! echo "$out" | grep -q '^PASS the allowed iCTRL port during the block is not refused$'; then
        status=1
    else
        echo "PASS: $(echo "$out" | grep -c '^PASS') destination policy cases, one log line"
    fi
    rm -f "$policy_log"
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_multicast
else
    echo "failed to build or stage regress_multicast" >&2
    status=1
fi
rm -f "$mcast_bin"

# Transparent TCP forwarding (fs/xnet.h) against a fake SOCKS5 entry, and
# the proof that it changes nothing while off: what plain sockets do must be
# byte for byte the same with no configuration, with the switch off, and
# with it on.
echo
echo "########## transparent TCP forwarding (xnet) ##########"
xnet_dir=$(mktemp -d "${TMPDIR:-/tmp}/regress_xnet.XXXXXX")
if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: no python3 for the fake entry"
elif "$CC_GUEST" -static -O1 -Wall -o "$xnet_dir/bin" tests/regress/regress_xnet.c -lpthread &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_xnet status=none < "$xnet_dir/bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_xnet; then
    head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$xnet_dir/pass"
    python3 tests/regress/xnet_fake_entry.py "$xnet_dir/port" "$xnet_dir/pass" "$xnet_dir/entry.log" &
    entry_pid=$!
    for _ in $(seq 50); do [ -s "$xnet_dir/port" ] && break; sleep 0.1; done
    # xnet_conf <port> <fail_closed> <enabled>
    xnet_conf() {
        printf 'port=%s\nuser=shell\npassword=%s\nconn_id=1\nhook=198.18.0.0/15,fd00:1::/64\n' "$1" "$(cat "$xnet_dir/pass")"
        printf 'exempt=198.19.0.0/16\nself=192.0.2.10,fd00:1::10\nfail_closed=%s\ngeneration=1\nenabled=%s\n' "$2" "$3"
    }
    xnet_conf "$(cat "$xnet_dir/port")" 0 1 > "$xnet_dir/on.conf"
    xnet_conf "$(cat "$xnet_dir/port")" 0 0 > "$xnet_dir/off.conf"
    xnet_conf 1 0 1 > "$xnet_dir/down.conf"
    xnet_conf 1 1 1 > "$xnet_dir/closed.conf"
    xnet_run() {
        ISH_XNET_CONFIG="$1" timeout 180 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_xnet "$2" 2>/dev/null 666>>"$xnet_dir/ish.log"
    }
    out=$(xnet_run "$xnet_dir/on.conf" hook; xnet_run "$xnet_dir/down.conf" entry-down; xnet_run "$xnet_dir/closed.conf" fail-closed)
    echo "$out" | grep -v '^PASS'
    if echo "$out" | grep -q '^FAIL' || ! echo "$out" | grep -q '^PASS nothing left waiting at the end$' ||
            [ "$(echo "$out" | grep -c '^PASS')" -lt 100 ]; then
        status=1
    else
        echo "PASS: $(echo "$out" | grep -c '^PASS') forwarding cases"
    fi
    if grep -q -F -f "$xnet_dir/pass" "$xnet_dir/ish.log"; then
        echo "FAIL: the entry password reached the log"
        status=1
    fi
    xnet_run "$xnet_dir/live.conf" follow > "$xnet_dir/follow.txt" &
    follow_pid=$!
    for step in on off; do
        for _ in $(seq 200); do grep -q "^want $step" "$xnet_dir/follow.txt" && break; sleep 0.1; done
        if [ "$step" = on ]; then
            cp "$xnet_dir/on.conf" "$xnet_dir/live.tmp" && mv "$xnet_dir/live.tmp" "$xnet_dir/live.conf"
        else
            rm -f "$xnet_dir/live.conf"
        fi
    done
    wait "$follow_pid"
    if [ "$(grep -c '^PASS' "$xnet_dir/follow.txt")" = 4 ] && ! grep -q '^FAIL' "$xnet_dir/follow.txt"; then
        echo "PASS: a running guest follows the configuration file"
    else
        echo "FAIL: a running guest does not follow the configuration file"
        cat "$xnet_dir/follow.txt"
        status=1
    fi
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_xnet direct > "$xnet_dir/plain.txt" 2>/dev/null
    same=1
    for conf in off on; do
        xnet_run "$xnet_dir/$conf.conf" direct > "$xnet_dir/$conf.txt"
        cmp -s "$xnet_dir/plain.txt" "$xnet_dir/$conf.txt" || { echo "FAIL: plain sockets differ with xnet $conf"; diff "$xnet_dir/plain.txt" "$xnet_dir/$conf.txt"; same=0; status=1; }
    done
    [ "$same" = 1 ] && echo "PASS: plain sockets unchanged with xnet unconfigured, off and on"
    kill "$entry_pid"
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_xnet
else
    echo "failed to build or stage regress_xnet" >&2
    status=1
fi
# A buffer past the end of the address space is EFAULT.
echo
echo "########## addresses that wrap around ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_address_wraps" tests/regress/regress_address_wraps.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_address_wraps 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_address_wraps"
else
    echo "failed to build regress_address_wraps" >&2
    status=1
fi

# Ranges past the end of the address space.
echo
echo "########## ranges past the end of the address space ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_address_ranges" tests/regress/regress_address_ranges.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_address_ranges 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_address_ranges"
else
    echo "failed to build regress_address_ranges" >&2
    status=1
fi
rm -rf "$xnet_dir"

# Transparent UDP and DNS forwarding (fs/xnet.h, stage 2): the same fake
# entry with UDP ASSOCIATE, one that refuses it, and the same proof that
# plain datagram sockets are untouched while off.
echo
echo "########## transparent UDP and DNS forwarding (xnet) ##########"
xudp_dir=$(mktemp -d "${TMPDIR:-/tmp}/regress_xnet_udp.XXXXXX")
if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: no python3 for the fake entry"
elif "$CC_GUEST" -static -O1 -Wall -o "$xudp_dir/bin" tests/regress/regress_xnet_udp.c &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/dd of=/tmp/regress_xnet_udp status=none < "$xudp_dir/bin" &&
        "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/chmod 755 /tmp/regress_xnet_udp; then
    head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$xudp_dir/pass"
    python3 tests/regress/xnet_fake_entry.py "$xudp_dir/port" "$xudp_dir/pass" "$xudp_dir/entry.log" &
    udp_entry_pid=$!
    python3 tests/regress/xnet_fake_entry.py "$xudp_dir/port2" "$xudp_dir/pass" "$xudp_dir/entry2.log" noudp &
    noudp_entry_pid=$!
    for _ in $(seq 50); do [ -s "$xudp_dir/port" ] && [ -s "$xudp_dir/port2" ] && break; sleep 0.1; done
    # xudp_conf <port> <fail_closed> <enabled>
    xudp_conf() {
        printf 'port=%s\nuser=shell\npassword=%s\nconn_id=1\n' "$1" "$(cat "$xudp_dir/pass")"
        printf 'hook=198.18.0.0/15,fd00:1::/64,10.99.0.0/16\nudp_hook=198.18.0.0/15,fd00:1::/64\n'
        printf 'exempt=198.19.0.0/16\nresolvers=198.18.0.53,10.250.0.53\ndns_intercept=1\n'
        printf 'self=192.0.2.10,fd00:1::10\nfail_closed=%s\ngeneration=1\nenabled=%s\n' "$2" "$3"
    }
    xudp_conf "$(cat "$xudp_dir/port")" 0 1 > "$xudp_dir/on.conf"
    xudp_conf "$(cat "$xudp_dir/port")" 0 0 > "$xudp_dir/off.conf"
    xudp_conf "$(cat "$xudp_dir/port2")" 0 1 > "$xudp_dir/noudp.conf"
    xudp_conf 1 0 1 > "$xudp_dir/down.conf"
    xudp_conf 1 1 1 > "$xudp_dir/closed.conf"
    xudp_run() {
        ISH_XNET_CONFIG="$1" timeout 180 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_xnet_udp "$2" 2>/dev/null 666>>"$xudp_dir/ish.log"
    }
    out=$(xudp_run "$xudp_dir/on.conf" udp; xudp_run "$xudp_dir/down.conf" entry-down
          xudp_run "$xudp_dir/closed.conf" fail-closed; xudp_run "$xudp_dir/noudp.conf" noudp)
    echo "$out" | grep -v '^PASS'
    if echo "$out" | grep -q '^FAIL' || ! echo "$out" | grep -q '^PASS every association closed with its socket$' ||
            [ "$(echo "$out" | grep -c '^PASS')" -lt 70 ]; then
        status=1
    else
        echo "PASS: $(echo "$out" | grep -c '^PASS') UDP/DNS forwarding cases"
    fi
    if grep -q -F -f "$xudp_dir/pass" "$xudp_dir/ish.log"; then
        echo "FAIL: the entry password reached the log"
        status=1
    fi
    if grep -q '^DNS shell~x[0-9a-f]*~dns tailnode.example.ts.net$' "$xudp_dir/entry.log" &&
            grep -q '^DNS-TCP shell~x[0-9a-f]*~dns tailnode.example.ts.net$' "$xudp_dir/entry.log" &&
            ! grep -q '^SPOOF' "$xudp_dir/entry.log"; then
        echo "PASS: the entry saw DNS over UDP and TCP marked ~dns, and no datagram from elsewhere"
    else
        echo "FAIL: the entry's log is not what the DNS cases should leave"
        status=1
    fi
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_xnet_udp direct > "$xudp_dir/plain.txt" 2>/dev/null
    same=1
    for conf in off on; do
        xudp_run "$xudp_dir/$conf.conf" direct > "$xudp_dir/$conf.txt"
        cmp -s "$xudp_dir/plain.txt" "$xudp_dir/$conf.txt" || { echo "FAIL: plain datagram sockets differ with xnet $conf"; diff "$xudp_dir/plain.txt" "$xudp_dir/$conf.txt"; same=0; status=1; }
    done
    [ "$same" = 1 ] && echo "PASS: plain datagram sockets unchanged with xnet unconfigured, off and on"
    kill "$udp_entry_pid" "$noudp_entry_pid"
    "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/rm -f /tmp/regress_xnet_udp
else
    echo "failed to build or stage regress_xnet_udp" >&2
    status=1
fi
rm -rf "$xudp_dir"

# When init exits with a child still running, iSH must stop the child and
# exit 0 at once (it used to wait 2 s and die of its own SIGTERM, status 143).
echo
echo "########## init exits with a child still running ##########"
halt_start=$(date +%s)
"$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/sh -c 'sleep 30 & sleep 0.1; exit 0' < /dev/null
halt_rc=$?
halt_took=$(( $(date +%s) - halt_start ))
if [ "$halt_rc" = 0 ] && [ "$halt_took" -lt 2 ]; then
    echo "PASS: exit status 0 in under 2 s"
else
    echo "FAIL: exit status $halt_rc after ${halt_took}s"
    status=1
fi

# What a plain user may do.
echo
echo "########## what a plain user may do ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_permissions" tests/regress/regress_permissions.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_permissions 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_permissions"
else
    echo "failed to build regress_permissions" >&2
    status=1
fi

# Answers where no names can be made (/proc, /sys).
echo
echo "########## answers where no names can be made (/proc, /sys) ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_fixed_names" tests/regress/regress_fixed_names.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fixed_names 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_fixed_names"
else
    echo "failed to build regress_fixed_names" >&2
    status=1
fi

# #669: a loop whose hoisted window check failed re-entered its own block
# forever (100% CPU, no syscalls). A livelock never returns: the timeouts are
# the test. -O2 keeps high_base()'s loop in the shape that gets hoisted.
echo
echo "########## JIT hoisted window checks (#669) ##########"
if "$CC_GUEST" -static -O2 -Wall -o "$GUEST_ROOT/tmp/regress_jit_hoist" tests/regress/regress_jit_hoist.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_jit_hoist 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (124: timed out)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_jit_hoist"
else
    echo "failed to build regress_jit_hoist" >&2
    status=1
fi
# A call that waits goes on with the file it was given when another thread closes the number.
echo
echo "########## closed by another thread meanwhile ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_close_in_use" tests/regress/regress_close_in_use.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_close_in_use 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_close_in_use"
else
    echo "failed to build regress_close_in_use" >&2
    status=1
fi
# A process above the fastmem window (a static Go binary's heap is at 2^38):
# a guest register's window check remembered across the TLB slow path, and
# the live-flags TLB hit test's shift (51469d54). A host fault in native code
# shows as a guest SIGSEGV (rc 139).
echo
echo "########## JIT fastmem accesses above the window ##########"
if "$CC_GUEST" -static -O2 -Wall -o "$GUEST_ROOT/tmp/regress_jit_fastmem" tests/regress/regress_jit_fastmem.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_jit_fastmem 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: a host fault in native code)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_jit_fastmem"
else
    echo "failed to build regress_jit_fastmem" >&2
    status=1
fi
# ftruncate() of a mapped file: SIGBUS for the program, EFAULT for a system call.
echo
echo "########## a mapped file that is cut ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_mmap_cut" tests/regress/regress_mmap_cut.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_mmap_cut 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_mmap_cut"
else
    echo "failed to build regress_mmap_cut" >&2
    status=1
fi

# A file that is cut while it is mapped.
echo
echo "########## a file that is cut while it is mapped ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_cut_while_mapped" tests/regress/regress_cut_while_mapped.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_cut_while_mapped 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_cut_while_mapped"
else
    echo "failed to build regress_cut_while_mapped" >&2
    status=1
fi

# What a program sees of itself at a fault.
echo
echo "########## what a program sees of itself at a fault ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_fault_state" tests/regress/regress_fault_state.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fault_state 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_fault_state"
else
    echo "failed to build regress_fault_state" >&2
    status=1
fi

# Messages that come late.
echo
echo "########## messages that come late ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_late_message" tests/regress/regress_late_message.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_late_message 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_late_message"
else
    echo "failed to build regress_late_message" >&2
    status=1
fi
# DONTNEED outside the window: the kernel and the guest see the same pages
# (the hypervisor engine kept the old ones; chromium's readdir spun).
echo
echo "########## DONTNEED outside the window (hvf) ##########"
if "$CC_GUEST" -static -O1 -Wall -o "$GUEST_ROOT/tmp/regress_hvf_discard" tests/regress/regress_hvf_discard.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_hvf_discard 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v '^ok'
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_hvf_discard"
else
    echo "failed to build regress_hvf_discard" >&2
    status=1
fi
# A tmpfs can be unmounted, and getcwd() works in one.
echo
echo "########## umount of a tmpfs ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_tmpfs" tests/regress/regress_tmpfs.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_tmpfs 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_tmpfs"
else
    echo "failed to build regress_tmpfs" >&2
    status=1
fi

# What a tmpfs can do.
echo
echo "########## what a tmpfs can do ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_tmpfs_files" tests/regress/regress_tmpfs_files.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_tmpfs_files 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_tmpfs_files"
else
    echo "failed to build regress_tmpfs_files" >&2
    status=1
fi
# IP_RECVERR / IPV6_RECVERR accepted (glibc's resolver over UDP).
echo
echo "########## setsockopt IP_RECVERR ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_ip_recverr" tests/regress/regress_ip_recverr.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_ip_recverr 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_ip_recverr"
else
    echo "failed to build regress_ip_recverr" >&2
    status=1
fi
# Neither .. nor a link leads out of a chroot, and paths are told from its root.
echo
echo "########## chroot ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_chroot" tests/regress/regress_chroot.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_chroot 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_chroot"
else
    echo "failed to build regress_chroot" >&2
    status=1
fi
# SCM_RIGHTS on a 64-bit guest: the cmsghdr layout, several fds, truncation,
# MSG_CMSG_CLOEXEC and bad input (OpenMinis/OpenMinis#637).
echo
echo "########## SCM_RIGHTS fd passing ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_scm_rights" tests/regress/regress_scm_rights.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_scm_rights 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_scm_rights"
else
    echo "failed to build regress_scm_rights" >&2
    status=1
fi
# A folder of mode 0700 stays closed to others right after root went through it.
echo
echo "########## folders closed to others ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_search_permission" tests/regress/regress_search_permission.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_search_permission 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_search_permission"
else
    echo "failed to build regress_search_permission" >&2
    status=1
fi
# eventfd: the counter, EFD_SEMAPHORE, and pread/pwrite as ESPIPE (not a host crash).
echo
echo "########## eventfd ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_eventfd" tests/regress/regress_eventfd.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_eventfd 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: the emulator crashed)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_eventfd"
else
    echo "failed to build regress_eventfd" >&2
    status=1
fi
# setitimer() in the handler, called off, and changed by another thread.
echo
echo "########## a timer set again as its signal comes ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_timer_again" tests/regress/regress_timer_again.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_timer_again 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_timer_again"
else
    echo "failed to build regress_timer_again" >&2
    status=1
fi

# What is left of a timer.
echo
echo "########## what is left of a timer ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_alarm" tests/regress/regress_alarm.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_alarm 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_alarm"
else
    echo "failed to build regress_alarm" >&2
    status=1
fi
# A fault and another signal together, and what a handler blocks.
echo
echo "########## several signals at once ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_signal_order" tests/regress/regress_signal_order.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_signal_order 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_signal_order"
else
    echo "failed to build regress_signal_order" >&2
    status=1
fi

# Waiting calls and signals, and arguments out of every range.
echo
echo "########## waiting calls and signals, and arguments out of every range ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_waits" tests/regress/regress_waits.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_waits 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_waits"
else
    echo "failed to build regress_waits" >&2
    status=1
fi

# What poll(), epoll and select() say of ends that are closed.
echo
echo "########## what poll(), epoll and select() say of ends that are closed ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_poll_ends" tests/regress/regress_poll_ends.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_poll_ends 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_poll_ends"
else
    echo "failed to build regress_poll_ends" >&2
    status=1
fi
# inotify events for every kind of change, signalfd, and a sigwait loop.
echo
echo "########## inotify / signalfd ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_inotify" tests/regress/regress_inotify.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_inotify 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: the emulator crashed)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_inotify"
else
    echo "failed to build regress_inotify" >&2
    status=1
fi
# mkfifo() on a name that is taken fails, and so does missing/..
echo
echo "########## names that are taken, and missing/.. ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_names" tests/regress/regress_names.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_names 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_names"
else
    echo "failed to build regress_names" >&2
    status=1
fi
# Files as Linux has them, and arguments out of every range.
echo
echo "########## files as Linux has them, and arguments out of every range ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_files" tests/regress/regress_files.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_files 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_files"
else
    echo "failed to build regress_files" >&2
    status=1
fi
# Files and folders held while they are used.
echo
echo "########## files and folders held while they are used ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_held_files" tests/regress/regress_held_files.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_held_files 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_held_files"
else
    echo "failed to build regress_held_files" >&2
    status=1
fi

# The port of a netlink socket.
echo
echo "########## the port of a netlink socket ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_netlink_port" tests/regress/regress_netlink_port.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_netlink_port 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_netlink_port"
else
    echo "failed to build regress_netlink_port" >&2
    status=1
fi

# A route netlink socket as Go and iproute2 use it.
echo
echo "########## A route netlink socket as Go and iproute2 use it ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_netlink" tests/regress/regress_netlink.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_netlink 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_netlink"
else
    echo "failed to build regress_netlink" >&2
    status=1
fi

# add/sub/cmp (extended register), with sp and without
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_ext_reg" tests/regress/regress_ext_reg.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_ext_reg 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: the emulator crashed)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_ext_reg"
else
    echo "failed to build regress_ext_reg" >&2
    status=1
fi
# Atomics across 16 bytes are SIGBUS in the program that does them.
echo
echo "########## atomics that are not aligned ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_misaligned_atomic" tests/regress/regress_misaligned_atomic.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_misaligned_atomic 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_misaligned_atomic"
else
    echo "failed to build regress_misaligned_atomic" >&2
    status=1
fi
# adcs/sbcs chains and mul/umulh pairs
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_carry" tests/regress/regress_carry.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_carry 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: the emulator crashed)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_carry"
else
    echo "failed to build regress_carry" >&2
    status=1
fi
# What a process had mapped is free once its parent knows that it ended.
echo
echo "########## umount right after waitpid() ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_exit_unmaps" tests/regress/regress_exit_unmaps.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_exit_unmaps 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_exit_unmaps"
else
    echo "failed to build regress_exit_unmaps" >&2
    status=1
fi
# An access to a page of PROT_NONE is a SIGSEGV with the right address, and EFAULT in a system call.
echo
echo "########## a page without any permission ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_no_access" tests/regress/regress_no_access.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_no_access 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_no_access"
else
    echo "failed to build regress_no_access" >&2
    status=1
fi
# What a thread writes while another one forks is in the parent after it.
echo
echo "########## fork() with threads that write ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_fork_threads" tests/regress/regress_fork_threads.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fork_threads 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_fork_threads"
else
    echo "failed to build regress_fork_threads" >&2
    status=1
fi
# integer vector instructions against known results
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_simd_int" tests/regress/regress_simd_int.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_simd_int 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: the emulator crashed)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_simd_int"
else
    echo "failed to build regress_simd_int" >&2
    status=1
fi
# Positions in the last 4095 bytes below 4 GB are no errors.
echo
echo "########## lseek below 4 GB ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_lseek_4g" tests/regress/regress_lseek_4g.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_lseek_4g 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_lseek_4g"
else
    echo "failed to build regress_lseek_4g" >&2
    status=1
fi
# times, getrusage, process CPU clock, /proc/pid/stat
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_cputime" tests/regress/regress_cputime.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_cputime 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (139: the emulator crashed)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_cputime"
else
    echo "failed to build regress_cputime" >&2
    status=1
fi
# Terminals: what ssh, tmux, script and a terminal program rely on. Up to two minutes when much is wrong.
echo
echo "########## terminals ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_pty" tests/regress/regress_pty.c; then
    out=$(timeout 200 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_pty 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_pty"
else
    echo "failed to build regress_pty" >&2
    status=1
fi
# What headless Chromium and Firefox need: SO_PASSCRED/SCM_CREDENTIALS,
# /proc/self/task's link count, the CPU-time clocks, PI futexes, poll of a
# one-way socketpair, and /proc/self/fd/N of a pipe.
echo
echo "########## headless browser kernel features ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_headless_browser" tests/regress/regress_headless_browser.c -lpthread; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_headless_browser 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS$' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_headless_browser"
else
    echo "failed to build regress_headless_browser" >&2
    status=1
fi
# Socket calls, and lengths out of every range.
echo
echo "########## socket calls, and lengths out of every range ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_sockets" tests/regress/regress_sockets.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_sockets 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_sockets"
else
    echo "failed to build regress_sockets" >&2
    status=1
fi
# Who is at the other end of a Unix socket.
echo
echo "########## who is at the other end of a Unix socket ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_unix_peers" tests/regress/regress_unix_peers.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_unix_peers 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_unix_peers"
else
    echo "failed to build regress_unix_peers" >&2
    status=1
fi
# The SIMD/FP instructions Geekbench 7 uses that the decoder lacked, against native results.
echo
echo "########## SIMD/FP coverage for Geekbench 7 ##########"
if "$CC_GUEST" -static -O1 -march=armv8-a+crypto -o "$GUEST_ROOT/tmp/regress_simd_gb7" tests/regress/regress_simd_gb7.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_simd_gb7 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=} (132: illegal instruction)"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_simd_gb7"
else
    echo "failed to build regress_simd_gb7" >&2
    status=1
fi
# The target of a link and the rest of the path do not fit one buffer together.
echo
echo "########## a long link in a long path ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_long_link" tests/regress/regress_long_link.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_long_link 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_long_link"
else
    echo "failed to build regress_long_link" >&2
    status=1
fi
# Processes creating, removing, linking and moving the same names at once.
echo
echo "########## file system races ##########"
if "$CC_GUEST" -static -O1 -Wall -o "$GUEST_ROOT/tmp/regress_fs_races" tests/regress/regress_fs_races.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fs_races 2>/dev/null | tail -1)
    echo "$out"
    echo "$out" | grep -q '^PASS' || status=1
    rm -f "$GUEST_ROOT/tmp/regress_fs_races"
else
    echo "failed to build regress_fs_races" >&2
    status=1
fi
# open() of a FIFO, flock() and F_SETLKW begin again after a handler with SA_RESTART.
echo
echo "########## SA_RESTART: open, flock, fcntl ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_restart_open" tests/regress/regress_restart_open.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_restart_open 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_restart_open"
else
    echo "failed to build regress_restart_open" >&2
    status=1
fi
# Epoll sets in epoll sets, and edges that are neither lost nor doubled.
echo
echo "########## nested epoll ##########"
if "$CC_GUEST" -static -O1 -w -pthread -o "$GUEST_ROOT/tmp/regress_epoll_nested" tests/regress/regress_epoll_nested.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_epoll_nested 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || status=1
    rm -f "$GUEST_ROOT/tmp/regress_epoll_nested"
else
    echo "failed to build regress_epoll_nested" >&2
    status=1
fi
# Ptrace() and futexes.
echo
echo "########## ptrace() and futexes ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_ptrace_futex" tests/regress/regress_ptrace_futex.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_ptrace_futex 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_ptrace_futex"
else
    echo "failed to build regress_ptrace_futex" >&2
    status=1
fi
# A fault past a branch of its block: the pc and registers of the signal.
echo
echo "########## pc of a fault ##########"
if "$CC_GUEST" -static -O1 -w -o "$GUEST_ROOT/tmp/regress_fault_pc" tests/regress/regress_fault_pc.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fault_pc 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || status=1
    rm -f "$GUEST_ROOT/tmp/regress_fault_pc"
else
    echo "failed to build regress_fault_pc" >&2
    status=1
fi
# Broken programs.
echo
echo "########## broken programs ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_bad_programs" tests/regress/regress_bad_programs.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_bad_programs 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_bad_programs"
else
    echo "failed to build regress_bad_programs" >&2
    status=1
fi
# The scalar FP compares by register (Geekbench 7 under the JIT).
echo
echo "########## scalar FP compares by register ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_fcmp_scalar" tests/regress/regress_fcmp_scalar.c -lm; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_fcmp_scalar 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_fcmp_scalar"
else
    echo "failed to build regress_fcmp_scalar" >&2
    status=1
fi
# Every one of ARMv8.0, with sums of what a real processor answered.
echo
echo "########## vector and floating point instructions against a real processor ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_simd" tests/regress/regress_simd.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_simd 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_simd"
else
    echo "failed to build regress_simd" >&2
    status=1
fi
# The optional instructions, with sums of what a real processor answered.
echo
echo "########## AES, SHA and PMULL ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_crypto" tests/regress/regress_crypto.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_crypto 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_crypto"
else
    echo "failed to build regress_crypto" >&2
    status=1
fi
    for host in "" 0; do   # and as on a host without the instructions
        out=$(ISH_HOST_CRYPTO=$host timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_crypto 2>/dev/null; echo "rc=$?")
        echo "$out" | grep -v '^rc=' | grep -v ' ok$'
        echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    done
# The issue's own trigger: busybox ash's `shift`, hot.
out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/sh -c \
    'f() { shift; }; i=0; while [ $i -lt 200 ]; do f a b c d e; i=$((i+1)); done; echo shift-ok' < /dev/null 2>/dev/null; echo "rc=$?")
if echo "$out" | grep -q '^shift-ok$'; then
    echo "PASS: ash shift loop"
else
    echo "FAIL: ash shift loop, exit ${out##*rc=} (124: timed out)"
    status=1
fi
# Mounts.
echo
echo "########## mounts ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_mounts" tests/regress/regress_mounts.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_mounts 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_mounts"
else
    echo "failed to build regress_mounts" >&2
    status=1
fi

# A mounted folder of the host's: links in it do not lead the host out of it.
echo
echo "########## inside of a mounted folder ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_realfs_inside" tests/regress/regress_realfs_inside.c; then
    beside=$(mktemp -d)
    mkdir -p "$beside/in" "$beside/out/dir"
    echo outside > "$beside/out/secret"
    ln -s outside "$beside/out/l"
    for name in victim mode size time; do echo keep > "$beside/out/$name"; done
    touch -t 202001010000 "$beside/out/time"
    # (a link's own time, and that of the last access, may change)
    listing() { ls -l "$beside/out" | awk 'NR > 1 {print $1, $5, $6, $7, $8, $9, $10, $11}'; }
    before=$(listing)
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/sh -c "mkdir -p /mnt/in; mount -t real '$beside/in' /mnt/in; exec /tmp/regress_realfs_inside /mnt/in '$beside/out'" 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    [ "$(listing)" = "$before" ] || { echo "FAIL: the folder beside it was changed:"; listing; status=1; }
    rm -rf "$beside"
    rm -f "$GUEST_ROOT/tmp/regress_realfs_inside"
else
    echo "failed to build regress_realfs_inside" >&2
    status=1
fi


# close_range(~0, UNSHARE) and exec in a child that shares the descriptor table.
echo
echo "########## close_range and shared descriptor tables ##########"
if "$CC_GUEST" -static -O1 -o "$GUEST_ROOT/tmp/regress_close_range" tests/regress/regress_close_range.c; then
    out=$(timeout 60 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_close_range 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc='
    echo "$out" | grep -q '^PASS$' && echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_close_range"
else
    echo "failed to build regress_close_range" >&2
    status=1
fi
echo
echo "########## cp regressions ##########"
"$ISH" "$MOUNT_FLAG" "$ROOTFS" /bin/sh /tmp/regress_cp.sh ${FAKEFS_PATH:+"$FAKEFS_PATH"} || status=1

rm -f "$BIN" "$GUEST_ROOT/tmp/regress_cp.sh"

# Namespaces: host name and shared memory.
echo
echo "########## namespaces: host name and shared memory ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_namespaces" tests/regress/regress_namespaces.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_namespaces 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_namespaces"
else
    echo "failed to build regress_namespaces" >&2
    status=1
fi

# Mounts by namespace, bind mounts and pivot_root().
echo
echo "########## mounts by namespace, bind mounts and pivot_root() ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_mount_ns" tests/regress/regress_mount_ns.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_mount_ns 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_mount_ns"
else
    echo "failed to build regress_mount_ns" >&2
    status=1
fi

# Erofs, dbfs and overlay.
echo
echo "########## erofs, dbfs and overlay ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_overlay" tests/regress/regress_overlay.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_overlay 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_overlay"
else
    echo "failed to build regress_overlay" >&2
    status=1
fi

# Processes by namespace.
echo
echo "########## processes by namespace ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_pid_ns" tests/regress/regress_pid_ns.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_pid_ns 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_pid_ns"
else
    echo "failed to build regress_pid_ns" >&2
    status=1
fi

# Video: decoder and encoder devices.
echo
echo "########## video: decoder and encoder devices ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_video" tests/regress/regress_video.c; then
    out=$(ISH_TEST_VIDEO=1 timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_video 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_video"
else
    echo "failed to build regress_video" >&2
    status=1
fi

# The network by namespace.
echo
echo "########## the network by namespace ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_net_ns" tests/regress/regress_net_ns.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_net_ns 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_net_ns"
else
    echo "failed to build regress_net_ns" >&2
    status=1
fi

# The policy of sockets, by group and both ways.
echo
echo "########## the policy of sockets, by group and both ways ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_firewall" tests/regress/regress_firewall.c; then
    out=$(ISH_NETPOLICY_RULES=tests/regress/regress_firewall.rules timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_firewall 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_firewall"
else
    echo "failed to build regress_firewall" >&2
    status=1
fi

# Users by namespace.
echo
echo "########## users by namespace ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_user_ns" tests/regress/regress_user_ns.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_user_ns 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_user_ns"
else
    echo "failed to build regress_user_ns" >&2
    status=1
fi

# Control groups, version 2.
echo
echo "########## control groups, version 2 ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_cgroup" tests/regress/regress_cgroup.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_cgroup 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_cgroup"
else
    echo "failed to build regress_cgroup" >&2
    status=1
fi

# The terminals of each mount of devpts.
echo
echo "########## the terminals of each mount of devpts ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_devpts" tests/regress/regress_devpts.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_devpts 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_devpts"
else
    echo "failed to build regress_devpts" >&2
    status=1
fi

# Devices of file systems that are on none.
echo
echo "########## Devices of file systems that are on none ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_mount_devs" tests/regress/regress_mount_devs.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_mount_devs 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_mount_devs"
else
    echo "failed to build regress_mount_devs" >&2
    status=1
fi

# AF_VSOCK.
echo
echo "########## AF_VSOCK ##########"
if "$CC_GUEST" -static -O1 -pthread -o "$GUEST_ROOT/tmp/regress_vsock" tests/regress/regress_vsock.c; then
    out=$(timeout 90 "$ISH" "$MOUNT_FLAG" "$ROOTFS" /tmp/regress_vsock 2>/dev/null; echo "rc=$?")
    echo "$out" | grep -v '^rc=' | grep -v ' ok$'
    echo "$out" | grep -q '^rc=0$' || { echo "FAIL: exit ${out##*rc=}"; status=1; }
    rm -f "$GUEST_ROOT/tmp/regress_vsock"
else
    echo "failed to build regress_vsock" >&2
    status=1
fi

echo
if [ "$status" = "0" ]; then
    echo "regress: all cases passed"
else
    echo "regress: FAILURES (see above)"
fi
exit $status
