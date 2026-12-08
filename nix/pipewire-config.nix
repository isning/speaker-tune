{
  pkgs,
  lib ? pkgs.lib,
  package,
  endpoints ? null,
  # Single-endpoint convenience arguments (used when endpoints == null)
  nodeTarget ? null,
  filterName ? "speaker_tune",
  role ? null,
  endpoint ? "internal_speaker",
  defaultProfile ? "movie",
  hardwareOffload ? false,
  overrides ? { },
}:

let
  profileMap = {
    off = 0;
    movie = 1;
    dynamic = 2;
    music = 3;
    game = 4;
    voice = 5;
  };

  overrideMap = {
    auto = -1;
    off = 0;
    on = 1;
  };

  rawEndpoints =
    if endpoints != null then
      (if builtins.isList endpoints then endpoints else builtins.attrValues endpoints)
    else
      assert lib.assertMsg (
        nodeTarget != null
      ) "speaker-tune mkPipewireConfig requires either `endpoints` or `nodeTarget`.";
      [
        {
          inherit
            nodeTarget
            filterName
            defaultProfile
            hardwareOffload
            overrides
            ;
          role = if role != null then role else endpoint;
        }
      ];

  renderRule =
    ep:
    let
      epRole = ep.role or "internal_speaker";
      epFilterName = ep.filterName or "speaker_tune";
      epDefaultProfile = ep.defaultProfile or "movie";
      epHwOffload = ep.hardwareOffload or false;
      epOverrides = ep.overrides or { };

      profileIdx =
        profileMap.${epDefaultProfile}
          or (throw "Unknown speaker-tune defaultProfile '${epDefaultProfile}' (expected off/movie/dynamic/music/game/voice)");
      lvlStr = epOverrides.leveler or "auto";
      virtStr = epOverrides.virtualizer or "auto";
      regStr = epOverrides.regulator or "auto";
      loudStr = epOverrides.loudness or "auto";
      lvlIdx =
        overrideMap.${lvlStr}
          or (throw "Unknown speaker-tune leveler override '${lvlStr}' (expected auto/on/off)");
      virtIdx =
        overrideMap.${virtStr}
          or (throw "Unknown speaker-tune virtualizer override '${virtStr}' (expected auto/on/off)");
      regIdx =
        overrideMap.${regStr}
          or (throw "Unknown speaker-tune regulator override '${regStr}' (expected auto/on/off)");
      loudIdx =
        overrideMap.${loudStr}
          or (throw "Unknown speaker-tune loudness override '${loudStr}' (expected auto/on/off)");

      label = if epRole == "headphone" then "speaker_tune_headphone" else "speaker_tune_speaker";
      hwVal = if epHwOffload then 1 else 0;
    in
    assert lib.assertOneOf "speaker-tune role" epRole [
      "internal_speaker"
      "headphone"
    ];
    ''
      {
        matches = [
          {
            node.name = ${builtins.toJSON ep.nodeTarget}
          }
        ]
        actions = {
          update-props = {
            speaker-tune.filter-name = ${builtins.toJSON epFilterName}
            audioconvert.filter-graph.0 = {
              nodes = [
                {
                  type = ladspa
                  name = ${builtins.toJSON epFilterName}
                  plugin = speaker_tune
                  label = ${label}
                  control = {
                    "Profile" = ${toString profileIdx}
                    "Leveler Enable" = ${toString lvlIdx}
                    "Virtualizer Enable" = ${toString virtIdx}
                    "Regulator Enable" = ${toString regIdx}
                    "Hardware Offload" = ${toString hwVal}
                    "System Volume dB" = 1.0
                    "Loudness Comp Enable" = ${toString loudIdx}
                  }
                }
              ]
              inputs = [ ${builtins.toJSON "${epFilterName}:in_l"} ${builtins.toJSON "${epFilterName}:in_r"} ]
              outputs = [ ${builtins.toJSON "${epFilterName}:out_l"} ${builtins.toJSON "${epFilterName}:out_r"} ]
            }
          }
        }
      }'';

  rulesBlock = lib.concatMapStringsSep "\n" renderRule rawEndpoints;
in
pkgs.writeTextFile {
  name = "speaker-tune-pipewire-config";
  destination = "/share/pipewire/pipewire.conf.d/60-speaker-tune.conf";
  text =
    if rawEndpoints == [ ] then
      ''
        node.rules = [ ]
      ''
    else
      ''
        node.rules = [
        ${rulesBlock}
        ]
      '';
  passthru = {
    inherit package;
    requiredLadspaPackages = [ package ];
  };
}
