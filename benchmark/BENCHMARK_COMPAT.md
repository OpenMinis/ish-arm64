# iSH Compatibility: x86 vs ARM64

> **Generated:** 2026-12-27 00:39:25 | **Tests:** 326 | **Host:** macOS 27.0.1
>
> Both architectures use **fakefs** mode with virtual device nodes.
> x86 rootfs = Alpine x86 minirootfs (busybox only)
> ARM64 rootfs = Alpine aarch64 full rootfs (apk, python3, node, gcc, go, etc.)
>
> All tests attempt to run on both architectures. x86 failures in the
> software/language categories reflect genuine 32-bit architecture limitations
> (no python3/node/gcc packages available for i386, or runtime VA requirements).

| Architecture | Pass | Fail | Rate |
|:---:|:---:|:---:|:---:|
| **x86** (Jitter) | 0 | 0 | **0%** |
| **ARM64** (Asbestos JIT) | 317 | 9 | **97%** |

---

### Core (28 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| ls | SKIP | PASS |
| cat | SKIP | PASS |
| echo | SKIP | PASS |
| grep | SKIP | PASS |
| sed | SKIP | PASS |
| awk | SKIP | PASS |
| wc | SKIP | PASS |
| sort | SKIP | PASS |
| uniq | SKIP | PASS |
| head | SKIP | PASS |
| tail | SKIP | PASS |
| cut | SKIP | PASS |
| tr | SKIP | PASS |
| tee | SKIP | PASS |
| xargs | SKIP | PASS |
| find | SKIP | PASS |
| which | SKIP | PASS |
| whoami | SKIP | PASS |
| pwd | SKIP | PASS |
| basename | SKIP | PASS |
| dirname | SKIP | PASS |
| date | SKIP | PASS |
| sleep | SKIP | PASS |
| yes | SKIP | PASS |
| seq | SKIP | PASS |
| expr | SKIP | PASS |
| env | SKIP | PASS |
| printenv | SKIP | PASS |

> x86: 0/28 — ARM64: 28/28

### FileOps (22 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| cp | SKIP | PASS |
| mv | SKIP | PASS |
| rm | SKIP | PASS |
| mkdir | SKIP | PASS |
| touch | SKIP | PASS |
| chmod | SKIP | PASS |
| ln -s | SKIP | PASS |
| readlink | SKIP | PASS |
| stat | SKIP | PASS |
| file | SKIP | PASS |
| du | SKIP | PASS |
| df | SKIP | PASS |
| dd | SKIP | PASS |
| truncate | SKIP | PASS |
| split | SKIP | PASS |
| tar | SKIP | PASS |
| gzip | SKIP | PASS |
| bzip2 | SKIP | PASS |
| xz | SKIP | PASS |
| zstd | SKIP | PASS |
| sync | SKIP | PASS |
| rsync | SKIP | PASS |

> x86: 0/22 — ARM64: 22/22

### TextProc (16 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| diff | SKIP | PASS |
| fold | SKIP | PASS |
| nl | SKIP | PASS |
| rev | SKIP | PASS |
| strings | SKIP | PASS |
| hexdump | SKIP | PASS |
| od | SKIP | PASS |
| base64 | SKIP | PASS |
| iconv | SKIP | PASS |
| fmt | SKIP | PASS |
| column | SKIP | PASS |
| numfmt | SKIP | PASS |
| comm | SKIP | PASS |
| shuf | SKIP | PASS |
| jq | SKIP | PASS |
| bc | SKIP | PASS |

> x86: 0/16 — ARM64: 16/16

### Build (18 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| gcc | SKIP | PASS |
| g++ | SKIP | PASS |
| cc | SKIP | PASS |
| make | SKIP | PASS |
| cmake | SKIP | PASS |
| ld | SKIP | PASS |
| as | SKIP | PASS |
| ar | SKIP | PASS |
| nm | SKIP | PASS |
| objdump | SKIP | PASS |
| strip | SKIP | PASS |
| readelf | SKIP | PASS |
| pkg-config | SKIP | PASS |
| autoconf | SKIP | PASS |
| automake | SKIP | PASS |
| bison | SKIP | PASS |
| flex | SKIP | PASS |
| m4 | SKIP | PASS |

