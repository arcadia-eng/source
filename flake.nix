{
  description = "Fast pure-C23 Git engine and copy-on-write worktrees for coding agents";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-26.05-darwin";

  outputs = { self, nixpkgs }:
    let
      systems = [ "aarch64-darwin" "x86_64-darwin" "x86_64-linux" "aarch64-linux" ];
    in {
      packages = nixpkgs.lib.genAttrs systems (system:
        let
          pkgs = import nixpkgs { inherit system; };
        in {
          default = pkgs.stdenv.mkDerivation {
            pname = "source";
            version = "0.4.0";
            src = self;
            installPhase = ''
              runHook preInstall
              make install PREFIX="$out"
              runHook postInstall
            '';
            meta = {
              description = "Fast pure-C23 Git engine and copy-on-write worktrees for coding agents";
              license = pkgs.lib.licenses.mit;
              mainProgram = "src";
              platforms = systems;
            };
          };
        });
    };
}
