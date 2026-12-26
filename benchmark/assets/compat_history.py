#!/usr/bin/env python3
"""What broke before, one function per kind of failure in the fix history.

    python3 compat_history.py <case>...     run these (exit 1 if one fails)
    python3 compat_history.py --list        the names, one per line

Every case checks behaviour of Linux itself through plain Python, so it must
pass on a real Linux host as well; the commit a case stands for is in its
docstring. Each takes a few seconds at most.
"""
import ctypes, errno, faulthandler, fcntl, mmap, multiprocessing, os, platform, pty, re, select, shutil
import signal, socket, stat, struct, subprocess, sys, tempfile, termios, threading, time, tty

CASES = {}
def case(f):
    CASES[f.__name__] = f
    return f

def sh(cmd, **kw):
    return subprocess.run(["/bin/sh", "-c", cmd], capture_output=True, text=True, timeout=60, **kw)

def fails_with(err, f, *a, **kw):
    try:
        f(*a, **kw)
    except OSError as e:
        assert e.errno == err, f"{errno.errorcode.get(e.errno)} instead of {errno.errorcode[err]}"
        return
    raise AssertionError(f"no {errno.errorcode[err]}")

def in_child(f):
    """f() in a forked child: its exit status, or -signal."""
    pid = os.fork()
    if pid == 0:
        code = 1
        try:
            code = f() or 0
        finally:
            os._exit(code)
    return os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])

def later(seconds, f, *a):
    t = threading.Timer(seconds, f, a)
    t.daemon = True
    t.start()
    return t

# ── poll, select, epoll ─────────────────────────────────────────────
@case
def epoll_nested():
    "e81d4bac: an epoll set inside another, as Electron and sd-event use them"
    r, w = os.pipe()
    inner, outer = select.epoll(), select.epoll()
    inner.register(r, select.EPOLLIN)
    outer.register(inner.fileno(), select.EPOLLIN)
    assert outer.poll(0.05) == []
    later(0.2, os.write, w, b"x")
    assert outer.poll(5) and inner.poll(0) == [(r, select.EPOLLIN)]
    os.read(r, 1)
    assert outer.poll(0.05) == []

@case
def epoll_edge_batch():
    "3280f670: edges beyond maxevents come with the next wait, each once"
    ep, pipes = select.epoll(), [os.pipe() for _ in range(20)]
    for r, w in pipes:
        ep.register(r, select.EPOLLIN | select.EPOLLET)
        os.write(w, b"x")
    seen = []
    # (ended after 40 edges: a poll that repeats them would go on for ever)
    while len(seen) < 40 and (got := ep.poll(0.2, 3)):
        seen += [fd for fd, _ in got]
    assert sorted(seen) == sorted(r for r, _ in pipes), seen

@case
def epoll_oneshot_rearm():
    "ONESHOT freed in place while poll_wakeup used it"
    r, w = os.pipe()
    ep = select.epoll()
    ep.register(r, select.EPOLLIN | select.EPOLLONESHOT)
    for _ in range(200):
        os.write(w, b"x")
        assert ep.poll(5), "event lost"
        assert ep.poll(0) == [], "reported twice"
        os.read(r, 1)
        ep.modify(r, select.EPOLLIN | select.EPOLLONESHOT)

@case
def epoll_add_during_wait():
    "a2c0693d: another thread changes the set somebody waits on"
    ep, (r, w) = select.epoll(), os.pipe()
    os.write(w, b"x")
    later(0.2, ep.register, r, select.EPOLLIN)
    t = time.monotonic()
    assert ep.poll(5) == [(r, select.EPOLLIN)] and time.monotonic() - t < 3

@case
def poll_regular_file():
    "340732be, 43a1614c: a file and /dev/null are always ready"
    with tempfile.TemporaryFile() as f, open("/dev/null") as n:
        assert len(select.select([f, n], [f], [], 5)[0]) == 2
        fails_with(errno.EPERM, select.epoll().register, f.fileno(), select.EPOLLIN)

@case
def poll_pipe_hangup():
    "6d6a4284: an empty pipe without writers is POLLHUP; bytes come first"
    r, w = os.pipe()
    os.write(w, b"x")
    os.close(w)
    p = select.poll()
    p.register(r, select.POLLIN)
    assert p.poll(1000)[0][1] & select.POLLIN
    assert os.read(r, 9) == b"x"
    assert p.poll(1000)[0][1] & select.POLLHUP and os.read(r, 9) == b""

