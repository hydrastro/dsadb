{
  description = "DSA DB: an embedded SQL engine in C89";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/3109eaae18e09d0b8aef23dc2579e7d94b8d4b4e";
    dsa-src = {
      url = "github:hydrastro/dsa/89d67ce1417fa0e2f115034e9b329c5fc9841486";
      flake = false;
    };
  };

  outputs = { self, nixpkgs, dsa-src }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
      pkgsFor = system: import nixpkgs { inherit system; };
      # No version numbers: the library names the commit it was built from.
      commit = self.shortRev or (self.dirtyShortRev or "unknown");
    in {
      packages = forAllSystems (system:
        let
          pkgs = pkgsFor system;
          packages = self.packages.${system};
          benchScripts = pkgs.lib.cleanSourceWith {
            src = ./bench;
            filter = path: type: type == "regular" &&
              (pkgs.lib.hasSuffix ".py" path || pkgs.lib.hasSuffix ".sh" path);
          };
          # The benchmarks use the compiled module; DSADB_ADAPTER=ctypes selects ctypes.
          modulePath = "export PYTHONPATH=${packages.dsadb-python}/${pkgs.python3.sitePackages}\${PYTHONPATH:+:$PYTHONPATH}";
          parallelBench = python: pkgs.writeShellApplication {
            name = "dsadb-benchmark-parallel";
            runtimeInputs = [ python ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_LIB=${packages.dsadb}/lib/libdsadb.so
              ${modulePath}
              exec python ${benchScripts}/parallel.py "$@"
            '';
          };
          runner = mode:
            let
              postgres = builtins.elem mode [ "all" "servers" "durable" "quick" "postgres" ];
              maria = builtins.elem mode [ "all" "servers" "durable" "quick" "mariadb" ];
              python = if postgres || maria then pkgs.python3.withPackages
                (ps: pkgs.lib.optional postgres ps.psycopg ++ pkgs.lib.optional maria ps.pymysql)
                else pkgs.python3;
            in pkgs.writeShellApplication {
              name = "dsadb-benchmark-${mode}";
              runtimeInputs = [ pkgs.coreutils pkgs.bash python ]
                ++ pkgs.lib.optional (mode == "native" || mode == "all") packages.nativeBench
                ++ pkgs.lib.optional postgres pkgs.postgresql
                ++ pkgs.lib.optional maria pkgs.mariadb;
              text = ''
                export BENCH_MODE=${mode}
                export BENCH_SRC=${benchScripts}
                export DSADB_LIB=${packages.dsadb}/lib/libdsadb.so
                ${modulePath}
                ${pkgs.lib.optionalString maria "export MARIADB_BASE=${pkgs.mariadb}"}
                ${builtins.readFile ./bench/run.sh}
              '';
            };
        in rec {
          dsa = pkgs.stdenv.mkDerivation {
            pname = "dsa";
            version = "0-89d67ce1417f";
            src = dsa-src;
            strictDeps = true;
            nativeBuildInputs = [ pkgs.gnumake ];
            enableParallelBuilding = true;
            installPhase = ''
              runHook preInstall
              make install PREFIX="$out"
              runHook postInstall
            '';
            meta.platforms = systems;
          };

          dsadb = pkgs.stdenv.mkDerivation {
            pname = "dsadb";
            version = "0-${commit}";
            src = pkgs.lib.cleanSourceWith {
              src = ./.;
              filter = path: type:
                pkgs.lib.cleanSourceFilter path type &&
                !(builtins.elem (baseNameOf path) [ "build" "deps" "result" ]);
            };
            strictDeps = true;
            nativeBuildInputs = [ pkgs.gnumake pkgs.pkg-config ];
            # The server's TLS (make TLS=1): OpenSSL, found by pkg-config.
            buildInputs = [ pkgs.openssl ];
            # Named time zones read tzdata's files where the system has none.
            makeFlags = [ "TLS=1" "DSADB_TZDIR=${pkgs.tzdata}/share/zoneinfo" "DSADB_COMMIT=${commit}" ];
            nativeCheckInputs = [ pkgs.python3 ];
            DSA_CFLAGS = "-I${dsa}/include";
            DSA_LIBS = "${dsa}/lib/libdsa.a -lm";
            enableParallelBuilding = true;
            doCheck = true;
            checkPhase = ''
              runHook preCheck
              export TZDIR=${pkgs.tzdata}/share/zoneinfo
              make test test-differential
              runHook postCheck
            '';
            installPhase = ''
              runHook preInstall
              make install PREFIX="$out"
              runHook postInstall
            '';
            meta = {
              platforms = systems;
              mainProgram = "dsadb";
            };
          };
          # Same SQL core, compiled independently of the server and its dependencies.
          dsadb-embedded = pkgs.stdenv.mkDerivation {
            pname = "dsadb-embedded";
            inherit (dsadb) version src;
            strictDeps = true;
            nativeBuildInputs = [ pkgs.gnumake ];
            DSA_CFLAGS = "-I${dsa}/include";
            DSA_LIBS = "${dsa}/lib/libdsa.a -lm";
            makeFlags = [ "TLS=0" "DSADB_TZDIR=${pkgs.tzdata}/share/zoneinfo" "DSADB_COMMIT=${commit}" ];
            buildFlags = [ "embedded" ];
            enableParallelBuilding = true;
            doCheck = true;
            checkTarget = "test-embedded";
            preCheck = ''
              export TZDIR=${pkgs.tzdata}/share/zoneinfo
            '';
            installPhase = ''
              runHook preInstall
              install -Dm644 include/db.h "$out/include/db.h"
              install -Dm644 build/libdsadb.a "$out/lib/libdsadb.a"
              mkdir -p "$out/lib/pkgconfig"
              cat > "$out/lib/pkgconfig/dsadb.pc" <<EOF
              Name: dsadb
              Description: Embedded DSADB SQL engine
              Version: ${dsadb.version}
              Cflags: -I$out/include
              Libs: -L$out/lib -ldsadb ${dsa}/lib/libdsa.a -lm -pthread
              EOF
              runHook postInstall
            '';
            meta.platforms = systems;
          };

          # import dsadb: the CPython extension, linked with the static library.
          dsadb-python = pkgs.stdenv.mkDerivation {
            pname = "python3-dsadb";
            version = dsadb.version;
            src = ./bindings/python;
            strictDeps = true;
            nativeBuildInputs = [ pkgs.python3 ];
            dontConfigure = true;
            buildPhase = ''
              runHook preBuild
              suffix=$(python3 -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')
              include=$(python3 -c 'import sysconfig; print(sysconfig.get_paths()["include"])')
              $CC -O2 -fPIC -shared -I${dsadb}/include -I"$include" dsadb_module.c \
                ${dsadb}/lib/libdsadb.a ${dsa}/lib/libdsa.a -lm -o "dsadb$suffix"
              runHook postBuild
            '';
            installPhase = ''
              runHook preInstall
              mkdir -p "$out/${pkgs.python3.sitePackages}"
              cp dsadb*.so "$out/${pkgs.python3.sitePackages}/"
              runHook postInstall
            '';
            meta.platforms = systems;
          };

          # Local development build without test execution.
           dsadb-fast = dsadb.overrideAttrs (_: {
             doCheck = false;
           });

           # Native regression tests only.
           dsadb-native = dsadb.overrideAttrs (_: {
             doCheck = true;

             checkPhase = ''
               runHook preCheck
               export TZDIR=${pkgs.tzdata}/share/zoneinfo
               make test
               runHook postCheck
             '';
           });

          nativeBench = pkgs.stdenv.mkDerivation {
            pname = "dsadb-native-benchmark";
            version = dsadb.version;
            src = ./bench/embedded.c;
            dontUnpack = true;
            buildInputs = [ dsadb pkgs.sqlite ];
            buildPhase = ''
              $CC -std=c89 -pedantic-errors -Wall -Wextra -Werror -O2 -x c "$src" -ldsadb -o dsadb-bench
              $CC -std=c89 -pedantic-errors -Wall -Wextra -Werror -O2 -DUSE_SQLITE -x c "$src" -lsqlite3 -o sqlite-bench
            '';
            installPhase = ''
              mkdir -p "$out/bin"
              cp dsadb-bench sqlite-bench "$out/bin"
            '';
          };
          benchmark = runner "native";
          benchmark-servers = runner "servers";
          benchmark-durable = runner "durable";
          benchmark-postgres = runner "postgres";
          benchmark-mariadb = runner "mariadb";
          benchmark-all = runner "all";
          bench = benchmark-all;
          benchmark-indexed = pkgs.writeShellApplication {
            name = "dsadb-benchmark-indexed";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              exec python ${benchScripts}/indexed.py "$@"
            '';
          };
          benchmark-paged-secondary = pkgs.writeShellApplication {
            name = "dsadb-benchmark-paged-secondary";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              exec python ${benchScripts}/paged_secondary.py "$@"
            '';
          };
          benchmark-paged-unique = pkgs.writeShellApplication {
            name = "dsadb-benchmark-paged-unique";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              exec python ${benchScripts}/paged_unique.py "$@"
            '';
          };
          benchmark-live-index = pkgs.writeShellApplication {
            name = "dsadb-benchmark-live-index";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              exec python ${benchScripts}/live_index.py "$@"
            '';
          };
          benchmark-paged-writer = pkgs.writeShellApplication {
            name = "dsadb-benchmark-paged-writer";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              exec python ${benchScripts}/paged_writer.py "$@"
            '';
          };
          benchmark-window-hybrid = pkgs.stdenv.mkDerivation {
            pname = "dsadb-benchmark-window-hybrid";
            version = dsadb.version;
            src = ./bench/window_hybrid.c;
            dontUnpack = true;
            buildInputs = [ dsadb ];
            buildPhase = ''
              $CC -std=c89 -pedantic-errors -Wall -Wextra -Werror -O2 -x c "$src" -ldsadb -o dsadb-benchmark-window-hybrid
            '';
            installPhase = ''
              install -Dm755 dsadb-benchmark-window-hybrid "$out/bin/dsadb-benchmark-window-hybrid"
            '';
            meta.mainProgram = "dsadb-benchmark-window-hybrid";
          };
          benchmark-window-skew = pkgs.writeShellApplication {
            name = "dsadb-benchmark-window-skew";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              exec python ${benchScripts}/window_skew.py "$@"
            '';
          };
          benchmark-window-clients = pkgs.writeShellApplication {
            name = "dsadb-benchmark-window-clients";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_LIBPQ=${pkgs.lib.getLib (pkgs.libpq or pkgs.postgresql)}/lib/libpq.so.5
              exec python ${benchScripts}/window_clients.py "$@"
            '';
          };
          benchmark-hybrid = pkgs.writeShellApplication {
            name = "dsadb-benchmark-hybrid";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/hybrid.py "$@"
            '';
          };
          benchmark-graph = pkgs.writeShellApplication {
            name = "dsadb-benchmark-graph";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/graph_traversal.py "$@"
            '';
          };
          benchmark-graph-batch = pkgs.writeShellApplication {
            name = "dsadb-benchmark-graph-batch";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/graph_batch.py "$@"
            '';
          };
          benchmark-paged-spill = pkgs.writeShellApplication {
            name = "dsadb-benchmark-paged-spill";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/paged_spill.py "$@"
            '';
          };
          benchmark-live-views = pkgs.writeShellApplication {
            name = "dsadb-benchmark-live-views";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/live_views.py "$@"
            '';
          };
          benchmark-kv = pkgs.writeShellApplication {
            name = "dsadb-benchmark-kv";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/kv.py "$@"
            '';
          };
          benchmark-ranges = pkgs.writeShellApplication {
            name = "dsadb-benchmark-ranges";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/ranges.py "$@"
            '';
          };
          benchmark-expiry = pkgs.writeShellApplication {
            name = "dsadb-benchmark-expiry";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              ${modulePath}
              export DSADB_REVISION="${self.rev or (self.dirtyRev or "source-archive")}"
              export DSADB_DSA_REVISION="${dsa-src.rev}"
              export DSADB_COMPILER="${pkgs.stdenv.cc.name}"
              export DSADB_BUILD_FLAGS="Makefile defaults, TLS=1, Nix stdenv"
              exec python ${benchScripts}/expiry.py "$@"
            '';
          };
          benchmark-parallel = parallelBench pkgs.python3;
          benchmark-tcp = parallelBench (pkgs.python3.withPackages (ps: [ ps.psycopg ps.pymysql ]));
          benchmark-subqueries = pkgs.writeShellApplication {
            name = "dsadb-benchmark-subqueries";
            runtimeInputs = [ pkgs.python3 ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              exec python ${benchScripts}/subqueries.py "$@"
            '';
          };
          benchmark-scaling = pkgs.writeShellApplication {
            name = "dsadb-benchmark-scaling";
            runtimeInputs = [ pkgs.bash pkgs.coreutils pkgs.postgresql pkgs.mariadb
              (pkgs.python3.withPackages (ps: [ ps.psycopg ps.pymysql ])) ];
            text = ''
              export DSADB_BIN=${packages.dsadb}/bin/dsadb
              export DSADB_LIB=${packages.dsadb}/lib/libdsadb.so
              ${modulePath}
              export MARIADB_BASE=${pkgs.mariadb}
              export DSADB_SETUP_LOCAL_SERVERS=1
              exec python ${benchScripts}/parallel.py --engines dsadb sqlite postgres mariadb "$@"
            '';
          };
          # Every workload against every engine in one run: private
          # PostgreSQL and MariaDB servers, the native C harness, reports.
          benchmark-complete = pkgs.writeShellApplication {
            name = "dsadb-benchmark-complete";
            runtimeInputs = [ pkgs.bash pkgs.coreutils pkgs.postgresql pkgs.mariadb packages.nativeBench
              (pkgs.python3.withPackages (ps: [ ps.psycopg ps.pymysql ])) ];
            text = ''
              export BENCH_SRC=${benchScripts}
              export DSADB_LIB=${packages.dsadb}/lib/libdsadb.so
              ${modulePath}
              export MARIADB_BASE=${pkgs.mariadb}
              export DSADB_NATIVE_BENCH=${packages.nativeBench}/bin/dsadb-bench
              export SQLITE_NATIVE_BENCH=${packages.nativeBench}/bin/sqlite-bench
              exec bash ${benchScripts}/complete.sh "$@"
            '';
          };
          benchmark-release = pkgs.writeShellApplication {
            name = "dsadb-benchmark-release";
            text = ''
              exec ${packages.benchmark-complete}/bin/dsadb-benchmark-complete --require-servers "$@"
            '';
          };
          benchmark-embedded = runner "embedded";
          benchmark-quick = runner "quick";
          default = dsadb;
        });

      checks = forAllSystems (system: {
        embedded = self.packages.${system}.dsadb-embedded;
        c89-sql = self.packages.${system}.dsadb;
      });

      apps = forAllSystems (system: {
        default = {
          type = "app";
          meta.description = "DSA DB embedded SQL command line";
          program = "${self.packages.${system}.dsadb}/bin/dsadb";
        };
      });

      devShells = forAllSystems (system:
        let
          pkgs = pkgsFor system;
          dsa = self.packages.${system}.dsa;
        in {
          default = pkgs.mkShell {
            packages = [ pkgs.gnumake pkgs.git pkgs.python3 pkgs.gdb pkgs.valgrind pkgs.sqlite ];
            DSA_CFLAGS = "-I${dsa}/include";
            DSA_LIBS = "${dsa}/lib/libdsa.a -lm";
          };
        });
    };
}
