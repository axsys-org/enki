{
  description = "enki C library project with Nix, Make, Greatest, theft, and libFuzzer";

  inputs = {
    # Share nogfx's nixpkgs so Linux builds link a single glibc alongside SDL3/HarfBuzz.
    nixpkgs.follows = "nogfx/nixpkgs";
    flake-utils.url = "github:numtide/flake-utils";
    treefmt-nix = {
      url = "github:numtide/treefmt-nix";
      inputs.nixpkgs.follows = "nixpkgs";
    };
    reaver = {
      url = "github:axsys-org/shrine-plan/main";
      flake = false;
    };
    sljit = {
      url = "github:zherczeg/sljit/39c508d1b8fbae332d60c7450db20236913089da";
      flake = false;
    };
    # Keep its newer nixpkgs pin for Metal 4, SDL3 and HarfBuzz GPU support.
    nogfx.url = "github:axsys-org/no-gfx";
  };

  outputs = {
    self,
    nixpkgs,
    flake-utils,
    treefmt-nix,
    reaver,
    sljit,
    nogfx,
  }:
    flake-utils.lib.eachSystem [
      "x86_64-linux"
      "aarch64-linux"
      "aarch64-darwin"
    ] (
      system: let
        pkgs = import nixpkgs {inherit system;};
        lib = pkgs.lib;
        stdenv = pkgs.stdenv;
        # Upstream does not currently support aarch64-linux.
        nogfxPackages = nogfx.packages.${system} or {};
        # Upstream nogfx/harfbuzz-gpu checks invoke GPU/display devices that are
        # unavailable inside the Nix build sandbox; disable their checkPhase here.
        disableNogfxChecks = pkg:
          pkg.overrideAttrs (old: let
            patchHarfbuzz = p:
              if (p.pname or "") == "harfbuzz-gpu"
              then p.overrideAttrs (_: {doCheck = false;})
              else p;
          in {
            doCheck = false;
            buildInputs = map patchHarfbuzz (old.buildInputs or []);
            propagatedBuildInputs = map patchHarfbuzz (old.propagatedBuildInputs or []);
          });
        nogfxPkg =
          if nogfxPackages ? nogfx
          then disableNogfxChecks nogfxPackages.nogfx
          else null;
        graphicsInputs = lib.optionals (nogfxPkg != null) [nogfxPkg pkgs.freetype pkgs.icu];
        src = lib.fileset.toSource {
          root = ./.;
          fileset = lib.fileset.unions [
            ./.clang-format
            ./.clang-tidy
            ./Makefile
            ./pkg
            ./tests
            ./tools
            ./web
          ];
        };

        mesaBridge = pkgs.rustPlatform.buildRustPackage {
          pname = "enki-mesa";
          version = "0.1.0";
          src = lib.cleanSourceWith {
            src = ./pkg/mesa;
            filter = path: type: baseNameOf path != "target";
          };
          cargoLock = {
            lockFile = ./pkg/mesa/Cargo.lock;
            # libmesa is a git dependency at one commit (pkg/mesa/Cargo.toml).
            # Each of its crates has the hash of that one source.
            outputHashes = lib.genAttrs (map (name: "mesa-${name}-0.0.1") [
              "bytes"
              "core"
              "crypto"
              "flow"
              "identity"
              "jael"
              "keys"
              "lss"
              "noun"
              "pki"
              "transport"
              "urbit"
              "wire"
            ]) (_: "sha256-+KFKUM/6++JeNpGzjAgOKicP6qyLP0KOKnp6Yh2cT2s=");
          };
          __darwinAllowLocalNetworking = true;
          installPhase = ''
            runHook preInstall
            install -Dm644 target/${pkgs.stdenv.hostPlatform.rust.rustcTarget}/release/libenki_mesa.a $out/lib/libenki_mesa.a
            runHook postInstall
          '';
        };

        treefmtEval = treefmt-nix.lib.evalModule pkgs {
          projectRootFile = "flake.nix";
          programs.clang-format.enable = true;
          programs.alejandra.enable = true;
          programs.rustfmt.enable = true;
          programs.mdformat.enable = true;
          settings.formatter.clang-format.includes = [
            "*.c"
            "*.h"
            "*.cpp"
            "*.inc"
          ];
          settings.formatter.mdformat.includes = [
            "*.md"
          ];
          settings.formatter.alejandra.includes = [
            "*.nix"
          ];
        };

        compilerFor = buildType:
          if buildType == "coverage"
          then {
            stdenv = pkgs.gccStdenv;
            compiler = pkgs.gccStdenv.cc;
            cc = "gcc";
          }
          else if stdenv.isDarwin
          then {
            stdenv = pkgs.llvmPackages.stdenv;
            compiler = pkgs.llvmPackages.stdenv.cc;
            cc = "clang";
          }
          else if lib.elem buildType ["debug" "release"]
          then {
            stdenv = pkgs.gccStdenv;
            compiler = pkgs.gccStdenv.cc;
            cc = "gcc";
          }
          else {
            stdenv = pkgs.llvmPackages.stdenv;
            compiler = pkgs.llvmPackages.stdenv.cc;
            cc = "clang";
          };

        mkWithCompiler = buildType: let
          selected = compilerFor buildType;
        in
          import ./nix/mkenki.nix {
            inherit lib src sljit mesaBridge graphicsInputs;
            inherit (pkgs) gnumake curl gmp lmdb openssl libsodium libblake3 secp256k1 libwebsockets python3 criterion pkg-config;
            inherit (selected) stdenv compiler cc;
          };

        mkenki = buildType: let
          selected = compilerFor buildType;
          pgoMakeArgs =
            lib.optionalString (buildType == "pgo")
            (lib.concatStringsSep " " [
              "PGO_REAVER_SRC=${reaver}/src"
              "PGO_CC=${selected.compiler}/bin/${selected.cc}"
              "LLVM_PROFDATA=${pkgs.llvmPackages.llvm}/bin/llvm-profdata"
            ]);
        in
          (mkWithCompiler buildType {
            pname = "enki${lib.optionalString (buildType != "release") "-${buildType}"}";
            inherit buildType;
            makeArgs = pgoMakeArgs;
          }).overrideAttrs (_old: {
            installPhase = ''
              runHook preInstall
              make install BUILD_TYPE=${buildType} PREFIX=$out SLJIT_DEFAULT_DIR=${sljit} ${pgoMakeArgs}
              runHook postInstall
            '';
          });

        enkiRelease = mkenki "pgo";
        enkiReleaseNoPGO = mkenki "release";

        jplanDemo = stdenv.mkDerivation {
          pname = "enki-jplan-demo";
          version = "0.1.0";
          inherit src;

          nativeBuildInputs = [pkgs.nodejs];

          dontConfigure = true;

          buildPhase = ''
            runHook preBuild
            node web/compile-jplan-demo.mjs ${enkiReleaseNoPGO}/bin/wisp ${reaver}/src build/jplan-demo
            runHook postBuild
          '';

          installPhase = ''
            runHook preInstall
            mkdir -p $out
            cp -R build/jplan-demo/. $out/
            runHook postInstall
          '';
        };

        mkBinPackage = name: extraInstall:
          pkgs.runCommand "enki-${name}-0.1.0" {
            meta = {
              description = "${name} binary from enki";
              homepage = "https://github.com/axsys-org/enki";
              license = lib.licenses.mit;
              mainProgram = name;
              platforms = lib.platforms.unix;
            };
          } ''
            mkdir -p $out/bin
            ln -s ${enkiRelease}/bin/${name} $out/bin/${name}
            ${extraInstall}
          '';
        wispPackage = mkBinPackage "wisp" ''
          mkdir -p $out/share/enki/reaver
          cp -R ${reaver}/src $out/share/enki/reaver/src
        '';
        assemblerPackage = mkBinPackage "assembler" "";

        wasmPkgs = pkgs.pkgsCross.wasi32;
        enkiWasm = wasmPkgs.stdenv.mkDerivation {
          pname = "enki-wasm";
          version = "0.1.0";
          inherit src;

          nativeBuildInputs = [
            pkgs.gnumake
            pkgs.nodejs
            pkgs.python3
          ];

          dontConfigure = true;
          enableParallelBuilding = true;
          hardeningDisable = ["fortify" "fortify3"];

          buildPhase = ''
            runHook preBuild
            make BUILD_TYPE=wasm REAVER_SRC=${reaver}/src JPLAN_DEMO_DIR=${jplanDemo} lib wasm-browser
            runHook postBuild
          '';

          installPhase = ''
            runHook preInstall
            install -d $out/lib $out/include/axsys $out/include/plan $out/include/enki $out/share/enki/browser
            install -m 0644 build/wasm/lib/*.a $out/lib/
            install -m 0644 pkg/axsys/include/axsys/*.h $out/include/axsys/
            install -m 0644 pkg/plan/include/plan/*.h $out/include/plan/
            install -m 0644 pkg/enki/include/enki/*.h $out/include/enki/
            install -m 0644 build/wasm/browser/wisp.wasm $out/share/enki/browser/wisp.wasm
            install -m 0644 build/wasm/browser/reaver-src.json $out/share/enki/browser/reaver-src.json
            install -m 0644 web/wisp.html $out/share/enki/browser/wisp.html
            install -m 0644 web/wisp.js $out/share/enki/browser/wisp.js
            install -m 0644 web/jplan.html $out/share/enki/browser/jplan.html
            install -m 0644 web/jplan.js $out/share/enki/browser/jplan.js
            install -m 0644 web/jplan-host.mjs $out/share/enki/browser/jplan-host.mjs
            install -m 0644 web/wormhole-table.mjs $out/share/enki/browser/wormhole-table.mjs
            install -m 0644 web/silo-storage.mjs $out/share/enki/browser/silo-storage.mjs
            install -m 0644 web/silo-worker.mjs $out/share/enki/browser/silo-worker.mjs
            install -m 0644 web/silo-smoke.html $out/share/enki/browser/silo-smoke.html
            install -m 0644 web/silo-browser-smoke.mjs $out/share/enki/browser/silo-browser-smoke.mjs
            install -m 0755 web/reaver-bundle.mjs $out/share/enki/browser/reaver-bundle.mjs
            install -m 0755 web/wisp-devserver.mjs $out/share/enki/browser/wisp-devserver.mjs
            runHook postInstall
          '';

          meta = {
            description = "enki libraries and browser Wisp harness cross-compiled to wasm32-wasi modules";
            license = lib.licenses.mit;
            platforms = ["wasm32-wasi"];
          };
        };

        enkiWasmCheck = wasmPkgs.stdenv.mkDerivation {
          pname = "enki-wasm-check";
          version = "0.1.0";
          inherit src;

          nativeBuildInputs =
            [
              pkgs.gnumake
              pkgs.nodejs
              pkgs.python3
            ]
            ++ lib.optionals stdenv.isLinux [
              pkgs.playwright-driver.browsers
              pkgs.playwright-test
            ];

          PLAYWRIGHT_BROWSERS_PATH = lib.optionalString stdenv.isLinux "${pkgs.playwright-driver.browsers}";
          PLAYWRIGHT_SKIP_VALIDATE_HOST_REQUIREMENTS = "true";
          ENKI_PLAYWRIGHT_MODULE = lib.optionalString stdenv.isLinux "${pkgs.playwright-test}/lib/node_modules/playwright/index.mjs";

          dontConfigure = true;
          enableParallelBuilding = true;
          hardeningDisable = ["fortify" "fortify3"];

          buildPhase = ''
            runHook preBuild
            node web/silo-storage-test.mjs
            make BUILD_TYPE=wasm REAVER_SRC=${reaver}/src JPLAN_DEMO_DIR=${jplanDemo} lib wasm-test-binaries wasm-browser
            node web/run-wasm-tests.mjs build/wasm/tests/unit build/wasm/tests/property
            node web/wisp-smoke.mjs build/wasm/browser/wisp.wasm .
            ${lib.optionalString stdenv.isLinux ''
              ENKI_WASM_BROWSER=build/wasm/browser/wisp.wasm node web/silo-browser-test.mjs
            ''}
            runHook postBuild
          '';

          installPhase = ''
            runHook preInstall
            mkdir -p $out
            touch $out/passed
            runHook postInstall
          '';
        };

        mkCheckArgs = buildType: suffix: makeArgs:
          (mkWithCompiler buildType {
            pname = "enki-tests-${buildType}${suffix}";
            inherit buildType makeArgs;
            makeTarget = "test";
            installPackage = false;
          }).overrideAttrs (_old: {
            ENKI_TEST_FONT = "${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans.ttf";
            SDL_VIDEODRIVER = "dummy";
            ENKI_REAVER_SRC_DIR = "${reaver}/src";
            ENKI_REAVER_PLAN_DIR = "${reaver}/src/plan";
            # The HTTP tests talk to a loopback mock server; the Darwin
            # sandbox blocks even localhost without this.
            __darwinAllowLocalNetworking = true;
          });

        mkCheck = buildType: mkCheckArgs buildType "" "";
        /*
        no TSAN for macOS - causes occasional (nondeterministic) crashes in CI
        ASAN should be disabled until we fix bytecode lifecycles
        */
        # release: the only leg that runs the -O3 -DNDEBUG codegen that ships
        # (assert() and the PL_GC_FORBID accounting compile out there).
        testBuildTypes = ["debug" "ubsan" "release"];
        linuxTestBuildTypes = ["tsan"];
        testChecks =
          lib.listToAttrs
          (map
            (buildType: {
              name = "tests-${buildType}";
              value = mkCheck buildType;
            })
            testBuildTypes)
          // (lib.optionalAttrs (stdenv.hostPlatform.isLinux) (
            (lib.listToAttrs (map
              (buildType: {
                name = "tests-${buildType}";
                value = mkCheck buildType;
              })
              linuxTestBuildTypes))
            // {
              # Upstream compiler-rt 21.1.8 ASan hangs and TSan SIGSEGVs before
              # main() on macOS 26; keep both active on Linux.
              bundles-asan = mkWithCompiler "asan" {
                pname = "enki-bundles-asan";
                buildType = "asan";
                makeTarget = "test-bundle-suite";
                installPackage = false;
              };
              bundles-tsan = mkWithCompiler "tsan" {
                pname = "enki-bundles-tsan";
                buildType = "tsan";
                makeTarget = "test-bundle-suite";
                installPackage = false;
              };
            }
          ))
          // {
            # Keep bundle validation and executable/signing tests in sanitizer
            # legs (ASan/TSan run on Linux above).
            bundles-ubsan = mkWithCompiler "ubsan" {
              pname = "enki-bundles-ubsan";
              buildType = "ubsan";
              makeTarget = "test-bundle-suite";
              installPackage = false;
            };
            tests-release-sljit = mkCheckArgs "release" "-sljit" "SLJIT_DIR=${sljit}";
            tests-ubsan-sljit = mkCheckArgs "ubsan" "-sljit" "SLJIT_DIR=${sljit}";
            # YIELD_STRESS (spec §10.1): every depth-0 safepoint suspends
            tests-debug-yield-stress =
              mkCheckArgs "debug" "-yield-stress" "YIELD_STRESS=1";
            # GC_STRESS (DEVELOP.md): every pl_gc_reserve collects, so a
            # missing root fails deterministically instead of by luck
            tests-debug-gc-stress =
              mkCheckArgs "debug" "-gc-stress" "GC_STRESS=1";
          };

        coverageReport = (compilerFor "coverage").stdenv.mkDerivation {
          pname = "enki-coverage-report";
          version = "0.1.0";
          inherit src;

          nativeBuildInputs = [
            pkgs.gnumake
            pkgs.lcov
            pkgs.python3
            pkgs.pkg-config
          ];

          ENKI_TEST_FONT = "${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans.ttf";
          ENKI_REAVER_SRC_DIR = "${reaver}/src";
          ENKI_REAVER_PLAN_DIR = "${reaver}/src/plan";
          SDL_VIDEODRIVER = "dummy";
          NOGFX =
            if graphicsInputs == []
            then "0"
            else "1";
          buildInputs =
            [
              pkgs.curl
              pkgs.gmp
              pkgs.lmdb
              pkgs.openssl
              pkgs.libsodium
              pkgs.libblake3
              pkgs.secp256k1
              pkgs.libwebsockets
              pkgs.criterion
            ]
            ++ graphicsInputs
            # The Mesa library is Rust; on Darwin its standard library links
            # libiconv, which the GCC used for coverage does not bring.
            ++ lib.optionals stdenv.isDarwin [pkgs.libiconv];
          __darwinAllowLocalNetworking = true;

          dontConfigure = true;
          strictDeps = true;
          enableParallelBuilding = true;
          buildPhase = ''
            runHook preBuild
            make coverage BUILD_TYPE=coverage CC=${(compilerFor "coverage").compiler}/bin/${(compilerFor "coverage").cc} MESA_LIB=${mesaBridge}/lib/libenki_mesa.a
            runHook postBuild
          '';

          installPhase = ''
            runHook preInstall
            mkdir -p $out
            cp -R build/coverage/html $out/html
            sed "s#^SF:$PWD/#SF:#" \
              build/coverage/coverage/enki.filtered.info > $out/enki.info
            runHook postInstall
          '';
        };

        coverageApp = pkgs.writeShellApplication {
          name = "enki-coverage-report";
          text = ''
            report="${coverageReport}/html/index.html"
            if command -v xdg-open >/dev/null 2>&1 && [ -n "''${DISPLAY:-}" ]; then
              xdg-open "$report" >/dev/null 2>&1 || true
            elif command -v open >/dev/null 2>&1; then
              open "$report" >/dev/null 2>&1 || true
            fi
            printf '%s\n' "$report"
          '';
        };
      in {
        packages =
          {
            default = enkiRelease;
            enki = enkiRelease;
            enki-release = enkiReleaseNoPGO;
            wisp = wispPackage;
            assembler = assemblerPackage;
            jplan-demo = jplanDemo;
            enki-wasm = enkiWasm;
            mesa = mesaBridge;
            enki-debug = mkenki "debug";
            enki-asan = mkenki "asan";
            enki-ubsan = mkenki "ubsan";
            enki-tsan = mkenki "tsan";
            enki-coverage = mkenki "coverage";
            coverage = coverageReport;
          }
          // lib.optionalAttrs (nogfxPkg != null) {
            nogfx = nogfxPkg;
          }
          // lib.optionalAttrs (nogfxPackages ? nogfx-static) {
            nogfx-static = disableNogfxChecks nogfxPackages.nogfx-static;
          };

        checks =
          testChecks
          // {
            wasm = enkiWasmCheck;
            format = treefmtEval.config.build.check self;
            plangrm-generated =
              pkgs.runCommand "enki-plangrm-generated" {
                nativeBuildInputs = [pkgs.gnumake pkgs.python3];
              } ''
                cp -R ${src} source
                chmod -R u+w source
                cd source
                make check-plangrm-generated BUILD_DIR=build/plangrm-check MESA=0 SLJIT_DIR=
                mkdir -p $out
                cp build/plangrm-check/generated/plangrm_passes.inc $out/
              '';
          };

        apps = {
          wisp = flake-utils.lib.mkApp {
            drv = wispPackage;
            name = "wisp";
          };
          assembler = flake-utils.lib.mkApp {
            drv = assemblerPackage;
            name = "assembler";
          };
          coverage-report = flake-utils.lib.mkApp {drv = coverageApp;};
        };

        formatter = treefmtEval.config.build.wrapper;

        devShells.default = pkgs.mkShell {
          CC = "${pkgs.llvmPackages.stdenv.cc}/bin/clang";
          PGO_CC = "${pkgs.llvmPackages.stdenv.cc}/bin/clang";
          LLVM_PROFDATA = "${pkgs.llvmPackages.llvm}/bin/llvm-profdata";
          SLJIT_DEFAULT_DIR = "${sljit}";
          ENKI_TEST_FONT = "${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans.ttf";
          ENKI_REAVER_SRC_DIR = "${reaver}/src";
          ENKI_REAVER_PLAN_DIR = "${reaver}/src/plan";
          SDL_VIDEODRIVER = "dummy";
          NOGFX =
            if graphicsInputs == []
            then "0"
            else "1";

          packages =
            [
              pkgs.gcc
              pkgs.clang
              pkgs.clang-tools
              pkgs.llvmPackages.llvm
              pkgs.bear
              pkgs.rustc
              pkgs.cargo
              pkgs.rustfmt
              pkgs.gnumake
              pkgs.pkg-config
              pkgs.curl
              pkgs.gmp
              pkgs.lmdb
              pkgs.openssl
              pkgs.libsodium
              pkgs.libblake3
              pkgs.secp256k1
              pkgs.libwebsockets
              pkgs.criterion
              pkgs.lcov
              pkgs.python3
              pkgs.gcovr
              pkgs.compiledb
              pkgs.alejandra
              pkgs.mdformat
              pkgs.samply
              treefmtEval.config.build.wrapper
            ]
            ++ graphicsInputs
            ++ lib.optionals stdenv.isLinux [
              pkgs.valgrind
              pkgs.binutils
            ];

          shellHook = ''
            cat <<'BANNER'
            enki development shell

            Common targets:
              make                              # PGO + SLJIT
              make test
              make BUILD_TYPE=debug test
              make BUILD_TYPE=asan test
              make BUILD_TYPE=ubsan test
              make BUILD_TYPE=tsan test
              make coverage
              make compile-commands
              make tidy
              make format-check
              # make CC=clang BUILD_TYPE=asan fuzz FUZZ_ARGS="-max_total_time=60"
            BANNER
          '';
        };
      }
    );
}