@case
def poll_while_closing():
    "801d53e4: fds closed under a poll() in another thread"
    end = time.monotonic() + 1.5
    def churn():
        while time.monotonic() < end:
            a, b = socket.socketpair()
            p = select.poll()
            p.register(a, select.POLLIN)
            later(0.001, b.close)
            p.poll(20)
            a.close()
    ts = [threading.Thread(target=churn) for _ in range(4)]
    [t.start() for t in ts]
    [t.join(20) for t in ts]
    assert not any(t.is_alive() for t in ts)

@case
def short_timeouts():
    "420b234c, 8a064b62: sub-millisecond waits neither spin nor last"
    t = time.monotonic()
    for _ in range(50):
        select.select([], [], [], 0.0005)
        time.sleep(0.0005)
    took = time.monotonic() - t
    assert 0.05 <= took < 3, took

@case
def accepted_socket_blocks():
    "b069f716: accept() does not hand on the listener's O_NONBLOCK"
    s = socket.create_server(("127.0.0.1", 0))
    s.setblocking(False)
    c = socket.create_connection(s.getsockname())
    select.select([s], [], [], 5)
    fd, _ = s._accept()
    assert not fcntl.fcntl(fd, fcntl.F_GETFL) & os.O_NONBLOCK
    os.close(fd)

# ── signals ─────────────────────────────────────────────────────────
@case
def signal_restarts_read():
    "a32a612e: handlers run during a blocking read, which then gets its data"
    r, w = os.pipe()
    hits = []
    signal.signal(signal.SIGALRM, lambda *a: hits.append(1))
    signal.setitimer(signal.ITIMER_REAL, 0.05, 0.05)
    later(0.6, os.write, w, b"data")
    assert os.read(r, 9) == b"data"
    signal.setitimer(signal.ITIMER_REAL, 0)
    assert len(hits) >= 3, hits

@case
def signal_to_waiting_thread():
    "390193dd: a signal for the process goes to the thread that takes it"
    signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGUSR1])
    got = []
    t = threading.Thread(target=lambda: got.append(signal.sigtimedwait([signal.SIGUSR1], 5)))
    t.start()
    time.sleep(0.2)
    os.kill(os.getpid(), signal.SIGUSR1)
    t.join(8)
    assert got and got[0].si_signo == signal.SIGUSR1

@case
def kill_gone_group():
    "d9cbc116: a group that is gone is ESRCH, and nothing hangs afterwards"
    for _ in range(20):
        p = subprocess.Popen(["true"], start_new_session=True)
        p.wait()
        try:
            os.killpg(p.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        else:
            raise AssertionError("no ESRCH")
    assert sh("echo alive").stdout == "alive\n"

@case
def segv_status():
    "be157ec2: reading address 0 is SIGSEGV, not a zero"
    faulthandler.disable()
    assert in_child(lambda: ctypes.c_char.from_address(8).value and 0) == -signal.SIGSEGV

@case
def sigchld_storm():
    "every one of 60 children is reaped from the handler"
    done = []
    def reap(*_):
        while True:
            try:
                pid, _ = os.waitpid(-1, os.WNOHANG)
            except ChildProcessError:
                return
            if pid == 0:
                return
            done.append(pid)
    signal.signal(signal.SIGCHLD, reap)
    pids = []
    for _ in range(60):
        pid = os.fork()
        if pid == 0:
            os._exit(0)
        pids.append(pid)
    end = time.monotonic() + 20
    while len(done) < 60 and time.monotonic() < end:
        time.sleep(0.02)
    signal.signal(signal.SIGCHLD, signal.SIG_DFL)
    assert sorted(done) == sorted(pids), len(done)

# ── processes and threads ───────────────────────────────────────────
@case
def exit_with_stuck_threads():
    "25085c1c, 6917cb6e: threads blocked in the kernel do not hold up exit"
    def child():
        r, w = os.pipe()
        s = socket.create_server(("127.0.0.1", 0))
        for f in (lambda: os.read(r, 1), s.accept, lambda: time.sleep(99), lambda: select.select([r], [], []),
                  threading.Event().wait) * 2:
            threading.Thread(target=f, daemon=True).start()
        time.sleep(0.1)
        return 7
    t = time.monotonic()
    assert in_child(child) == 7 and time.monotonic() - t < 8

@case
def exec_from_thread():
    "a8267f1f: execve in a second thread replaces the whole process"
    code = ("import os, threading, time\n"
            "print(os.getpid(), flush=True)\n"
            "threading.Thread(target=os.execv, args=('/bin/sh', ['sh', '-c', 'echo $$'])).start()\n"
            "time.sleep(30)\n")
    a, b = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, timeout=20).stdout.split()
    assert a == b, (a, b)

