CC ?= cc
AR ?= ar
PYTHON ?= python3
PREFIX ?= /usr/local
BUILD_DIR ?= build
DSA_DIR ?= deps/dsa
DSA_CFLAGS ?= -I$(DSA_DIR)/include
DSA_LIBS ?= $(DSA_DIR)/build/libdsa.a -lm
CPPFLAGS ?=
CFLAGS ?= -O2 -g
LDFLAGS ?=
# Parallel scans run POSIX threads (parallel.c).
THREAD_LIBS ?= -pthread
# TLS in the server (OpenSSL): on where pkg-config finds it; TLS=0 or 1 to say.
TLS ?= $(shell pkg-config --exists openssl 2>/dev/null && echo 1 || echo 0)
ifeq ($(TLS),1)
TLS_CFLAGS ?= -DDSADB_TLS $(shell pkg-config --cflags openssl 2>/dev/null)
TLS_LIBS ?= $(shell pkg-config --libs openssl 2>/dev/null || echo -lssl -lcrypto)
endif
# Named time zones: a tz database's directory read before $$TZDIR's and the
# usual places (make DSADB_TZDIR=/path/to/zoneinfo; Nix builds pass tzdata's).
DSADB_TZDIR ?=
ZONE_CFLAGS = $(if $(DSADB_TZDIR),-DDSADB_TZDIR='"$(DSADB_TZDIR)"')
STRICT_CFLAGS = -std=c89 -pedantic-errors -Wall -Wextra -Werror \
  -Wdeclaration-after-statement -Wstrict-prototypes -Wmissing-prototypes
