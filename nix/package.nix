{ lib
, stdenv
, cmake
, ninja
, python3
, qt6
, kdePackages
}:

stdenv.mkDerivation {
  pname = "thunderbird-plasma-calendar";
  # The VERSION file is the single source of truth (see docs/DEVELOPMENT.md).
  version = lib.fileContents ../VERSION;
  src = lib.cleanSourceWith {
    # cleanSource drops .git, result symlinks and editor backups so that
    # unrelated changes do not alter the derivation.
    src = lib.cleanSource ../.;
    filter = path: _type:
      !(builtins.elem (baseNameOf (toString path)) [
        "build"
        "build-install"
        "dist"
        "_install"
        "result"
        "__pycache__"
      ]);
  };

  nativeBuildInputs = [
    cmake
    ninja
    kdePackages.extra-cmake-modules
    qt6.wrapQtAppsHook
    python3
  ];

  buildInputs = [
    qt6.qtbase
    qt6.qtdeclarative
    kdePackages.kcoreaddons
    kdePackages.kdeclarative
    kdePackages.kconfig
  ];

  cmakeGenerator = "Ninja";

  # The test programs are for development, and are neither built nor run when
  # packaging. Run them from a development checkout (see docs/DEVELOPMENT.md).
  cmakeFlags = [ "-DBUILD_TESTING=OFF" ];
  doCheck = false;

  meta = {
    description = "Thunderbird calendar events for the KDE Plasma 6 Digital Clock";
    longDescription = ''
      A Thunderbird MailExtension and native-messaging host that exports calendar
      events to a KDE Plasma CalendarEvents plugin.
    '';
    license = lib.licenses.gpl2Plus;
    platforms = lib.platforms.linux;
    maintainers = [ ];
  };
}
