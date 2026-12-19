#!/usr/bin/env python3
"""BM25 (TS_RANK_BM25) and reciprocal rank fusion (RRF), against a model.

Random documents of a small vocabulary are indexed both ways a text index
can hold them (an expression index on to_tsvector('simple', body) and a
TSVECTOR column), changed by inserts, updates and deletes, and ranked
by random queries (AND, OR, NOT, repeated lexemes, k1 and b given or
not). Every score must equal Okapi BM25 computed in Python from the
rows: term frequencies and lengths of the row, documents, average
length and document frequencies of the table. Ranked lists then meet in
RRF, with the ranks a window gives and ties broken by the key, as a
hybrid query would order them. A document that is no indexed column or
expression, and bad parameters, are refused.

Usage: bm25.py DSADB_MODULE.so [SEED] [ROUNDS]
"""
import importlib.util
import math
import random
import sys

CHECKS = [0]
WORDS = ["fox", "dog", "cat", "bird", "quick", "lazy", "brown", "red", "jumps", "runs", "sleeps", "and"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def bm25(docs, doc, terms, k1=1.2, b=0.75):
    n = len(docs)
    if not n:
        return 0.0
    average = sum(len(d) for d in docs.values()) / n
    score = 0.0
    for t in terms:
        tf = doc.count(t)
        if not tf:
            continue
        df = sum(1 for d in docs.values() if t in d)
        idf = math.log(1 + (n - df + 0.5) / (df + 0.5))
        score += idf * tf * (k1 + 1) / (tf + k1 * (1 - b + b * len(doc) / average))
    return score


def random_query(rng):
    """A tsquery's text, and the lexemes BM25 counts (not those under NOT)."""
    picks = [rng.choice(WORDS) for _ in range(rng.randint(1, 4))]
    parts = []
    counted = []
    for w in picks:
        if rng.random() < 0.15:
            parts.append("!" + w)
        else:
            parts.append(w)
            if w not in counted:
                counted.append(w)
    text = parts[0]
    for p in parts[1:]:
        text += rng.choice([" & ", " | "]) + p
    return text, counted


def close(a, b):
    return abs(a - b) <= 1e-9 * max(1.0, abs(b))


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 5
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    rng = random.Random(seed)
    db = dsadb.connect()
    db.execute("CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT, tsv TSVECTOR)")
    db.execute("CREATE INDEX notes_text ON notes USING GIN (to_tsvector('simple', body))")
    db.execute("CREATE INDEX notes_tsv ON notes USING GIN (tsv)")
    docs = {}
    next_id = 0
    for r in range(rounds):
        # Changes: inserts, updates and deletes.
        for _ in range(rng.randint(1, 12)):
            what = rng.random()
            if what < 0.6 or not docs:
                words = [rng.choice(WORDS) for _ in range(rng.randint(1, 9))]
                body = " ".join(words)
                db.execute("INSERT INTO notes VALUES (?, ?, to_tsvector('simple', ?))", (next_id, body, body))
                docs[next_id] = words
                next_id += 1
            elif what < 0.8:
                key = rng.choice(sorted(docs))
                words = [rng.choice(WORDS) for _ in range(rng.randint(1, 9))]
                body = " ".join(words)
                db.execute("UPDATE notes SET body = ?, tsv = to_tsvector('simple', ?) WHERE id = ?", (body, body, key))
                docs[key] = words
            else:
                key = rng.choice(sorted(docs))
                db.execute("DELETE FROM notes WHERE id = ?", (key,))
                del docs[key]
        text, counted = random_query(rng)
        params = rng.choice([(), (rng.choice([0.5, 1.2, 2.0]),), (rng.choice([0.9, 1.5]), rng.choice([0, 0.5, 1]))])
        extra = "".join(", %r" % p for p in params)
        for document in ("to_tsvector('simple', body)", "tsv"):
            got = db.execute("SELECT id, ts_rank_bm25(%s, to_tsquery('simple', ?)%s) FROM notes ORDER BY id"
                             % (document, extra), (text,))
            check(len(got) == len(docs), ("every row", len(got), len(docs)))
            for key, score in got:
                want = bm25(docs, docs[key], counted, *params)
                check(close(score, want), ("BM25", r, document, text, params, key, docs[key], score, want))
        # A ranked list, and two fused.
        ranked = db.execute("SELECT id, ROW_NUMBER() OVER (ORDER BY ts_rank_bm25(tsv, to_tsquery('simple', ?)) "
                            "DESC, id) FROM notes WHERE tsv @@ to_tsquery('simple', ?) ORDER BY 2", (text, text))
        model = sorted((k for k in docs if any(w in docs[k] for w in counted) or "!" in text),
                       key=lambda k: (-bm25(docs, docs[k], counted), k))
        matching = [k for k, _ in ranked]
        check([k for k in model if k in matching] == matching, ("ranked by score, ties by key", text, ranked))
        other = db.execute("SELECT id, ROW_NUMBER() OVER (ORDER BY ABS(id - ?), id) FROM notes ORDER BY 2",
                           (next_id // 2,))
        fused = db.execute(
            "SELECT o.id, RRF(60, t.r, o.r) AS score FROM (SELECT id, ROW_NUMBER() OVER (ORDER BY ABS(id - ?), id) "
            "AS r FROM notes) AS o LEFT JOIN (SELECT id, ROW_NUMBER() OVER (ORDER BY ts_rank_bm25(tsv, "
            "to_tsquery('simple', ?)) DESC, id) AS r FROM notes WHERE tsv @@ to_tsquery('simple', ?)) AS t "
            "ON t.id = o.id ORDER BY score DESC, o.id", (next_id // 2, text, text))
        text_rank = dict(ranked)
        want = sorted(((k, 1 / (60 + r) + (1 / (60 + text_rank[k]) if k in text_rank else 0)) for k, r in other),
                      key=lambda x: (-x[1], x[0]))
        check([k for k, _ in fused] == [k for k, _ in want] and all(close(a[1], b[1]) for a, b in zip(fused, want)),
              ("fused", text, fused[:5], want[:5]))
    check(db.execute("SELECT RRF(60, 1, 3), RRF(0, 2), RRF(60, NULL, 2), RRF(60, NULL, NULL), RRF(NULL, 1)") ==
          [(1 / 61 + 1 / 63, 0.5, 1 / 62, None, None)], "RRF's sums and NULLs")
    for sql, fragment in (("SELECT ts_rank_bm25(to_tsvector('english', body), to_tsquery('fox')) FROM notes",
                           "text index"),
                          ("SELECT ts_rank_bm25(tsv, to_tsquery('simple', 'fox'), -1) FROM notes", "k1"),
                          ("SELECT ts_rank_bm25(tsv, to_tsquery('simple', 'fox'), 1.2, 2) FROM notes", "b from 0"),
                          ("SELECT RRF(60, 0)", "from 1"),
                          ("SELECT RRF(-1, 1)", "negative"),
                          ("SELECT RRF('a', 1)", "numbers")):
        try:
            db.execute(sql)
            check(False, ("expected an error", sql))
        except Exception as e:
            check(fragment.lower() in str(e).lower(), ("the error", sql, str(e)))
    print("bm25: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
