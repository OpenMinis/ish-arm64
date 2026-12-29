# fs/wait syscall regression tests

These pin the observable behaviour of five fixes so a future change that
reintroduces one of them fails here instead of in a user's shell.

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| #30 `O_DIRECTORY` flag value | `O_DIRECTORY_` carried the x86 value `1<<16` instead of aarch64's `0x4000`, so the `ENOTDIR` check never fired and `O_DIRECT` (`1<<16` on arm64) was misread as `O_DIRECTORY`. GNU `cp` over an existing file failed with `cannot create regular file '<dst>/<src>': Not a directory`. | `regress_syscall.c`, `regress_cp.sh` |
| #30 `O_NOFOLLOW` | Translated to the host `open()`, but `generic_openat()` resolves the last path component first, so the flag was a no-op and `open(symlink, O_NOFOLLOW)` returned an fd to the target. | `regress_syscall.c` |
| Files closed while in use | `read()`, `recv()` and the other calls used the file of a number without a reference: another thread's `close()` freed it under a call that waited. Each holds one until it is done (FD_HELD in fs/fd.h), and gets what comes afterwards, as on Linux. | `regress_close_in_use.c` |
| #31 fakefs `stat`/`fstat` | The hook-routed branch of `fakefs_stat()` never set `dev` (nor `nlink`/`blksize`), so `stat()` and `fstat()` disagreed on `st_dev` for one file. GNU `cp` reads that as `skipping file '...', as it was replaced while being copied`. | `regress_syscall.c`, `regress_cp.sh` |
| #29 `waitpid` EINTR | `do_wait()` treated its internal 1s timeout (`_ETIMEDOUT`) as a signal, so any child running longer than a second made its parent's wait fail with `EINTR`. gcc died with `failed to get exit status: Interrupted system call`. | `regress_syscall.c` |
| Mapped files of a process that ended | The thread's TLB held a reference on the address space until the thread was gone from the host, after the parent had been told: `umount()` right after `waitpid()` said EBUSY (255 times of 300), and `shm_nattch` was one too many. It is given up first now, and who asks (umount, IPC_STAT) waits for address spaces that are taken apart in the background. | `regress_exit_unmaps.c` |
| Pages without access | SIGSEGV / SEGV_ACCERR with the right address for an access to a `PROT_NONE` page, and EFAULT in a system call. | `regress_no_access.c` |
| `fork()` while other threads write | A page is copied for a write with the address space's lock given up and taken again; a `fork()` in between shared the copy, and the write was the child's, too. | `regress_fork_threads.c` |
| FMOV (immediate) decode | `gen.c` had two call sites expanding an 8-bit AArch64 FP immediate through `arm64_fpimm_to_bits()`, which expects bit6 already inverted. `gen_simd_fp()` inverted it; the scalar `FMOV Dd/Sd, #imm` path passed the raw imm8, so every scalar FP immediate was mis-scaled 8x (`#0.71875` -> `11.5`). V8's `ieee754::cos` loads its C1/C2 range-reduction constants this way, making `Math.cos(Math.PI/4)` return `15.707106781186546`. | `regress_fmov_imm.{c,S}` |
| `waitid` siginfo | `sys_waitid` returned the raw wait status instead of decoding it: `si_status` was `7936` for `exit(31)` and `si_code` was always 0, so a killed child looked like an exited one. `si_uid` was never set at all. | `regress_syscall.c` |
| umount of a tmpfs | `tmpfs_umount()` was a TODO that aborts: `umount` of any tmpfs ended the whole emulator. The tree is freed now (without recursion). `getcwd()` below the top of a tmpfs was ENAMETOOLONG, because the loop that builds the path never went up, and `mkdir()` kept a reference to the inode too many. | `regress_tmpfs.c` |
| tmpfs | It could make files and folders and nothing else: no `unlink()`, `rename()`, links, `chmod()`, times, `truncate()`, `mmap()`, `pread()`, devices, pipes or sockets. | `regress_tmpfs_files.c` |
| POSIX timer `SIGEV_SIGNAL` | `sys_timer_create`'s `SIGEV_SIGNAL` branch left `timer->thread_pid` at 0, and `posix_timer_callback` resolves its target with `pid_get_task(thread_pid)`. Pid 0 is never a live task, so the lookup returned NULL and the callback dropped the signal — both syscalls reported success, the clock expired on time, and nothing was delivered. GNU coreutils `timeout` schedules its deadline this way, so `timeout 3 sleep 300` ran the full 300s and exited 0, which reads from the outside as "processes cannot be killed". busybox's `timeout` was unaffected: it polls with `kill(pid, 0)` from a watchdog grandchild and arms no timer, which is why the same command worked in one rootfs and hung in another. | `regress_syscall.c` |
| JIT gadget-buffer OOM | `gen()` called `abort()` when `realloc()` could not grow the gadget buffer, so one guest process outgrowing memory (a `python3` thread pool backgrounded on a phone) killed the whole app — every other guest thread plus the UI — with SIGABRT in `gen_ldst`/`gen_step`. It also advanced `capacity` before the `realloc`, leaving it describing memory that was never allocated. | `regress_jit_oom.c` |
| A mapped file that is cut | After `ftruncate()` the pages behind the new end raise SIGBUS in the host, too. A system call that was given such an address (`write(fd, map, n)`) ended the whole emulator; it says EFAULT now (kernel/user.c). The program that touches one itself got SIGSEGV, or a zero, or was ended as stuck, with an address that was the host's: it gets SIGBUS / BUS_ADRERR at the right one. | `regress_mmap_cut.c` |
| Registers at a fault | After a SIGBUS of a mapped file that was cut the stack pointer and other registers were wrong, as the block had run 16 times; atomics, `ld1` to `ld4`, a jump there and `futex()` ended the emulator with all guests. | `regress_fault_state.c` |
| AF_NETLINK stub hang | The stub answered a request only when it was sent with `sendto()`/`sendmsg()`, and its read was a bare blocking `read()` of the backing socketpair that ignored `MSG_PEEK`, `MSG_DONTWAIT` and `O_NONBLOCK`. busybox `ip` sends with `write()`, so `ip addr` waited for a reply that was never produced until the 900 s tool timeout or a manual stop (exit 143); iproute2 peeks first, and the peek consumed the only reply. Since the stub was switched on by default (`2952b439`) this hit every `ip addr \|\| ifconfig`. Now every send path is answered, links and addresses come from the host's `getifaddrs()`, what the host cannot tell us (routes, rules, neighbours) is `NLMSG_ERROR EOPNOTSUPP` at once, and no read blocks without bound. | `regress_netlink_stub.c` |
| Leaked thread wedges every fork | `do_exit_group`'s safety valve gives up on a thread that has not left the group within 500 + 10*N ms, unlinks it and releases its sighand/files, but leaves the host thread running. A thread parked in `epoll_wait` then woke from `poll_wait`'s bounded 1 s host wait and dereferenced its torn-down `current->group`; in the idle check it did so holding `pids_lock`, faulted, and `jit_crash_handler` parked it forever with the lock held, so no `fork()` ever completed again (Minis 1.16(1), 2026-10-14, `gh` netpoller). `poll_wait` and `do_wait` now leave as soon as they wake up orphaned (`task_orphaned()`), and the post-syscall guard ends the thread. On an idle host the valve seldom leaks anything, so the test passing locally is necessary but not sufficient: the leak itself reproduces on a loaded iPhone. | `regress_leaked_thread_exit.c` |
| Timers that are set again | A program that sets its timer anew as soon as its signal comes could lose it: the thread of the timer still was sending. It waits on a condition now and not in a sleep that a host signal ends, which it could miss, too. | `regress_timer_again.c` |
| What is left of a timer | `getitimer()` was not there (0, and nothing written), and once a timer had gone off, `alarm()`, `setitimer()` and `timer_settime()` gave a time below zero as what had been left of it: `alarm(0)` returned four billion. | `regress_alarm.c` |
| Several signals at once | A fault while another signal was already pending got its frame second: it said the program was at the start of the other handler, on the signal stack, and Go ended with "split stack overflow". A signal that a handler blocks was taken inside that handler when both were pending; a handler in `sigsuspend()` ran with the mask from before the call; a fault with its signal blocked or ignored was not the end of the process; and without a stack for a handler, SIGSEGV's own handler was told a wrong place. | `regress_signal_order.c` |
| Waiting calls and signals | `select()` counted a file that can be read and written once. | `regress_waits.c` |
| Times and polls | `sigtimedwait()` with 2 G nanoseconds went in circles with its lock held, and with it everybody; `poll()` and `epoll_wait()` put as much on the stack as they were told. A child could free a timer of its parent. | `regress_waits.c` |
| Signals by number | `rt_sigaction()` of a negative number read and wrote the memory before the table, as far as an int goes. | `regress_waits.c` |
| The other end is closed | A hangup or an error was told in sets of `select()` that did not ask. `POLLRDHUP` was never told, half-closed TCP connections were `POLLHUP` on Darwin, and pipes that nobody reads were that in place of `POLLERR`. | `regress_poll_ends.c` |
| JIT hoisted window checks (#669) | A loop block checks the base registers its body never writes once, before the head (63254f9e). Every load/store's Rn counted as such a base, also a register-offset `str x1, [x0, x19]` - busybox ash's `shift` keeps dst - src = -8 there - and a failed check sent the block through its own slot into the same code, so it failed again forever: the guest thread spun at 100% CPU with no syscalls (a Minis Bot computer's health check never finished, Oracle A1, ish-cli d1bd4b1f). Only immediate-offset bases are hoisted now, and a failed check runs the block as gadgets. A livelock never returns: the 60 s timeouts are the test. | `regress_jit_hoist.c` (both causes, separately), the ash `shift` loop in `run.sh` |
| JIT fastmem accesses above the window | A static Go binary (gh) crashed under the Mac JIT since 51469d54 (a guest SIGSEGV, or Go's "malloc deadlock" / "unexpected return pc"): its heap is at 2^38, above the 2^35 window. Two faults: a guest register's window check was remembered for the segment although, failed, it took the TLB slow path and came back, so the next access on that register went to x30 + register far outside the alias and its guards (a host fault, the block restarted from its start); and the live-flags TLB hit test shifted the address's distance from the entry's page by 44 instead of 12, so any page within 16 TB above the entry's passed as a hit. Only a hoisted check, which fails into the gadgets, is remembered now, and the shift is 12. | `regress_jit_fastmem.c` (both, separately: accesses through one register in a block; two pages 2^38 apart in one TLB slot, the upper read first) |
| Names | `mkfifo()` and `mknod()` on a name that is there said 0 and made nothing: EEXIST. `missing/..` was where it began: ENOENT, as Linux looks for each name on the way. | `regress_names.c` |
| New files | `O_CREAT | O_EXCL` made the file that a dangling link leads to. | `regress_files.c` |
| The two ends of a pipe | They had different inode numbers. | `regress_files.c` |
| Numbers past the end of a table | A device number, or a pid, just past its table was looked up behind it. | `regress_files.c` |
| Files by number | `close_range()` from 2^31 on read before the table and ended the emulator, and so did a path relative to an eventfd or a socket, whose name is no path. Root could raise the limit of files without an end. | `regress_files.c` |
| Sizes of reads and writes | `pread()` and `pwrite()` of 2^32 - 1 bytes made a buffer of 0 and wrote behind it, `readlinkat()` put as much on the stack as it was told. Reading the log could show memory of the app. | `regress_files.c` |
| Large counts of which little is there | `read()` and `write()` made their buffer as large as the count. What is there is moved, as on Linux. | `regress_files.c` |
| A lock that is none | `flock()` of 0, and of two kinds at once, was granted. | `regress_files.c` |
| A working directory that is none | `fchdir()` took any file, and kept it open. | `regress_files.c` |
| Files held while they are used | The working directory, and the descriptors of the `...at()` calls, `fstat()` and others, were used without a reference: another thread that closed them, or went elsewhere, took them away meanwhile. | `regress_held_files.c` |
| DONTNEED under the hypervisor engine | `madvise(MADV_DONTNEED)` of anonymous memory outside the 32 GB window gives the data object fresh host pages (`mmap MAP_FIXED` in `pt_discard_anon()`), but the VM's stage 2 keeps the pages `hv_vm_map` was given, so the guest read and wrote the old pages and the kernel the new ones. Chromium's PartitionAlloc frees that way. The next `opendir()` got its buffer there, `getdents64` filled the kernel's copy, and `readdir()` read zeros (`d_reclen` 0) and returned the same empty entry forever: a thread spun on `stat(component_crx_cache)` and headless Chromium never finished under the default (hypervisor-signed) Mac build. The discarded range is now mapped into the VM again (`hvf_data_remap()`). | `regress_hvf_discard.c` (passes under the JIT anyway; the test is for the hypervisor-signed build) |
| Scalar FP compares by register | The gadget decoder knew FCMEQ/FCMGE/FCMGT only against #0.0; the register forms (and FACGE/FACGT) were illegal instructions, so Geekbench 7's Asset Compression workload died under the JIT (`fcmgt s7, s4, s2`). The hypervisor engine runs them natively, which is why the ish-hvf run completed. | `regress_fcmp_scalar.c` (five ops, single and double, NaN and signed zero) |
| Errors of Unix socket names | `connect()` where nobody listens any more was no ECONNREFUSED. | `regress_sockets.c` |
| Lengths of socket calls | Names, options and messages were as large on the stack as the guest said, so one `setsockopt()` ended the emulator; `sendto()` of 2^32 - 1 bytes wrote behind a buffer of 0. | `regress_sockets.c` |
| Large messages of which little is there | The socket calls made their buffer as large as the count. A datagram above 16 MB is EMSGSIZE. | `regress_sockets.c` |
| Sockets held while they are used | `accept()` and `SCM_RIGHTS` used descriptors without a reference: another thread that closed them took them away meanwhile. | `regress_unix_peers.c` |
| Who is at the other end of a Unix socket | A datagram socket could not connect again, nor one of a pair to somebody else, and its first message was one of the emulator's. Who waited for an `accept()` that never came could not be ended. | `regress_unix_peers.c` |
| Descriptors nobody asked for | `read()` and `recv()` left the descriptors of a message in the queue: they stayed open, and the next `recvmsg()` got them instead of its own. | `regress_unix_peers.c` |
| `IP_RECVERR` on datagram sockets | `setsockopt(IPPROTO_IP, IP_RECVERR)` was ENOPROTOOPT (Darwin has no error queue). glibc's resolver sets it on every UDP socket and drops the server when that fails, so nothing resolved over UDP on an Ubuntu rootfs (Geekbench 7 could not upload; `options use-vc` worked around it); musl's resolver does not set it. Both it and `IPV6_RECVERR` are accepted as no-ops now: without the queue, send errors come back from the next call, as they do on Linux without the option. | `regress_ip_recverr.c` |
| SCM_RIGHTS on a 64-bit guest (OpenMinis/OpenMinis#637) | The guest `struct cmsghdr` kept the 32-bit layout (4-byte length, 12-byte header). arm64 musl writes an 8-byte length, so sendmsg read the level from the padding, skipped the message, and sent the data without the fds or an error (Firefox and Chromium children: "Message needs unreceived descriptors"). The header now follows the guest's pointer width. Receiving also follows Linux: only as many fds as fit, the rest closed with MSG_CTRUNC, and `msg_controllen` capped at the buffer. A receiver with no buffer no longer leaves the fds queued for the next message, and MSG_CMSG_CLOEXEC is honoured. Closed fds give EBADF and overlong lengths EINVAL. A name buffer on a connected stream socket gets length 0 instead of EINVAL (ish decoded the untouched buffer), which is what kept Python's `socket.recv_fds` from working. | `regress_scm_rights.c` |
| `chroot()` | It only changed where a path with a slash in front begins: `..` and links to absolute paths led out of it, `getcwd()` and `/proc/self/cwd` told the path from the real root, so `realpath()` and everything built on it failed inside. | `regress_chroot.c` |
| eventfd | Reading the counter was already right; this keeps it so. `EFD_SEMAPHORE` was refused with EINVAL. `pread`/`pwrite` on a file without `lseek` (eventfd, socket) called a NULL pointer and crashed the emulator; they are ESPIPE now, as `preadv`/`pwritev` already were. | `regress_eventfd.c` |
| A folder closed to others | Where a path leads is remembered for 100 ms for all processes together, and with it that the folders on the way may be searched: another user came through a folder of mode 0700 right after root did. An entry is for one user and group now. | `regress_search_permission.c` |
| Headless Chromium / Firefox | Chromium's crashpad and zygote use SO_PASSCRED/SCM_CREDENTIALS (setsockopt was ENOPROTOOPT; now Linux's rules, with a writer's credentials falling back to the peer's for plain `write()`). The zygote CHECKs that `/proc/self/task` has 2 + threads links (procfs said 0 for everything). `base::ThreadTicks` CHECKs `clock_gettime(CLOCK_THREAD_CPUTIME_ID)` (EINVAL, as were the `pthread_getcpuclockid` clocks). `FUTEX_LOCK_PI`/`UNLOCK_PI`/`TRYLOCK_PI`/`LOCK_PI2` were EINVAL, and musl then slept for ever in a contended `PTHREAD_PRIO_INHERIT` lock. Darwin's poll says POLLHUP when either direction of a socket is shut: the sandbox IPC socketpair (one end SHUT_RD, the other SHUT_WR) looked hung up, its handler thread quit and every renderer request after that hung. `stat`/`open` of `/proc/self/fd/N` followed the link text, so a pipe (`unknown:[...]`) was ENOENT; they use the open file now, as Linux's magic links do. Also in the tree: a guest AF_UNIX bind on a realfs root makes a host socket node (was EPERM). | `regress_headless_browser.c` |
| Process groups | A process that joined the group of another one was in no list of that group: `kill(-pgid)`, and `^C`, reached only who began it. | `regress_pgroup.c` |
| SIMD/FP coverage for Geekbench 7 | A probe that ran every SIMD/FP encoding in the Geekbench 7.1.2 binary found 23 base-ISA forms the gadget decoder lacked (the rest were FP16 / dot-product, which ish does not advertise): the vector fixed-point converts (`fcvtzs v.4s, #8` killed Ray Tracer), saturating shift left by immediate, SQABS/SQNEG, scalar saturating add/sub, scalar rounding shift right, the SIMD-scalar rounding converts and FCVT to and from half precision. A differential probe (every encoding on fixed register contents, native Linux vs ish) then found two wrong results: FMSUB/FNMSUB with Ra = 9..11 decoded as SSHLL/USHLL (mask without bit 28; Structure from Motion's essential-matrix check failed on it) and PMULL with Vd = Vn (the helper overwrote its input). Each is checked against the value native execution gives. | `regress_simd_gb7.c` |
| poll / select vs close | `poll_common()` took its fd reference after `f_get()` had dropped `files->lock` (the old FIXME), and `select_common()` took none before `poll_add_fd()`. A `close()` of the number in that window freed the fd under the poller: on a macOS host ish died with SIGSEGV within a second of threads polling pipes that other threads close and recreate; on Windows `realfs_poll()` asserted on `POLLNVAL`. Both now use `f_get_retained()` (FIX-261109-13). | `regress_poll_close_race.c` |
| Calls that wait and SA_RESTART | `open()` of a FIFO, `flock()` and `fcntl(F_SETLKW)` were not among the calls that begin again after a handler with SA_RESTART: EINTR, which programs do not expect from them (`cat fifo` in a shell with a timer or children). | `regress_restart_open.c` |
| Idle for a minute = ended with status 0 | `poll_wait` ended every tty-less process whose group made no progress for 60 s (a "safety valve" for V8 / libuv exit hangs, whose causes have been fixed since; the futex one went in 4227c5c8). `asyncio.sleep(80)`, `setTimeout(..., 80000)`, a request answered after more than a minute: the process ended silently, as if it had succeeded; `npm install` on a slow network installed nothing and returned 0. Removed; FIX-261212-19 had only exempted listening sockets. Takes over a minute. | `regress_poll_idle.c` |
| Bind mount file modes | Every file under a static bind mount (a host folder the user mounted) reported a fixed 0644, every folder 0755: the host's own bits were dropped when the meta.db row was made. A 0600 private key in a mounted folder was refused by ssh (`UNPROTECTED PRIVATE KEY FILE`), a 0755 script was not executable, and a host-made git checkout showed a mode change on every executable. A path the guest never chmod'ed now reports the host file's bits (from the host stat already done - no extra call, no meta.db write); a guest chmod still wins and is still not written through. | `regress_bind_mode.sh` |
| A traced thread | A thread that called `ptrace(PTRACE_TRACEME)` and got a signal waited for its own lock, and every process with it: the parent it tells is a thread of the same process. | `regress_ptrace_futex.c` |
| Futexes | `FUTEX_WAKE_OP` on an address that is not aligned was a fault of the host; `FUTEX_REQUEUE` onto the same futex went in circles up to 2^32 times with the lock held. | `regress_ptrace_futex.c` |
| Locks of `ptrace()` | It looked for the child without the lock of the list, and four of its errors kept the child's. | `regress_ptrace_futex.c` |
| Bind mount path overflow | A guest path under a bind mount was turned into its host path with a bare `snprintf` into a `PATH_MAX` buffer (1024 on Darwin; the guest allows 4096). A result that did not fit was cut off and used: `echo x > dir/victimEXTRA`, five characters too long, wrote to `dir/victim` and returned success; unlink and rename hit the cut-off name the same way. A join that does not fit now yields a path no host call accepts, so the operation fails with `ENAMETOOLONG` and touches nothing. | `regress_bind_long_path.sh` |
| A long link in a long path | `__path_normalize()` joined a link's target and the rest of the path in a buffer that holds only one of them (`strcat` into `MAX_PATH`): `stat()` of such a path overran the host's stack and ended the whole emulator. ENAMETOOLONG now. | `regress_long_link.c` |
| Long paths under a bind (FIX-261119-W) | `fakefs_readdir` appended each entry's name to its folder's guest path with unchecked `strcat` into a `MAX_PATH + 1` buffer, and `bind_link_matches` compared the two ends of a junction case-sensitively, so a user folder mounted whole (Windows, 0.1.0.6973) failed to attach when the casing differed and risked a buffer overrun in its deep `AppData` trees. The append is now bounded (an entry that does not fit is skipped), `MAX_PATH` is asserted to be the kernel's 4096 at build time, and the compare ignores case on Windows. | `regress_bind_long_path_guest.sh` (`ish.exe -f <rootfs> -b /mnt/longpath=<empty host folder> /bin/sh /mnt/longpath/<copy of it>`). Passes since FIX-261119-LP-W (below). |
| Addresses that wrap around | A buffer that goes past the end of the address space was no error: `uname()` and `read()` filled nothing and said they had, and `write()` sent memory of the emulator that nobody had filled. | `regress_address_wraps.c` |
| Ranges past the end of the address space | `munmap()` of more than the address space has went through it page by page, with the lock of the memory held: the process could not be ended any more. `madvise()` took the lower 32 bits of the length: `MADV_DONTNEED` of 4 GB did nothing. | `regress_address_ranges.c` |
| Long host paths are never cut (FIX-261119-LP-W) | `PATH_MAX` was 260 in every Windows translation unit (mingw's `<limits.h>` came before compat.h's `#ifndef PATH_MAX` 4096), and `bind_mount_translate_path_ex` built `host_path + rest` with an unchecked `snprintf` into `char[PATH_MAX]`: past 259 host characters the cut path was used - a write landed on and overwrote the file with the cut name, mkdir made a folder with the cut name (INV-261119-LP). compat.h now sets 4096 (px included), and every host path built in fakefs is checked: one that does not fit is `ENAMETOOLONG`, a bind whose host folder does not fit is refused. `F_GETPATH` had the same 260 cap, which emptied `ls` and broke `rm -rf` in deep rootfs folders. | `regress_bind_wrong_place.sh <guest root> <host folder length>` (cut-name file untouched by write / rename / unlink / mkdir; past 4095: `ENAMETOOLONG`, nothing made), `regress_rootfs_deep_listing.sh` (ls / find / rm -rf of a 420-character rootfs tree) |
| The port of a netlink socket | Replies said port 0, and so did `getsockname()`, whatever `bind()` had asked for: bubblewrap, which binds its process number and looks whether a reply is for it, gave up. | `regress_netlink_port.c` |
| Rows a cutting build left behind (FIX-261119-LP-W) | Before the fix a cut write that hit a folder recorded the long name in meta.db as a folder; after it that name was still a "folder" (create failed, `ls` showed a 0-byte directory) although the host had a file. A row whose kind (folder / regular file) disagrees with the host is repaired at the next stat / fstat, which ask the host anyway. | `regress_bind_stale_kind.sh <bind root> <second bind of the same folder>`; also: run `regress_bind_long_path_guest.sh` with the old ish, then the new one on the same rootfs |
| Broken programs | A name of the interpreter without an end, and parts past the address space or the file, ended the emulator. So did a part with nothing in the file, which is a right program. | `regress_bad_programs.c` |
| Instruction words without a meaning | The JIT gave them to the host nearly as they were, where they ended the app: a jump into data was enough. An address between two instructions could keep it in a loop for good. | `regress_bad_programs.c` |
| Rootfs guard on Windows (FIX-261119-W2) | `fakefs_set_rootfs_data_path` (ed3c8189) was only ever called by iOS (`ISHKernel.m`); ish.exe never registered its rootfs, so a `-b` of a folder holding it (a whole user folder: the rootfs is under `%LOCALAPPDATA%`) made every rootfs fd map back into that bind and every exec fail with EACCES. ish.exe now registers `realpath(-f) + "/data"` right after mounting the root, and host paths compare without case on Windows (one helper for the guard, the reverse mapping and `bind_link_matches`). | `regress_bind_rootfs_ancestor.sh` (`ish.exe -f <dir>\rootfs -b /mnt/anc=<dir> -b /mnt/t=<folder with the script> /bin/sh /mnt/t/regress_bind_rootfs_ancestor.sh`) |
| Not root | Who is not root could change modes, owners and times of any file, make and remove names in any directory, empty a file that is not theirs to write, mount, take any group, and look into every process; groups other than the first did not count. | `regress_permissions.c` |
| `regress_fixed_names.c` | /proc, /sys, /dev/pts | What the calls that make and remove names answer there: EEXIST for what is there (`mkdir -p /proc`), ENOENT, EPERM, EISDIR as on Linux |
| Fault pc past a branch | A JIT block goes on past its conditional branches, but the pc of a fault was found by decoding the block again without that, so an access behind the first branch was reported at the start of the block with the registers half way through it. Go turns a nil dereference into a panic by that pc: a recovered one killed the program ("traceback did not unwind completely"; syncthing). The block remembers how it was generated (`gen_how`) and is decoded the same way. | `regress_fault_pc.c` (cold and warm) |
| Atomics that are not aligned | An LSE atomic or STXR across 16 bytes is an alignment fault on hardware. Here the host took it inside of the C helper, where x1 is not `_cpu` any more, and the crash handler wrote the guest's fault over whatever x1 pointed to; the program went on with broken state (SIGILL, or worse). It gets SIGBUS / BUS_ADRALN now, and within 16 bytes they also work on hosts without FEAT_LSE2. | `regress_misaligned_atomic.c` |
| Two SVE instructions ran | `eor z.d` and `xar z.d` were implemented, nothing else of SVE. Those are what a libcrypto without `getauxval()` runs to find out about SVE; it then used it and died of SIGILL (Python `cryptography` on Alpine). | `regress_syscall.c` |
| Whom a program runs as | `AT_UID` and `AT_SECURE` were always 0, so a set-user-ID program took `LD_PRELOAD` from who ran it; root that was only saved came back after `execve()`; scripts were set-user-ID; one could run what one may only read, and not what one may only run. | `regress_exec_ids.c` |
| `connect()` after a refused one | Darwin answers EISCONN; Linux gives the error. hiredis asks that way and took the socket for connected. | `regress_syscall.c` |
| `lseek()` just below 4 GB | A result between 0xfffff001 and 0xffffffff was taken for a negative errno of 32 bits; for `lseek()` it is a position in the last 4095 bytes below 4 GB, and came back as -1. | `regress_lseek_4g.c` |
| No `/proc/<pid>/smaps` | redis-server checks the kernel with it at startup and refused to start; psutil's USS/PSS read it too. `smaps` and `smaps_rollup` now exist, with VmRSS's idea of resident. | `regress_syscall.c` |
| Names of one file, and races on a path | `rename(a, b)` of two hard links of one file does nothing on Linux and on the host, but fakefs moved the row in meta.db: `a` was gone for the guest with its file still there, and a `link()` of such a name aborted all of iSH. Host call and row are now kept together by a lock per path instead of the lock of meta.db. Processes create, remove, link and move the same names for 5 s, next to a FIFO opened with `O_CREAT` and a `rmdir` that keeps failing. | `regress_fs_races.c` |
| Mount options | `mount()` refused `relatime`, `noatime`, `nodiratime` and `strictatime`. | `regress_mounts.c` |
| A mount inside of another one | It was not seen when the outer one was the last that was used. | `regress_mounts.c` |
| Epoll sets in epoll sets | An epoll fd had no poll operation: in another set, or in a `poll()`, it was never ready. Electron joins a thread that waits for libuv's set that way and never exited; sd-event, GLib and libinput hand out such fds. The inner set is scanned without taking anything, its host poll is registered in the outer one, wakeups go outwards, loops are ELOOP. In the same code: more ready fds than `maxevents` lost the edges and oneshots that did not fit, and an edge that was there before the wait was reported twice. | `regress_epoll_nested.c` |
| Terminals | Listing `/dev/pts` while terminals come and go ended the whole emulator (an assert on one that was gone since). What a program wrote before it ended was lost to the master; no SIGHUP when the master closes or the session leader ends, so shells and what they ran stayed; one could type only while somebody had the slave open; ^D behind a line, `VMIN`/`VTIME`, a line longer than the buffer, echo and ICRNL without ICANON, changing to raw while somebody waits; `termios2`, `TIOCGSID`, `TIOCOUTQ`, `tcdrain()`; a master became a controlling terminal; deadlocks between the locks of a pair. | `regress_pty.c` |
| `/proc`: names with inode number 0, missing limits | A name in `/proc` got its number when it was first opened, and glibc's `readdir()` leaves out names with number 0: `ls /proc/self` on Debian showed 7 of 16. Every entry has a number of its own now, the same in `d_ino` and `st_ino`. Added what programs were seen to look for: `/proc/<pid>/{cgroup,mounts,oom_score,oom_score_adj,root}`, `/proc/filesystems`, `/proc/sys/{fs,kernel,net,vm}` limits. | `regress_syscall.c` |
| Messages that come late | On a Windows host (`platform/nt`) a `recvmsg()` that found nothing cleared the length of the control data in the header it was given, and the kernel asked again with that after it had waited: a file sent over a Unix socket was dropped, and a datagram's `IP_PKTINFO`. | `regress_late_message.c` |
| Who waits to connect | On Windows a `connect()` that waited for room at a listener waited on when the listener was closed. | `regress_unix_peers.c` |
| Host descriptors are the emulator's own | None was close-on-exec: programs that an embedding app starts got the pipes, sockets and files of all guests, 28 of 35 in the test. With the writing end of a pipe in another program its reader never sees the end. | `regress_host_cloexec.c`, `host_open_fds.c` |
| `/proc` listed threads | `ps` and `pgrep` showed every thread as a process of its own. Threads are still there by number. | `regress_syscall.c` |
| Inside of a mounted folder | The walk of a path resolves links the guest's way, but the host followed one that was put there between the walk and the open: two threads of a guest read, changed, made and removed files of the host's outside of a folder mounted with `-t real`. | `regress_realfs_inside.c` |
| `run_realfs_folder.sh` | realfs of an open folder | A folder that the host mounts by its descriptor: files, folders, running a program, the paths the guest sees, and that all of it goes on while the host moves the folder elsewhere |
| Crash after a V8 banner = status 0 (#37) | `sys_write` dropped a process's stderr from the first line that looked like V8's fatal message on, and the SIGTRAP / SIGABRT / SIGSEGV that followed became exit status 0 (added in 2126ea01 / 508c1e24 for V8 CHECKs that failed while npm's node was exiting; none in the npm / npx runs of 2026-12-28). node out of memory looked like success. Both removed: stderr and the signal reach the caller. | `regress_crash_status.c` |
| Vector and floating point instructions | Each data processing instruction of ARMv8.0 on those registers, against the results of a real ARM64 processor (regress_simd.h). It holds what the JIT keeps in a register from one instruction to the next. | `regress_simd.c` |
| AES, SHA1, SHA2, SHA512 and PMULL | Over pseudo-random registers, against a real ARM64 processor, also with one register in all places. | `regress_crypto.c` |
| AES, SHA1, SHA2, SHA512 and PMULL | Over pseudo-random registers, against a real ARM64 processor, also with one register in all places, and in the kernel's own C, as on a host without them (`ISH_HOST_CRYPTO=0`). | `regress_crypto.c` |
| `/proc` directories that shared a table | An entry of `/proc` points to its one parent directory, but `/proc/net` and `/proc/<pid>/net` had the same table of entries (75d52f0b), and so had `/proc/sys/net/ipv6/conf/{all,default,lo}`. Looking into one and then into another was an assertion failure in `proc_lookup`, which ended all of ish: `cat /proc/net/route /proc/self/net/route`, `claude -p` 9 times in 10. A table each now. The test also walks all of `/proc` and `/sys`, so the next shared table fails there. | `regress_proc_tree.c` |
| Namespaces | `clone()`, `unshare()` and `setns()` with `CLONE_NEWUTS` and `CLONE_NEWIPC`, and the files in `/proc/<pid>/ns`: there were none, and a host name could not be set. | `regress_namespaces.c` |
| Mounts by namespace | `CLONE_NEWNS`; `mount()` with `MS_BIND`, `MS_REC`, `MS_MOVE` and `MS_REMOUNT`; `umount2()` of what is in use; `pivot_root()`: there was one list of mounts for all, a read-only one could be written, and `umount()` was for everybody. | `regress_mount_ns.c` |
| erofs, dbfs, overlay | The three as such, and an overlay with its upper folder on each kind of file system: with extended attributes and without, over an image, by an ordinary user in a namespace. | `regress_overlay.c` |
| Processes by namespace | `CLONE_NEWPID`: numbers of their own in every call and in `/proc`, number 1 that gets the orphans, and whose end is that of all. | `regress_pid_ns.c` |
| The network by namespace | `CLONE_NEWNET`: a loopback of its own and nothing else, down until `ip link set lo up`; ports and abstract names that others do not see. | `regress_net_ns.c` |
| `regress_firewall.c` | the policy of sockets | `fs/netpolicy.h` with `regress_firewall.rules`: rules by control group, user and SO_MARK, for what comes in, and for what goes elsewhere without the guest noticing |
| Users by namespace | `CLONE_NEWUSER`: somebody who is not root is it in one of their own, over what belongs to that and nothing else; `uid_map`, `gid_map` and `setgroups`; mounts from outside stay as they are. | `regress_user_ns.c` |
| `regress_cgroup.c` | control groups | Version 2: the tree and its files, membership, `clone3(CLONE_INTO_CGROUP)`, pids.max, memory.max and the choice of what has to go, cpu.max, freezing, cgroup.kill, events by poll and inotify, the namespace, a subtree given to a user |
| `regress_devpts.c` | devpts | Each mount has terminals of its own, counted from 0, with its own options; /dev/ptmx makes them in the "pts" beside it; what is open when it is umounted goes on |
| `regress_vsock.c`, `run_vsock.sh` | AF_VSOCK | Between programs of one guest: addresses, listen, accept, connect, errors, poll, a port space for each network namespace. The script is about the host: any program connects to the path of `ish -v`, and the guest to ports of the host |

## Running

```sh
tests/regress/run.sh                          # against alpine-arm64-321 via -r
tests/regress/run.sh -i build/ish -r myrootfs # pick binary / rootfs
tests/regress/run.sh -m -f -r alpine-arm64-fakefs   # fakefs: runs the cp cases
```

`run.sh` cross-compiles `regress_syscall.c` for the guest with
`aarch64-linux-musl-gcc` (override with `$CC_GUEST`). If no cross-compiler is
installed it skips rather than fails, since the toolchain is not vendored here.

Every assertion in `regress_syscall.c` is mount-independent, so `-r` mode is the
one that matters for the syscall cases. `-f` mode exists for the `cp` cases,
which need GNU coreutils — usually only present in the fakefs rootfs. Staging a
static binary into a fakefs means registering it in `meta.db`, which is slow, so
`-f` skips the syscall binary and runs only `regress_cp.sh`.

`regress_cp.sh` needs GNU coreutils `cp`, not busybox `cp`: only GNU `cp` probes
its destination with `open(dst, O_PATH|O_DIRECTORY)` and compares
`(st_dev, st_ino)` across `stat`/`fstat`. Without it the `cp` cases skip.

To exercise #31 against a real fakefs mount point, pass the guest path of a file
under one:

```sh
tests/regress/run.sh -m -f -r alpine-arm64-fakefs -f /var/minis/shared/doc.txt
```

That requires a path-translate hook, which only the iOS app installs, so it is
optional — the `stat`/`fstat` assertions still run against the rootfs without it.

## Verifying the tests actually catch the bugs

Run the built binary against an iSH built from a commit before these fixes; it
should report 16 failures across all five areas:

```sh
aarch64-linux-musl-gcc -static -O0 -o <rootfs>/tmp/regress_syscall \
    tests/regress/regress_syscall.c
<old-ish> -r <rootfs> /tmp/regress_syscall
```

## fs hot path / exit race (2026-09-19)

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| process-wide path cache (e78c6980) | `__thread` cache was empty for every forked process; fork storms spent 85% CPU re-resolving the same paths through SQLite and host fstatat | `regress_path_cache.sh` |
| orphan cleanup on demand (43b7c59b) | every last close ran a SQLite write transaction under `inodes_lock`; rename-over-a-closed-file leaked its `stats` row | `regress_inode_orphan.sh` + host-side orphan count |
| inode ref taken in open() (608530ba) | `generic_openat` held `inodes_lock` across a SQLite read; the naive "fstat outside the lock" reorder reintroduces the d57b6d26 open-vs-unlink race | `regress_open_unlink_race.c` |
| mm unpublished under general_lock in do_exit | `/proc/<pid>/{cmdline,stat,statm,maps,mem}` readers took `mem->lock` on an mm that `do_exit` was destroying without `general_lock`: `mem_destroy` trapped on `pthread_rwlock_destroy`=EBUSY or the reader hit freed memory. Killed iSH in <1s with a fork storm plus `ps`/`/proc` readers | `regress_proc_exit_race.sh` |

All four run from `tests/regress/run_fs_perf.sh -i build-native/ish -r <fakefs rootfs> [-b]`,
which works on a COPY of the rootfs so the meta.db orphan check is reproducible.

## poll waits woken for nothing (2026-10-08)

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| poll spin guards (T-ish-poll-spin-guard) | A guest poll that wants only hangups (`events=0`, as the Rust runtime probes fds 0-2 before `main()`) registered the fd with kqueue `EVFILT_READ` + `NOTE_LOWAT=INT_MAX`. xnu ignores that low-water mark for regular files and clamps it to the buffer size for pipes, so a full pipe or a file with unread bytes fired forever while the guest check found nothing. With timeout 0 `poll_wait` never returned; otherwise it spun at 100% of a host core. `head -n 7604 big.py \| rg ...` hung (rg never read, head stayed blocked) and, backgrounded, got the app killed for its CPU budget. | `regress_poll_spurious.c` |

`regress_poll_spurious.c` runs each case in a child under a 3 s watchdog and
also checks CPU time inside timed waits. `/proc/ish/poll_spin` switches the four
guards (`regfile`, `hupedge`, `deadline`, `backoff`) off one by one, e.g.
`echo hupedge 0 > /proc/ish/poll_spin`; with all four off the test must fail
(5 of 7 cases hang), which proves it catches the bug.

## CLI command line longer than 4 KB (2026-10-26, ish-arm64#42)

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| argv sized from the arguments, E2BIG past `ARGV_MAX` | `xX_main_Xx.h` packed the guest argv into a fixed `char argv_copy[4096]` on the stack with unchecked `strcpy`, while the kernel accepts up to `ARGV_MAX` (128 KB). A ~16 KB `sh -c` command line smashed `main`'s frame and SIGSEGVed the host. | `regress_long_cmdline.sh` |
| crash report always exits | The report symbolized every frame with `backtrace_symbols_fd` (dladdr, not async-signal-safe); on the smashed return address `0x616161616161` dladdr spun inside dyld, so the crashed CLI never reached `_exit` and had to be killed. Frames past the first non-code address are now printed raw, and a 3 s `SIGALRM` watchdog ends the process if the report still stalls. | manual: see the commit |

`tests/regress/regress_long_cmdline.sh -i <ish> -t <alpine minirootfs tarball>`
runs 4 KB to exactly 128 KB command lines and two past it, each under a 30 s
watchdog. Against an unfixed `ish` the 16 KB and longer cases fail with 142
(killed by the watchdog: the hang).

## POSIX timer ids and signal numbers (2026-10-31, FIX-261031-04)

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| timer syscall bounds | `timer_delete` indexed `posix_timers[]` with the guest's id and no upper bound (an out-of-range read, `timer_free` and NULL store into host memory: `timer_delete(16)` crashed iSH in `timer_free`); `timer_settime` checked `> TIMERS_MAX` instead of `>=` and used an empty slot's NULL timer (`timer_settime(16)` crashed in `timer_set`). | `regress_posix_timer_bounds.c` (`ids`, `diag`) |
| timer signal numbers | `timer_create` stored any signal number for `posix_timer_callback` to send; `send_signal` then indexed `sighand->action[sig]` (a 10-31 SIGBUS had sig=0x40814800). Now EINVAL outside 1..NUM_SIGS-1 for SIGEV_SIGNAL / SIGEV_THREAD_ID, and `send_signal` drops and records such a number. | `regress_posix_timer_bounds.c` (`signo`), `host_timer_diag.c` |
| SIGEV_THREAD_ID, no such thread | `timer_create` returned EINVAL with `pids_lock` still held: the next fork / kill / wait hung forever. | `regress_posix_timer_bounds.c` (`thread_id`) |
| probes | Counters (`timer_create`, `timer_delete`, `timer_delete_oob`, `timer_settime_oob`, `timer_signo_rejected`, `send_signal_oob`, `timer_leaked_at_exit`, `timer_threads_live`), events (`send_signal_oob`, `timer_oob`, `timer_leak_exit`, `timer_stale`) and a 16-slot ring of the last `timer_fire`s in the crash dump. Observation only. | `regress_posix_timer_bounds.c` (`diag`, `leak`), `host_timer_diag.c` |

`tests/regress/run_posix_timer.sh [-i build-native/ish]` runs each guest case in its
own iSH under a 20 s host timeout (a crash or a hang fails only that case) and
builds `host_timer_diag.c` against the `libish.a` next to the binary. The guest
binary is static, so without `-r` a throwaway rootfs with only `/tmp` is used.
The `normal` case pins the unchanged paths: SIGEV_SIGNAL SIGALRM with its
siginfo, `timer_create(clock, NULL, &id)` (coreutils `timeout`), SIGEV_THREAD_ID
to the caller, all 16 slots then ENOMEM, `setitimer` and `alarm`.

## FUTEX_WAIT_BITSET deadline clock (2026-11-19, FIX-261119-11)

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| absolute futex deadline read on the caller's clock | `sys_futex` converted FUTEX_WAIT_BITSET's absolute deadline against CLOCK_REALTIME whether or not FUTEX_CLOCK_REALTIME was set. Without the flag the deadline is on CLOCK_MONOTONIC (seconds since boot), which against the wall clock is decades in the past: the wait returned ETIMEDOUT at once, and a caller waiting until a deadline (Rust std `park_timeout` / `recv_timeout`) waited again at once - a busy loop holding one core (23,385 futex calls in 2 s; codex's `OpenTelemetry.M` thread on a device). | `regress_futex_abs_clock.c` |

`tests/regress/run_futex_clock.sh [-i build-native/ish]` runs it under a 60 s
host timeout: a monotonic deadline blocks until it passes (private and shared),
a FUTEX_CLOCK_REALTIME deadline is still wall-clock time (and a monotonic
reading passed with that flag is long past), a past deadline on either clock
returns at once, FUTEX_WAIT's relative timeout is unchanged, a wait-until loop
over 1 s makes one futex call, a wake ends a deadline wait with 0, and a
changed word is EAGAIN. Against an unfixed `ish` the two monotonic-deadline
cases, the loop (100,000 calls in 144 ms) and the wake case fail.

## Interval timer firing into an exiting process (2026-11-20, FIX-261120-04)

| Fix | What broke before it | Covered by |
| --- | --- | --- |
| a signal sender keeps its own reference to the target's sighand; the exiting task empties its signal queue under that lock; the itimer moves to a remaining thread when the thread that armed it exits | `send_signal` locked `task->sighand` and `deliver_signal_unlocked` read the pointer again after `do_exit` had cleared it (only senders holding `pids_lock` were safe; a timer thread is not): SIGSEGV at `deliver_signal_unlocked <- send_signal <- itimer_notify <- timer_thread`, twice in four minutes on one device (crash point BMSbJxXTmk3lJ83-5fdtjL). The timer's target was also the thread that called `setitimer`, left dangling when that thread exited before its process. | `regress_itimer_exit.c` |

`tests/regress/run_itimer_exit.sh [-i build-native/ish]`: children arm a 100 us
interval timer and exit (an unfixed `ish` crashes within seconds), then
children whose helper thread arms the timer and exits must still receive
SIGALRM on the main thread.
