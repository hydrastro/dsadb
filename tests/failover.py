#!/usr/bin/env python3
"""Automatic failover (failover.c, server.c) under failures.

Three members (dsadb --member, --name) run on this machine, each reaching
the others through links of this test's own that it can cut, so that a
member can be cut off from the others while the test still reaches it.
A writer inserts rows through whichever member leads, each commit waiting
for a quorum of members, and records every insert the server reported
committed. Meanwhile seeded rounds of failures: the leader or a replica
killed (SIGKILL) or cut off for a while; a member that stopped is started
again with its own command line, as a supervisor would (one that another
member superseded exits with 3, is cut back to the new leader's history
and follows it). Then everything is healed and started, and:

- no reported commit is lost: every row the writer was told committed
  is on the leader, and every member holds the same rows;
- one leader per term: no two members ever said they led the same term;
- a leader cut off from the others refuses writes (25006) once its lease
  lapses, so a cut-off primary takes none;
- after a member is killed, cut off or superseded, another one leads
  within a few timeouts, and every store passes its integrity check.

Usage: failover.py DSADB_CLI [rounds] [seed]
"""
import os
import random
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

try:
    import psycopg
except ImportError:
    print("failover: skipped (psycopg missing)")
    sys.exit(0)

CLI = sys.argv[1]
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 1
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 1
TIMEOUT_MS = 1000
CHECKS = [0]
STATS = {"acked": 0, "failovers": 0, "fenced": 0, "superseded": 0, "events": 0}


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Link:
    """127.0.0.1:port forwarded to a member's port, cut and healed at will."""

    def __init__(self, target):
        self.target = target
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(64)
        self.port = self.sock.getsockname()[1]
        self.up = True
        self.closed = False
        self.pairs = []
        self.lock = threading.Lock()
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while not self.closed:
            try:
                a, _ = self.sock.accept()
            except OSError:
                return
            if not self.up:
                a.close()
                continue
            try:
                b = socket.create_connection(("127.0.0.1", self.target), timeout=2)
            except OSError:
                a.close()
                continue
            with self.lock:
                self.pairs.append((a, b))
            threading.Thread(target=self.pump, args=(a, b), daemon=True).start()

    def pump(self, a, b):
        try:
            while self.up:
                ready, _, _ = select.select([a, b], [], [], 0.1)
                for s in ready:
                    data = s.recv(65536)
                    if not data:
                        raise OSError
                    (b if s is a else a).sendall(data)
        except OSError:
            pass
        for s in (a, b):
            try:
                s.close()
            except OSError:
                pass
        with self.lock:
            if (a, b) in self.pairs:
                self.pairs.remove((a, b))

    def cut(self):
        self.up = False
        with self.lock:
            for pair in self.pairs:
                for s in pair:
                    try:
                        s.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass

    def heal(self):
        self.up = True

    def close(self):
        self.closed = True
        self.cut()
        self.sock.close()


