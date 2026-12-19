# compat "AF_UNIX path socket": bind/listen/connect on a filesystem path.
import os
import socket

path = "/tmp/_compat_unix.sock"
if os.path.exists(path):
    os.unlink(path)
server = socket.socket(socket.AF_UNIX)
server.bind(path)
server.listen(1)
client = socket.socket(socket.AF_UNIX)
client.connect(path)
conn, _ = server.accept()
client.sendall(b"hi")
assert conn.recv(2) == b"hi"
os.unlink(path)