@case
def cpu_time_accounting():
    "66abb9ce, fcf95ffd: the CPU time of threads and of waited-for children"
    def burn(s):
        end = time.thread_time() + s
        while time.thread_time() < end:
            pass
    before = time.process_time()
    t = threading.Thread(target=burn, args=(0.3,))
    t.start(); t.join()
    assert time.process_time() - before > 0.2
    c = os.times().children_user + os.times().children_system
    assert in_child(lambda: burn(0.3)) == 0
    assert os.times().children_user + os.times().children_system - c > 0.2

@case
def multiprocessing_pool():
    "semaphores in /dev/shm, pipes and threads together (cb229c0c)"
    with multiprocessing.get_context("fork").Pool(4) as p:
        assert p.map(abs, range(-500, 0), chunksize=7) == list(range(500, 0, -1))

@case
def condition_timeout():
    "33818952: a timed futex wait ends on time, and a notify ends it early"
    c = threading.Condition()
    with c:
        t = time.monotonic()
        assert not c.wait(0.3)
        took = time.monotonic() - t
        assert 0.29 <= took < 2, took
        later(0.1, lambda: (c.acquire(), c.notify(), c.release()))
        assert c.wait(5)

@case
def idle_longer_than_a_minute():
    "747fc7ed: a process that only waits lives on (66 s)"
    r, w = os.pipe()
    later(66, os.write, w, b"x")
    p = select.poll()
    p.register(r, select.POLLIN)
    assert p.poll(90000) and os.read(r, 1) == b"x"

# ── sockets ─────────────────────────────────────────────────────────
@case
def unix_first_bytes():
    "b4f6258e: the first bytes on a new AF_UNIX connection are the client's"
    path = tempfile.mktemp()
    s = socket.socket(socket.AF_UNIX)
    s.bind(path)
    s.listen(8)
    try:
        for i in range(100):
            c = socket.socket(socket.AF_UNIX)
            c.connect(path)
            c.sendall(b"%016d" % i)
            a, _ = s.accept()
            assert a.recv(16, socket.MSG_WAITALL) == b"%016d" % i
            a.close(); c.close()
    finally:
        os.unlink(path)

@case
def listen_twice():
    "4d09cd54: listen() again changes the backlog and nothing else"
    s = socket.create_server(("127.0.0.1", 0))
    for n in (1, 5, 10):
        s.listen(n)
    for _ in range(3):
        c = socket.create_connection(s.getsockname(), 5)
        s.accept()[0].close()
        c.close()

@case
def refused_then_connected():
    "5c1c5410: connect() after a refusal, and to a server that came up"
    probe = socket.create_server(("127.0.0.1", 0))
    addr = probe.getsockname()
    probe.close()
    c = socket.socket()
    c.setblocking(False)
    if c.connect_ex(addr) == errno.EINPROGRESS:
        select.select([], [c], [], 5)
        assert c.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) == errno.ECONNREFUSED
    s = socket.create_server(addr)
    socket.create_connection(addr, 5).close()

@case
def ipv6_socket_takes_ipv4():
    "873325f4: a wildcard IPv6 listener serves 127.0.0.1"
    s = socket.create_server(("::", 0), family=socket.AF_INET6, dualstack_ipv6=True)
    c = socket.create_connection(("127.0.0.1", s.getsockname()[1]), 5)
    assert s.accept()[1][0] == "::ffff:127.0.0.1"

@case
def sendfile_slow_reader():
    "7987d608: sendfile to a full non-blocking socket loses nothing"
    data = os.urandom(1 << 20) * 4
    a, b = socket.socketpair()
    a.setblocking(False)
    got = bytearray()
    def drain():
        while chunk := b.recv(30000):
            got.extend(chunk)
            if len(got) % 7 == 0:
                time.sleep(0.001)
    t = threading.Thread(target=drain)
    t.start()
    with tempfile.TemporaryFile() as f:
        f.write(data)
        f.flush()
        off = 0
        while off < len(data):
            try:
                off += os.sendfile(a.fileno(), f.fileno(), off, len(data) - off)
            except BlockingIOError:
                select.select([], [a], [], 5)
    a.close()
    t.join(30)
    assert got == data, (len(got), len(data))