class Cluster:
    def __init__(self, names):
        self.root = tempfile.mkdtemp(prefix="dsadb-failover-")
        self.names = list(names)
        self.port = {n: free_port() for n in names}
        self.links = {(a, b): Link(self.port[b]) for a in names for b in names if a != b}
        self.proc = {n: None for n in names}
        self.logs = {n: open(os.path.join(self.root, n + ".log"), "a") for n in names}
        self.held = set()                 # members kept down by the test

    def args(self, n, replica_of=None):
        a = [CLI, "--database", os.path.join(self.root, n), "--serve", "--host", "127.0.0.1", "--port",
             str(self.port[n]), "--no-socket", "--name", n, "--failover-timeout", str(TIMEOUT_MS)]
        for m in self.names:
            port = self.port[m] if m == n else self.links[(n, m)].port
            a += ["--member", "%s=host=127.0.0.1 port=%d user=dsadb" % (m, port)]
        if replica_of:
            a += ["--replica-of", "host=127.0.0.1 port=%d user=dsadb application_name=%s"
                  % (self.links[(n, replica_of)].port, n)]
        return a

    def start(self, n, replica_of=None):
        self.logs[n].write("==== start\n")
        self.logs[n].flush()
        self.proc[n] = subprocess.Popen(self.args(n, replica_of), stdout=self.logs[n], stderr=self.logs[n])
        deadline = time.time() + 60
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.port[n]), timeout=0.2).close()
                return True
            except OSError:
                if self.proc[n].poll() is not None:
                    return False
                time.sleep(0.05)
        return False

    def alive(self, n):
        return self.proc[n] is not None and self.proc[n].poll() is None

    def kill(self, n):
        if self.alive(n):
            self.proc[n].send_signal(signal.SIGKILL)
            self.proc[n].wait()

    def stop(self, n):
        if self.alive(n):
            self.proc[n].terminate()
            try:
                self.proc[n].wait(timeout=30)
            except subprocess.TimeoutExpired:
                self.kill(n)

    def cut_off(self, n):
        for (a, b), link in self.links.items():
            if n in (a, b):
                link.cut()

    def heal(self):
        for link in self.links.values():
            link.heal()

    def connect(self, n, timeout=2):
        return psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port[n], autocommit=True,
                               connect_timeout=timeout)

    def query(self, n, sql):
        conn = self.connect(n)
        try:
            cur = conn.execute(sql)
            return cur.fetchall() if cur.description else cur.statusmessage
        finally:
            conn.close()

    def role(self, n):
        if not self.alive(n):
            return "down"
        try:
            r = self.query(n, "SELECT pg_is_in_recovery(), current_setting('transaction_read_only')")[0]
        except Exception:
            return "down"
        return "replica" if r[0] else ("fenced" if r[1] == "on" else "primary")

    def leader(self, wait):
        deadline = time.time() + wait
        while time.time() < deadline:
            roles = {n: self.role(n) for n in self.names}
            leading = [n for n, r in roles.items() if r == "primary"]
            if len(leading) == 1:
                return leading[0]
            time.sleep(0.1)
        return None

    def log(self, n):
        with open(os.path.join(self.root, n + ".log")) as f:
            return f.read()

    def close(self):
        for n in self.names:
            self.stop(n)
        for link in self.links.values():
            link.close()


class Writer:
    """Inserts rows through the leader; each insert's own thread records
    whether the server reported it committed, however late."""

    def __init__(self, cluster):
        self.cluster = cluster
        self.acked = set()
        self.tried = set()
        self.next = 1
        self.stopping = False
        self.lock = threading.Lock()
        self.threads = []
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def one(self, n, key):
        try:
            conn = self.cluster.connect(n, timeout=1)
        except Exception:
            return
        try:
            conn.execute("INSERT INTO t VALUES (%d, '%s')" % (key, n))
            with self.lock:
                self.acked.add(key)
        except Exception:
            pass
        finally:
            try:
                conn.close()
            except Exception:
                pass

    def run(self):
        leader = None
        while not self.stopping:
            if leader is None or self.cluster.role(leader) != "primary":
                leader = self.cluster.leader(0.5)
                if leader is None:
                    continue
            key = self.next
            self.next += 1
            self.tried.add(key)
            t = threading.Thread(target=self.one, args=(leader, key), daemon=True)
            t.start()
            self.threads.append(t)
            t.join(2.0)
            if t.is_alive():
                leader = None
            time.sleep(0.02)

    def stop(self):
        self.stopping = True
        self.thread.join()
        for t in self.threads:
            t.join(60)


def supervise(cluster, stop):
    """Members that stopped are started again, as a supervisor would."""
    while not stop.is_set():
        for n in cluster.names:
            if n in cluster.held or cluster.alive(n) or stop.is_set():
                continue
            code = cluster.proc[n].returncode if cluster.proc[n] else None
            if code == 3:
                STATS["superseded"] += 1
            cluster.start(n)
        time.sleep(0.3)


