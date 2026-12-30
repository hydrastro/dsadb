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
# Build profiles: subsystems a build leaves out, e.g. make OMIT="gql vector kv".
# Each becomes stubs that fail with SQLSTATE 0A000 (see docs/build-profiles.md).
OMIT ?=
OMITTABLE = gql native_graph period spatial fts vector kv
OMIT_CFLAGS := $(foreach f,$(sort $(OMIT)),$(if $(filter $(f),$(OMITTABLE)),-DDSADB_OMIT_$(shell echo $(f) | tr a-z A-Z),$(error unknown OMIT item $(f); choose from $(OMITTABLE))))
DSADB_TZDIR ?=
ZONE_CFLAGS = $(if $(DSADB_TZDIR),-DDSADB_TZDIR='"$(DSADB_TZDIR)"')
# SIMD loops (simd.c): make SIMD=1 adds and multiplies four lanes at once
# with GCC's vector extensions, SIMD=native for this machine's widest
# instructions too; the same bits as the portable loops either way.
SIMD ?= 0
SIMD_CFLAGS = $(if $(filter 1 native,$(SIMD)),-DDSADB_SIMD -ffp-contract=off) $(if $(filter native,$(SIMD)),-march=native)
STRICT_CFLAGS = -std=c89 -pedantic-errors -Wall -Wextra -Werror \
  -Wdeclaration-after-statement -Wstrict-prototypes -Wmissing-prototypes