@case
def tcp_echo_many():
    "40 clients at once through one epoll loop, 64 KB each way, every byte checked"
    s = socket.create_server(("127.0.0.1", 0), backlog=64)
    def serve():
        for _ in range(40):
            c, _ = s.accept()
            threading.Thread(target=echo, args=(c,), daemon=True).start()
    def echo(c):
        while d := c.recv(65536):
            c.sendall(d)
        c.close()
    threading.Thread(target=serve, daemon=True).start()
    bad = []
    def client(i):
        c = socket.create_connection(s.getsockname(), 20)
        c.settimeout(30)
        out = bytes([i]) * 65536
        c.sendall(out)
        c.shutdown(socket.SHUT_WR)
        back = b"".join(iter(lambda: c.recv(65536), b""))
        if back != out:
            bad.append(i)
    ts = [threading.Thread(target=client, args=(i,)) for i in range(40)]
    [t.start() for t in ts]
    [t.join(40) for t in ts]
    assert not bad and not any(t.is_alive() for t in ts), bad

# ── files ───────────────────────────────────────────────────────────
@case
def touch_keeps_other_time():
    "b4b278ea: UTIME_OMIT; touch -a set mtime to 1970"
    with tempfile.TemporaryDirectory() as d:
        f = d + "/f"
        open(f, "w").close()
        os.utime(f, (1e9, 1.1e9))
        assert sh(f"touch -a {f}").returncode == 0
        assert os.stat(f).st_mtime == 1.1e9 and abs(os.stat(f).st_atime - time.time()) < 90
        os.utime(f, (1e9, 1.1e9))
        assert sh(f"touch -m {f}").returncode == 0 and os.stat(f).st_atime == 1e9
        assert sh(f"touch -d @1200000000 {f}; cp -p {f} {f}2").returncode == 0 and os.stat(f + "2").st_mtime == 1.2e9

@case
def rename_onto_hard_link():
    "fd409c08: both names stay when they are the same file"
    with tempfile.TemporaryDirectory() as d:
        a, b, c = d + "/a", d + "/b", d + "/c"
        open(a, "w").write("one")
        open(c, "w").write("two")
        os.link(a, b)
        os.rename(a, b)
        assert os.path.exists(a) and os.stat(b).st_nlink == 2
        os.rename(c, b)
        assert open(a).read() == "one" and open(b).read() == "two" and os.stat(a).st_nlink == 1

@case
def deleted_open_file():
    "d18ea733: an open file outlives its name, for its owner and a child"
    with tempfile.TemporaryDirectory() as d:
        f = open(d + "/f", "w+b", buffering=0)
        f.write(b"kept")
        os.unlink(d + "/f")
        assert os.fstat(f.fileno()).st_nlink == 0 and os.pread(f.fileno(), 9, 0) == b"kept"
        assert in_child(lambda: os.pread(f.fileno(), 9, 0) != b"kept") == 0
        assert os.listdir(d) == []

@case
def append_from_processes():
    "c9a3ea52: O_APPEND holds with O_NONBLOCK and between processes"
    with tempfile.TemporaryDirectory() as d:
        def add(c):
            fd = os.open(d + "/log", os.O_WRONLY | os.O_CREAT | os.O_APPEND | os.O_NONBLOCK, 0o600)
            for _ in range(200):
                os.write(fd, c * 15 + b"\n")
        pids = []
        for c in (b"a", b"b", b"c", b"d"):
            pid = os.fork()
            if pid == 0:
                add(c)
                os._exit(0)
            pids.append(pid)
        [os.waitpid(p, 0) for p in pids]
        lines = open(d + "/log").read().split()
        assert len(lines) == 800 and all(len(set(l)) == 1 and len(l) == 15 for l in lines), len(lines)

