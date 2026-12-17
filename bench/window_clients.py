"""Loopback hybrid search with concurrent libpq readers and one writer."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import csv
import ctypes as c
from ctypes.util import find_library
import os
import socket
import subprocess
import sys
import threading
import time

# Separate PGconn per worker. No server, schema or credentials are taken from the caller.
pg = c.CDLL(os.environ.get('DSADB_LIBPQ') or find_library('pq') or 'libpq.so.5')
P, T, I = c.c_void_p, c.c_char_p, c.c_int


def bind(name, result, *args):
    fn = getattr(pg, name)
    fn.restype = result
    fn.argtypes = args
    return fn


connect = bind("PQconnectdb", P, T)
finish = bind("PQfinish", None, P)
status = bind("PQstatus", I, P)
error = bind("PQerrorMessage", T, P)
execute = bind("PQexec", P, P, T)
prepare = bind("PQprepare", P, P, T, T, I, P)
run = bind("PQexecPrepared", P, P, T, I, c.POINTER(T), P, P, I)
clear = bind("PQclear", None, P)
result_status = bind("PQresultStatus", I, P)
rows = bind("PQntuples", I, P)
cols = bind("PQnfields", I, P)
value = bind("PQgetvalue", T, P, I, I)


def result(db, res):
    if not res:
        raise RuntimeError(error(db))
    try:
        if result_status(res) not in (1, 2):
            raise RuntimeError(error(db))
        return [tuple(value(res,i,j).decode() for j in range(cols(res))) for i in range(rows(res))]
    finally:
        clear(res)


def q(db, sql):
    return result(db, execute(db, sql.encode()))


@contextmanager
def clients(program, count):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0))
        port = sock.getsockname()[1]
    command = [program,"--serve","--no-socket","--host","127.0.0.1","--port",str(port)]
    proc = subprocess.Popen(command)
    conns = []
    try:
        dsn = (f"host=127.0.0.1 hostaddr=127.0.0.1 port={port} user=dsadb dbname=db sslmode=disable "
               "connect_timeout=3").encode()
        for _ in range(count):
            for attempt in range(120):
                if proc.poll() is not None:
                    raise RuntimeError("Server exited during startup")
                conn = connect(dsn)
                if not status(conn):
                    conns.append(conn)
                    break
                reason = error(conn)
                finish(conn)
                time.sleep(.025)
            else:
                raise RuntimeError(reason)
        yield conns
    finally:
        for db in conns:
            finish(db)
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise
        if proc.returncode:
            raise RuntimeError(f"server exit {proc.returncode}")


QUERY = b"""SELECT id,region,COUNT(*) OVER (PARTITION BY region),
 SUM(price) OVER (PARTITION BY region ORDER BY v <-> '[0,0]',id ROWS UNBOUNDED PRECEDING),
 ROW_NUMBER() OVER (PARTITION BY region ORDER BY v <-> '[0,0]',id) AS pos
 FROM deals WHERE price<=$1 AND ST_DWithin(site,ST_Point($5,$6),$2)
 AND to_tsvector('simple',body) @@ to_tsquery('simple','hot & bike')
 QUALIFY pos BETWEEN $3 AND $4 ORDER BY region,pos,id LIMIT 7 OFFSET 1"""


def setup(writer, readers, n):
    q(writer, """CREATE TABLE deals(id INTEGER PRIMARY KEY,region INTEGER,price INTEGER,
                 body TEXT,site TEXT,v VECTOR(2))""")
    q(writer, f"""INSERT INTO deals SELECT n,n%3,n,
        CASE WHEN n<=65 THEN 'cold car' WHEN n%5=1 THEN 'hot bike' ELSE 'hot car' END,
        CASE WHEN n<=65 THEN 'POINT(50000 1)' ELSE 'POINT(' || CAST(n AS TEXT) || ' 1)' END,
        '[' || CAST(n%17 AS TEXT) || ',0]' FROM generate_series(1,{n}) AS t(n)""")
    for ddl in ("price_ix ON deals(price)", "words ON deals USING gin(to_tsvector('simple',body))",
                "geo ON deals USING rtree(site)"):
        q(writer, "CREATE INDEX " + ddl)
    settings = []
    for i,db in enumerate(readers):
        cap,delta = (16,0,64,1)[i%4],(128,0,64,512)[i%4]
        q(db, f"SET hybrid_search=on, hybrid_probe_limit={cap}, spatial_delta_limit={delta}")
        result(db,prepare(db,b"nearby",QUERY,0,None))
        settings.append((cap,delta))
    return settings


def expected(near, args):
    price,radius,lo,hi = args
    ids = list(range(1,66)) if near else []
    ids.extend(i for i in range(66,int(min(price,radius))+1) if i%5==1)
    out = []
    for g in range(3):
        group = sorted((i for i in ids if i%3==g and i<=price), key=lambda i:(i%17,i))
        subtotal = 0
        for pos,i in enumerate(group,1):
            subtotal += i
            if lo<=pos<=hi:
                out.append(tuple(map(str,(i,g,len(group),subtotal,pos))))
    return out[1:8]


def read(db, args, gate=None):
    params = (T*6)(*(str(x).encode() for x in (*args,0.0,1.0)))
    if gate:
        gate.wait(15)
    start = time.perf_counter_ns()
    got = result(db,run(db,b"nearby",6,params,None,None,0))
    return got,(time.perf_counter_ns()-start)/1000


def write(db, gate, near, rollback):
    site,body = ('POINT(0 1)','hot bike') if near else ('POINT(50000 1)','cold car')
    sql = f"UPDATE deals SET site='{site}',body='{body}' WHERE id<=65"
    if rollback:
        sql = "BEGIN; "+sql+"; ROLLBACK"
    gate.wait(15)
    q(db,sql)


def exercise(conns, n, rounds):
    writer,*readers=conns
    settings = setup(writer,readers,n)
    out = csv.writer(sys.stdout,delimiter='\t',lineterminator='\n')
    out.writerow(('round','reader','probe_limit','delta_limit','price','radius','lo','hi',
                  'rollback','snapshot','read_us','after_us'))
    near = False
    with ThreadPoolExecutor(max_workers=len(conns)) as pool:
        for step in range(rounds):
            rollback = step%4==3
            after = near if rollback else not near
            gate = threading.Barrier(len(conns))
            cases = [(n//2, (4.5,17.125,90.5,600.75,n+0.125)[(step+i)%5], 1+i%3, 5+step%3)
                     for i in range(len(readers))]
            futures = [pool.submit(read,db,args,gate) for db,args in zip(readers,cases)]
            pool.submit(write,writer,gate,not near,rollback).result()
            for i,(db,args,future) in enumerate(zip(readers,cases,futures)):
                got,elapsed = future.result()
                old,new = expected(near,args),expected(after,args)
                if got!=old and got!=new:
                    raise AssertionError(('mixed snapshot',step,i,args,got,old,new))
                visible,check_time = read(db,args)
                if visible!=new:
                    raise AssertionError(('stale read',step,i,args,visible,new))
                cap,delta=settings[i]
                if (q(db,"SHOW hybrid_probe_limit")!=[(str(cap),)] or
                        q(db,"SHOW spatial_delta_limit")!=[(str(delta),)]):
                    raise AssertionError('session setting changed')
                seen = 'unchanged' if old==new else 'before' if got==old else 'after'
                out.writerow((step,i,cap,delta,*args,int(rollback),seen,f'{elapsed:.2f}',f'{check_time:.2f}'))
            near = after
    print(f"Concurrent search: {2*rounds*len(readers)} prepared reads, {rounds} writes "
          f"({rounds//4} rolled back), {len(readers)} readers matched",file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin',default=os.getenv('DSADB_BIN','./build/dsadb'))
    parser.add_argument('--readers',type=int,default=4)
    parser.add_argument('--rounds',type=int,default=12)
    parser.add_argument('--rows',type=int,default=4096)
    args = parser.parse_args()
    if not 1<=args.readers<=16 or args.rounds<1 or args.rows<1024:
        parser.error('use 1 to 16 readers, positive rounds and at least 1024 rows')
    with clients(args.bin, args.readers+1) as conns:
        exercise(conns,args.rows,args.rounds)


if __name__=='__main__':
    main()