INCLUDES = -Iinclude -Isrc $(DSA_CFLAGS)
SOURCES = src/catalog.c src/information_schema.c src/string.c src/json.c src/temporal.c src/numeric.c src/memory.c src/sql.c src/plan.c src/join_columns.c src/select.c src/window.c src/set.c src/spill.c src/distinct.c src/ordered.c src/sequence.c src/similar.c src/regex.c src/unicode_data.c src/interval.c src/pginterval.c src/sqlite_dates.c src/dialect_dates.c src/sqlserver_format.c src/reader.c src/writeset.c src/pool.c src/value.c src/scalar.c src/db.c src/snapshot.c src/snapshot_file.c src/indexed_snapshot.c src/postings.c src/tail.c src/runs.c src/transaction.c src/live.c src/background.c src/mutation.c src/unique.c src/reference.c src/constraint.c src/index.c src/trigger.c src/match.c src/domain.c src/assertion.c src/unicode_norm.c src/versioning.c src/sqlstate.c src/keyorder.c src/schema.c src/collection.c src/authorization.c src/routine.c src/matview.c src/incremental.c src/comment.c src/keymap.c src/kv.c src/graph.c src/graph_projection.c src/graph_partition.c src/graph_catalog.c src/graph_types.c src/graph_named.c src/graph_topology.c src/graph_routes.c src/digest.c src/format.c src/collate.c src/vector.c src/hnsw.c src/copy.c src/fts.c src/tsparser.c src/settings.c src/crc.c src/session.c src/columnar.c src/concurrency.c src/mysql.c src/ddl.c src/policy.c src/partition.c src/foreign.c src/dump.c src/spatial.c src/period.c src/gql.c src/graph_reach.c src/storage_policy.c src/key_layout.c src/write_times.c src/cql_functions.c src/cql.c src/cql_udf.c src/cql_system.c src/cube.c src/mdx.c src/mdx_eval.c src/document.c src/docvalue.c src/bson.c src/engine.c src/owned.c src/exprindex.c src/login.c src/pg_catalog.c src/stats.c src/map.c src/analyze.c src/ssi.c src/advisory.c src/zones.c src/stream.c src/monitor.c src/twophase.c src/parallel.c src/logical.c src/heap.c src/evict.c src/compress.c src/ledger.c src/arrow.c src/arrow_import.c src/simd.c src/cipher.c src/pack.c src/jsonb.c src/jsonb_sql.c src/jsonb_index.c src/jsonpath.c src/plpgsql.c src/notify.c src/contrib.c src/inet.c src/range.c src/record.c src/builtins.c src/sizes.c src/crypt.c src/phonetic.c
SOURCES += src/version.c
OBJECTS = $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SOURCES))
# The optional Python module follows CPython's C dialect, not C89.
PYTHON_INCLUDE ?= $(shell $(PYTHON) -c 'import sysconfig; print(sysconfig.get_paths()["include"])' 2>/dev/null)
PYTHON_SUFFIX ?= $(shell $(PYTHON) -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX") or ".so")' 2>/dev/null)
PYTHON_MODULE = $(BUILD_DIR)/python/dsadb$(PYTHON_SUFFIX)

.PHONY: all test check-headers test-differential test-torture test-encrypted test-compressed test-python python bench bench-complete clean install deps
all: $(BUILD_DIR)/libdsadb.a $(BUILD_DIR)/libdsadb.so $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb-cli.a

$(BUILD_DIR):
	mkdir -p $@

# No version numbers: the library names the commit it was built from
# (make DSADB_COMMIT=... where there is no git checkout, as Nix's build).
ifeq ($(origin DSADB_COMMIT),undefined)
DSADB_COMMIT := $(shell c=$$(git rev-parse --short HEAD 2>/dev/null) && \
  { git diff --quiet HEAD -- 2>/dev/null && echo $$c || echo $$c-dirty; })
endif

$(BUILD_DIR)/commit.h: FORCE | $(BUILD_DIR)
	@c=$$(printf '%s' '$(DSADB_COMMIT)' | tr -cd 'A-Za-z0-9._+-'); \
	printf '#define DSADB_COMMIT "%s"\n' "$${c:-unknown}" > $@.new; \
	if cmp -s $@.new $@; then rm -f $@.new; else mv $@.new $@; fi

$(BUILD_DIR)/version.o: src/version.c $(BUILD_DIR)/commit.h include/db.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -fPIC -Iinclude -I$(BUILD_DIR) -c $< -o $@

FORCE:
.PHONY: FORCE

# A build directory may be reused with different options. Keep the
# timestamp when the effective flags agree, as for commit.h. Quote
# embedded apostrophes too (ZONE_CFLAGS contains them).
$(BUILD_DIR)/compile.flags: build_flags = $(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(OMIT_CFLAGS)
$(BUILD_DIR)/simd.flags: build_flags = $(SIMD_CFLAGS)
$(BUILD_DIR)/zones.flags: build_flags = $(ZONE_CFLAGS)
$(BUILD_DIR)/link.flags: build_flags = $(LDFLAGS) $(DSA_LIBS) $(THREAD_LIBS)
$(BUILD_DIR)/tls.flags: build_flags = $(TLS_CFLAGS) $(TLS_LIBS)
$(BUILD_DIR)/python.flags: build_flags = $(PYTHON_INCLUDE)
$(addprefix $(BUILD_DIR)/,compile.flags simd.flags zones.flags link.flags tls.flags python.flags): FORCE | $(BUILD_DIR)
	@set -e; printf '%s\n' '$(subst ','"'"',$(build_flags))' > $@.new; \
	if cmp -s $@.new $@; then rm -f $@.new; else mv $@.new $@; fi

$(BUILD_DIR)/%.o: src/%.c include/db.h src/internal.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(OMIT_CFLAGS) -fPIC $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/compress.o: src/compress.h
$(BUILD_DIR)/arrow.o: include/db_arrow.h
$(BUILD_DIR)/arrow_import.o: include/db_arrow.h

$(BUILD_DIR)/zones.o: src/zones.c include/db.h src/internal.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(ZONE_CFLAGS) $(OMIT_CFLAGS) -fPIC $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/simd.o $(BUILD_DIR)/hnsw.o: $(BUILD_DIR)/%.o: src/%.c src/simd.h include/db.h src/internal.h Makefile \
  | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(SIMD_CFLAGS) $(OMIT_CFLAGS) -fPIC $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/snapshot.o $(BUILD_DIR)/indexed_snapshot.o $(BUILD_DIR)/snapshot_file.o $(BUILD_DIR)/live.o: src/snapshot.h
$(BUILD_DIR)/snapshot.o: src/paged_writer.inc
$(BUILD_DIR)/graph_projection.o $(BUILD_DIR)/graph_partition.o $(BUILD_DIR)/graph_topology.o $(BUILD_DIR)/graph_routes.o: src/graph_projection.h
$(BUILD_DIR)/graph_catalog.o $(BUILD_DIR)/graph_named.o $(BUILD_DIR)/sql.o $(BUILD_DIR)/db.o $(BUILD_DIR)/dump.o: src/graph_catalog.h
$(BUILD_DIR)/graph_routes.o: src/graph_risk.inc
$(BUILD_DIR)/cube.o $(BUILD_DIR)/mdx.o $(BUILD_DIR)/mdx_eval.o: src/mdx.h
$(BUILD_DIR)/snapshot.o $(BUILD_DIR)/postings.o: src/postings.h

$(BUILD_DIR)/libdsadb.a: $(OBJECTS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/libdsadb.so: $(OBJECTS) $(BUILD_DIR)/link.flags
	$(CC) $(LDFLAGS) -shared -o $@ $(OBJECTS) $(DSA_LIBS) $(THREAD_LIBS)

# SQL/CLI (ISO/IEC 9075-3) routines: a library of their own, as their
# names are the standard's (SQLConnect, SQLFetch, ...).
$(BUILD_DIR)/settings.o: src/settings_defaults.h

$(BUILD_DIR)/sqlcli.o: src/sqlcli.c src/settings_defaults.h include/sqlcli.h include/db.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -fPIC -Iinclude -c $< -o $@

$(BUILD_DIR)/libdsadb-cli.a: $(BUILD_DIR)/sqlcli.o
	$(AR) rcs $@ $^

$(BUILD_DIR)/test-sqlcli: tests/sqlcli.c $(BUILD_DIR)/libdsadb-cli.a $(BUILD_DIR)/libdsadb.a include/sqlcli.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ tests/sqlcli.c $(BUILD_DIR)/libdsadb-cli.a $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

PROGRAM_SOURCES = src/cli.c src/dump_file.c src/script.c src/server.c src/upstream.c src/failover.c src/pgtext.c src/shell.c \
  src/editor.c src/pgwire.c
PROGRAM_HEADERS = src/script.h src/dump_file.h src/server.h src/upstream.h src/failover.h src/pgtext.h src/shell.h \
  src/editor.h src/pgwire.h \
  src/cqlwire.inc src/mongowire.inc src/rediswire.inc src/redisbits.inc src/engines.inc src/compress.h src/bson.h

# The program: the CLI, the shell and the server (POSIX); the library stays C89 alone.
$(BUILD_DIR)/dsadb: $(PROGRAM_SOURCES) $(PROGRAM_HEADERS) $(BUILD_DIR)/libdsadb.a include/db.h \
  $(BUILD_DIR)/link.flags $(BUILD_DIR)/tls.flags
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(TLS_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $(PROGRAM_SOURCES) $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS) $(TLS_LIBS)

$(BUILD_DIR)/test-fork-guard: tests/fork_guard.c $(PROGRAM_SOURCES) $(PROGRAM_HEADERS) \
  $(BUILD_DIR)/libdsadb.a include/db.h $(BUILD_DIR)/link.flags $(BUILD_DIR)/tls.flags
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(TLS_CFLAGS) -Iinclude $(LDFLAGS) \
	  -Wl,--wrap=pthread_atfork -o $@ tests/fork_guard.c $(PROGRAM_SOURCES) \
	  $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS) $(TLS_LIBS)

.PHONY: test-fork-guard
test-fork-guard: $(BUILD_DIR)/test-fork-guard
	$(PYTHON) tests/fork_guard.py $(abspath $(BUILD_DIR)/test-fork-guard)

$(BUILD_DIR)/test-dump-file: tests/dump_file.c src/dump_file.c src/dump_file.h $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -Wl,--wrap=write,--wrap=fsync,--wrap=close,--wrap=linkat \
	  -o $@ tests/dump_file.c src/dump_file.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

# Only the probe executable inspects temporary file descriptors.
$(BUILD_DIR)/test-spill-probe: tests/spill_probe.c $(PROGRAM_SOURCES) $(PROGRAM_HEADERS) \
  $(BUILD_DIR)/libdsadb.a include/db.h $(BUILD_DIR)/link.flags $(BUILD_DIR)/tls.flags
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(TLS_CFLAGS) -Iinclude $(LDFLAGS) \
	  -Wl,--wrap=fclose,--wrap=close -o $@ tests/spill_probe.c $(PROGRAM_SOURCES) \
	  $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS) $(TLS_LIBS)

.PHONY: test-spill-sealing
test-spill-sealing: $(BUILD_DIR)/test-spill-probe $(PYTHON_MODULE) $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb.so
	DSADB_SPILL_PROBE=$(abspath $(BUILD_DIR)/test-spill-probe) \
	  $(PYTHON) -B tests/encryption.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/libdsadb.so)