> x86: 0/18 — ARM64: 18/18

### Python (20 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| python3 | SKIP | PASS |
| pip3 | SKIP | PASS |
| pip list | SKIP | PASS |
| import os | SKIP | PASS |
| import json | SKIP | PASS |
| import re | SKIP | PASS |
| import math | SKIP | PASS |
| import sqlite3 | SKIP | PASS |
| import hashlib | SKIP | PASS |
| import socket | SKIP | PASS |
| import datetime | SKIP | PASS |
| import venv | SKIP | PASS |
| import csv | SKIP | PASS |
| import subprocess | SKIP | PASS |
| import pathlib | SKIP | PASS |
| import tempfile | SKIP | PASS |
| import argparse | SKIP | PASS |
| async/await | SKIP | PASS |
| dataclass | SKIP | PASS |
| http.server | SKIP | PASS |

> x86: 0/20 — ARM64: 20/20

### Node.js (18 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| node | SKIP | PASS |
| npm | SKIP | PASS |
| console.log | SKIP | PASS |
| require fs | SKIP | PASS |
| require path | SKIP | PASS |
| require os | SKIP | PASS |
| require crypto | SKIP | PASS |
| require http | SKIP | PASS |
| require url | SKIP | PASS |
| require zlib | SKIP | PASS |
| require stream | SKIP | PASS |
| require events | SKIP | PASS |
| Promise | SKIP | PASS |
| async/await | SKIP | PASS |
| Buffer | SKIP | PASS |
| JSON parse | SKIP | PASS |
| Map/Set | SKIP | PASS |
| RegExp | SKIP | PASS |

> x86: 0/18 — ARM64: 18/18

### Lang (10 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| perl | SKIP | PASS |
| ruby | SKIP | PASS |
| php | SKIP | PASS |
| lua | SKIP | PASS |
| bash | SKIP | PASS |
| ash | SKIP | PASS |
| go version | SKIP | PASS |
| go env | SKIP | PASS |
| go compile | SKIP | PASS |
| clang | SKIP | FAIL |

> x86: 0/10 — ARM64: 9/10

### Network (25 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| curl | SKIP | PASS |
| wget | SKIP | PASS |
| ssh | SKIP | PASS |
| scp | SKIP | PASS |
| ping localhost | SKIP | PASS |
| ping 4-pkt | SKIP | PASS |
| netstat | SKIP | PASS |
| ss | SKIP | PASS |
| nslookup localhost | SKIP | PASS |
| nslookup 8.8.8.8 | SKIP | PASS |
| dig | SKIP | PASS |
| nc -l + nc->127.0.0.1 | SKIP | PASS |
| nc port-scan | SKIP | PASS |
| socat | SKIP | PASS |
| ip | SKIP | PASS |
| ifconfig | SKIP | PASS |
| ip addr (real, no hang) | SKIP | PASS |
| ip link (real, no hang) | SKIP | PASS |
| ip -4 addr has 127.0.0.1 | SKIP | PASS |
| ip route (real, no hang) | SKIP | PASS |
| ip refused, error text | SKIP | PASS |
| ip addr, then fallback | SKIP | PASS |
| ip refused, then fallback | SKIP | PASS |
| /proc/net/dev has lo | SKIP | PASS |
| openssl | SKIP | PASS |

> x86: 0/25 — ARM64: 25/25

### VCS (10 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| git | SKIP | PASS |
| git init | SKIP | PASS |
| hg | SKIP | PASS |
| svn | SKIP | PASS |
| git config | SKIP | PASS |
| gh --version | SKIP | PASS |
| gh help | SKIP | PASS |
| gh completion | SKIP | PASS |
| gh config | SKIP | PASS |
| gh api (no-auth) | SKIP | PASS |

> x86: 0/10 — ARM64: 10/10

### Editor (6 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| vi | SKIP | PASS |
| vim | SKIP | PASS |
| nano | SKIP | PASS |
| ed | SKIP | PASS |
| sed -i | SKIP | PASS |
| awk script | SKIP | PASS |

> x86: 0/6 — ARM64: 6/6

### Shell (6 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| bash | SKIP | PASS |
| ash | SKIP | PASS |
| screen | SKIP | PASS |
| tmux | SKIP | PASS |
| timeout | SKIP | PASS |
| time | SKIP | PASS |

