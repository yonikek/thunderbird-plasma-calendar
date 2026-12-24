{
  description = "Thunderbird calendar events in the KDE Plasma 6 Digital Clock";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in {
      nixosModules.default = import ./nix/nixos-module.nix;

      packages = forAllSystems (system:
        let pkgs = import nixpkgs { inherit system; }; in {
          default = pkgs.callPackage ./nix/package.nix { };
          thunderbird-plasma-calendar = pkgs.callPackage ./nix/package.nix { };
          xdg-native-messaging-proxy = pkgs.callPackage ./nix/xdg-native-messaging-proxy.nix { };
        });

      # `nix flake check` builds both checks.
      #   tests         the whole CTest suite, in the Nix sandbox
      #   nixos-module  boots virtual machines (needs KVM to run at a reasonable speed)
      # Build one explicitly with, for example,
      #   nix build .#checks.x86_64-linux.tests
      checks = forAllSystems (system:
        let pkgs = import nixpkgs { inherit system; }; in {
          tests = import ./nix/tests.nix { inherit pkgs; package = self.packages.${system}.default; };
          nixos-module = import ./nix/nixos-module-test.nix { inherit pkgs self; };
        });

      devShells = forAllSystems (system:
        let pkgs = import nixpkgs { inherit system; }; in {
          default = pkgs.mkShell {
            packages = with pkgs; [
              cmake
              ninja
              kdePackages.extra-cmake-modules
              python3
              nodejs # extension tests
              dbus # dbus-run-session, dbus-monitor and dbus-send for the host tests
              qt6.qtbase
              qt6.qtdeclarative
              kdePackages.kcoreaddons
              kdePackages.kdeclarative
              kdePackages.kconfig
            ];
          };
        });
    };
}
