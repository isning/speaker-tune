{
  description = "Device-independent Linux audio enhancement and speaker protection LADSPA processor, PipeWire module, and SOF4 topology helper";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
      mkOverlay =
        final: _prev:
        let
          speakerTune = final.callPackage ./default.nix { };
        in
        {
          speaker-tune = speakerTune;
          speaker-tune-sof-tplg = speakerTune.sofTplgTool;
        };
    in
    {
      packages = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          speakerTune = pkgs.callPackage ./default.nix { };
        in
        {
          default = speakerTune;
          speaker-tune = speakerTune;
          speaker-tune-sof-tplg = speakerTune.sofTplgTool;
        }
      );

      overlays = {
        default = mkOverlay;
        speaker-tune = mkOverlay;
      };

      lib = {
        mkPipewireConfig =
          args:
          let
            sys = args.pkgs.stdenv.hostPlatform.system;
            package = args.package or self.packages.${sys}.speaker-tune;
          in
          import ./nix/pipewire-config.nix (args // { inherit package; });

        mkWireplumberConfig =
          args:
          import ./nix/wireplumber-config.nix args;

        patchSofTopology =
          args:
          let
            sys = args.pkgs.stdenv.hostPlatform.system;
            sofTplgTool = args.sofTplgTool or self.packages.${sys}.speaker-tune-sof-tplg;
          in
          import ./nix/patch-sof-topology.nix (args // { inherit sofTplgTool; });
      };

      nixosModules = {
        default = ./nix/module.nix;
        speaker-tune = ./nix/module.nix;
      };

      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          pySci = pkgs.python3.withPackages (ps: [
            ps.numpy
            ps.scipy
          ]);
        in
        {
          default = pkgs.mkShell {
            packages = [
              pkgs.gcc
              pkgs.gnumake
              pkgs.expat
              pySci
              pkgs.pipewire
              pkgs.wireplumber
              pkgs.alsa-utils
              pkgs.zstd
              pkgs.nixfmt
            ];
          };
        }
      );

      formatter = forAllSystems (system: nixpkgs.legacyPackages.${system}.nixfmt);

      checks = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          lib = pkgs.lib;
          pkg = self.packages.${system}.speaker-tune;

          pwTestCfg = self.lib.mkPipewireConfig {
            inherit pkgs;
            package = pkg;
            nodeTarget = "test.speaker";
            filterName = "speaker_tune";
            endpoint = "internal_speaker";
            defaultProfile = "movie";
            hardwareOffload = false;
          };

          wpTestCfg = self.lib.mkWireplumberConfig {
            inherit pkgs;
            nodeTarget = "test.speaker";
            filterName = "speaker_tune";
          };

          evalNixos =
            modCfg:
            nixpkgs.lib.nixosSystem {
              inherit system;
              modules = [
                self.nixosModules.default
                {
                  system.stateVersion = "25.05";
                  boot.loader.grub.enable = false;
                  fileSystems."/" = {
                    device = "none";
                    fsType = "tmpfs";
                  };
                }
                modCfg
              ];
            };

          altXml = pkgs.writeText "headphone-calibration.xml" (builtins.readFile ./examples/calibration.xml);

          case1 = evalNixos {
            services.pipewire.enable = true;
            services.speaker-tune = {
              enable = true;
              calibrationXml = ./examples/calibration.xml;
              endpoints.speaker.nodeTarget = "test.speaker.sink";
            };
          };

            case3 = evalNixos {
              services.pipewire.enable = true;
              services.speaker-tune = {
                enable = true;
                volumeFeedback.enable = false;
                calibrationXml = ./examples/calibration.xml;
                endpoints.speaker = {
                  nodeTarget = "test.speaker.novf";
                  overrides.loudness = "off";
                };
              };
            };

            case2 = evalNixos {
              nixpkgs.overlays = [ self.overlays.default ];
              services.pipewire.enable = true;
              services.speaker-tune = {
                enable = true;
                defaultEndpoint = "hp";
                calibrationXml = ./examples/calibration.xml;
                endpoints = {
                  speaker = {
                    nodeTarget = "test.spk";
                    overrides = {
                      leveler = "on";
                      loudness = "on";
                    };
                  };
                hp = {
                  nodeTarget = ''~alsa_output\..*__Headphones__sink'';
                  role = "headphone";
                  calibrationXml = altXml;
                  defaultProfile = "music";
                  overrides = {
                    virtualizer = "off";
                    regulator = "off";
                  };
                  hardwareOffload = {
                    enable = true;
                    alsaCard = "0";
                  };
                };
              };
            };
          };

          failedMessages =
            modCfg: map (a: a.message) (builtins.filter (a: !a.assertion) (evalNixos modCfg).config.assertions);

          assertChecks = {
            noEndpoints = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  calibrationXml = ./examples/calibration.xml;
                };
              };
              needle = "no endpoints are enabled";
            };
            noXml = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  endpoints.spk.nodeTarget = "x";
                };
              };
              needle = "must have calibrationXml set";
            };
            dupNodeTarget = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  calibrationXml = ./examples/calibration.xml;
                  endpoints = {
                    a.nodeTarget = "same";
                    b.nodeTarget = "same";
                  };
                };
              };
              needle = "distinct nodeTarget";
            };
            conflictingRoleXml = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  endpoints = {
                    a = {
                      nodeTarget = "a";
                      calibrationXml = ./examples/calibration.xml;
                    };
                    b = {
                      nodeTarget = "b";
                      calibrationXml = altXml;
                    };
                  };
                };
              };
              needle = "same calibrationXml";
            };
            noPipewire = {
              msgs = failedMessages {
                services.pipewire.enable = false;
                services.speaker-tune = {
                  enable = true;
                  calibrationXml = ./examples/calibration.xml;
                  endpoints.spk.nodeTarget = "x";
                };
              };
              needle = "requires services.pipewire.enable = true";
            };
            badDefaultEndpoint = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  defaultEndpoint = "missing";
                  calibrationXml = ./examples/calibration.xml;
                  endpoints.spk.nodeTarget = "x";
                };
              };
              needle = "defaultEndpoint must name an enabled endpoint";
            };
            missingAlsaCard = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  calibrationXml = ./examples/calibration.xml;
                  endpoints.spk = {
                    nodeTarget = "x";
                    hardwareOffload.enable = true;
                  };
                };
              };
              needle = "must set hardwareOffload.alsaCard";
            };
            missingTopologyFilename = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  calibrationXml = ./examples/calibration.xml;
                  endpoints.spk = {
                    nodeTarget = "x";
                    hardwareOffload = {
                      enable = true;
                      alsaCard = "0";
                      baseTopology = ./examples/calibration.xml;
                    };
                  };
                };
              };
              needle = "must also set hardwareOffload.topologyFilename";
            };
            dupTopologyFilename = {
              msgs = failedMessages {
                services.pipewire.enable = true;
                services.speaker-tune = {
                  enable = true;
                  calibrationXml = ./examples/calibration.xml;
                  endpoints = {
                    a = {
                      nodeTarget = "a";
                      hardwareOffload = {
                        enable = true;
                        alsaCard = "0";
                        baseTopology = ./examples/calibration.xml;
                        topologyFilename = "shared.tplg";
                      };
                    };
                    b = {
                      nodeTarget = "b";
                      hardwareOffload = {
                        enable = true;
                        alsaCard = "0";
                        baseTopology = ./examples/calibration.xml;
                        topologyFilename = "shared.tplg";
                      };
                    };
                  };
                };
              };
              needle = "distinct topologyFilename";
            };
          };

          case1Ladspa = case1.config.systemd.user.services.pipewire.environment.LADSPA_PATH;
          case2Ladspa = case2.config.systemd.user.services.pipewire.environment.LADSPA_PATH;
          case1PwCfg = lib.findFirst (
            p: lib.hasPrefix "speaker-tune-pipewire-config" (p.name or "")
          ) null case1.config.services.pipewire.configPackages;
          case2PwCfg = lib.findFirst (
            p: lib.hasPrefix "speaker-tune-pipewire-config" (p.name or "")
          ) null case2.config.services.pipewire.configPackages;
          case3PwCfg = lib.findFirst (
            p: lib.hasPrefix "speaker-tune-pipewire-config" (p.name or "")
          ) null case3.config.services.pipewire.configPackages;
          case1WpCfg = lib.findFirst (
            p: lib.hasPrefix "speaker-tune-wireplumber-config" (p.name or "")
          ) null case1.config.services.pipewire.wireplumber.configPackages;
          case3WpCfg = lib.findFirst (
            p: lib.hasPrefix "speaker-tune-wireplumber-config" (p.name or "")
          ) null case3.config.services.pipewire.wireplumber.configPackages;
        in
        assert lib.all (
          c:
          lib.assertMsg (lib.any (
            m: lib.hasInfix c.needle m
          ) c.msgs) "Expected NixOS assertion matching '${c.needle}', got: ${builtins.toJSON c.msgs}"
        ) (builtins.attrValues assertChecks);
        assert lib.assertMsg (
          (builtins.filter (a: !a.assertion) case1.config.assertions) == [ ]
        ) "Case 1 should have no failed assertions";
        assert lib.assertMsg (
          (builtins.filter (a: !a.assertion) case2.config.assertions) == [ ]
        ) "Case 2 should have no failed assertions";
        assert lib.assertMsg (
          (builtins.filter (a: !a.assertion) case3.config.assertions) == [ ]
        ) "Case 3 should have no failed assertions";
        assert lib.assertMsg (
          case1WpCfg != null && case3WpCfg == null
        ) "volumeFeedback.enable should gate wireplumber configPackages";
        assert lib.assertMsg (
          (case2.config.systemd.user.services.pipewire.environment.SPEAKER_TUNE_XML or null)
          == "/etc/speaker-tune/calibration.xml"
          &&
            (case2.config.systemd.user.services.pipewire.environment.SPEAKER_TUNE_HEADPHONE_XML or null)
            == "/etc/speaker-tune/headphone.xml"
          && !(case2.config.systemd.user.services.pipewire.environment ? SPEAKER_TUNE_SPEAKER_XML)
        ) "Case 2 pipewire environment role XML routing mismatch";
        assert lib.assertMsg (
          builtins.length case1.config.systemd.user.services.pipewire.restartTriggers >= 2
        ) "Expected PipeWire restartTriggers to include config and XML";
        {
          default = pkg;

          sof-tplg-import =
            pkgs.runCommand "speaker-tune-sof-tplg-check"
              {
                nativeBuildInputs = [ self.packages.${system}.speaker-tune-sof-tplg ];
              }
              ''
                speaker-tune-sof-tplg --help >/dev/null
                touch "$out"
              '';

          pipewire-integration =
            pkgs.runCommand "speaker-tune-pipewire-check"
              {
                nativeBuildInputs = [
                  pkgs.python3
                  pkgs.pipewire
                ];
              }
              ''
                python3 ${./tests/test_pipewire_speaker_tune.py} \
                  ${pkg} ${pwTestCfg} ${./examples/calibration.xml} ${pkgs.wireplumber} ${wpTestCfg}
                touch "$out"
              '';

          nixos-module =
            pkgs.runCommand "speaker-tune-nixos-module-check"
              {
                nativeBuildInputs = [
                  pkgs.python3
                  pkgs.ripgrep
                ];
                case1Ctl = case1.config.environment.etc."speaker-tune/ctl.json".text;
                case2Ctl = case2.config.environment.etc."speaker-tune/ctl.json".text;
              }
              ''
                                set -euo pipefail
                                test -e "${case1Ladspa}/speaker_tune.so"
                                test -e "${case2Ladspa}/speaker_tune.so"
                                test -e "${case1.config.environment.etc."speaker-tune/calibration.xml".source}"
                                test -e "${case2.config.environment.etc."speaker-tune/headphone.xml".source}"

                                rg -q "speaker_tune_speaker" "${case1PwCfg}/share/pipewire/pipewire.conf.d/60-speaker-tune.conf"
                                rg -q "test.speaker.sink" \
                                  "${case1PwCfg}/share/pipewire/pipewire.conf.d/60-speaker-tune.conf"

                                pw2="${case2PwCfg}/share/pipewire/pipewire.conf.d/60-speaker-tune.conf"
                                rg -q "speaker_tune_speaker" "$pw2"
                                rg -q "speaker_tune_headphone" "$pw2"
                                rg -q '"Leveler Enable" = 1' "$pw2"
                                rg -q '"Virtualizer Enable" = 0' "$pw2"
                                rg -q '"Regulator Enable" = 0' "$pw2"
                                rg -q '"Hardware Offload" = 1' "$pw2"
                                rg -q '"Loudness Comp Enable" = 1' "$pw2"
                                rg -q '"Loudness Comp Enable" = 0' "${case3PwCfg}/share/pipewire/pipewire.conf.d/60-speaker-tune.conf"
                                test -e "${case1WpCfg}/share/wireplumber/wireplumber.conf.d/60-speaker-tune.conf"
                                test -e "${case1WpCfg}/share/wireplumber/scripts/speaker-tune-volume-sync.lua"

                                python3 - <<'PY'
                import json, os

                c1 = json.loads(os.environ["case1Ctl"])
                assert c1["default_endpoint"] == "speaker", c1
                assert c1["endpoints"]["speaker"]["role"] == "internal_speaker", c1
                assert c1["endpoints"]["speaker"]["hardware_offload"] is False, c1

                c2 = json.loads(os.environ["case2Ctl"])
                assert c2["default_endpoint"] == "hp", c2
                assert c2["endpoints"]["hp"]["role"] == "headphone", c2
                assert c2["endpoints"]["hp"]["hardware_offload"] is True, c2
                assert c2["endpoints"]["hp"]["alsa_card"] == "0", c2
                assert c2["endpoints"]["hp"]["node_target"] == r"~alsa_output\..*__Headphones__sink", c2
                print("[PASS] nixos-module cases, overlay resolution, ctl.json, and negative assertions")
                PY
                                touch "$out"
              '';
        }
      );
    };
}
