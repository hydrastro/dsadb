#!/usr/bin/env python3
"""Compare exact filtered top-k access paths on the same deterministic workload."""
import argparse
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path
import platform
import random
import statistics
import subprocess
import sys
import time
from xml.sax.saxutils import escape

HERE = Path(__file__).resolve().parent
PROFILES = ('scan', 'range', 'text', 'spatial', 'both', 'control', 'all', 'recheck')
INDEXES = {
    'spatial': "CREATE INDEX locations ON products USING rtree (ST_GeomFromText(site,4326))",
    'range': "CREATE INDEX price ON products (cents)",
    'text': "CREATE INDEX terms ON products USING GIN (to_tsvector('simple', body))",
}
SEARCH = """SELECT id, embedding <-> ? AS dist FROM products
WHERE tenant=1 AND cents<=? AND to_tsvector('simple',body) @@ to_tsquery('simple','bike')
AND ST_Within(ST_GeomFromText(site,4326),ST_MakeEnvelope(10,40,20,50,4326))
ORDER BY dist, id LIMIT ?"""
COLORS = {'scan': '#667e93', 'range': '#bd5d28', 'text': '#00776a', 'both': '#4045be',
          'spatial': '#b94467', 'all': '#11639d', 'control': '#826126', 'recheck': '#5d3579'}


def args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--module', help='path to the dsadb CPython extension')
    p.add_argument('--quick', action='store_true', help='smaller defaults for smoke tests')
    for key in ('rows', 'dimensions', 'queries', 'repeat', 'warmup', 'k'):
        p.add_argument('--'+key, type=int)
    p.add_argument('--profiles', nargs='+', choices=PROFILES, default=list(PROFILES[:-1]))
    p.add_argument('--spatial-recheck-rows', type=int, default=16,
                   help='candidate limit for the recheck profile, 1..64 (default 16)')
    p.add_argument('--write-every', type=int, default=0, help='change a price and text every N timed reads')
    p.add_argument('--write-spatial', action='store_true',
                   help='also move a point on each scheduled write to exercise spatial maintenance')
    p.add_argument('--memory-mib', type=int, default=256,
                   help='engine memory budget in MiB (default 256, 0 uses the engine default)')
    p.add_argument('--seed', type=int, default=2023)
    p.add_argument('--output', type=Path, help='new report directory')
    a = p.parse_args()
    defaults = (1000, 16, 5, 1, 1, 5) if a.quick else (10000, 128, 24, 3, 3, 10)
    for name, default in zip(('rows','dimensions','queries','repeat','warmup','k'), defaults):
        if getattr(a, name) is None:
            setattr(a, name, default)
        if getattr(a, name) < (0 if name == 'warmup' else 1):
            p.error(name+' must be positive (warmup may be zero)')
    if a.memory_mib < 0:
        p.error('memory budget must be nonnegative')
    if a.dimensions > 16000:
        p.error('VECTOR dimensions cannot exceed 16000')
    if a.write_every < 0 or len(set(a.profiles)) != len(a.profiles):
        p.error('supply unique profiles and a nonnegative write interval')
    if not 1 <= a.spatial_recheck_rows <= 64:
        p.error('--spatial-recheck-rows must be 1..64')
    if a.write_spatial and not a.write_every:
        p.error('--write-spatial requires a positive --write-every')
    if a.output is None:
        a.output = Path('bench/results') / time.strftime('hybrid-%Y%m%d-%H%M%S')
    return a


def digest(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(65536), b''):
            h.update(chunk)
    return h.hexdigest()