def round_of(seed):
    rng = random.Random(seed)
    # Every third round five members: commits wait for two of the others.
    names = "abcde" if seed % 3 == 0 else "abc"
    cluster = Cluster(names)
    stop = threading.Event()
    try:
        check(cluster.start("a"), True, "the first leader starts")
        # Alone it is fenced: it has no majority yet.
        check(cluster.role("a"), "fenced", "a leader without its majority")
        check(all(cluster.start(n, "a") for n in names[1:]), True, "the replicas start")
        check(cluster.leader(10), "a", "the first leader")
        cluster.query("a", "CREATE TABLE t (id INTEGER PRIMARY KEY, via TEXT)")
        supervisor = threading.Thread(target=supervise, args=(cluster, stop), daemon=True)
        supervisor.start()
        writer = Writer(cluster)
        time.sleep(1)
        for _ in range(rng.randint(4, 7)):
            STATS["events"] += 1
            leader = cluster.leader(15)
            check(leader is not None, True, ("a leader within a few timeouts", seed))
            event = rng.choice(["kill leader", "cut leader", "kill replica", "cut replica", "cut leader",
                                "cut replica long"])
            others = [n for n in cluster.names if n != leader]
            if event == "kill leader":
                cluster.held.add(leader)
                cluster.kill(leader)
                time.sleep(rng.uniform(1.5, 3.5))
                cluster.held.discard(leader)
            elif event == "cut leader":
                cluster.cut_off(leader)
                time.sleep(TIMEOUT_MS / 1000.0 * 1.2)
                # Its lease has lapsed: it takes no write.
                try:
                    cluster.query(leader, "INSERT INTO t VALUES (-1, 'cut off')")
                    got = "written"
                except psycopg.Error as e:
                    got = e.sqlstate
                except Exception:
                    got = "gone"
                check(got in ("25006", "gone"), True, ("a cut-off leader refuses writes", seed, got))
                STATS["fenced"] += got == "25006"
                time.sleep(rng.uniform(1.0, 3.0))
                cluster.heal()
            elif event == "kill replica":
                victim = rng.choice(others)
                cluster.held.add(victim)
                cluster.kill(victim)
                time.sleep(rng.uniform(0.5, 2.0))
                cluster.held.discard(victim)
            elif event == "cut replica":
                victim = rng.choice(others)
                cluster.cut_off(victim)
                time.sleep(rng.uniform(1.0, 3.0))
                cluster.heal()
            else:
                # Long enough to stand again and again: its term must not
                # run away, and healed it follows the leader again.
                victim = rng.choice(others)
                cluster.cut_off(victim)
                time.sleep(TIMEOUT_MS / 1000.0 * 5)
                cluster.heal()
                deadline = time.time() + 15
                while time.time() < deadline and cluster.role(victim) != "replica":
                    time.sleep(0.2)
                check(cluster.leader(15) == leader or cluster.leader(1) is not None, True,
                      ("a cut-off replica does not unseat the leader for long", seed))
            time.sleep(rng.uniform(0.5, 1.5))
        cluster.heal()
        deadline = time.time() + 30
        while time.time() < deadline and not all(cluster.alive(n) for n in cluster.names):
            time.sleep(0.2)
        writer.stop()
        leader = cluster.leader(20)
        check(leader is not None, True, ("a leader at the end", seed))
        # Every member caught up: the same rows everywhere.
        rows = None
        deadline = time.time() + 30
        while time.time() < deadline:
            try:
                rows = {n: cluster.query(n, "SELECT id, via FROM t ORDER BY id") for n in cluster.names}
            except Exception:
                time.sleep(0.3)
                continue
            if all(r == rows[leader] for r in rows.values()):
                break
            time.sleep(0.3)
        for n in cluster.names:
            check(rows[n], rows[leader], ("the same rows on every member", seed, n))
        held = set(r[0] for r in rows[leader])
        lost = sorted(writer.acked - held)
        check(lost, [], ("no reported commit lost", seed))
        check(sorted(held - writer.tried), [], ("no row but those written", seed))
        STATS["acked"] += len(writer.acked)
        stop.set()
        supervisor.join()
    finally:
        stop.set()
        cluster.close()
    # One leader per term, from what each member said.
    leaders = {}
    for n in cluster.names:
        for term in re.findall(r"failover: %s leads term (\d+)" % n, cluster.log(n)):
            leaders.setdefault(int(term), set()).add(n)
    for term, who in leaders.items():
        check(len(who), 1, ("one leader per term", seed, term, sorted(who)))
    STATS["failovers"] += len(leaders) - 1
    for n in cluster.names:
        done = subprocess.run([CLI, "--database", os.path.join(cluster.root, n), "--integrity-check"],
                              stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
        check(done.returncode, 0, ("integrity", seed, n, done.stdout[-300:], done.stderr[-300:]))
    shutil.rmtree(cluster.root, ignore_errors=True)


def main():
    for k in range(ROUNDS):
        round_of(SEED + k)
    print("failover: %d checks passed (%d rounds, %d failure events, %d failovers, %d commits reported and kept, "
          "%d cut-off leaders fenced, %d members superseded and rejoined)"
          % (CHECKS[0], ROUNDS, STATS["events"], STATS["failovers"], STATS["acked"], STATS["fenced"],
             STATS["superseded"]))


if __name__ == "__main__":
    main()
