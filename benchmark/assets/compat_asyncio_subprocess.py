# compat "asyncio subprocess": child pipes driven by the event loop (epoll).
import asyncio


async def main():
    p = await asyncio.create_subprocess_exec("sh", "-c", "echo 1; echo 2", stdout=asyncio.subprocess.PIPE)
    out, _ = await p.communicate()
    assert out.split() == [b"1", b"2"] and p.returncode == 0, (out, p.returncode)


asyncio.run(main())
