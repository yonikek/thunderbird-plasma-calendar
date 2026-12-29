# Builds the package with its tests and runs the whole CTest suite in the Nix
# sandbox, against the Qt and KDE Frameworks versions of the pinned nixpkgs:
#
#   nix build .#checks.x86_64-linux.tests --print-build-logs
#
# The package itself is built without tests (see package.nix), so installing it
# stays fast. This derivation exists only to run them; its output is empty.
{ pkgs, package }:

let
  # What `ctest -N` lists when every group is registered: 11 Qt tests (the
  # floating-time test runs in four time zones), 7 extension tests, the XPI and
  # contract tests, the installer test, and 8 host tests. Raise this when adding a test, so that a
  # test that goes unregistered is noticed. It is a minimum: where appstreamcli
  # is installed (Arch, for one), KDE's ECM registers one more test, an AppStream
  # check, which is why such a build lists 30. The sandbox build logs "Could not
  # set up the appstream test" and lists 29.
  expectedTests = 29;
in
package.overrideAttrs (old: {
  pname = "${old.pname}-tests";

  cmakeFlags = [ "-DBUILD_TESTING=ON" ];

  # The tests run Node.js scripts and create private D-Bus sessions
  # (dbus-run-session, dbus-monitor and dbus-send). CMake looks for these
  # programs when it configures, and registers the tests that need them only if
  # it finds them, so they are build inputs and not just check inputs: a test
  # that is silently not registered would pass this check without running.
  nativeBuildInputs = old.nativeBuildInputs ++ [
    pkgs.nodejs
    pkgs.dbus
  ];

  doCheck = true;

  # Serial on purpose: the suite contains timing-sensitive tests (a 50,000-event
  # performance fixture and tests that wait for file notifications), which
  # parallel load would make flaky. nixpkgs runs ctest in parallel by default,
  # so the level is given explicitly.
  checkPhase = ''
    runHook preCheck
    export HOME="$TMPDIR"
    export QT_QPA_PLATFORM=offscreen
    # The sandbox has no /usr/share/zoneinfo, and the floating-time tests
    # depend on real time zones.
    export TZDIR=${pkgs.tzdata}/share/zoneinfo
    # Fail if a test was left out of the run (for example because a program
    # that registers it was not found when CMake configured).
    registered=$(ctest -N | sed -n 's/^Total Tests: //p')
    if [ "''${registered:-0}" -lt ${toString expectedTests} ]; then
      echo "only $registered tests are registered, expected at least ${toString expectedTests}" >&2
      ctest -N >&2
      exit 1
    fi
    ctest --output-on-failure --parallel 1
    runHook postCheck
  '';

  # Nothing to install or wrap: the derivation only has to succeed.
  dontFixup = true;
  dontWrapQtApps = true;
  installPhase = ''
    runHook preInstall
    touch $out
    runHook postInstall
  '';
})
