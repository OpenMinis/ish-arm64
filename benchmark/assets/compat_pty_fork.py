# compat "pty.fork + tty": the child gets a pts as its controlling terminal,
# and the parent's read of the master ends (EIO on Linux) once it exits.
import os
import pty

pid, fd = pty.fork()
if pid == 0:
    os.execlp("sh", "sh", "-c", "tty")
out = b""
while True:
    try:
        data = os.read(fd, 1024)
    except OSError:
        break
    if not data:
        break
    out += data
os.waitpid(pid, 0)
assert b"/dev/pts/" in out, out