> x86: 0/6 — ARM64: 6/6

### DB (5 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| sqlite3 | SKIP | PASS |
| sqlite3 query | SKIP | PASS |
| redis-cli | SKIP | PASS |
| psql | SKIP | PASS |
| mariadb | SKIP | PASS |

> x86: 0/5 — ARM64: 5/5

### Media (6 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| ffmpeg | SKIP | PASS |
| ffprobe | SKIP | PASS |
| convert | SKIP | PASS |
| identify | SKIP | PASS |
| sox | SKIP | FAIL |
| gm | SKIP | FAIL |

> x86: 0/6 — ARM64: 4/6

### Crypto (8 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| openssl enc | SKIP | PASS |
| sha256sum | SKIP | PASS |
| sha512sum | SKIP | PASS |
| md5sum | SKIP | PASS |
| gpg | SKIP | PASS |
| ssh-keygen | SKIP | PASS |
| base64 enc | SKIP | PASS |
| /dev/urandom | SKIP | PASS |

> x86: 0/8 — ARM64: 8/8

### SysMon (8 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| ps | SKIP | PASS |
| free | SKIP | PASS |
| uptime | SKIP | PASS |
| /proc/meminfo | SKIP | PASS |
| /proc/cpuinfo | SKIP | PASS |
| /proc/version | SKIP | PASS |
| /dev/null | SKIP | PASS |
| /dev/zero | SKIP | PASS |

> x86: 0/8 — ARM64: 8/8

### Debug (8 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| strace | SKIP | PASS |
| ldd | SKIP | PASS |
| gdb | SKIP | PASS |
| lsof | SKIP | PASS |
| objdump | SKIP | PASS |
| valgrind | SKIP | PASS |
| ltrace | SKIP | PASS |
| perf | SKIP | PASS |

> x86: 0/8 — ARM64: 8/8

### PkgMgr (3 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| apk | SKIP | PASS |
| pip3 | SKIP | PASS |
| npm | SKIP | PASS |

> x86: 0/3 — ARM64: 3/3

### Signal (4 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| trap | SKIP | PASS |
| kill | SKIP | PASS |
| wait | SKIP | PASS |
| bg job | SKIP | PASS |

> x86: 0/4 — ARM64: 4/4

### Skill (15 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| yt-dlp (youtube-watcher 287★) | SKIP | PASS |
| ffmpeg (video-frames 115★) | SKIP | PASS |
| jq (trello 140★) | SKIP | PASS |
| ImageMagick convert (imagemagick) | SKIP | PASS |
| ImageMagick magick (imagemagick) | SKIP | PASS |
| ImageMagick smoke (vision/image-resize) | SKIP | PASS |
| matplotlib (chart-mpl/python-dataviz) | SKIP | PASS |
| pandas (pandas-skill) | SKIP | PASS |
| numpy (numpy) | SKIP | PASS |
| akshare (akshare-stock 76★) | SKIP | PASS |
| khal (caldav-calendar 216★) | SKIP | FAIL |
| vdirsyncer (caldav-calendar 216★) | SKIP | FAIL |
| mcporter (mcporter 184★) | SKIP | FAIL |
| meitu-cli (meitu-skills 119★) | SKIP | FAIL |
| node-edge-tts (edge-tts 29★) | SKIP | FAIL |

> x86: 0/15 — ARM64: 10/15

### AICLIs (4 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| bun lang+stdlib | SKIP | FAIL |
| claude --version | SKIP | PASS |
| claude -p (no-auth) | SKIP | PASS |
| codex --version | SKIP | PASS |

> x86: 0/4 — ARM64: 3/4

### Regress (17 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| chromium headless shot | SKIP | PASS |
| chromium --dump-dom | SKIP | PASS |
| firefox headless shot | SKIP | PASS |
| asyncio subprocess | SKIP | PASS |
| 30 piped children | SKIP | PASS |
| pty.fork + tty | SKIP | PASS |
| tmux send/capture | SKIP | PASS |
| setitimer SIGALRM | SKIP | PASS |
| kill bg job, wait 143 | SKIP | PASS |
| node worker_threads | SKIP | PASS |
| py threads + futex | SKIP | PASS |
| /proc fd scan vs exits | SKIP | PASS |
| /proc/self/fd of a pipe | SKIP | PASS |
| SCM_RIGHTS fd passing | SKIP | PASS |
| AF_UNIX path socket | SKIP | PASS |
| sqlite3 WAL file db | SKIP | PASS |
| git commit + clone | SKIP | PASS |