@case
def locks_between_processes():
    "61eb005d, acdb85fd: byte ranges and flock() exclude another process"
    with tempfile.TemporaryDirectory() as d:
        f = open(d + "/db", "w+")
        f.truncate(100)
        fcntl.lockf(f, fcntl.LOCK_EX, 10, 0)
        def other(start, flock=False):
            g = open(d + "/db", "r+")
            try:
                if flock:
                    fcntl.flock(g, fcntl.LOCK_EX | fcntl.LOCK_NB)
                else:
                    fcntl.lockf(g, fcntl.LOCK_EX | fcntl.LOCK_NB, 10, start)
            except OSError as e:
                return 3 if e.errno in (errno.EAGAIN, errno.EACCES) else 4
            return 0
        assert in_child(lambda: other(5)) == 3 and in_child(lambda: other(10)) == 0
        fcntl.lockf(f, fcntl.LOCK_UN, 10, 0)
        assert in_child(lambda: other(5)) == 0
        fcntl.flock(f, fcntl.LOCK_EX)
        assert in_child(lambda: other(0, True)) == 3
        fcntl.flock(f, fcntl.LOCK_UN)
        assert in_child(lambda: other(0, True)) == 0

@case
def fifo_opened_as_directory():
    "60fc6397: opendir() of a fifo is ENOTDIR at once; find and rm -r pass it"
    with tempfile.TemporaryDirectory() as d:
        os.mkfifo(d + "/p")
        t = time.monotonic()
        fails_with(errno.ENOTDIR, os.open, d + "/p", os.O_RDONLY | os.O_DIRECTORY)
        fails_with(errno.ENOTDIR, os.listdir, d + "/p")
        assert sh(f"find {d} -type p | wc -l").stdout.strip() == "1" and time.monotonic() - t < 5

@case
def path_only_descriptor():
    "f6ea060e: O_PATH names a file without opening it"
    with tempfile.TemporaryDirectory() as d:
        open(d + "/f", "w").write("x")
        os.symlink("f", d + "/l")
        fd = os.open(d + "/f", os.O_PATH)
        assert os.fstat(fd).st_size == 1 and os.path.samefile(f"/proc/self/fd/{fd}", d + "/f")
        fails_with(errno.EBADF, os.read, fd, 1)
        lfd = os.open(d + "/l", os.O_PATH | os.O_NOFOLLOW)
        assert stat.S_ISLNK(os.fstat(lfd).st_mode)
        dfd = os.open(d, os.O_PATH | os.O_DIRECTORY)
        assert os.open("f", os.O_RDONLY, dir_fd=dfd) > 0

@case
def errno_of_removals():
    "a063ca95: the errors rm, mkdir -p and shutil build on"
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(d + "/a/b")
        open(d + "/f", "w").close()
        os.symlink("loop", d + "/loop")
        fails_with(errno.EISDIR, os.unlink, d + "/a")
        fails_with(errno.ENOTEMPTY, os.rmdir, d + "/a")
        fails_with(errno.ENOTDIR, os.rmdir, d + "/f")
        fails_with(errno.EEXIST, os.mkdir, d + "/a")
        fails_with(errno.ELOOP, os.stat, d + "/loop")
        fails_with(errno.ENAMETOOLONG, open, d + "/" + "n" * 256)
        shutil.rmtree(d + "/a")

@case
def offsets_past_4_gb():
    "490c9857, 7987d608: pread, preadv and mmap at 5 GiB"
    with tempfile.TemporaryFile() as f:
        big = 5 << 30
        os.pwrite(f.fileno(), b"low.", 1 << 30)
        os.pwritev(f.fileno(), [b"hi", b"gh"], big)
        got = bytearray(4)
        assert os.preadv(f.fileno(), [got], big) == 4 and got == b"high"
        with mmap.mmap(f.fileno(), 4, offset=big, prot=mmap.PROT_READ) as m:
            assert m[:4] == b"high", m[:4]

@case
def relative_paths():
    "7987d608: truncate, rename and *at calls start at the working directory"
    with tempfile.TemporaryDirectory() as d:
        os.chdir(d)
        open("f", "w").write("12345")
        os.truncate("f", 2)
        os.mkdir("sub")
        dfd = os.open("sub", os.O_RDONLY)
        os.rename("f", "g", dst_dir_fd=dfd)
        got = open("sub/g").read(), os.listdir("sub"), os.path.samefile(".", d)
        assert got == ("12", ["g"], True), got
        os.chdir("/")