INCLUDES = -Iinclude -Isrc $(DSA_CFLAGS)
SOURCES = src/catalog.c src/information_schema.c src/string.c src/temporal.c src/numeric.c src/memory.c src/sql.c src/plan.c src/join_columns.c src/select.c src/window.c src/set.c src/spill.c src/distinct.c src/ordered.c src/sequence.c src/similar.c src/regex.c src/unicode_data.c src/interval.c src/value.c src/scalar.c src/db.c src/snapshot.c src/snapshot_file.c src/indexed_snapshot.c src/postings.c src/transaction.c src/live.c src/mutation.c src/unique.c src/reference.c src/constraint.c src/index.c src/trigger.c src/match.c src/domain.c src/assertion.c src/unicode_norm.c src/versioning.c src/sqlstate.c src/keyorder.c src/schema.c src/collection.c src/authorization.c src/routine.c src/matview.c src/comment.c src/keymap.c src/kv.c src/graph.c src/graph_projection.c src/graph_partition.c src/graph_routes.c src/digest.c src/format.c src/collate.c src/vector.c src/copy.c src/fts.c src/tsparser.c src/settings.c src/crc.c src/session.c src/columnar.c src/concurrency.c src/mysql.c src/ddl.c src/policy.c src/partition.c src/foreign.c src/dump.c src/spatial.c src/owned.c src/exprindex.c src/login.c src/pg_catalog.c src/stats.c src/map.c src/analyze.c src/ssi.c src/advisory.c src/zones.c src/stream.c src/monitor.c src/twophase.c src/parallel.c src/logical.c src/heap.c src/evict.c
OBJECTS = $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SOURCES))
# The optional Python module follows CPython's C dialect, not C89.
PYTHON_INCLUDE ?= $(shell $(PYTHON) -c 'import sysconfig; print(sysconfig.get_paths()["include"])' 2>/dev/null)
PYTHON_SUFFIX ?= $(shell $(PYTHON) -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX") or ".so")' 2>/dev/null)
PYTHON_MODULE = $(BUILD_DIR)/python/dsadb$(PYTHON_SUFFIX)

.PHONY: all test check-headers test-differential test-torture test-python python bench bench-complete clean install deps
all: $(BUILD_DIR)/libdsadb.a $(BUILD_DIR)/libdsadb.so $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb-cli.a

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/%.o: src/%.c include/db.h src/internal.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -fPIC $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/zones.o: src/zones.c include/db.h src/internal.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(ZONE_CFLAGS) -fPIC $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/snapshot.o $(BUILD_DIR)/indexed_snapshot.o $(BUILD_DIR)/snapshot_file.o $(BUILD_DIR)/live.o: src/snapshot.h
$(BUILD_DIR)/snapshot.o: src/paged_writer.inc
$(BUILD_DIR)/graph_projection.o $(BUILD_DIR)/graph_partition.o $(BUILD_DIR)/graph_routes.o: src/graph_projection.h
$(BUILD_DIR)/graph_routes.o: src/graph_risk.inc
$(BUILD_DIR)/snapshot.o $(BUILD_DIR)/postings.o: src/postings.h

$(BUILD_DIR)/libdsadb.a: $(OBJECTS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/libdsadb.so: $(OBJECTS)
	$(CC) $(LDFLAGS) -shared -o $@ $^ $(DSA_LIBS) $(THREAD_LIBS)

# SQL/CLI (ISO/IEC 9075-3) routines: a library of their own, as their
# names are the standard's (SQLConnect, SQLFetch, ...).
$(BUILD_DIR)/sqlcli.o: src/sqlcli.c include/sqlcli.h include/db.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -fPIC -Iinclude -c $< -o $@

$(BUILD_DIR)/libdsadb-cli.a: $(BUILD_DIR)/sqlcli.o
	$(AR) rcs $@ $^

$(BUILD_DIR)/test-sqlcli: tests/sqlcli.c $(BUILD_DIR)/libdsadb-cli.a $(BUILD_DIR)/libdsadb.a include/sqlcli.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ tests/sqlcli.c $(BUILD_DIR)/libdsadb-cli.a $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

PROGRAM_SOURCES = src/cli.c src/script.c src/server.c src/upstream.c src/pgtext.c src/shell.c src/editor.c src/pgwire.c
PROGRAM_HEADERS = src/script.h src/server.h src/upstream.h src/pgtext.h src/shell.h src/editor.h src/pgwire.h

# The program: the CLI, the shell and the server (POSIX); the library stays C89 alone.
$(BUILD_DIR)/dsadb: $(PROGRAM_SOURCES) $(PROGRAM_HEADERS) $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(TLS_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $(PROGRAM_SOURCES) $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS) $(TLS_LIBS)

$(BUILD_DIR)/test-db: tests/test_db.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ tests/test_db.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-postings: tests/postings.c src/postings.c src/postings.h include/db.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude -Isrc $(LDFLAGS) -o $@ tests/postings.c src/postings.c

.PHONY: test-postings
test-postings: $(BUILD_DIR)/test-postings
	./$(BUILD_DIR)/test-postings

$(BUILD_DIR)/test-graph-partition: tests/graph_partition.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-graph-routes: tests/graph_routes.c src/graph_projection.h $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-kv: tests/kv.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-window-hybrid: tests/hybrid/sessions.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-hybrid-intersections: tests/hybrid/intersections.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/hybrid-oracle: tests/hybrid/oracle.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(LDFLAGS) -o $@ $<

.PHONY: test-hybrid-reference test-window-hybrid
test-hybrid-reference: $(BUILD_DIR)/hybrid-oracle $(BUILD_DIR)/dsadb
	./$(BUILD_DIR)/hybrid-oracle > $(BUILD_DIR)/hybrid-oracle.tsv
	diff -u tests/hybrid/expected.tsv $(BUILD_DIR)/hybrid-oracle.tsv
	./$(BUILD_DIR)/dsadb < tests/hybrid/reference.sql > $(BUILD_DIR)/hybrid-reference.out
	sed '/^OK [0-9][0-9]*$$/d' $(BUILD_DIR)/hybrid-reference.out > $(BUILD_DIR)/hybrid-reference.tsv
	diff -u tests/hybrid/expected.tsv $(BUILD_DIR)/hybrid-reference.tsv

test-window-hybrid: $(BUILD_DIR)/test-window-hybrid $(BUILD_DIR)/test-hybrid-intersections
	./$(BUILD_DIR)/test-window-hybrid
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-window-hybrid
	./$(BUILD_DIR)/test-hybrid-intersections
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-hybrid-intersections

$(BUILD_DIR)/test-sort-io: tests/sort_io.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -Wl,--wrap=tmpfile,--wrap=setvbuf,--wrap=fputc,--wrap=fwrite,--wrap=fgetc,--wrap=fread,--wrap=fflush,--wrap=fseek \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-snapshot-io: tests/snapshot_io.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -Wl,--wrap=fsync,--wrap=rename -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-live-io: tests/live_io.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -Wl,--wrap=fsync,--wrap=fdatasync,--wrap=pwrite,--wrap=pread,--wrap=ftruncate,--wrap=renameat -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-wal-crash: tests/wal_crash.c $(BUILD_DIR)/libdsadb.a src/snapshot.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/embedded: examples/embedded.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ examples/embedded.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/bench: bench/lookup.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ bench/lookup.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/bench-window-hybrid: bench/window_hybrid.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: bench-window-skew bench-window-clients test-hybrid-indexes test-hybrid-loopback
bench-window-skew: $(PYTHON_MODULE)
	$(PYTHON) -B bench/window_skew.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

bench-window-clients: $(BUILD_DIR)/dsadb
	$(PYTHON) -B bench/window_clients.py --bin $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

test-hybrid-indexes: $(PYTHON_MODULE)
	$(PYTHON) -B bench/window_skew.py --module $(abspath $(PYTHON_MODULE)) --rows 2048 --check

test-hybrid-loopback: $(BUILD_DIR)/dsadb
	$(PYTHON) -B bench/window_clients.py --bin $(abspath $(BUILD_DIR)/dsadb) --rounds 4 > $(BUILD_DIR)/hybrid-clients.tsv

.PHONY: bench-window-hybrid
bench-window-hybrid: $(BUILD_DIR)/bench-window-hybrid
	./$(BUILD_DIR)/bench-window-hybrid $(BENCH_ARGS)

python: $(PYTHON_MODULE)

# The complete benchmark against the engines found here; BENCH_ARGS passes
# options such as --quick or --rows 10000 100000 1000000.
bench-complete: all $(PYTHON_MODULE)
	$(PYTHON) bench/complete.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

$(PYTHON_MODULE): bindings/python/dsadb_module.c bindings/python/graph_methods.inc $(BUILD_DIR)/libdsadb.a include/db.h
	mkdir -p $(BUILD_DIR)/python
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Wno-missing-field-initializers -Werror -fPIC -shared \
	  -Iinclude -I$(PYTHON_INCLUDE) $(LDFLAGS) -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

test-python: all $(PYTHON_MODULE) test-graph test-indexed test-live-index test-paged-writer test-paged-spill test-live-views test-kv
	$(PYTHON) tests/python_module.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	cd tests && $(PYTHON) fast_paths.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/syntax_extras.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/sqlstate.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/grouping_budget.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/key_order.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/columnar.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/concurrency.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/schedulers.py $(abspath $(BUILD_DIR)/libdsadb.so) 30
	$(PYTHON) tests/snapshots.py $(abspath $(BUILD_DIR)/libdsadb.so) 30
	$(PYTHON) tests/snapshot_fk.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/snapshot_search.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/serializable.py $(abspath $(BUILD_DIR)/libdsadb.so) 20
	$(PYTHON) tests/row_locks.py $(abspath $(BUILD_DIR)/libdsadb.so) 20
	$(PYTHON) tests/advisory_locks.py $(abspath $(BUILD_DIR)/libdsadb.so) 20
	$(PYTHON) tests/replication.py $(abspath $(BUILD_DIR)/libdsadb.so) 4
	$(PYTHON) tests/monitoring.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/parallel.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/buffer.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/logins.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/evaluation.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_probes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/temporary.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/ddl_extras.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/binary.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/dynamic.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/time_zones.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/cursors.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/schemas.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/collection_types.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/privileges.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/routines.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/conformance.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/subquery_checks.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/pivot.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/compat.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/matviews.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/keymap.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/formats.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/expressions.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/collations.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hierarchical.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/enums.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/scans.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/distinct_on.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/joined_writes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/dialects.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/vectors.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/windows.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/ranking.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/nearby.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/analytics.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/copy_files.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/mysql_compat.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/fts.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/show_create.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/row_security.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/partitions.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/foreign_tables.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/dump.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/spatial.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/pg_compat.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/expression_indexes.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/ordered_indexes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/structures.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb) 40
	$(PYTHON) tests/optimizer.py $(abspath $(PYTHON_MODULE)) 6
	$(PYTHON) tests/bitmaps.py $(abspath $(PYTHON_MODULE)) 6
	$(PYTHON) tests/text_indexes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/settings.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/server.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/shapes.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/shell.py $(abspath $(BUILD_DIR)/dsadb)

check-headers: | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude -c tests/header.c -o $(BUILD_DIR)/header.o

# This profile has no command-line, wire server, OpenSSL or Python prerequisite.
.PHONY: embedded test-embedded
embedded: $(BUILD_DIR)/libdsadb.a $(BUILD_DIR)/embedded check-headers

test-embedded: embedded test-postings test-window-hybrid $(BUILD_DIR)/test-db $(BUILD_DIR)/test-kv $(BUILD_DIR)/test-graph-partition $(BUILD_DIR)/test-graph-routes $(BUILD_DIR)/test-sort-io $(BUILD_DIR)/test-snapshot-io $(BUILD_DIR)/test-live-io $(BUILD_DIR)/test-wal-crash
	./$(BUILD_DIR)/test-db
	./$(BUILD_DIR)/test-kv
	./$(BUILD_DIR)/test-graph-partition
	./$(BUILD_DIR)/test-graph-routes
	./$(BUILD_DIR)/test-sort-io
	./$(BUILD_DIR)/test-snapshot-io
	./$(BUILD_DIR)/test-live-io
	./$(BUILD_DIR)/test-wal-crash
	./$(BUILD_DIR)/embedded

test: all test-embedded test-hybrid-reference $(BUILD_DIR)/test-sqlcli
	./$(BUILD_DIR)/test-sqlcli
	./$(BUILD_DIR)/dsadb < examples/demo.sql

test-differential: all
	$(PYTHON) tests/paged.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/catalog.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/identity.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/numerics.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/differential.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/windows.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/named_zones.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) recursive.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) doubles.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) returning.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) correlated.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) grouping_sets.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) unique.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) merge.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) binary_set.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) ordered.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) lateral.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) sequence_crash.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) similar.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) foreign_keys.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) constraint_log.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) indexes.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) row_membership.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) regex.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) search_cycle.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) query_extras.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) unicode_text.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) intervals.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) functions.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) triggers.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) predicates.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) views.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) instead.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) match.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) domains.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) match_predicate.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) assertions.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) normalize.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) table_like.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) delta_tables.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) primary_keys.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) periods.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) portions.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) versioning.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) drop_behavior.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/cli.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/live_cli.py $(abspath $(BUILD_DIR)/dsadb)
	$(MAKE) test-python