.PHONY: test-debezium-resume
# An explicit integration test. Missing Java or connector dependencies fail it.
test-debezium-resume: $(BUILD_DIR)/dsadb
	$(PYTHON) -B tests/debezium_resume.py $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-jdbc
# Run once per driver jar. This explicit target requires Java and JPype.
test-jdbc: $(BUILD_DIR)/dsadb
	@test -f "$(JDBC_JAR)" || { echo "Set JDBC_JAR to the PostgreSQL JDBC driver jar" >&2; exit 1; }
	$(PYTHON) tests/jdbc_metadata.py $(abspath $(BUILD_DIR)/dsadb) "$(JDBC_JAR)"

.PHONY: test-profile test-profile-switch
# The smallest build profile, in its own build directory, then its smoke test.
test-profile:
	$(MAKE) BUILD_DIR=$(BUILD_DIR)/profile-min OMIT="$(OMITTABLE)" $(BUILD_DIR)/profile-min/dsadb
	sh tests/build_profile.sh $(BUILD_DIR)/profile-min/dsadb

test-profile-switch:
	$(MAKE) BUILD_DIR=$(BUILD_DIR)/profile-switch OMIT= $(BUILD_DIR)/profile-switch/dsadb
	sh tests/build_profile.sh $(BUILD_DIR)/profile-switch/dsadb full
	$(MAKE) BUILD_DIR=$(BUILD_DIR)/profile-switch OMIT="$(OMITTABLE)" $(BUILD_DIR)/profile-switch/dsadb
	sh tests/build_profile.sh $(BUILD_DIR)/profile-switch/dsadb
	$(MAKE) BUILD_DIR=$(BUILD_DIR)/profile-switch OMIT= $(BUILD_DIR)/profile-switch/dsadb
	sh tests/build_profile.sh $(BUILD_DIR)/profile-switch/dsadb full

.PHONY: test-dump-to
test-dump-to: $(BUILD_DIR)/dsadb $(BUILD_DIR)/test-dump-file
	./$(BUILD_DIR)/test-dump-file
	$(PYTHON) -B tests/dump_to.py $(abspath $(BUILD_DIR)/dsadb)

$(BUILD_DIR)/test-db: tests/test_db.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ tests/test_db.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-postings: tests/postings.c src/postings.c src/postings.h include/db.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude -Isrc $(LDFLAGS) -o $@ tests/postings.c src/postings.c

.PHONY: test-postings
test-postings: $(BUILD_DIR)/test-postings
	./$(BUILD_DIR)/test-postings

$(BUILD_DIR)/test-compress: tests/compress.c src/compress.c src/compress.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/compress.c src/compress.c

# The change stream under seeded drops, duplicates, swaps, partitions and
# crashes (tests/simulation.py: replay and shrink a failing seed).
.PHONY: test-simulation
test-simulation: $(BUILD_DIR)/libdsadb.so
	$(PYTHON) tests/simulation.py $(abspath $(BUILD_DIR)/libdsadb.so) 8

.PHONY: test-compress
test-compress: $(BUILD_DIR)/test-compress
	./$(BUILD_DIR)/test-compress

# simd.c's loops built both ways, portable and four lanes at once (make
# SIMD=1), against the portable references: both print the same digest.
$(BUILD_DIR)/test-simd: tests/test_simd.c src/simd.c src/simd.h src/internal.h include/db.h Makefile | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) -o $@ tests/test_simd.c src/simd.c -lm

$(BUILD_DIR)/test-simd-lanes: tests/test_simd.c src/simd.c src/simd.h src/internal.h include/db.h Makefile \
  | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -DDSADB_SIMD -ffp-contract=off $(INCLUDES) $(LDFLAGS) -o $@ \
	  tests/test_simd.c src/simd.c -lm

