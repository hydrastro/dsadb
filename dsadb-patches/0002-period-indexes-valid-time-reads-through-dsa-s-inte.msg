Period indexes: valid-time reads through dsa's interval tree

"Which rows are valid at t" was a scan, or worse a range on the start
column that holds half the rows. An index whose first two columns are a
period's start and end (or any two DATE, TIMESTAMP, TIME, INTEGER or
BIGINT columns) now gets dsa's interval tree over each row's [start,
end], built on the first read that wants it. CONTAINS a point or a
period, EQUALS, OVERLAPS either way round with literals or parameters,
and start < high AND end > low with any of <, <=, >, >= and BETWEEN read
the rows it offers. EXPLAIN shows PERIOD SEARCH USING INDEX name OR
SCAN.

The tree holds closed intervals of each row's two values, a superset of
what half-open periods match, and the WHERE checks every row it offers,
so NULLs and ends before starts keep their answers. Over half the rows,
a value of another type, or more than candidate_budget rows, and the
table is read instead. Writes only note the slots they change, without
allocating, and those slots are always offered; past period_delta_limit
of them (default 256, DSADB_DEFAULT_PERIOD_DELTA_LIMIT), or when they
alone would be half the offer, the next read builds the tree again.
search_stats reports period_candidates, period_builds, period_delta and
period_used.

Over 100,000 prices, valid at a date went from 5 ms to 0.4-0.7 ms and vf
<= ? AND ? < vt from 10 ms to 0.4 ms. tests/period_index.py compares
every form with an unindexed copy, with writes, FOR PORTION OF and
rolled-back transactions between reads, at delta limits 0, 3 and 256;
tests/snapshot_pushdown.py reads periods under another session's writes.