# Every database gets a buffer pool and every row it may evict leaves at
# every safe point (evict.c): the read paths all run through evicted rows.
test-torture: all $(BUILD_DIR)/test-db $(BUILD_DIR)/test-sqlcli $(BUILD_DIR)/test-live-io
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-db
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-sqlcli
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-live-io
	DSADB_EVICT_TORTURE=1 $(MAKE) test-differential

bench: $(BUILD_DIR)/bench
	./$(BUILD_DIR)/bench

deps:
	./scripts/fetch-dsa.sh
	$(MAKE) -C deps/dsa

install: all
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include
	install -m 0755 $(BUILD_DIR)/dsadb $(DESTDIR)$(PREFIX)/bin/dsadb
	install -m 0755 $(BUILD_DIR)/libdsadb.so $(DESTDIR)$(PREFIX)/lib/libdsadb.so
	install -m 0644 $(BUILD_DIR)/libdsadb.a $(DESTDIR)$(PREFIX)/lib/libdsadb.a
	install -m 0644 include/db.h $(DESTDIR)$(PREFIX)/include/db.h
	install -m 0644 $(BUILD_DIR)/libdsadb-cli.a $(DESTDIR)$(PREFIX)/lib/libdsadb-cli.a
	install -m 0644 include/sqlcli.h $(DESTDIR)$(PREFIX)/include/sqlcli.h