def manifest(a, module):
    """Nix supplies exact input identities. Outside Nix use local pins and artifact hashes."""
    revision = os.getenv('DSADB_REVISION')
    lock = HERE.parent / 'flake.lock'
    dsa = os.getenv('DSADB_DSA_REVISION')
    if not dsa and lock.is_file():
        dsa = json.loads(lock.read_text())['nodes']['dsa-src']['locked']['rev']
    if not revision and (HERE.parent / '.git').exists():
        try:
            def git(*cmd):
                return subprocess.check_output(['git', '-C', str(HERE.parent), *cmd],
                                               text=True, stderr=subprocess.DEVNULL).strip()
            revision = git('rev-parse', 'HEAD') + ('-dirty' if git('status','--porcelain') else '')
        except (OSError, subprocess.CalledProcessError):
            pass
    return dict(revision=revision, dsa_pin=dsa, module_sha256=digest(module.__file__),
                script_sha256=digest(__file__), lock_sha256=digest(lock) if lock.exists() else None,
                python=platform.python_version(), system=platform.platform(), cpu=platform.machine(),
                cpu_count=os.cpu_count(), compiler=os.getenv('DSADB_COMPILER',os.getenv('CC')),
                cflags=os.getenv('DSADB_BUILD_FLAGS',os.getenv('CFLAGS')),
                options={k:v for k,v in vars(a).items() if k not in ('output','module')},
                mode='embedded Python, cached statements, single client, in memory, exact L2',
                sql=SEARCH, indexes=INDEXES, clock='perf_counter_ns')


def dataset(a):
    # Quantized integer coordinates make all partial sums exact in binary64.
    rng = random.Random(a.seed)
    for i in range(1, a.rows + 1):
        yield (i, rng.choice([1,1,1,2]), rng.randrange(10000),
               rng.choice(['bike','bus','van','car','train']),
               rng.randrange(5,26), rng.randrange(35,56), rng.randbytes(a.dimensions))


def setup(module, a, data, profile):
    # The matrix includes large vectors. Let DSADB use a configurable
    # memory budget instead of assuming that every dataset fits the default.
    db = module.connect(memory_limit=a.memory_mib << 20) if a.memory_mib else module.connect()
    settings = {row[0] for row in db.execute('SHOW ALL')}
    hybrid = None
    if 'hybrid_search' in settings:
        hybrid = profile != 'control'
        db.execute('SET hybrid_search=' + ('on' if hybrid else 'off'))
    elif profile == 'control' and hasattr(db, 'search_stats'):
        raise RuntimeError('control profile requires the hybrid_search switch')
    spatial_recheck = None
    if 'hybrid_spatial_recheck_rows' in settings:
        spatial_recheck = a.spatial_recheck_rows if profile == 'recheck' else 0
        db.execute('SET hybrid_spatial_recheck_rows=%d' % spatial_recheck)
    elif profile == 'recheck':
        raise RuntimeError('recheck profile requires the hybrid_spatial_recheck_rows setting')
    db.execute('CREATE TABLE products (id INTEGER PRIMARY KEY, tenant INTEGER, cents INTEGER, '
               'body TEXT, site TEXT, embedding VECTOR(%d))' % a.dimensions)
    begin = time.perf_counter_ns()
    db.execute('BEGIN')
    try:
        for start in range(0,len(data),512):
            db.executemany('INSERT INTO products VALUES (?,?,?,?,?,?)',
                           [(i,t,c,body,'POINT(%d %d)' % (x,y),list(vec))
                            for i,t,c,body,x,y,vec in data[start:start+512]])
        db.execute('COMMIT')
    except Exception:
        if db.in_transaction:
            db.execute('ROLLBACK')
        raise
    loaded = time.perf_counter_ns()
    for name in INDEXES:
        if profile in (name, 'all', 'control', 'recheck') or (profile == 'both' and name in ('range','text')):
            db.execute(INDEXES[name])
    built = time.perf_counter_ns()
    return db, dict(load_ns=loaded-begin,index_ddl_ns=built-loaded,hybrid_search=hybrid,
                    spatial_recheck_rows=spatial_recheck,
                    setup_memory=getattr(db, 'memory_stats', None))


