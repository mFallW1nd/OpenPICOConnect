# SPDX-License-Identifier: Apache-2.0
# Clean-room NixOS module for OpenPICOConnect (`services.openpicoconnect`).
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.services.openpicoconnect;
  defaultPackage =
    pkgs.openpicoconnect or (pkgs.callPackage ./package.nix {
      src = ../.;
    });
in
{
  options.services.openpicoconnect = {
    enable = lib.mkEnableOption "OpenPICOConnect PICO Connect Linux streaming host";

    package = lib.mkOption {
      type = lib.types.package;
      default = defaultPackage;
      defaultText = lib.literalExpression "pkgs.openpicoconnect";
      description = "The OpenPICOConnect package to install and run.";
    };

    region = lib.mkOption {
      type = lib.types.enum [
        "CN"
        "OVERSEA"
        "TTP"
      ];
      default = "CN";
      description = "Default PICO_REGION environment variable passed to openpico-server.";
    };

    openFirewall = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = ''
        Open UDP discovery ports (61537 for PICO Connect v20.6.7, 61375 & 61735 for legacy
        v10.6 / companion discovery, and 5353 for mDNS) and enable Avahi DNS-SD publishing.
      '';
    };

    enableUinput = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Load the Linux uinput kernel module and install OpenPICOConnect udev rules
        (99-pico-vr.rules) for PICO USB headsets and Smart Type virtual input devices.
      '';
    };

    enableUserDaemon = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = "Install and enable the openpico-server systemd user service.";
    };

    enableSteamVr = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = ''
        Enable optional SteamVR / OpenVR runtime integration hooks and graphics prerequisites
        for PCVR headset streaming sessions.
      '';
    };
  };

  config = lib.mkIf cfg.enable (
    lib.mkMerge [
      {
        environment.systemPackages = [ cfg.package ];
      }

      (lib.mkIf cfg.enableUinput {
        boot.kernelModules = [ "uinput" ];
        services.udev.packages = [ cfg.package ];
      })

      (lib.mkIf cfg.openFirewall {
        networking.firewall.allowedUDPPorts = [
          5353
          61375
          61537
          61735
        ];

        services.avahi = {
          enable = lib.mkDefault true;
          nssmdns4 = lib.mkDefault true;
          publish = {
            enable = lib.mkDefault true;
            userServices = lib.mkDefault true;
          };
        };
      })

      (lib.mkIf cfg.enableUserDaemon {
        systemd.user.services.openpico-server = {
          description = "OpenPICOConnect Streaming Daemon (wire-compatible PICO Connect host)";
          documentation = [ "https://github.com/mFallW1nd/OpenPICOConnect" ];
          after = [
            "pipewire.service"
            "pipewire-pulse.service"
            "avahi-daemon.service"
          ];
          wants = [ "pipewire.service" ];
          wantedBy = [ "default.target" ];

          serviceConfig = {
            Type = "simple";
            ExecStart = "${cfg.package}/bin/openpico-server";
            Restart = "on-failure";
            RestartSec = "2s";
            TimeoutStopSec = "5s";
            KillMode = "mixed";
            Environment = [
              "PICO_REGION=${cfg.region}"
            ];
            RuntimeDirectory = "openpicoconnect";
            RuntimeDirectoryMode = "0700";
            NoNewPrivileges = true;
            LockPersonality = true;
            RestrictSUIDSGID = true;
            RestrictRealtime = false;
            UMask = "0077";
            LimitNOFILE = 65536;
          };
        };
      })

      (lib.mkIf cfg.enableSteamVr {
        programs.steam.enable = lib.mkDefault true;
        hardware.graphics.enable = lib.mkDefault true;
        environment.sessionVariables = {
          OPENPICO_STEAMVR_ENABLE = "1";
        };
      })
    ]
  );
}