@case
def names_not_ascii():
    "305ba5e9: UTF-8 names, through readdir, tar and back"
    names = {"日本語.txt", "ümlaut é", "emoji 😀", "a'b\"c $x"}
    with tempfile.TemporaryDirectory() as d:
        os.mkdir(d + "/in")
        os.mkdir(d + "/out")
        for n in names:
            open(f"{d}/in/{n}", "w").write(n)
        assert set(os.listdir(d + "/in")) == names
        assert sh(f"tar cf - -C {d}/in . | tar xf - -C {d}/out").returncode == 0
        assert set(os.listdir(d + "/out")) == names and all(open(f"{d}/out/{n}").read() == n for n in names)

@case
def delete_while_listing():
    "readdir of 1500 names while they go: each once, and the folder empties"
    with tempfile.TemporaryDirectory() as d:
        for i in range(1500):
            os.close(os.open(f"{d}/{i}", os.O_CREAT | os.O_WRONLY))
        seen = []
        with os.scandir(d) as it:
            for e in it:
                seen.append(e.name)
                os.unlink(e.path)
        assert len(seen) == len(set(seen)) == 1500 and os.listdir(d) == [], len(seen)

@case
def replace_under_readers():
    "atomic replace: a reader sees the old or the new file, never neither"
    with tempfile.TemporaryDirectory() as d:
        open(d + "/f", "w").write("0" * 100)
        pid = os.fork()
        if pid == 0:
            for i in range(300):
                open(d + "/new", "w").write(str(i % 10) * 100)
                os.replace(d + "/new", d + "/f")
            os._exit(0)
        reads = 0
        while os.waitpid(pid, os.WNOHANG)[0] == 0:
            s = open(d + "/f").read()
            assert len(s) == 100 and len(set(s)) == 1, s
            reads += 1
        assert reads

@case
def tar_keeps_links_and_modes():
    "hard links, symlinks, modes and times through tar"
    with tempfile.TemporaryDirectory() as d:
        os.mkdir(d + "/in"); os.mkdir(d + "/out")
        open(d + "/in/f", "w").write("x")
        os.chmod(d + "/in/f", 0o4751)
        os.utime(d + "/in/f", (1e9, 1e9))
        os.link(d + "/in/f", d + "/in/hard")
        os.symlink("f", d + "/in/soft")
        assert sh(f"tar cf - -C {d}/in . | tar xpf - -C {d}/out").returncode == 0
        s = os.stat(d + "/out/f")
        assert stat.S_IMODE(s.st_mode) == 0o4751 and s.st_nlink == 2 and s.st_mtime == 1e9, (oct(s.st_mode), s.st_nlink)
        assert os.readlink(d + "/out/soft") == "f"