def queries(a, repeat):
    rng = random.Random(a.seed+1000+repeat)
    for ceiling in (99, 999, 2499, 9999):
        for index in range(-a.warmup, a.queries):
            change = None
            if index >= 0 and a.write_every and (index+1) % a.write_every == 0:
                price, body, i = rng.randrange(10000), rng.choice(['bike','car']), rng.randint(1,a.rows)
                xy = (rng.randrange(5,26), rng.randrange(35,56)) if a.write_spatial else None
                change = (price,body,i,xy)
            yield ceiling, index, list(rng.randbytes(a.dimensions)), change


def oracle(data, changes, ceiling, vec, k):
    scores = []
    for i,t,c,body,x,y,embedding in data:
        if i in changes:
            c,body,xy = changes[i]
            if xy is not None:
                x,y = xy
        if t==1 and c<=ceiling and body=='bike' and 10<x<20 and 40<y<50:
            scores.append((sum((a-b)*(a-b) for a,b in zip(embedding,vec)),i))
    scores.sort()
    return len(scores), [(i,math.sqrt(d)) for d,i in scores[:k]]


def reference(data, a, repeat):
    changes = {}
    out = []
    for ceiling,index,vec,change in queries(a,repeat):
        if change:
            c,body,i,xy = change
            changes[i] = c,body,xy
        out.append(oracle(data, changes, ceiling, vec, a.k))
    return out


def path(stats):
    if not stats or stats.get('redacted'):
        return 'unavailable'
    return '+'.join(name for name in ('range','text','spatial') if stats.get(name+'_used')) or 'scan'


def quantile(samples, fraction):
    return sorted(samples)[math.ceil(len(samples)*fraction)-1]