> x86: 0/17 — ARM64: 17/17

### History (69 tests)

| Test | x86 | ARM64 |
|------|:---:|:---:|
| epoll_nested | SKIP | PASS |
| recv_short_read_keeps_tail | SKIP | PASS |
| epoll_edge_batch | SKIP | PASS |
| epoll_oneshot_rearm | SKIP | PASS |
| epoll_add_during_wait | SKIP | PASS |
| poll_regular_file | SKIP | PASS |
| poll_pipe_hangup | SKIP | PASS |
| poll_while_closing | SKIP | PASS |
| short_timeouts | SKIP | PASS |
| accepted_socket_blocks | SKIP | PASS |
| signal_restarts_read | SKIP | PASS |
| signal_to_waiting_thread | SKIP | PASS |
| kill_gone_group | SKIP | PASS |
| segv_status | SKIP | PASS |
| sigchld_storm | SKIP | PASS |
| exit_with_stuck_threads | SKIP | PASS |
| exec_from_thread | SKIP | PASS |
| cpu_time_accounting | SKIP | PASS |
| multiprocessing_pool | SKIP | PASS |
| condition_timeout | SKIP | PASS |
| idle_longer_than_a_minute | SKIP | PASS |
| unix_first_bytes | SKIP | PASS |
| listen_twice | SKIP | PASS |
| refused_then_connected | SKIP | PASS |
| ipv6_socket_takes_ipv4 | SKIP | PASS |
| sendfile_slow_reader | SKIP | PASS |
| tcp_echo_many | SKIP | PASS |
| touch_keeps_other_time | SKIP | PASS |
| rename_onto_hard_link | SKIP | PASS |
| deleted_open_file | SKIP | PASS |
| append_from_processes | SKIP | PASS |
| locks_between_processes | SKIP | PASS |
| fifo_opened_as_directory | SKIP | PASS |
| path_only_descriptor | SKIP | PASS |
| errno_of_removals | SKIP | PASS |
| offsets_past_4_gb | SKIP | PASS |
| relative_paths | SKIP | PASS |
| names_not_ascii | SKIP | PASS |
| delete_while_listing | SKIP | PASS |
| replace_under_readers | SKIP | PASS |
| tar_keeps_links_and_modes | SKIP | PASS |
| shared_and_private_maps | SKIP | PASS |
| file_map_grows | SKIP | PASS |
| dontneed_reads_zero | SKIP | PASS |
| huge_reservation | SKIP | PASS |
| rewritten_code | SKIP | PASS |
| pidfd_of_an_ended_child | SKIP | PASS |
| ps_while_processes_start | SKIP | PASS |
| proc_lists_processes | SKIP | PASS |
| proc_self_files | SKIP | PASS |
| uptime_runs_at_one_second | SKIP | PASS |
| pty_line_and_interrupt | SKIP | PASS |
| pty_big_output | SKIP | PASS |
| node 8 thread-pool jobs | SKIP | PASS |
| node child_process | SKIP | PASS |
| node http keep-alive | SKIP | PASS |
| node fs.watch | SKIP | PASS |
| bash <(...) and >(...) | SKIP | PASS |
| su to another user | SKIP | PASS |
| lscpu and nproc agree | SKIP | PASS |
| gcc builds, program runs | SKIP | PASS |
| make -j4 | SKIP | PASS |
| python venv runs | SKIP | PASS |
| curl from http.server | SKIP | PASS |
| sqlite3, two writers | SKIP | PASS |
| rsync a tree | SKIP | PASS |
| timeout ends a process | SKIP | PASS |
| flock(1) serializes | SKIP | PASS |
| pipe reader leaves early | SKIP | PASS |

> x86: 0/69 — ARM64: 69/69

---

## Failures

### x86 only

_None_

### ARM64 only

_None_