# ChaCha20-Poly1305 against RFC 8439, and the portable Poly1305 (8-bit
# limbs) against the 64-bit one on a digest of random messages.
$(BUILD_DIR)/test-crc: tests/test_crc.c $(BUILD_DIR)/libdsadb.a | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ tests/test_crc.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-crc
test-crc: $(BUILD_DIR)/test-crc
	./$(BUILD_DIR)/test-crc

$(BUILD_DIR)/test-cipher: tests/test_cipher.c $(BUILD_DIR)/libdsadb.a src/cipher.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ tests/test_cipher.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-cipher-portable: tests/test_cipher.c src/cipher.c $(BUILD_DIR)/libdsadb.a src/cipher.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -DDB_POLY_PORTABLE $(INCLUDES) $(LDFLAGS) \
	  -o $@ tests/test_cipher.c src/cipher.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

# Compressed pages against a model, reopened, and crashed every way.
$(BUILD_DIR)/test-pack: tests/test_pack.c $(BUILD_DIR)/libdsadb.a src/pack.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ tests/test_pack.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-pack
test-pack: $(BUILD_DIR)/test-pack
	./$(BUILD_DIR)/test-pack

# Binary documents against a model, and fuzzed.
$(BUILD_DIR)/test-jsonb: tests/test_jsonb.c $(BUILD_DIR)/libdsadb.a src/jsonb.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ tests/test_jsonb.c $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-jsonb
test-jsonb: $(BUILD_DIR)/test-jsonb
	./$(BUILD_DIR)/test-jsonb

.PHONY: test-cipher
test-cipher: $(BUILD_DIR)/test-cipher $(BUILD_DIR)/test-cipher-portable
	./$(BUILD_DIR)/test-cipher > $(BUILD_DIR)/cipher-wide.txt
	./$(BUILD_DIR)/test-cipher-portable > $(BUILD_DIR)/cipher-portable.txt
	cmp $(BUILD_DIR)/cipher-wide.txt $(BUILD_DIR)/cipher-portable.txt
	cat $(BUILD_DIR)/cipher-wide.txt

.PHONY: test-simd
test-simd: $(BUILD_DIR)/test-simd $(BUILD_DIR)/test-simd-lanes
	./$(BUILD_DIR)/test-simd > $(BUILD_DIR)/simd-portable.txt
	./$(BUILD_DIR)/test-simd-lanes > $(BUILD_DIR)/simd-lanes.txt
	cat $(BUILD_DIR)/simd-portable.txt $(BUILD_DIR)/simd-lanes.txt
	test "$$(sed 's/.*digest //' $(BUILD_DIR)/simd-portable.txt)" = "$$(sed 's/.*digest //' $(BUILD_DIR)/simd-lanes.txt)"

$(BUILD_DIR)/test-vector-ann: tests/vector_ann.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-vector-ann
test-vector-ann: $(BUILD_DIR)/test-vector-ann
	./$(BUILD_DIR)/test-vector-ann

$(BUILD_DIR)/test-graph-partition: tests/graph_partition.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-graph-catalog: tests/graph_catalog.c src/graph_catalog.h $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-graph-catalog
test-graph-catalog: $(BUILD_DIR)/test-graph-catalog
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; ./$(BUILD_DIR)/test-graph-catalog "$$tmp/live" "$$tmp/old.snap"

$(BUILD_DIR)/test-graph-topology: tests/graph_topology.c $(BUILD_DIR)/libdsadb.a include/db.h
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

# Many threads writing one database through a pool (tests/pool.c).
$(BUILD_DIR)/test-pool: tests/pool.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) \
	  $(THREAD_LIBS)

# A power loss for a server's log, preloaded (tests/sync_thread.py).
$(BUILD_DIR)/power-loss.so: tests/power_loss.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c99 -fPIC -shared -o $@ $< -ldl $(THREAD_LIBS)

$(BUILD_DIR)/test-live-io: tests/live_io.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -Wl,--wrap=fsync,--wrap=fdatasync,--wrap=pwrite,--wrap=pread,--wrap=ftruncate,--wrap=renameat -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

$(BUILD_DIR)/test-wal-crash: tests/wal_crash.c $(BUILD_DIR)/libdsadb.a src/snapshot.h src/cipher.h src/pack.h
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

# The server's engine threads against none, with pgbench (bench/engine_threads.py).
.PHONY: bench-engine-threads
bench-engine-threads: $(BUILD_DIR)/dsadb $(BUILD_DIR)/power-loss.so
	$(PYTHON) -B bench/engine_threads.py --bin $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

# Where the server's time goes: its waits and lags by path (bench/server_profile.py).
.PHONY: bench-server-profile
bench-server-profile: $(BUILD_DIR)/dsadb
	$(PYTHON) -B bench/server_profile.py --bin $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

# The hybrid planner's candidate choice against each list forced (bench/hybrid_calibrate.py).
.PHONY: bench-hybrid-calibrate
bench-hybrid-calibrate: $(PYTHON_MODULE)
	$(PYTHON) -B bench/hybrid_calibrate.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

# Pipelined clients against one statement a round trip, here and on a
# PostgreSQL server given as BENCH_ARGS='--pg "host=... port=..."' (bench/pipeline.py).
.PHONY: bench-pipeline
bench-pipeline: $(BUILD_DIR)/dsadb
	$(PYTHON) -B bench/pipeline.py --bin $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

