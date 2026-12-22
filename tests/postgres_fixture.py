"""Isolated test clusters. DSADB_TEST_TCP=1 is for hosts without Unix sockets."""
import os
from pathlib import Path
import secrets
import subprocess

TCP = os.environ.get("DSADB_TEST_TCP") == "1"


def endpoint(directory):
    if TCP:
        return ["--host", "127.0.0.1", "--no-socket"]
    return ["--socket-dir", directory]


def cluster(initdb, root, port, settings=""):
    data = Path(root) / "pg"
    args = [initdb, "-D", str(data), "-U", "postgres", "--no-sync"]
    dsn = f"port={port} user=postgres dbname=postgres"
    if TCP:
        password = secrets.token_hex(18)
        # Keep the new cluster private even on shared build hosts.
        pwfile = Path(root) / "pg-password"
        pwfile.write_text(password + "\n")
        args += ["-A", "scram-sha-256", "--pwfile=" + str(pwfile)]
        host, sockets = "127.0.0.1", ""
        dsn += f" host={host} password={password}"
    else:
        host, sockets = "", root.replace("'", "''")
        args += ["-A", "trust"]
        dsn += f" host={root}"
    try:
        subprocess.run(args, check=True, capture_output=True)
    finally:
        if TCP:
            pwfile.unlink()
    with (data / "postgresql.conf").open("a") as f:
        f.write(f"port = {port}\nunix_socket_directories = '{sockets}'\nlisten_addresses = '{host}'\n")
        f.write(settings)
    return dsn
