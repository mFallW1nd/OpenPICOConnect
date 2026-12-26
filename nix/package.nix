# SPDX-License-Identifier: Apache-2.0
# Clean-room Nix derivation for OpenPICOConnect (React 18 UI + C++23 Release binaries).
{
  lib,
  gcc14Stdenv,
  cmake,
  ninja,
  pkg-config,
  makeWrapper,
  wrapGAppsHook3,
  nodejs_22,
  pnpm,
  abseil-cpp,
  alsa-lib,
  avahi,
  boost,
  dbus,
  fmt,
  glib,
  gtest,
  gtk3,
  libayatana-appindicator,
  libdrm,
  libei,
  libevdev,
  libpulseaudio,
  libusb1,
  libva,
  mesa,
  nlohmann_json,
  openssl,
  pipewire,
  protobuf,
  spdlog,
  systemd,
  vulkan-headers,
  vulkan-loader,
  wayland,
  wayland-protocols,
  wayland-scanner,
  webkitgtk_4_1,
  wl-clipboard,
  xclip,
  xorg,
  xsel,
  zlib,
  src ? ../.,
  version ? "2.0.0",
  doCheck ? false,
  # Optional prebuilt ui/dist path; when null, builds UI via pnpm.fetchDeps + pnpm.configHook.
  uiDist ? null,
  # Replace with the computed SRI hash from `nix build` when building UI inside the Nix sandbox.
  uiPnpmDepsHash ? lib.fakeHash,
}:

let
  builtUiDist =
    if uiDist != null then
      uiDist
    else
      gcc14Stdenv.mkDerivation {
        pname = "openpicoconnect-ui";
        inherit version;
        src = "${src}/ui";

        pnpmDeps = pnpm.fetchDeps {
          pname = "openpicoconnect-ui";
          inherit version;
          src = "${src}/ui";
          fetcherVersion = 2;
          hash = uiPnpmDepsHash;
        };

        nativeBuildInputs = [
          nodejs_22
          pnpm
          pnpm.configHook
        ];

        buildPhase = ''
          runHook preBuild
          pnpm build
          runHook postBuild
        '';

        installPhase = ''
          runHook preInstall
          mkdir -p "$out"
          cp -r dist/. "$out/"
          runHook postInstall
        '';
      };

  runtimeLibraryPath = lib.makeLibraryPath [
    libdrm
    libusb1
    libva
    vulkan-loader
  ];

  runtimeClipboardPath = lib.makeBinPath [
    wl-clipboard
    xclip
    xsel
  ];
in
gcc14Stdenv.mkDerivation {
  pname = "openpicoconnect";
  inherit version src;

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    protobuf
    wayland-scanner
    makeWrapper
    wrapGAppsHook3
  ];

  buildInputs = [
    abseil-cpp
    alsa-lib
    avahi
    boost
    dbus
    fmt
    glib
    gtk3
    libayatana-appindicator
    libdrm
    libei
    libevdev
    libpulseaudio
    libusb1
    libva
    mesa
    nlohmann_json
    openssl
    pipewire
    protobuf
    spdlog
    systemd
    vulkan-headers
    vulkan-loader
    wayland
    wayland-protocols
    webkitgtk_4_1
    xorg.libX11
    xorg.libXdamage
    xorg.libXext
    xorg.libXrandr
    xorg.libXtst
    zlib
  ]
  ++ lib.optional doCheck gtest;

  # Stage the built React 18 UI bundle before CMake configures packaging/CMakeLists.txt
  # so `cmake --install` installs share/openpicoconnect/ui alongside desktop/systemd/udev assets.
  preConfigure = ''
    mkdir -p ui/dist
    cp -r "${builtUiDist}/." ui/dist/
  '';

  cmakeFlags = [
    (lib.cmakeFeature "CMAKE_BUILD_TYPE" "Release")
    (lib.cmakeFeature "CMAKE_INSTALL_PREFIX" (placeholder "out"))
    (lib.cmakeFeature "CMAKE_INSTALL_LIBDIR" "lib")
    (lib.cmakeBool "OPENPICO_USE_SYSTEM_DEPS" true)
    (lib.cmakeBool "OPENPICO_BUILD_DESKTOP_SHELL" true)
    (lib.cmakeBool "OPENPICO_BUILD_TESTS" doCheck)
    (lib.cmakeBool "OPENPICO_WARNINGS_AS_ERRORS" false)
  ];

  inherit doCheck;

  # Explicitly wrap the GTK3/WebKitGTK desktop shell with wrapGAppsHook3 while keeping
  # openpico-server and openpico-cli lightweight and preserving user Wayland/NVIDIA env vars.
  dontWrapGApps = true;

  preFixup = ''
    gappsWrapperArgs+=(
      --set-default OPENPICO_UI_DIR "$out/share/openpicoconnect/ui"
      --prefix LD_LIBRARY_PATH : "${runtimeLibraryPath}:/run/opengl-driver/lib"
      --prefix PATH : "${runtimeClipboardPath}"
    )
  '';

  postFixup = ''
    if [ -x "$out/bin/openpico-connect" ]; then
      wrapGApp "$out/bin/openpico-connect"
    fi

    for bin in openpico-server openpico-cli; do
      if [ -x "$out/bin/$bin" ]; then
        wrapProgram "$out/bin/$bin" \
          --prefix LD_LIBRARY_PATH : "${runtimeLibraryPath}:/run/opengl-driver/lib"
      fi
    done
  '';

  meta = {
    description = "Clean-room Linux client, streaming daemon, and CLI for PICO Connect (v20.6.7 & v10.6)";
    homepage = "https://github.com/mFallW1nd/OpenPICOConnect";
    license = lib.licenses.asl20;
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
    mainProgram = "openpico-connect";
  };
}
