{
  inputs.self.submodules = true;
  outputs = inputs@{
    self, nixpkgs, flake-parts,
  }: let
    ecc-tools-bin = {
      lib,
      python3Packages,
      stdenv,
      zlib,
      zstd,
      xxHash,
      tcl,
      boost191,
      eigen,
      libunwind,
      glog,
      gtest,
      gflags,
      gmp,
      curl,
      tbb_2022,
      qhull,
      cmake,
      ninja,
      flex,
      bison,
      patchelf,
      pkg-config,
    }: python3Packages.buildPythonPackage rec {
      name = "ecc-tools-bin";
      format = "pyproject";

      src = with lib.fileset; toSource {
        root = ./.;
        fileset = unions [
          ./src
          ./ecc_tools_bin
          ./CMakeLists.txt
          ./pyproject.toml
          ./uv.lock
        ];
      };

      build-system = [
        python3Packages.scikit-build-core
        python3Packages.numpy
      ];

      dependencies = with python3Packages; [
        matplotlib
        numpy
      ];

      buildInputs = [
        stdenv.cc.cc.lib
        zlib
        zstd
        xxHash
        tcl
        boost191
        eigen
        libunwind
        glog
        gtest
        gflags
        gmp
        curl
        tbb_2022
        qhull
        flex
      ];
      nativeBuildInputs = [
        cmake
        ninja
        flex
        bison
        patchelf
        pkg-config
        tcl
      ];
      dontUseCmakeConfigure = true;

      pythonImportsCheck = [ "ecc_tools_bin.ecc_py" ];

      passthru.rawBuildInputs = buildInputs;
      passthru.rawNativeBuildInputs = nativeBuildInputs;
    };
  in flake-parts.lib.mkFlake { inherit inputs; } {
    systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];
    perSystem = { self', pkgs, system, config, ... }: let
      boost191 = pkgs.lib.fix (self:
        pkgs.callPackage "${pkgs.path}/pkgs/development/libraries/boost/generic.nix" {
          version = "1.91.0";
          src = pkgs.fetchurl {
            urls = [
              "https://archives.boost.io/release/1.91.0/source/boost_1_91_0.tar.bz2"
            ];
            sha256 = "de5e6b0e4913395c6bdfa90537febd9028ea4c0735d2cdb0cd9b45d5f51264f5";
          };
          # The pinned nixpkgs applies its fix-clang-target.patch to b2 for any
          # boost >= 1.81 with no upper bound, but 1.91 moved --target handling
          # into set-triple, so the hunk no longer applies. nixpkgs master now
          # bounds the patch to [1.81, 1.88); drop it here the same way.
          boost-build = (pkgs.boost-build.override { useBoost = self; }).overrideAttrs (old: {
            patches = builtins.filter (
              p: !pkgs.lib.hasInfix "fix-clang-target" (toString p)
            ) (old.patches or [ ]);
          });
        });
    in {
      # Re-export packages and the devShell as checks so CI
      # (`nix flake check`) builds them.
      checks = config.packages // {
        devShell = config.devShells.default;
      };
      packages.default = pkgs.callPackage ecc-tools-bin { inherit boost191; };
      devShells.default = pkgs.mkShell.override {
        stdenv = pkgs.ccacheStdenv;
      } {
        buildInputs = self'.packages.default.rawBuildInputs;
        nativeBuildInputs = self'.packages.default.rawNativeBuildInputs ++ (with pkgs; [ uv ]);
        shellHook = ''
          export CCACHE_DIR="$PWD/.ccache"
        '';
      };
    };
  };
}
