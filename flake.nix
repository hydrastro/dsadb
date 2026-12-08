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
    in {
      packages = forAllSystems (system:
        let pkgs = pkgsFor system;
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
            version = "0.17.0";
            src = pkgs.lib.cleanSourceWith {
              src = ./.;
              filter = path: type:
                pkgs.lib.cleanSourceFilter path type &&
                !(builtins.elem (baseNameOf path) [ "build" "deps" "result" ]);
            };
            strictDeps = true;
            nativeBuildInputs = [ pkgs.gnumake ];
            nativeCheckInputs = [ pkgs.python3 ];
            DSA_CFLAGS = "-I${dsa}/include";
            DSA_LIBS = "${dsa}/lib/libdsa.a -lm";
            enableParallelBuilding = true;
            doCheck = true;
            checkPhase = ''
              runHook preCheck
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
          benchmark = pkgs.stdenv.mkDerivation {
            pname = "dsadb-embedded-benchmark";
            version = dsadb.version;
            src = ./.;
            buildInputs = [ dsadb dsa pkgs.sqlite ];
            buildPhase = ''
              $CC -O2 bench/embedded.c -ldsadb -o dsadb-bench
              $CC -O2 -DUSE_SQLITE bench/embedded.c -lsqlite3 -o sqlite-bench
            '';
            installPhase = ''
              mkdir -p $out/bin
              cp dsadb-bench sqlite-bench $out/bin
              cat > $out/bin/run-bench <<EOF
              #!${pkgs.runtimeShell}
              set -eu
              $out/bin/dsadb-bench > dsadb-native.jsonl
              $out/bin/sqlite-bench > sqlite-native.jsonl
              ${pkgs.python3}/bin/python ${./bench/plot.py} embedded.svg dsadb-native.jsonl sqlite-native.jsonl
              ${pkgs.python3}/bin/python ${./bench/plot.py} embedded-p95.svg dsadb-native.jsonl sqlite-native.jsonl --p95
              EOF
              chmod +x $out/bin/run-bench
            '';
            meta.mainProgram = "run-bench";
          };
          benchmark-servers = pkgs.writeShellApplication {
            name = "benchmark-servers";
            runtimeInputs = [ pkgs.postgresql pkgs.mariadb pkgs.coreutils
              (pkgs.python3.withPackages (ps: [ ps.psycopg ps.pymysql ])) ];
            text = ''
              export BENCH_SRC=${./bench}
              export DSADB_LIB=${dsadb}/lib/libdsadb.so
              export MARIADB_BASE=${pkgs.mariadb}
              ${builtins.readFile ./bench/servers.sh}
            '';
          };
          default = dsadb;
        });

      checks = forAllSystems (system: {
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
