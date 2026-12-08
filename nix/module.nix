{
  config,
  lib,
  pkgs,
  ...
}:

with lib;

let
  cfg = config.services.speaker-tune;

  dedupePaths =
    paths:
    builtins.attrValues (
      builtins.listToAttrs (
        map (p: {
          name = builtins.unsafeDiscardStringContext "${p}";
          value = p;
        }) paths
      )
    );

  endpointSubmodule = types.submodule (
    { ... }:
    {
      options = {
        enable = mkOption {
          type = types.bool;
          default = true;
          description = "Whether to enable speaker-tune processing for this endpoint.";
        };

        nodeTarget = mkOption {
          type = types.str;
          example = ''~alsa_output\..*Speaker.*'';
          description = ''
            Target PipeWire sink `node.name` to attach the speaker-tune filter-graph to.
            A leading `~` specifies a full-match regular expression (SPA-JSON & speaker-tune-ctl).
          '';
        };

        role = mkOption {
          type = types.enum [
            "internal_speaker"
            "headphone"
          ];
          default = "internal_speaker";
          description = "XML endpoint role (`internal_speaker` or `headphone`) loaded for this sink.";
        };

        calibrationXml = mkOption {
          type = types.nullOr types.path;
          default = null;
          description = ''
            Optional endpoint-specific XML calibration path. When null, inherits
            `services.speaker-tune.calibrationXml`.
          '';
        };

        defaultProfile = mkOption {
          type = types.enum [
            "off"
            "movie"
            "dynamic"
            "music"
            "game"
            "voice"
          ];
          default = "movie";
          description = "Initial tuning profile applied when PipeWire attaches the filter-graph.";
        };

        filterName = mkOption {
          type = types.str;
          default = "speaker_tune";
          description = "LADSPA filter node name inside `audioconvert.filter-graph.0`.";
        };

        overrides = {
          leveler = mkOption {
            type = types.enum [
              "auto"
              "on"
              "off"
            ];
            default = "auto";
            description = "Override Volume Leveler state (`auto` follows the active XML profile).";
          };

          virtualizer = mkOption {
            type = types.enum [
              "auto"
              "on"
              "off"
            ];
            default = "auto";
            description = "Override Surround Virtualizer state (`auto` follows the active XML profile).";
          };

          regulator = mkOption {
            type = types.enum [
              "auto"
              "on"
              "off"
            ];
            default = "auto";
            description = "Override Multiband Regulator state (`auto` follows the active XML profile).";
          };

          loudness = mkOption {
            type = types.enum [
              "auto"
              "on"
              "off"
            ];
            default = "auto";
            description = "Override ISO 226 volume-linked equal-loudness compensation (`auto` engages below -1 dB volume).";
          };
        };

        hardwareOffload = {
          enable = mkEnableOption "SOF4 DSP hardware offload (`eqiir` + `multiband_drc`) with ALSA control sync";

          alsaCard = mkOption {
            type = types.nullOr types.str;
            default = null;
            example = "0";
            description = ''
              ALSA card ID or numeric index controlled by `speaker-tune-ctl` when offload is enabled
              (check `/proc/asound/cards`). Required whenever `hardwareOffload.enable = true`.
            '';
          };

          baseTopology = mkOption {
            type = types.nullOr types.path;
            default = null;
            description = ''
              Optional base SOF4 IPC4 `.tplg` (or `.tplg.zst`) to automatically patch from the endpoint XML
              and install into `hardware.firmware`.
            '';
          };

          topologyFilename = mkOption {
            type = types.nullOr types.str;
            default = null;
            example = "speaker-tune.tplg";
            description = ''
              Target filename under `/lib/firmware/intel/sof-ipc4-tplg/` for the patched SOF topology.
              Required whenever `hardwareOffload.baseTopology` is set.
            '';
          };

          topologyProfile = mkOption {
            type = types.str;
            default = "movie";
            description = "XML profile used for SOF `eqiir` Audio Optimizer + Stage 2 Regulator limits.";
          };

          topologyMusicProfile = mkOption {
            type = types.str;
            default = "music";
            description = "XML profile used for SOF Stage 1 Music `multiband_drc`.";
          };

          alsaControls = {
            iirBytes = mkOption {
              type = types.nullOr types.str;
              default = null;
              description = "Optional override for the ALSA TLV bytes control carrying SOF Audio Optimizer EQ.";
            };

            regSwitch = mkOption {
              type = types.nullOr types.str;
              default = null;
              description = "Optional override for the ALSA switch control enabling Stage 2 Regulator MBDRC.";
            };

            musicSwitch = mkOption {
              type = types.nullOr types.str;
              default = null;
              description = "Optional override for the ALSA switch control enabling Stage 1 Music MBDRC.";
            };
          };
        };
      };
    }
  );

  enabledEndpoints = filterAttrs (_: ep: ep.enable) cfg.endpoints;
  enabledList = attrValues enabledEndpoints;
  enabledNames = attrNames enabledEndpoints;

  effectiveXml = ep: if ep.calibrationXml != null then ep.calibrationXml else cfg.calibrationXml;

  speakerXmls = dedupePaths (
    filter (x: x != null) (map effectiveXml (filter (ep: ep.role == "internal_speaker") enabledList))
  );
  headphoneXmls = dedupePaths (
    filter (x: x != null) (map effectiveXml (filter (ep: ep.role == "headphone") enabledList))
  );

  speakerOverrideXml =
    if
      length speakerXmls == 1
      && (cfg.calibrationXml == null || "${head speakerXmls}" != "${cfg.calibrationXml}")
    then
      head speakerXmls
    else
      null;

  headphoneOverrideXml =
    if
      length headphoneXmls == 1
      && (cfg.calibrationXml == null || "${head headphoneXmls}" != "${cfg.calibrationXml}")
    then
      head headphoneXmls
    else
      null;

  resolvedDefaultEndpoint =
    if cfg.defaultEndpoint != null then
      cfg.defaultEndpoint
    else if elem "speaker" enabledNames then
      "speaker"
    else if enabledNames != [ ] then
      head enabledNames
    else
      "";

  topologyEndpoints = filter (
    ep: ep.hardwareOffload.enable && ep.hardwareOffload.baseTopology != null
  ) enabledList;

  validTopologyEndpoints = filter (
    ep: ep.hardwareOffload.topologyFilename != null && ep.hardwareOffload.topologyFilename != ""
  ) topologyEndpoints;

  ctlAlsaControls =
    ac:
    filterAttrs (_: v: v != null) {
      iir_bytes = ac.iirBytes;
      reg_switch = ac.regSwitch;
      music_switch = ac.musicSwitch;
    };

  pwConfig = cfg.package.mkPipewireConfig {
    inherit pkgs;
    package = cfg.package;
    endpoints = mapAttrsToList (_: ep: {
      inherit (ep)
        nodeTarget
        filterName
        role
        defaultProfile
        overrides
        ;
      hardwareOffload = ep.hardwareOffload.enable;
    }) enabledEndpoints;
  };

  wpConfig = cfg.package.mkWireplumberConfig {
    inherit pkgs;
    endpoints = mapAttrsToList (_: ep: {
      inherit (ep) nodeTarget filterName;
    }) enabledEndpoints;
  };
