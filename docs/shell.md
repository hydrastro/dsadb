# The shell

`dsadb`'s interactive shell: psql's ways on an embedded database, or on any
server that speaks PostgreSQL's protocol.

**On this page:** [Starting it](#starting-it) · [Typing](#typing) · [What it prints](#what-it-prints) · [Meta-commands](#meta-commands) · [Variables and scripts](#variables-and-scripts) · [Where it differs from psql](#where-it-differs-from-psql)

## Starting it

On a terminal, `dsadb` with nothing else to do opens the shell. It needs no
readline and no libpq; the line editor and the protocol client are part of
the program.

```sh
dsadb                       # a database in memory, gone when you quit
dsadb shop                  # the durable database in the directory shop (as --database shop)
dsadb --load shop.snap      # a snapshot, loaded; --paged reads it in place instead
```

The other database options (`--memory-limit`, `--buffer-pool`, `--set`,
`--timeout-ms`, `--save`, ...) apply as they do without the shell. As a
server's does, the shell's database may use up to half the machine's
memory unless `--memory-limit` says otherwise. The prompt carries the
database's name: `shop=#`.

The embedded shell accepts the same [paged storage](paged-writer.md)
options with a directory argument or `--database DIR`. For example, on
a fresh directory, create an indexed base, update it and read it back.

```sh
dsadb shop --vacuum-indexed -X -v ON_ERROR_STOP=1 \
  -c "CREATE TABLE stock(id INT PRIMARY KEY, qty INT)" \
  -c "INSERT INTO stock VALUES (7,10)"
dsadb shop --paged-write -X -c "UPDATE stock SET qty=qty-1 WHERE id=7"
dsadb shop --paged -XAt -c "SELECT qty FROM stock WHERE id=7"
```

The last command prints `9`. A nonzero shell exit skips the final vacuum
and snapshot export. Use `-v ON_ERROR_STOP=1` to stop a script on the first
SQL error. An offline `--rebuild-live-index` or `--compact-paged` runs on
its own, without shell commands. These storage options apply only to local
databases.

To work with a server instead, name it as psql would: a URL, `key=value`
pairs, or `-h`, `-p`, `-U` and `-d`. It can be `dsadb --serve` or PostgreSQL
itself.

```sh
dsadb -h localhost -p 5433 -U alice -d shop
dsadb postgresql://alice@db.example.com/shop?sslmode=verify-full
dsadb "host=/tmp port=5433 dbname=shop"
```

Unset parts come from `PGHOST`, `PGPORT`, `PGUSER`, `PGDATABASE`,
`PGPASSWORD`, `PGSSLMODE` and `PGAPPNAME`. Without a host, the shell looks
for a Unix socket in `/tmp` (where `dsadb --serve` puts it), then in
`/run/postgresql`, and otherwise uses TCP to localhost. Passwords are taken
from `PGPASSWORD`, `~/.pgpass` (`PGPASSFILE`; ignored unless only you can
read it), or asked for when the server wants one (`-W` asks first, `-w`
never). The shell logs in with SCRAM-SHA-256, md5 or a plain password. It
asks for TLS where it can (`sslmode=prefer`); `require`, `verify-ca` and
`verify-full` insist, the last two with `sslrootcert` (default
`~/.postgresql/root.crt`).

Scripts go through the shell too, with psql's options:

| Option | What it does |
| --- | --- |
| `-c COMMAND` | Runs SQL or a meta-command, then quits; repeatable |
| `-f FILE` | Runs the commands in FILE (`-` for standard input), then quits; repeatable |
| `-v NAME=VALUE` | Sets a variable before anything runs |
| `-A`, `-t`, `-x`, `--csv` | Unaligned, rows only, expanded, CSV output |
| `-F SEP`, `-P NAME=VALUE` | The field separator; any `\pset` option |
| `-1` | `-c` and `-f` in one transaction |
| `-q`, `-X` | Quiet; no `~/.dsadbrc` |
| `--shell` | The shell for whatever comes on standard input |

Any of them selects the shell. A script piped to `dsadb` with none of them
runs as it always did, with tab-separated output (`dsadb -e` too); that is
what tools and tests read.

```sh
dsadb shop -At -c "SELECT count(*) FROM orders"      # 1042
dsadb shop --csv -c "SELECT * FROM customers" > customers.csv
dsadb shop -v ON_ERROR_STOP=1 -1 -f migration.sql
```

The exit status is 0, or 1 when a `-c` failed, 2 when the connection
failed, and 3 when `ON_ERROR_STOP` stopped a script.

## Typing

A statement runs when it ends with a semicolon, however many lines it
takes. While it goes on, the prompt says what is open:

| Prompt | Means |
| --- | --- |
| `shop=#` | A new statement (`=>` for a user who is not a superuser) |
| `shop-#` | The statement goes on |
| `shop'#`, `shop"#` | Inside a quoted string or identifier |
| `shop(#` | Inside parentheses |
| `shop*#` | Inside a `/* comment */` |
| `shop$#` | Inside a `$$ dollar-quoted $$` body |
| `shop=*#` | In a transaction (`!` when it failed, over a connection) |

The line editor knows the usual keys:

| Keys | What they do |
| --- | --- |
| ← →, Ctrl-B, Ctrl-F | A character back, forward |
| Alt-B, Alt-F, Ctrl-← Ctrl-→ | A word back, forward |
| Home, End, Ctrl-A, Ctrl-E | The line's start, end |
| Backspace, Delete, Ctrl-D | Delete a character (Ctrl-D on an empty line quits) |
| Ctrl-W, Alt-D, Ctrl-U, Ctrl-K | Delete the word before, the word after, to the start, to the end |
| Ctrl-Y | Put back what was deleted last |
| Ctrl-T | Swap the two characters before the cursor |
| ↑ ↓, Ctrl-P, Ctrl-N | Earlier and later statements |
| Ctrl-R | Search the history backwards as you type; Ctrl-R again for older matches |
| Tab | Complete a keyword, a table, a column, a meta-command or a file name |
| Ctrl-L | Clear the screen |
| Ctrl-C | Drop what is typed; while a statement runs, cancel it |

History is kept in `~/.dsadb_history` (`DSADB_HISTORY`), readable only by
you, at most `HISTSIZE` entries (1000). A statement typed over several lines
comes back whole. Text pasted in a terminal that brackets pastes (most do)
is inserted as it is, newlines included, and runs on Enter.

On a color terminal, keywords, strings, numbers, comments and
meta-commands are colored as you type; `NO_COLOR` turns colors off.

## What it prints

Results print as psql prints them, byte for byte: the test suite runs the
same scripts through psql and through the shell and compares the output.

```text
shop=# SELECT id, name, city FROM customers ORDER BY id;
 id | name  |  city
----+-------+--------
  1 | Ada   | London
  2 | Grace |
  3 | Alan  | London
(3 rows)
```

Numbers align right. Values that hold newlines continue on the next lines
with `+` marks. Booleans print as `t` and `f`, arrays as `{1,2,3}` and
`bytea` as `\x...`, in PostgreSQL's text formats, which the shell takes
from the same code the server sends them with. Commands print their tags
(`INSERT 0 3`, `UPDATE 1`, `CREATE TABLE`).

`\x` turns expanded output on and off: a record per row, a line per
column. `\x auto` expands only results wider than the terminal. `\a`
switches to unaligned output, `\t` to rows only, and `\pset` sets the rest:
`border` (0, 1, 2), `format` (`aligned`, `unaligned`, `csv`), `null`,
`fieldsep`, `csv_fieldsep`, `footer`, `title` and `pager`.

Output taller or wider than the terminal goes through a pager:
`PSQL_PAGER`, `PAGER`, or `less`. Unless `LESS` is set, less is given
`-SRFX`: wide rows scroll sideways, and short output stays on the screen.
`\pset pager off` turns it off. `\o FILE` (or `\o |command`) sends results
elsewhere until `\o` alone. `\g FILE` does it for one statement. `\timing`
prints how long each statement took.

Errors carry their SQLSTATE, and a caret under the spot they name:

```text
shop=# SELECT name FROM customers WHERE nme = 'Ada';
ERROR:  42703: unknown column
LINE 1: SELECT name FROM customers WHERE nme = 'Ada';
                                         ^
```

`\set VERBOSITY default` leaves the SQLSTATE out, as psql does. `terse`
leaves out the caret too. `\errverbose` shows the last error again.

## Meta-commands

A backslash outside quotes starts a meta-command, which takes the rest of
the line. `\?` lists them; `\h` gives SQL statements' syntax (`\h select`).

| Command | What it does |
| --- | --- |
| `\q`, `quit`, `exit` | Quit |
| `\g [FILE]`, `\gx` | Run the query buffer (or the last statement), to a file; `\gx` expanded |
| `\gset [PREFIX]` | Run it and keep its single row's columns as variables |
| `\p`, `\r`, `\e [FILE]`, `\w FILE` | Show, clear, edit in `$EDITOR`, write the query buffer |
| `\watch [[i=]SEC] [c=N]` | Run the statement every SEC seconds (2), N times or until Ctrl-C |
| `\i FILE`, `\ir FILE` | Run a script (`\ir`: relative to the script running) |
| `\o [FILE]` | Results to a file or a pipe, or back |
| `\copy ...` | `COPY` with its data in a file here: `\copy t FROM 'data.csv' CSV`, `\copy (SELECT ...) TO 'out.csv' CSV` |
| `\echo`, `\qecho`, `\warn` | Write text to the terminal, to `\o`'s output, to standard error |
| `\d [NAME]` | List tables, views, sequences; or describe what NAME matches (columns, indexes, constraints, references, triggers) |
| `\dt`, `\dv`, `\dm`, `\di`, `\ds`, `\dE` | Tables, views, materialized views, indexes, sequences, foreign tables |
| `\df`, `\dn`, `\du`, `\l` | Functions, schemas, roles, databases |
| `\sv VIEW` | A view's definition |
| `\x`, `\a`, `\t`, `\C`, `\f`, `\pset` | Printing options |
| `\timing`, `\errverbose`, `\encoding` | Timing; the last error in full; the encoding (UTF8) |
| `\set`, `\unset`, `\prompt`, `\setenv` | Variables; environment variables |
| `\c [DB [USER [HOST [PORT]]]]`, `\conninfo` | Connect again (over a connection); where statements go |
| `\password [USER]` | Change a password; the SCRAM verifier is made here, so the password never travels |
| `\cd [DIR]`, `\! [COMMAND]`, `\s [FILE]` | Change directory; run a command or a shell; show the history |

`\d` and its kin take psql's patterns: `*` and `?` as wildcards,
`schema.name`, double quotes for exact case. With `+` they show what psql
shows with it (sizes, storage, access methods, descriptions); with `S`,
system objects too. Their output is psql 16's, and the same queries work on
an embedded database and over a connection.

## Variables and scripts

`\set name value` sets a variable. In SQL, `:name` is its value as it is,
`:'name'` the value as a string literal, and `:"name"` as an identifier;
`::` casts are left alone, and so are names that are not set.

```text
shop=# \set city 'London'
shop=# SELECT count(*) AS n FROM customers WHERE city = :'city' \gset
shop=# \echo :n customers in :city
2 customers in London
```

Some variables steer the shell:

| Variable | What it does |
| --- | --- |
| `ON_ERROR_STOP` | A script stops at its first error (status 3) |
| `QUIET` | No messages such as `Expanded display is on.` (`-q`) |
| `ECHO` | `all`: each line read; `queries`: each statement sent |
| `VERBOSITY` | `terse`, `default` (psql's), `verbose`; unset shows SQLSTATEs |
| `PROMPT1`, `PROMPT2` | The prompts, with psql's escapes: `%/` database, `%n` user, `%M` host, `%>` port, `%R` state, `%x` transaction, `%#` `#` or `>`, `%:name:` a variable, `%[`...`%]` around escape sequences |
| `HISTSIZE` | How many statements the history keeps |

After each statement the shell sets `ERROR` (`true` or `false`) and
`SQLSTATE`, and `LAST_ERROR_SQLSTATE` after a failure.

`~/.dsadbrc` (`DSADBRC`), when it exists, runs before anything else unless
`-X` is given: a place for `\set` and `\pset` lines. In scripts, errors name
the file and line (`dsadb:load.sql:12: ERROR: ...`). `COPY ... FROM STDIN`
reads the lines after it up to `\.`, as pg_dump writes them. MySQL's
`DELIMITER` works as it does in mysql's client. Dumps from `dsadb --dump`,
`pg_dump` and `mysqldump` load with `-f`.

## Where it differs from psql

The positional argument names a database directory, as `sqlite3` and
`duckdb` take a file; a server's database is named with `-d` or in a URL.
Errors show their SQLSTATE unless `VERBOSITY` says otherwise. psql's `\if`
conditionals, large objects (`\lo_*`), `\sf` and `\ef`, and HTML output are
not there yet; `\connect` is for connections (an embedded shell has one
database).
