# The host's half of run_vsock.sh: vsock_host.py ISH ROOT DIR
import os, socket, stat, subprocess, sys, threading, time
ish, root, dir = sys.argv[1:4]
passed = failed = 0
def check(what, ok):
    global passed, failed
    print(f'{what:<60} {"ok" if ok else "FAIL"}', flush=True)
    if ok: passed += 1
    else: failed += 1
def guest(path, *args):
    p = subprocess.Popen([ish, '-f', root] + (['-v', path] if path else []) + ['/bin/sh', '-c', 'mkdir -p /mnt/v; mount -t real "$0" /mnt/v; exec /mnt/v/vsock_guest "$@"', dir, *args],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p
def ready(p):
    while True:
        line = p.stdout.readline()
        if not line or line.startswith(b'ready'):
            return line
def unix(path):
    s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(path); return s
def line(s):
    got = b''
    while not got.endswith(b'\n'):
        c = s.recv(1)
        if not c: break
        got += c
    return got
def ask(path, what):
    s = unix(path); s.sendall(what)
    try: return s, line(s)
    except ConnectionResetError: return s, b''
def all_of(s):
    got = bytearray()
    while True:
        d = s.recv(65536)
        if not d: return bytes(got)
        got += d

path = dir + '/v'
p = guest(path, 'echo', '1234')
hello = ready(p)
check('the guest listens and knows its number', hello == b'ready 3\n')
check('only who runs it may connect', stat.S_IMODE(os.stat(path).st_mode) == 0o600)
s, ok = ask(path, b'CONNECT 1234\n')
s.sendall(b'hello'); got = s.recv(100)
check('CONNECT 1234', ok.startswith(b'OK ') and got == b'hello')
s2, ok = ask(path, b'CONNECT 1234\nbehind it')
check('what comes right behind the line is for the guest', ok.startswith(b'OK ') and s2.recv(100) == b'behind it')
s.shutdown(socket.SHUT_WR)
check('the end of it', all_of(s) == b'')
check('nobody listens', ask(path, b'CONNECT 1235\n')[1] == b'')
check('other lines', [ask(path, x)[1] for x in (b'connect 1234\n', b'CONNECT\n', b'CONNECT x\n', b'CONNECT 1234 5\n', b'CONNECT -1\n', b'A' * 100, b'CONNECT 9:1234\n')] == [b''] * 7)
slow = [unix(path) for _ in range(20)]     # who asks nothing keeps nobody out
check('with others that say nothing', ask(path, b'CONNECT 1234\n')[1].startswith(b'OK '))
data = os.urandom(4 << 20); s, ok = ask(path, b'CONNECT 1234\n')
t = threading.Thread(target=lambda: (s.sendall(data), s.shutdown(socket.SHUT_WR))); began = time.time(); t.start(); got = all_of(s); t.join()
check(f'4 MB there and back ({4 / (time.time() - began):.0f} MB/s)', got == data)
def one(i, res):
    c, ok = ask(path, b'CONNECT 1234\n'); c.sendall(b'%d' % i); res.append(ok.startswith(b'OK ') and c.recv(10) == b'%d' % i); c.close()
res = []; ts = [threading.Thread(target=one, args=(i, res)) for i in range(16)]; [t.start() for t in ts]; [t.join() for t in ts]
check('16 at once', res == [True] * 16)
q = guest(path, 'echo', '1')
check('another ish does not take the path', q.wait(20) == 1 and b'in use' in q.stdout.read())
p.kill(); p.wait()
check('left by one that was killed', os.path.exists(path))
p = guest(path, 'apart', '1234'); hello = ready(p); cid = hello.split()[1:]
check('taken over by the next', len(cid) == 1 and int(cid[0]) > 3)
check('a namespace: not by the port alone, but by its number', ask(path, b'CONNECT 1234\n')[1] == b'' and ask(path, b'CONNECT %s:1234\n' % cid[0])[1].startswith(b'OK '))
p.kill(); p.wait()
server = socket.socket(socket.AF_UNIX); server.bind(path + '_77'); server.listen(1); server.settimeout(15)
p = guest(path, 'to', '77'); c, _ = server.accept(); heard = all_of(c); c.sendall(b'from the host'); c.close(); out = p.communicate(timeout=20)[0]
check('the guest connects to port 77 of the host', heard == b'from the guest' and out.endswith(b'from the host\n') and p.returncode == 0)
check('nothing is left', not os.path.exists(path))
server.close(); os.unlink(path + '_77')
p = guest(path, 'to', '78'); check('a port where nobody is', b'reset by peer' in p.communicate(timeout=20)[0])
p = guest(None, 'to', '77'); check('without -v', b'reset by peer' in p.communicate(timeout=20)[0])
print(f'{passed} passed, {failed} failed'); sys.exit(failed != 0)