clean:
	rm -rf $(BUILD_DIR)


.PHONY: test-graph-reference test-graph
test-graph-reference:
	$(PYTHON) tests/graph_reference.py

# Graph scripts import dsadb and the examples/ helpers from these paths.
GRAPH_RUN = PYTHONPATH="$(abspath $(BUILD_DIR)/python):$(CURDIR)" $(PYTHON) -B

test-graph: $(PYTHON_MODULE) $(BUILD_DIR)/dsadb
	$(PYTHON) tests/graph_reference.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/graph_traversal.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) -B tests/graph_components.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) -B tests/graph_dependencies.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) -B tests/graph_weighted.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) -B tests/graph_resilience.py $(abspath $(PYTHON_MODULE))
	$(GRAPH_RUN) tests/graph_risk.py
	$(GRAPH_RUN) tests/graph_api.py
	$(GRAPH_RUN) tests/graph_nearest.py
	$(GRAPH_RUN) tests/graph_failover.py
	$(GRAPH_RUN) tests/graph_closures.py
	$(GRAPH_RUN) examples/graph_smoke.py

# Every small network, exhaustively; slower than test-graph.
.PHONY: test-graph-exhaustive
test-graph-exhaustive: $(PYTHON_MODULE)
	$(GRAPH_RUN) tests/graph_risk_exhaustive.py