def run(module, data, a, repeat, profile, expected, raw, summaries):
    db, setup_ns = setup(module, a, data, profile)
    try:
        groups = {}
        explanations = {}
        for (ceiling,index,vec,change), (eligible,want) in zip(queries(a,repeat), expected):
            group = groups.setdefault(ceiling, [])
            params = (vec, ceiling, a.k)
            if not group:
                explanations[ceiling] = db.execute('EXPLAIN '+SEARCH,params)[0][0]
            write_ns = None
            if change:
                start = time.perf_counter_ns()
                price,body,i,xy = change
                if xy is None:
                    db.execute('UPDATE products SET cents=?, body=? WHERE id=?', (price,body,i))
                else:
                    db.execute('UPDATE products SET cents=?, body=?, site=? WHERE id=?',
                               (price,body,'POINT(%d %d)' % xy,i))
                write_ns = time.perf_counter_ns()-start
            start = time.perf_counter_ns()
            got = db.execute(SEARCH,params)
            elapsed = time.perf_counter_ns()-start
            stats = getattr(db,'search_stats',None)
            row = dict(profile=profile, repeat=repeat, price_ceiling=ceiling, sample=index,
                       eligible=eligible, read_ns=elapsed, write_ns=write_ns, stats=stats,
                       engine_memory=getattr(db,'memory_stats',None),
                       effective=path(stats), ids=[r[0] for r in got], correct=got==want)
            if got != want:
                row.update(expected=want, actual=got, parameters=params, plan=explanations[ceiling])
            raw.write(json.dumps(row)+'\n')
            if got != want:
                raise RuntimeError('ordered result mismatch, see last row of samples.jsonl')
            group.append(row)
        for ceiling,group in groups.items():
            samples = [v for v in group if v['sample'] >= 0]
            reads = [v['read_ns']/1000 for v in samples]
            writes = [v['write_ns']/1000 for v in samples if v['write_ns'] is not None]
            plans = sorted(set(v['effective'] for v in samples))
            summary = dict(profile=profile,repeat=repeat,price_ceiling=ceiling,**setup_ns,
                           first_us=group[0]['read_ns']/1000, samples=len(samples),
                           median_us=statistics.median(reads), p95_us=quantile(reads,.95),
                           p99_us=quantile(reads,.99),read_qps=1e6/statistics.mean(reads),
                           verified=len(group), eligible_mean=statistics.mean(v['eligible'] for v in samples),
                           write_median_us=statistics.median(writes) if writes else None,
                           write_samples=len(writes),
                           write_p95_us=quantile(writes,.95) if writes else None,
                           write_p99_us=quantile(writes,.99) if writes else None,
                           spatial_builds=sum(v['stats']['spatial_builds'] for v in group if v['stats']),
                           effective=plans, plan=explanations[ceiling])
            summaries.write(json.dumps(summary)+'\n')
            print('%-6s %3d%%   %10.1f us   %s' %
                  (profile, (ceiling+1)//100, summary['median_us'], ', '.join(plans)))
        db.integrity_check()
    finally:
        db.close()


def plot(folder, a):
    samples = [json.loads(line) for line in (folder/'samples.jsonl').read_text().splitlines()]
    groups = {}
    for sample in samples:
        if sample['sample'] >= 0:
            groups.setdefault((sample['price_ceiling'],sample['profile']),[]).append(sample['read_ns']/1000)
    values = {k:statistics.median(v) for k,v in groups.items()}
    height = 172 + 4*(len(a.profiles)*33+27)
    svg = ['<svg xmlns="http://www.w3.org/2000/svg" width="930" height="%d" viewBox="0 0 930 %d">' % (height,height),
           '<rect width="100%" height="100%" fill="#f7fafb"/>',
           '<g font-family="system-ui,sans-serif" fill="#163340">',
           '<text x="32" y="46" font-size="26" font-weight="700">dsadb   /   Exact hybrid top-k</text>',
           '<text x="32" y="76" font-size="15">Median query time in µs · shorter is better · %d products · %d dimensions · k = %d</text>' % (a.rows,a.dimensions,a.k),
           '<text x="32" y="100" font-size="13">Price ceiling as a share of the price domain · groups show installed indexes</text>']
    y = 125
    for ceiling in (99,999,2499,9999):
        svg.append('<text x="32" y="%d" font-weight="bold">%d%%</text>'%(y+16,(ceiling+1)//100))
        for mode in a.profiles:
            v = values[ceiling,mode]
            w = v/max(values.values())*570
            svg.extend(['<text x="110" y="%d" font-size="14">%s</text>' % (y+16,escape(mode)),
                        '<rect x="193" y="%d" width="%.2f" height="20" rx="3" fill="%s"/>' % (y,w,COLORS[mode]),
                        '<text x="%.2f" y="%d" font-size="14">%.1f µs</text>' % (203+w,y+16,v)])
            y += 33
        y += 27
    svg.append('<text x="32" y="%d" font-size="13">Single client · in memory · %d reads per bar · seed %d · write interval %d (0 means read only) · point moves %s</text></g></svg>' %
               (height-18,a.repeat*a.queries,a.seed,a.write_every,'on' if a.write_spatial else 'off'))
    (folder/'latency.svg').write_text('\n'.join(svg), encoding='utf-8')


def main():
    a = args()
    if a.module:
        spec = importlib.util.spec_from_file_location('dsadb', a.module)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    else:
        import dsadb as module
    a.output.mkdir(parents=True, exist_ok=False)
    report = manifest(a,module)
    report['complete'] = False
    out = a.output/'manifest.json'
    out.write_text(json.dumps(report,indent=2)+'\n')
    print(a.output)
    try:
        data = list(dataset(a))
        with (a.output/'samples.jsonl').open('w') as raw, (a.output/'summary.jsonl').open('w') as summary:
            for repeat in range(1,a.repeat+1):
                expected = reference(data,a,repeat)
                order = a.profiles.copy()
                random.Random(a.seed+repeat).shuffle(order)
                for profile in order:
                    run(module,data,a,repeat,profile,expected,raw,summary)
        plot(a.output,a)
    except Exception as error:
        report['failure'] = dict(type=type(error).__name__, detail=str(error))
        out.write_text(json.dumps(report,indent=2)+'\n')
        raise
    report['complete'] = True
    out.write_text(json.dumps(report,indent=2)+'\n')
    print('All ordered answers agree. Plot saved to', a.output/'latency.svg')


if __name__ == '__main__':
    main()
