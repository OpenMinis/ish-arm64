# compat "py threads + futex": 8 threads contend for one lock.
import threading

count = 0
lock = threading.Lock()


def work():
    global count
    for _ in range(20000):
        with lock:
            count += 1


threads = [threading.Thread(target=work) for _ in range(8)]
for t in threads:
    t.start()
for t in threads:
    t.join()
assert count == 160000, count