# Benchmarks and their HTML reports, written under $(BUILD_DIR).
GRAPH_BENCH = $(BUILD_DIR)/bench-graph-partition
$(GRAPH_BENCH): bench/graph_partition.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: bench-graph bench-graph-api bench-graph-nearest bench-graph-failover bench-graph-closures bench-graph-risk demo-graph-risk
bench-graph: $(GRAPH_BENCH) $(PYTHON_MODULE)
	$(GRAPH_RUN) bench/graph_partition.py --runner $(abspath $(GRAPH_BENCH)) \
	  --output $(BUILD_DIR)/graph-partition.json --html $(BUILD_DIR)/graph-partition.html $(BENCH_ARGS)

bench-graph-api: $(PYTHON_MODULE)
	$(GRAPH_RUN) bench/graph_api.py --output $(BUILD_DIR)/graph-api.json $(BENCH_ARGS)
	$(PYTHON) -B bench/graph_api_report.py $(BUILD_DIR)/graph-api.json > $(BUILD_DIR)/graph-api.html

bench-graph-nearest: $(PYTHON_MODULE)
	$(GRAPH_RUN) bench/graph_nearest.py --output $(BUILD_DIR)/graph-nearest.json $(BENCH_ARGS)

bench-graph-failover: $(PYTHON_MODULE)
	$(GRAPH_RUN) bench/graph_failover.py --output $(BUILD_DIR)/graph-failover.json $(BENCH_ARGS)
	$(PYTHON) -B bench/graph_failover_report.py $(BUILD_DIR)/graph-failover.json > $(BUILD_DIR)/graph-failover.html

bench-graph-closures: $(PYTHON_MODULE)
	$(GRAPH_RUN) bench/graph_closures.py --output $(BUILD_DIR)/graph-closures.json $(BENCH_ARGS)

bench-graph-risk: $(PYTHON_MODULE)
	$(GRAPH_RUN) bench/graph_risk.py --output $(BUILD_DIR)/graph-risk.json $(BENCH_ARGS)
	$(PYTHON) -B bench/graph_risk_report.py $(BUILD_DIR)/graph-risk.json > $(BUILD_DIR)/graph-risk.html

demo-graph-risk: $(PYTHON_MODULE)
	$(GRAPH_RUN) examples/graph_risk.py --demo-network --backend native --html > $(BUILD_DIR)/graph-risk-demo.html
	@echo "Open $(BUILD_DIR)/graph-risk-demo.html"

.PHONY: bench-hybrid test-hybrid
test-hybrid: test-window-hybrid test-hybrid-reference test-hybrid-indexes $(PYTHON_MODULE) $(BUILD_DIR)/libdsadb.so
	$(PYTHON) tests/hybrid.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/windows.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/ranking.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/nearby.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/analytics.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/snapshot_fk.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/snapshot_search.py $(abspath $(BUILD_DIR)/libdsadb.so)

bench-hybrid: $(PYTHON_MODULE)
	$(PYTHON) bench/hybrid.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

# Isolate v2 checks for local development.
.PHONY: test-paged-secondary bench-paged-secondary
test-paged-secondary: test-postings $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/paged_secondary.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-paged-secondary: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/paged_secondary.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

.PHONY: test-indexed bench-indexed
test-indexed: test-paged-secondary $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/indexed_snapshot.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-indexed: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/indexed.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

.PHONY: test-live-index bench-live-index
test-live-index: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/live_index.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-live-index: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/live_index.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

.PHONY: test-paged-writer bench-paged-writer
test-paged-writer: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/paged_writer.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-paged-writer: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/paged_writer.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

.PHONY: test-paged-spill bench-paged-spill
test-paged-spill: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/paged_spill.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-paged-spill: $(PYTHON_MODULE)
	$(PYTHON) bench/paged_spill.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

.PHONY: test-kv bench-kv
test-kv: $(PYTHON_MODULE)
	$(PYTHON) tests/kv.py $(abspath $(PYTHON_MODULE))

bench-kv: $(PYTHON_MODULE)
	$(PYTHON) bench/kv.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

.PHONY: bench-expiry
bench-expiry: $(PYTHON_MODULE)
	$(PYTHON) bench/expiry.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

.PHONY: bench-ranges
bench-ranges: $(PYTHON_MODULE)
	$(PYTHON) bench/ranges.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

.PHONY: test-live-views bench-live-views
test-live-views: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/live_views.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-live-views: $(PYTHON_MODULE)
	$(PYTHON) bench/live_views.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)
