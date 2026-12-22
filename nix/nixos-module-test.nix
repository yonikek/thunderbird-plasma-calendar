# NixOS VM test of nix/nixos-module.nix: what the module installs, how its
# options take effect, and that the installed native host works.
#
#   nix build .#checks.x86_64-linux.nixos-module
#
# The test needs KVM to run at a reasonable speed.
{ pkgs, self }:
let
  system = pkgs.stdenv.hostPlatform.system;
  package = self.packages.${system}.default;
  python = "${pkgs.python3}/bin/python3";
  jq = "${pkgs.jq}/bin/jq";
in
pkgs.testers.runNixOSTest {
  name = "thunderbird-plasma-calendar-module";

  nodes.enabled = { ... }: {
    imports = [ self.nixosModules.default ];
    programs.thunderbird-plasma-calendar = {
      enable = true;
      # Not the default: the test checks that the option is what gets installed.
      inherit package;
      flatpakProxy = {
        enable = true;
        extraHostLocations = [ "/etc/test-native-hosts" ];
      };
    };

    # The tests of the host run against the installed binary.
    environment.etc = {
      "tests/native-host-journal-header.py".source = ../tests/native-host-journal-header.py;
      "tests/native-host-snapshot-limit.py".source = ../tests/native-host-snapshot-limit.py;
      "tests/native-host-limit.py".source = ../tests/native-host-limit.py;
    };
  };

  nodes.disabled = { ... }: {
    imports = [ self.nixosModules.default ];
  };

  testScript = ''
    start_all()
    enabled.wait_for_unit("multi-user.target")
    disabled.wait_for_unit("multi-user.target")

    manifest = "/run/current-system/sw/share/mozilla/native-messaging-hosts/org.kde.plasma.thunderbird_calendar.json"
    host = "/run/current-system/sw/bin/thunderbird-calendar-native-host"
    xpi = "/run/current-system/sw/share/thunderbird-plasma-calendar/thunderbird-plasma-calendar.xpi"

    with subtest("the module installs the host, its manifest and the XPI"):
        enabled.succeed(f"test -x {host}")
        enabled.succeed(f"test -f {manifest}")
        enabled.succeed(f"test -f {xpi}")

    with subtest("the manifest names the extension and points at the selected package"):
        enabled.succeed(f"${jq} -e '.name == \"org.kde.plasma.thunderbird_calendar\"' {manifest}")
        enabled.succeed(f"${jq} -e '.allowed_extensions == [\"thunderbird-calendar-bridge@kde.org\"]' {manifest}")
        path = enabled.succeed(f"${jq} -r .path {manifest}").strip()
        assert path.startswith("${package}/"), f"the manifest points at {path}, not into ${package}"
        enabled.succeed(f"test -x {path}")

    with subtest("the XPI carries the package version"):
        version = "${package.version}"
        enabled.succeed(f"${pkgs.unzip}/bin/unzip -p {xpi} manifest.json | ${jq} -e '.version == \"{version}\"'")

    with subtest("the Plasma plugin is part of the package"):
        enabled.succeed("find ${package}/lib -name 'thunderbirdcalendar*.so' | grep -q .")

    with subtest("the Flatpak proxy unit keeps the usual locations and adds the configured ones"):
        unit = enabled.succeed("cat /etc/systemd/user/xdg-native-messaging-proxy.service")
        for location in [
            "%h/.mozilla/native-messaging-hosts",
            "%E/mozilla/native-messaging-hosts",
            "/run/current-system/sw/share/mozilla/native-messaging-hosts",
            "${package}/share/mozilla/native-messaging-hosts",
            "/etc/test-native-hosts",
        ]:
            assert location in unit, f"the proxy does not search {location}:\n{unit}"
        exec_start = [line for line in unit.splitlines() if line.startswith("ExecStart=")][0].split("=", 1)[1].split()[0]
        enabled.succeed(f"test -x {exec_start}")

    with subtest("nothing is installed while the module is disabled"):
        disabled.fail(f"test -e {manifest}")
        disabled.fail(f"test -e {host}")
        disabled.fail("test -e /etc/systemd/user/xdg-native-messaging-proxy.service")

    with subtest("the installed host serves requests and enforces its limits"):
        for test in ["native-host-journal-header", "native-host-snapshot-limit", "native-host-limit"]:
            enabled.succeed(f"${python} /etc/tests/{test}.py {host}")
  '';
}
