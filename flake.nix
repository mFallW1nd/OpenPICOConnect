# SPDX-License-Identifier: Apache-2.0
# Clean-room NixOS flake for OpenPICOConnect (PICO Connect v20.6.7 & v10.6 Linux host).
{
  description = "OpenPICOConnect — native Apache-2.0 Linux client, daemon, and CLI for PICO Connect";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      supportedSystems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs supportedSystems;
    in
    {
      packages = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          openpicoconnect = pkgs.callPackage ./nix/package.nix {
            src = self;
          };
        in
        {
          inherit openpicoconnect;
          default = openpicoconnect;
        }
      );

      overlays.default = final: _prev: {
        openpicoconnect = final.callPackage ./nix/package.nix {
          src = self;
        };
      };

      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          mkShellGcc14 = pkgs.mkShell.override { stdenv = pkgs.gcc14Stdenv; };
        in
        {
          default = mkShellGcc14 {
            name = "openpicoconnect-dev";

            nativeBuildInputs = with pkgs; [
              cmake
              ninja
              pkg-config
              ccache
              protobuf
              nodejs_22
              pnpm
              shellcheck
              desktop-file-utils
              ffmpeg
            ];

            buildInputs = with pkgs; [
              abseil-cpp
              alsa-lib
              avahi
              boost
              dbus
              fmt
              glib
              gtest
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
            ];

            shellHook = ''
              export OPENPICO_USE_SYSTEM_DEPS=ON
              echo "OpenPICOConnect devShell ready (GCC 14, C++23, CMake/Ninja, Node 22 + pnpm)"
            '';
          };
        }
      );

      nixosModules = {
        openpicoconnect = import ./nix/module.nix;
        default = self.nixosModules.openpicoconnect;
      };
    };
}
