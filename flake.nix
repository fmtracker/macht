{
  description = "macht: sends what your media players play to femme";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      each = f: nixpkgs.lib.genAttrs [ "x86_64-linux" "aarch64-linux" ]
        (system: f nixpkgs.legacyPackages.${system});
    in
    {
      packages = each (pkgs: {
        default = pkgs.stdenv.mkDerivation {
          pname = "macht";
          version = "0.1.0";
          src = ./.;
          makeFlags = [
            "PREFIX=$(out)"
            "PLAYERCTL=${pkgs.playerctl}/bin/playerctl"
            "CURL=${pkgs.curl}/bin/curl"
            "DBUS_SEND=${pkgs.dbus}/bin/dbus-send"
          ];
          meta.mainProgram = "macht";
        };

        # nix build .#windows  ->  result/bin/macht.exe
        windows = pkgs.pkgsCross.mingw-msvcrt-x86_64.stdenv.mkDerivation {
          pname = "macht";
          version = "0.1.0";
          src = ./.;
          makeFlags = [ "WINDRES=x86_64-w64-mingw32-windres" ];
          buildFlags = [ "macht.exe" ];
          installPhase = "install -Dm755 macht.exe $out/bin/macht.exe";
        };
      });

      devShells = each (pkgs: {
        default = pkgs.mkShell { packages = [ pkgs.playerctl pkgs.curl pkgs.dbus ]; };
      });
    };
}