# ── memory ──────────────────────────────────────────────────────────
@case
def shared_and_private_maps():
    "20938ddd, d0f21d9e: a child's writes show in a shared map only"
    shared, private = mmap.mmap(-1, 1 << 20), mmap.mmap(-1, 1 << 20, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
    def child():
        for i in range(0, 1 << 20, 4096):
            shared[i] = private[i] = i >> 12 & 255
    assert in_child(child) == 0
    assert all(shared[i] == i >> 12 & 255 and private[i] == 0 for i in range(0, 1 << 20, 4096))

@case
def file_map_grows():
    "20938ddd: mremap of a shared file mapping, and the file sees the writes"
    with tempfile.TemporaryFile() as f:
        f.truncate(4096)
        m = mmap.mmap(f.fileno(), 4096)
        m[0:2] = b"ab"
        m.resize(1 << 20)
        assert m[0:2] == b"ab"
        m[-2:] = b"yz"
        m.flush()
        assert os.pread(f.fileno(), 9, (1 << 20) - 2) == b"yz" and os.pread(f.fileno(), 2, 0) == b"ab"

@case
def dontneed_reads_zero():
    "67fe6661, 747ee2e0: pages given back read as zeros, their neighbours stay"
    m = mmap.mmap(-1, 1 << 20, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
    m[:] = b"\xff" * (1 << 20)
    for off in range(4096, 1 << 20, 12288):
        m.madvise(mmap.MADV_DONTNEED, off, 4096)
    for off in range(0, 1 << 20, 4096):
        want = 0 if off % 12288 == 4096 else 255
        assert m[off] == m[off + 4095] == want, off

@case
def huge_reservation():
    "ca7a4c00: 64 GB reserved, a few pages used, as V8 and Go do"
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype = ctypes.c_void_p
    libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
    libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
    libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    size = 64 << 30
    p = libc.mmap(None, size, 0, 0x4022, -1, 0)  # NORESERVE | ANONYMOUS | PRIVATE
    assert p != ctypes.c_void_p(-1).value, os.strerror(ctypes.get_errno())
    for off in (0, size // 2, size - 65536):
        assert libc.mprotect(p + off, 65536, 3) == 0
        ctypes.memset(p + off, 7, 65536)
        assert ctypes.string_at(p + off + 65535, 1) == b"\x07"
    assert libc.munmap(p, size) == 0

@case
def rewritten_code():
    "96a18fff, IC IVAU: code written over code that ran, 2000 times"
    m = mmap.mmap(-1, 4096, prot=7)
    addr = ctypes.addressof(ctypes.c_char.from_buffer(m))
    f = ctypes.CFUNCTYPE(ctypes.c_int)(addr)
    if platform.machine() == "aarch64":
        flush = ctypes.CDLL("libgcc_s.so.1")["__clear_cache"]
        flush.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        flush.restype = None
        code = lambda i: struct.pack("<II", 0x52800000 | i << 5, 0xd65f03c0)  # mov w0, #i; ret
    else:
        flush = lambda a, b: None
        code = lambda i: b"\xb8" + struct.pack("<I", i) + b"\xc3"             # mov eax, i; ret
    for i in range(2000):
        m[:8] = code(i).ljust(8, b"\0")
        flush(addr, addr + 8)
        assert f() == i, i

# ── /proc ───────────────────────────────────────────────────────────
@case
def pidfd_of_an_ended_child():
    "asyncio: a child that is over before pidfd_open() is not ESRCH"
    pid = os.fork()
    if pid == 0:
        os._exit(7)
    os.waitid(os.P_PID, pid, os.WEXITED | os.WNOWAIT)
    fd = os.pidfd_open(pid)
    assert select.select([fd], [], [], 5)[0] == [fd], "not readable"
    assert os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) == 7
    fails_with(errno.ESRCH, os.pidfd_open, pid)
    os.close(fd)

@case
def ps_while_processes_start():
    "a3e891ea: reading /proc/<pid> of programs in the middle of an exec"
    stop = time.monotonic() + 2.5
    pid = os.fork()
    if pid == 0:
        while time.monotonic() < stop:
            subprocess.run(["/bin/true"])
        os._exit(0)
    odd = set()
    while time.monotonic() < stop:
        for p in filter(str.isdigit, os.listdir("/proc")):
            for name in ("stat", "status", "cmdline", "environ"):
                try:
                    open(f"/proc/{p}/{name}", "rb").read()
                except OSError as e:
                    if e.errno not in (errno.ENOENT, errno.ESRCH):
                        odd.add((name, errno.errorcode[e.errno]))
    os.waitpid(pid, 0)
    assert not odd, odd

@case
def proc_lists_processes():
    "08e05d3d: a thread has no entry of its own in /proc, but is in task/"
    hold, tid = threading.Event(), []
    t = threading.Thread(target=lambda: (tid.append(threading.get_native_id()), hold.wait()))
    t.start()
    while not tid:
        time.sleep(0.01)
    pids, tasks = os.listdir("/proc"), os.listdir("/proc/self/task")
    hold.set()
    t.join()
    assert str(os.getpid()) in pids and str(tid[0]) not in pids and str(tid[0]) in tasks, (os.getpid(), tid, pids, tasks)

@case
def proc_self_files():
    "fc63f5e9, ae0e49e8, ff293c99: stat, fdinfo, maps and exe hold together"
    fields = open("/proc/self/stat").read().rsplit(")", 1)[1].split()
    assert len(fields) == 50 and int(fields[1]) == os.getppid(), len(fields)
    started = int(fields[19]) / os.sysconf("SC_CLK_TCK")
    up = float(open("/proc/uptime").read().split()[0])
    assert -1 < up - started < 600, (up, started)
    end = 0
    for line in open("/proc/self/maps"):
        a, b = (int(x, 16) for x in line.split()[0].split("-"))
        assert end <= a < b, line
        end = b
    with tempfile.TemporaryFile() as f:
        f.write(b"12345"); f.flush()
        assert re.search(r"pos:\s+5\b", open(f"/proc/self/fdinfo/{f.fileno()}").read())
    assert os.path.samefile("/proc/self/exe", sys.executable)

@case
def uptime_runs_at_one_second():
    "80ab482e, e7f0644c: /proc/uptime advances like the clock"
    read = lambda: float(open("/proc/uptime").read().split()[0])
    a, t = read(), time.monotonic()
    time.sleep(1.5)
    d, took = read() - a, time.monotonic() - t
    assert abs(d - took) < 0.7, (d, took)

# ── terminals ───────────────────────────────────────────────────────
@case
def pty_line_and_interrupt():
    "e3e389b3: ttyname, echo, the window size and ^C on a pseudo-terminal"
    pid, fd = pty.fork()
    if pid == 0:
        os.execv("/bin/sh", ["sh", "-c", "tty; stty size; read x; echo got-$x; exec sleep 30"])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 33, 101, 0, 0))
    out = b""
    def until(word):
        nonlocal out
        end = time.monotonic() + 15
        while word not in out:
            assert select.select([fd], [], [], max(0, end - time.monotonic()))[0], out
            out += os.read(fd, 999)
    until(b"/dev/pts/")
    os.write(fd, b"hello\r")
    until(b"got-hello")
    time.sleep(0.3)
    os.write(fd, b"\x03")
    assert os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) in (-signal.SIGINT, 130), out
    os.close(fd)