# The server's I/O threads against none, with pgbench (bench/io_threads.py).
.PHONY: bench-io-threads
bench-io-threads: $(BUILD_DIR)/dsadb
	$(PYTHON) -B bench/io_threads.py --bin $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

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

$(OBJECTS) $(BUILD_DIR)/sqlcli.o: $(BUILD_DIR)/compile.flags
# A deps/dsa checkout moved to another revision rebuilds what its headers
# describe (a Nix build's DSA is a new path, so new flags, already).
$(OBJECTS) $(BUILD_DIR)/sqlcli.o: $(wildcard $(DSA_DIR)/include/dsa/*/*.h)
$(BUILD_DIR)/simd.o $(BUILD_DIR)/hnsw.o: $(BUILD_DIR)/simd.flags
$(BUILD_DIR)/zones.o: $(BUILD_DIR)/zones.flags

$(PYTHON_MODULE): bindings/python/dsadb_module.c bindings/python/graph_methods.inc bindings/python/vector_methods.inc \
  $(BUILD_DIR)/libdsadb.a include/db.h $(BUILD_DIR)/link.flags $(BUILD_DIR)/python.flags
	mkdir -p $(BUILD_DIR)/python
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Wno-missing-field-initializers -Werror -fPIC -shared \
	  -Iinclude -I$(PYTHON_INCLUDE) $(LDFLAGS) -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-conformance
test-conformance: $(BUILD_DIR)/dsadb $(BUILD_DIR)/embedded $(BUILD_DIR)/test-sqlcli $(PYTHON_MODULE)
	$(PYTHON) tests/conformance.py $(abspath $(PYTHON_MODULE)) --require-complete --cli $(abspath $(BUILD_DIR)/dsadb) \
	  --embedded $(abspath $(BUILD_DIR)/embedded) --sqlcli $(abspath $(BUILD_DIR)/test-sqlcli)
	$(PYTHON) -B tests/conformance_checks.py $(abspath $(PYTHON_MODULE))

$(BUILD_DIR)/test-arrow-stream: tests/arrow_stream.c include/db_arrow.h $(BUILD_DIR)/libdsadb.a $(BUILD_DIR)/link.flags
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) -o $@ $< \
	  $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-arrow-stream
test-arrow-stream: $(BUILD_DIR)/test-arrow-stream
	./$(BUILD_DIR)/test-arrow-stream

.PHONY: test-vector-ann-python
test-vector-ann-python: $(PYTHON_MODULE)
	$(PYTHON) tests/vector_ann.py $(abspath $(PYTHON_MODULE))

.PHONY: test-vector-roundtrip
test-vector-roundtrip: $(PYTHON_MODULE) $(BUILD_DIR)/libdsadb.so $(BUILD_DIR)/dsadb
	$(PYTHON) tests/vector_ann_roundtrip.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)

test-python: all $(PYTHON_MODULE) test-graph test-indexed test-live-index test-paged-writer test-paged-spill \
  test-live-views test-kv test-multimodel $(BUILD_DIR)/power-loss.so
	$(PYTHON) tests/python_module.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	cd tests && $(PYTHON) fast_paths.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/syntax_extras.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/sqlstate.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/grouping_budget.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/key_order.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/columnar.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/in_lists.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/concurrency.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/schedulers.py $(abspath $(BUILD_DIR)/libdsadb.so) 30
	$(PYTHON) tests/snapshots.py $(abspath $(BUILD_DIR)/libdsadb.so) 30
	$(PYTHON) tests/snapshot_fk.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/fk_concurrency.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/snapshot_search.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/snapshot_pushdown.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/serializable.py $(abspath $(BUILD_DIR)/libdsadb.so) 20
	$(PYTHON) tests/row_locks.py $(abspath $(BUILD_DIR)/libdsadb.so) 20
	$(PYTHON) tests/advisory_locks.py $(abspath $(BUILD_DIR)/libdsadb.so) 20
	$(PYTHON) tests/replication.py $(abspath $(BUILD_DIR)/libdsadb.so) 4
	$(PYTHON) tests/simulation.py $(abspath $(BUILD_DIR)/libdsadb.so) 8
	$(PYTHON) tests/encryption.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/compression.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/background_compaction.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/jsonb.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/array_index.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/plpgsql.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/jsonpath.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/crypt.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/monitoring.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/parallel.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/buffer.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/logins.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/evaluation.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/short_circuit.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/bigint_aggregates.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/bigint_cells.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_probes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_counts.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_cells.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/temporary.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/ddl_extras.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/added_keys.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/binary.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/dynamic.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/time_zones.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/cursors.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/schemas.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/collection_types.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/numeric_hashing.py $(abspath $(PYTHON_MODULE))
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
	$(PYTHON) tests/vector_ann.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/windows.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/ranking.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/nearby.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/analytics.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/candidates.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/pushdown.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/view_merge.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/vector_index.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/named_parameters.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/period_index.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/gql.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/gql_graph_types.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/storage_policy.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/columnar_types.py $(abspath $(PYTHON_MODULE)) 12
	$(PYTHON) tests/json_edit.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/document.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/aggregate.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/cross_model.py $(abspath $(PYTHON_MODULE)) 2
	$(PYTHON) tests/history_index.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/explain_costs.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/index_advice.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/ledger.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/ledger_updatable.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/arrow.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/internal_values.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/gql_changes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/incremental.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/unique_join.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/index_joins.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/key_prefixes.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/disjunctions.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/fast_comparisons.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/exact_arithmetic.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/key_layout.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/cql.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/blocks.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/cqlwire.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/mongowire.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/rediswire.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/write_behind.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/mdx.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/mixed_keys.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/temporal_fk.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/time_series.py $(abspath $(PYTHON_MODULE))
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
	$(PYTHON) tests/bm25.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/two_hop_random.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/settings.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/server.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/io_threads.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/engine_threads.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/engine_writes.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/sync_thread.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/power-loss.so)
	$(PYTHON) tests/pool.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/prepared_waits.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/transaction_memory.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/server_profile.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/background_server.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/vacuum_server.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/pgoutput.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/debezium.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/standby_log.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/online_index.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/failover.py $(abspath $(BUILD_DIR)/dsadb) 1
	$(PYTHON) tests/shapes.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/result_names.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/bitwise.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/pg_functions.py $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/pg_intervals.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/dialect_dates.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/pg_regex.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/shell.py $(abspath $(BUILD_DIR)/dsadb)

check-headers: | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude -c tests/header.c -o $(BUILD_DIR)/header.o

# This profile has no command-line, wire server, OpenSSL or Python prerequisite.
.PHONY: embedded test-embedded
embedded: $(BUILD_DIR)/libdsadb.a $(BUILD_DIR)/embedded check-headers

test-embedded: embedded test-postings test-compress test-simd test-crc test-cipher test-pack test-jsonb test-window-hybrid $(BUILD_DIR)/test-db $(BUILD_DIR)/test-kv $(BUILD_DIR)/test-graph-partition $(BUILD_DIR)/test-graph-routes $(BUILD_DIR)/test-sort-io $(BUILD_DIR)/test-snapshot-io $(BUILD_DIR)/test-live-io $(BUILD_DIR)/test-wal-crash $(BUILD_DIR)/test-graph-topology \
  $(BUILD_DIR)/test-pool
	./$(BUILD_DIR)/test-db
	rm -rf $(BUILD_DIR)/test-pool.db
	./$(BUILD_DIR)/test-pool $(BUILD_DIR)/test-pool.db
	rm -rf $(BUILD_DIR)/test-pool.db
	./$(BUILD_DIR)/test-kv
	./$(BUILD_DIR)/test-graph-partition
	./$(BUILD_DIR)/test-graph-routes
	./$(BUILD_DIR)/test-graph-topology
	./$(BUILD_DIR)/test-sort-io
	./$(BUILD_DIR)/test-snapshot-io
	./$(BUILD_DIR)/test-live-io
	./$(BUILD_DIR)/test-wal-crash
	./$(BUILD_DIR)/embedded

test: all test-embedded test-hybrid-reference $(BUILD_DIR)/test-sqlcli
	./$(BUILD_DIR)/test-sqlcli
	./$(BUILD_DIR)/dsadb < examples/demo.sql

.PHONY: test-json-dump
test-json-dump: $(BUILD_DIR)/dsadb
	$(PYTHON) tests/sql_json_dump.py $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-json-array
test-json-array: $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb.so
	$(PYTHON) tests/sql_json_array.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-json-object
test-json-object: $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb.so
	$(PYTHON) -B tests/sql_json_object.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-json-format
test-json-format: $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb.so
	$(PYTHON) -B tests/sql_json_format.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-json-serialize
test-json-serialize: $(BUILD_DIR)/dsadb $(BUILD_DIR)/libdsadb.so
	$(PYTHON) -B tests/sql_json_serialize.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-dump-expratomic
test-dump-expratomic: $(BUILD_DIR)/dsadb
	$(PYTHON) -B tests/dump_expratomic.py $(abspath $(BUILD_DIR)/dsadb)

.PHONY: test-dump-constraints
test-dump-constraints: $(BUILD_DIR)/dsadb
	$(PYTHON) -B tests/dump_constraints.py $(abspath $(BUILD_DIR)/dsadb)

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
	cd tests && $(PYTHON) prefix_ranges.py $(abspath $(BUILD_DIR)/libdsadb.so)
	cd tests && $(PYTHON) key_lists.py $(abspath $(BUILD_DIR)/libdsadb.so)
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
	cd tests && $(PYTHON) sql_json.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)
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
	$(MAKE) test-release-core

# Every database gets a buffer pool and every row it may evict leaves at
# every safe point (evict.c): the read paths all run through evicted rows.
test-torture: all $(BUILD_DIR)/test-db $(BUILD_DIR)/test-sqlcli $(BUILD_DIR)/test-live-io
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-db
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-sqlcli
	DSADB_EVICT_TORTURE=1 ./$(BUILD_DIR)/test-live-io
	DSADB_EVICT_TORTURE=1 $(MAKE) test-differential

# Every live store encrypted (DSADB_TEST_KEY: the key of every store
# made without one, cipher.c's pages under data, log, index and heap):
# the C suites, the live-store fault cases and test-python's suites.
test-encrypted: all $(PYTHON_MODULE) $(BUILD_DIR)/test-db $(BUILD_DIR)/test-sqlcli $(BUILD_DIR)/test-live-io \
                $(BUILD_DIR)/test-wal-crash
	DSADB_TEST_KEY=dsadb-test ./$(BUILD_DIR)/test-db
	DSADB_TEST_KEY=dsadb-test ./$(BUILD_DIR)/test-sqlcli
	DSADB_TEST_KEY=dsadb-test ./$(BUILD_DIR)/test-live-io
	./$(BUILD_DIR)/test-wal-crash
	DSADB_TEST_KEY=dsadb-test $(MAKE) test-python

# Every live store made with compressed pages (DSADB_TEST_COMPRESS:
# pack.c's map and records under every data file); with DSADB_TEST_KEY
# set as well, compressed and encrypted.
test-compressed: all $(PYTHON_MODULE) $(BUILD_DIR)/test-db $(BUILD_DIR)/test-sqlcli $(BUILD_DIR)/test-live-io \
                 $(BUILD_DIR)/test-wal-crash $(BUILD_DIR)/test-pack
	./$(BUILD_DIR)/test-pack
	DSADB_TEST_COMPRESS=1 ./$(BUILD_DIR)/test-db
	DSADB_TEST_COMPRESS=1 ./$(BUILD_DIR)/test-sqlcli
	DSADB_TEST_COMPRESS=1 ./$(BUILD_DIR)/test-live-io
	./$(BUILD_DIR)/test-wal-crash
	DSADB_TEST_COMPRESS=1 $(MAKE) test-python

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
	install -m 0644 include/db_arrow.h $(DESTDIR)$(PREFIX)/include/db_arrow.h
	install -m 0644 $(BUILD_DIR)/libdsadb-cli.a $(DESTDIR)$(PREFIX)/lib/libdsadb-cli.a
	install -m 0644 include/sqlcli.h $(DESTDIR)$(PREFIX)/include/sqlcli.h

clean:
	rm -rf $(BUILD_DIR)

.PHONY: test-graph-reference test-graph test-graph-topology
test-graph-reference:
	$(PYTHON) tests/graph_reference.py

# Graph scripts import dsadb and the examples/ helpers from these paths.
GRAPH_RUN = PYTHONPATH="$(abspath $(BUILD_DIR)/python):$(CURDIR)" $(PYTHON) -B

test-graph-topology: $(BUILD_DIR)/test-graph-topology $(PYTHON_MODULE)
	./$(BUILD_DIR)/test-graph-topology
	$(GRAPH_RUN) tests/graph_topology.py

test-graph: test-graph-catalog test-graph-topology $(PYTHON_MODULE) $(BUILD_DIR)/dsadb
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

# The named query API resolves SQL property graph definitions at each call.
.PHONY: test-graph-named
test-graph-named: $(PYTHON_MODULE)
	$(GRAPH_RUN) tests/graph_named.py

$(BUILD_DIR)/graph_named.o $(BUILD_DIR)/sql.o $(BUILD_DIR)/db.o: src/graph_match.h
test-graph: test-graph-named test-graph-table test-graph-dump test-graph-inspect test-graph-properties

.PHONY: test-graph-properties
test-graph-properties: $(PYTHON_MODULE) $(BUILD_DIR)/dsadb $(BUILD_DIR)/test-graph-properties
	./$(BUILD_DIR)/test-graph-properties
	$(GRAPH_RUN) tests/graph_properties.py $(abspath $(BUILD_DIR)/dsadb)

$(BUILD_DIR)/test-graph-properties: tests/graph_properties.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-graph-inspect
test-graph-inspect: $(PYTHON_MODULE) $(BUILD_DIR)/dsadb $(BUILD_DIR)/test-graph-catalog $(BUILD_DIR)/test-graph-inspect
	./$(BUILD_DIR)/test-graph-inspect
	$(GRAPH_RUN) tests/graph_inspect.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/test-graph-catalog)

$(BUILD_DIR)/test-graph-inspect: tests/graph_inspect.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-graph-dump
test-graph-dump: $(PYTHON_MODULE) $(BUILD_DIR)/dsadb $(BUILD_DIR)/test-graph-catalog $(BUILD_DIR)/test-graph-dump-auth
	./$(BUILD_DIR)/test-graph-dump-auth
	$(GRAPH_RUN) tests/graph_dump.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/test-graph-catalog)

$(BUILD_DIR)/test-graph-dump-auth: tests/graph_dump_auth.c $(BUILD_DIR)/libdsadb.a src/internal.h include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-graph-table
test-graph-table: $(PYTHON_MODULE) $(BUILD_DIR)/test-graph-table $(BUILD_DIR)/dsadb
	./$(BUILD_DIR)/test-graph-table
	$(GRAPH_RUN) tests/graph_table.py
	$(PYTHON) tests/graph_quantified.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/graph_adjacency.py $(abspath $(PYTHON_MODULE)) $(abspath $(BUILD_DIR)/dsadb)
	$(PYTHON) tests/graph_edge_groups.py $(abspath $(PYTHON_MODULE))

$(BUILD_DIR)/test-graph-table: tests/graph_table.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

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
SEEDS ?= 40
FIRST ?= 1
.PHONY: test-two-hop
test-two-hop: $(PYTHON_MODULE)
	$(PYTHON) tests/two_hop_random.py $(abspath $(PYTHON_MODULE)) $(SEEDS) $(FIRST)

test-hybrid: test-window-hybrid test-hybrid-reference test-hybrid-indexes $(PYTHON_MODULE) $(BUILD_DIR)/libdsadb.so
	$(PYTHON) tests/hybrid.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/windows.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/ranking.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/nearby.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/hybrid/analytics.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/snapshot_fk.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/snapshot_search.py $(abspath $(BUILD_DIR)/libdsadb.so)
	$(PYTHON) tests/snapshot_pushdown.py $(abspath $(BUILD_DIR)/libdsadb.so)

bench-hybrid: $(PYTHON_MODULE)
	$(PYTHON) bench/hybrid.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

# Isolate v2 checks for local development.
.PHONY: test-paged-secondary bench-paged-secondary
test-paged-secondary: test-postings $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/paged_secondary.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_typed.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_text.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_unique_probes.py $(abspath $(PYTHON_MODULE))

bench-paged-secondary: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/paged_secondary.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

.PHONY: bench-paged-typed
bench-paged-typed: $(PYTHON_MODULE)
	$(PYTHON) bench/paged_typed.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

.PHONY: test-indexed bench-indexed
test-indexed: test-paged-secondary $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/indexed_snapshot.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-indexed: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/indexed.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

$(BUILD_DIR)/test-paged-expr: tests/paged_expr.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) -Iinclude $(LDFLAGS) \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-paged-expr
test-paged-expr: $(BUILD_DIR)/dsadb $(BUILD_DIR)/test-paged-expr $(PYTHON_MODULE)
	$(PYTHON) -B tests/paged_expr.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/test-paged-expr) $(abspath $(PYTHON_MODULE))

.PHONY: test-paged-layout
test-paged-layout: $(BUILD_DIR)/dsadb $(BUILD_DIR)/test-paged-expr $(PYTHON_MODULE)
	$(PYTHON) -B tests/paged_layout.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(BUILD_DIR)/test-paged-expr) $(abspath $(PYTHON_MODULE))

.PHONY: test-live-index bench-live-index
test-live-index: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/live_index.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))

bench-live-index: $(BUILD_DIR)/dsadb
	$(PYTHON) bench/live_index.py --binary $(abspath $(BUILD_DIR)/dsadb) $(BENCH_ARGS)

$(BUILD_DIR)/test-paged-undo-io: tests/paged_undo_io.c $(BUILD_DIR)/libdsadb.a include/db.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(STRICT_CFLAGS) $(INCLUDES) $(LDFLAGS) \
	  -Wl,--wrap=ds_page_store_write,--wrap=ds_page_store_read \
	  -o $@ $< $(BUILD_DIR)/libdsadb.a $(DSA_LIBS) $(THREAD_LIBS)

.PHONY: test-paged-undo
test-paged-undo: $(PYTHON_MODULE) $(BUILD_DIR)/test-paged-undo-io
	$(PYTHON) tests/paged_undo.py $(abspath $(PYTHON_MODULE))
	@set -e; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; $(BUILD_DIR)/test-paged-undo-io "$$dir/db"

.PHONY: test-paged-writer bench-paged-writer
test-paged-writer: test-paged-undo $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(PYTHON) tests/paged_writer.py $(abspath $(BUILD_DIR)/dsadb) $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_bigint.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_batches.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_tail.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/online_compaction.py $(abspath $(PYTHON_MODULE))
	$(PYTHON) tests/paged_runs.py $(abspath $(PYTHON_MODULE))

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
	$(PYTHON) tests/kv_values.py $(abspath $(PYTHON_MODULE))

bench-kv: $(PYTHON_MODULE)
	$(PYTHON) bench/kv.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

.PHONY: bench-kv-multi
bench-kv-multi: $(PYTHON_MODULE)
	$(PYTHON) bench/kv_multi.py --module $(abspath $(PYTHON_MODULE)) $(BENCH_ARGS)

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

# Run the same workload through the SQL, graph, search and KV surfaces.
.PHONY: test-multimodel
test-multimodel: $(PYTHON_MODULE)
	$(GRAPH_RUN) tests/multimodel_atomic.py
	$(GRAPH_RUN) tests/multimodel_named.py
	$(GRAPH_RUN) tests/multimodel_labeled.py

# Isolated loopback, without psycopg, psql, or Unix-domain sockets.
.PHONY: test-server-tcp
test-server-tcp: $(BUILD_DIR)/dsadb
	$(PYTHON) -B tests/tcp_replication_smoke.py $(abspath $(BUILD_DIR)/dsadb)

# Uses optional psycopg, unlike the TCP release smoke above.
.PHONY: test-bench-dsadb-tcp
test-bench-dsadb-tcp: $(BUILD_DIR)/dsadb
	$(PYTHON) -B tests/tcp_benchmark.py $(abspath $(BUILD_DIR)/dsadb)

# CLI export/import of a single committed graph, JSON and key-map workload.
.PHONY: test-multimodel-dump
test-multimodel-dump: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(GRAPH_RUN) tests/multimodel_dump.py $(abspath $(BUILD_DIR)/dsadb)

# Single-transaction CLI replay, graph metadata and mixed indexes.
.PHONY: test-atomic-indexed-restore
test-atomic-indexed-restore: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(GRAPH_RUN) tests/atomic_indexed_restore.py $(abspath $(BUILD_DIR)/dsadb)

# Roles, graph properties and validated foreign keys across CLI replay.
.PHONY: test-atomic-fk-restore
test-atomic-fk-restore: $(BUILD_DIR)/dsadb $(PYTHON_MODULE)
	$(GRAPH_RUN) tests/atomic_fk_restore.py $(abspath $(BUILD_DIR)/dsadb)

# Targeted release gates; broad differential, sanitizer and Nix suites
# remain separate. Individual failures propagate through Make.
.PHONY: test-release-core
test-release-core: test-conformance test-graph-catalog test-graph-named \
  test-graph-table test-graph-inspect test-graph-properties test-graph-dump \
  test-dump-to test-dump-expratomic test-dump-constraints test-paged-expr \
  test-paged-layout test-json-dump test-json-array test-json-object test-json-format \
  test-json-serialize test-arrow-stream test-vector-ann test-vector-ann-python test-vector-roundtrip test-kv \
  test-multimodel test-multimodel-dump test-atomic-indexed-restore \
  test-atomic-fk-restore test-server-tcp $(BUILD_DIR)/libdsadb.so
	$(PYTHON) -B tests/sql_json.py $(abspath $(BUILD_DIR)/libdsadb.so) $(abspath $(BUILD_DIR)/dsadb)

