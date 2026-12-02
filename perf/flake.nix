{
  description = "Opt-in PLAN cross-language performance suite";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  outputs = {
    self,
    nixpkgs,
  }: let
    systems = ["x86_64-linux" "aarch64-linux" "aarch64-darwin" "x86_64-darwin"];
  in {
    devShells = nixpkgs.lib.genAttrs systems (system: let
      pkgs = import nixpkgs {inherit system;};
    in {
      default = pkgs.mkShell {
        packages = with pkgs; [clang gnumake ocaml ghc chez nodejs python3 pkg-config];
        shellHook = ''
          echo "PLAN perf shell (opt-in). Set PLAN_BIN to a freshly built wisp; see README.md."
        '';
      };
    });
  };
}
