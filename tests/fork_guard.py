"""A threaded server must reject startup if the queue guards cannot be installed:
I/O threads, engine threads or the log's sync thread (on by default), alone or
together. With none of them it serves."""
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


def run(io, engines, sync):
    with tempfile.TemporaryDirectory() as work:
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        args = [sys.argv[1], "--database", str(Path(work) / "db"), "--serve", "--no-socket",
                "--host", "127.0.0.1", "--port", str(port),
                "--io-threads", str(io), "--engine-threads", str(engines),
                "--sync-thread", "on" if sync else "off"]
        child = subprocess.Popen(args, stderr=subprocess.PIPE, text=True)
        try:
            if io or engines or sync:
                err = child.communicate(timeout=10)[1]
                assert child.returncode != 0 and "pthread_atfork" in err, (args, child.returncode, err)
                assert "serving 127.0.0.1" not in err, err
            else:
                deadline = time.monotonic() + 10
                while True:
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=0.25):
                            break
                    except OSError:
                        if child.poll() is not None or time.monotonic() > deadline:
                            raise AssertionError("single-threaded startup failed")
                        time.sleep(0.05)
        finally:
            if child.poll() is None:
                child.terminate()
                child.communicate(timeout=10)


for io in (0, 1):
    for engines in (0, 1):
        for sync in (False, True):
            run(io, engines, sync)
print("threaded startup refused without the fork guard (7 cases), single thread usable")
