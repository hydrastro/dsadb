Joined derived tables filled per join key when the rows before are few

FROM orders o JOIN product FOR SYSTEM_TIME AS OF ? AS p ON p.id = o.pid
WHERE o.id = ? read every product version before joining one order. When
no value is fixed but an equality ties a joined view, subquery or
history to a column of an earlier input, and the rows before it are few
(the first input read by its key or a list of keys, and every join
before it probing a key), the derived table is now filled once per value
it meets, with that value pushed into its arms as LATERAL would, instead
of once whole; a repeated value reuses the rows. With many rows before,
it is read whole once, as before. RIGHT and FULL joins are left out, and
only keys of a fixed width are tied. EXPLAIN shows DERIVED ROWS BY JOIN
KEY WHEN THE ROWS BEFORE ARE FEW. The order above went from a read of
20,000 products and their history to a few microseconds.

The Python module now also starts a statement over when the memory
budget runs out while its rows are fetched, outside an explicit
transaction, as it did when the statement was prepared or run: no row
has reached the caller then.

tests/pushdown.py and tests/snapshot_pushdown.py add these joins over
views, unions and histories, inner and left, with repeated and NULL keys
and a key probe before, against the same queries read whole.