in
{
  options.services.speaker-tune = {
    enable = mkEnableOption "XML-calibrated PipeWire speaker-tune filter-graph and optional SOF4 hardware offload";

    volumeFeedback.enable = mkOption {
      type = types.bool;
      default = true;
      description = ''
        Whether to enable the WirePlumber volume-sync script feeding real-time
        sink volume (dB) to speaker-tune LADSPA for ISO 226 equal-loudness
        compensation and volume-aware speaker protection.
      '';
    };

    package = mkOption {
      type = types.package;
      default = pkgs.speaker-tune or (pkgs.callPackage ../default.nix { });
      defaultText = literalExpression "pkgs.speaker-tune";
      description = "Package providing `speaker_tune.so`, `speaker-tune-ctl`, and PipeWire/SOF helpers.";
    };

    calibrationXml = mkOption {
      type = types.nullOr types.path;
      default = null;
      description = "Shared default path to the XML calibration file for enabled endpoints.";
    };

    operatingMode = mkOption {
      type = types.str;
      default = "normal";
      description = "XML `<endpoint operating_mode=\"...\">` attribute to load.";
    };

    defaultEndpoint = mkOption {
      type = types.nullOr types.str;
      default = null;
      description = "Default endpoint key in `endpoints` used by `speaker-tune-ctl` when `-e` is omitted.";
    };

    endpoints = mkOption {
      type = types.attrsOf endpointSubmodule;
      default = { };
      description = "Audio endpoints to attach speaker-tune PipeWire filter-graph rules to.";
    };
  };

  config = mkIf cfg.enable {
    assertions = [
      {
        assertion = config.services.pipewire.enable;
        message = "services.speaker-tune requires services.pipewire.enable = true.";
      }
      {
        assertion = enabledNames != [ ];
        message = "services.speaker-tune.enable is true, but no endpoints are enabled in services.speaker-tune.endpoints.";
      }
      {
        assertion = all (ep: effectiveXml ep != null) enabledList;
        message = "Every enabled services.speaker-tune endpoint must have calibrationXml set (either on the endpoint or via services.speaker-tune.calibrationXml).";
      }
      {
        assertion = length (unique (map (ep: ep.nodeTarget) enabledList)) == length enabledNames;
        message = "Enabled services.speaker-tune endpoints must have distinct nodeTarget values.";
      }
      {
        assertion = length speakerXmls <= 1;
        message = "All enabled internal_speaker endpoints must resolve to the same calibrationXml (LADSPA loads one XML per role via SPEAKER_TUNE_SPEAKER_XML).";
      }
      {
        assertion = length headphoneXmls <= 1;
        message = "All enabled headphone endpoints must resolve to the same calibrationXml (LADSPA loads one XML per role via SPEAKER_TUNE_HEADPHONE_XML).";
      }
      {
        assertion = cfg.defaultEndpoint == null || hasAttr cfg.defaultEndpoint enabledEndpoints;
        message = "services.speaker-tune.defaultEndpoint must name an enabled endpoint in services.speaker-tune.endpoints.";
      }
      {
        assertion = all (
          ep:
          !ep.hardwareOffload.enable
          || (ep.hardwareOffload.alsaCard != null && ep.hardwareOffload.alsaCard != "")
        ) enabledList;
        message = "Every enabled services.speaker-tune endpoint with hardwareOffload.enable = true must set hardwareOffload.alsaCard.";
      }
      {
        assertion = all (
          ep: ep.hardwareOffload.topologyFilename != null && ep.hardwareOffload.topologyFilename != ""
        ) topologyEndpoints;
        message = "Every enabled services.speaker-tune endpoint with hardwareOffload.baseTopology set must also set hardwareOffload.topologyFilename.";
      }
      {
        assertion =
          length (unique (map (ep: ep.hardwareOffload.topologyFilename) validTopologyEndpoints))
          == length validTopologyEndpoints;
        message = "Enabled services.speaker-tune endpoints with hardwareOffload.baseTopology must have distinct topologyFilename values.";
      }
    ];

    environment.etc = {
      "speaker-tune/ctl.json".text = builtins.toJSON {
        default_endpoint = resolvedDefaultEndpoint;
        endpoints = mapAttrs (
          _: ep:
          let
            ac = ctlAlsaControls ep.hardwareOffload.alsaControls;
          in
          {
            node_target = ep.nodeTarget;
            filter_name = ep.filterName;
            role = ep.role;
            hardware_offload = ep.hardwareOffload.enable;
            alsa_card = if ep.hardwareOffload.alsaCard != null then ep.hardwareOffload.alsaCard else "";
          }
          // optionalAttrs (ac != { }) {
            alsa_controls = ac;
          }
        ) enabledEndpoints;
      };
    }
    // optionalAttrs (cfg.calibrationXml != null) {
      "speaker-tune/calibration.xml".source = cfg.calibrationXml;
    }
    // optionalAttrs (speakerOverrideXml != null) {
      "speaker-tune/speaker.xml".source = speakerOverrideXml;
    }
    // optionalAttrs (headphoneOverrideXml != null) {
      "speaker-tune/headphone.xml".source = headphoneOverrideXml;
    };

    services.pipewire.configPackages = [ pwConfig ];
    services.pipewire.wireplumber.configPackages = optionals cfg.volumeFeedback.enable [ wpConfig ];

    systemd.user.services.pipewire.environment = {
      SPEAKER_TUNE_MODE = cfg.operatingMode;
    }
    // optionalAttrs (cfg.calibrationXml != null) {
      SPEAKER_TUNE_XML = "/etc/speaker-tune/calibration.xml";
    }
    // optionalAttrs (speakerOverrideXml != null) {
      SPEAKER_TUNE_SPEAKER_XML = "/etc/speaker-tune/speaker.xml";
    }
    // optionalAttrs (headphoneOverrideXml != null) {
      SPEAKER_TUNE_HEADPHONE_XML = "/etc/speaker-tune/headphone.xml";
    };

    systemd.user.services.pipewire.restartTriggers = [
      pwConfig
    ]
    ++ map (x: "${x}") (
      filter (x: x != null) [
        cfg.calibrationXml
        speakerOverrideXml
        headphoneOverrideXml
      ]
    );

    systemd.user.services.wireplumber.restartTriggers = optionals cfg.volumeFeedback.enable [
      wpConfig
    ];

    hardware.firmware = map (
      ep:
      cfg.package.patchSofTopology {
        inherit pkgs;
        baseTopology = ep.hardwareOffload.baseTopology;
        calibrationXml = effectiveXml ep;
        outputFilename = ep.hardwareOffload.topologyFilename;
        endpoint = ep.role;
        operatingMode = cfg.operatingMode;
        profile = ep.hardwareOffload.topologyProfile;
        musicProfile = ep.hardwareOffload.topologyMusicProfile;
      }
    ) validTopologyEndpoints;

    environment.systemPackages = [ cfg.package ];
  };
}