@case
def pty_big_output():
    "a full pty: 1 MB from a child arrives whole, then the end (EIO)"
    pid, fd = pty.fork()
    if pid == 0:
        tty.setraw(1)
        os.execv("/bin/sh", ["sh", "-c", "head -c 1000000 /dev/zero | tr '\\0' x"])
    n = 0
    while True:
        try:
            d = os.read(fd, 65536)
        except OSError as e:
            assert e.errno == errno.EIO
            break
        if not d:
            break
        n += d.count(b"x")
    assert os.waitpid(pid, 0)[1] == 0 and n == 1000000, n


@case
def recv_short_read_keeps_tail():
    """A receive that returns fewer bytes than asked for must not touch the rest
    of the caller's buffer. iSH copied the whole requested length back from its
    bounce buffer, so a 5-byte read into a 64 KB buffer (what Node, Go and any
    HTTP server do) overwrote 65531 bytes of it with uninitialized memory, and
    paid for a 64 KB copy on every read."""
    import socket
    a = socket.socket(); a.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    a.bind(("127.0.0.1", 0)); a.listen(1)
    cl = socket.socket(); cl.connect(a.getsockname()); sv, _ = a.accept()
    try:
        size = 65536
        buf = bytearray(b"\xAB" * size)
        sv.sendall(b"hello")
        got = cl.recv_into(buf, size)
        assert got == 5, got
        assert bytes(buf[:5]) == b"hello", bytes(buf[:5])
        assert buf[5:].count(0xAB) == size - 5, size - 5 - buf[5:].count(0xAB)
        # the same for recvfrom on a datagram socket
        u1 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u1.bind(("127.0.0.1", 0))
        u2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ubuf = bytearray(b"\xCD" * size)
        u2.sendto(b"xy", u1.getsockname())
        n, _ = u1.recvfrom_into(ubuf, size)
        assert n == 2, n
        assert ubuf[2:].count(0xCD) == size - 2, size - 2 - ubuf[2:].count(0xCD)
        u1.close(); u2.close()
    finally:
        cl.close(); sv.close(); a.close()


def main():
    names = sys.argv[1:]
    if names == ["--list"]:
        print("\n".join(CASES))
        return 0
    bad = 0
    for name in names or [n for n in CASES if n != "idle_longer_than_a_minute"]:
        t = time.monotonic()
        # each on its own: signal handlers, threads and a crash stay in there
        sys.stdout.flush()
        pid = os.fork()
        if pid == 0:
            status = 0
            try:
                CASES[name]()
            except BaseException as e:
                import traceback
                traceback.print_exc()
                status = 1
            sys.stderr.flush()
            os._exit(status)
        status = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
        bad += status != 0
        print(f"{'PASS' if status == 0 else 'FAIL'} {name} {time.monotonic() - t:.2f}s" + (f" (exit {status})" if status not in (0, 1) else ""), flush=True)
    return bad != 0

if __name__ == "__main__":
    sys.exit(main())
