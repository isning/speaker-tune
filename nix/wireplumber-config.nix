{
  pkgs,
  lib ? pkgs.lib,
  endpoints ? null,
  nodeTarget ? null,
  filterName ? "speaker_tune",
}:

let
  rawEndpoints =
    if endpoints != null then
      (if builtins.isList endpoints then endpoints else builtins.attrValues endpoints)
    else
      assert lib.assertMsg (
        nodeTarget != null
      ) "speaker-tune mkWireplumberConfig requires either `endpoints` or `nodeTarget`.";
      [
        {
          inherit nodeTarget filterName;
        }
      ];

  epEntries = map (ep: {
    node_target = ep.nodeTarget;
    filter_name = ep.filterName or "speaker_tune";
  }) rawEndpoints;

  luaEpLines = map (
    e:
    "  { node_target = ${builtins.toJSON e.node_target}, filter_name = ${builtins.toJSON e.filter_name} },"
  ) epEntries;

  scriptText = ''
    local SPEAKER_TUNE_ENDPOINTS = {
    ${lib.concatStringsSep "\n" luaEpLines}
    }
  ''
  + builtins.readFile ../tools/speaker-tune-volume-sync.lua;

  confText = ''
    wireplumber.components = [
      {
        name = speaker-tune-volume-sync.lua
        type = script/lua
        provides = custom.speaker-tune-volume-sync
        requires = [ api.mixer ]
      }
    ]

    wireplumber.profiles = {
      main = {
        api.mixer = required
        custom.speaker-tune-volume-sync = required
      }
      policy = {
        api.mixer = required
        custom.speaker-tune-volume-sync = required
      }
    }
  '';
in
pkgs.symlinkJoin {
  name = "speaker-tune-wireplumber-config";
  paths = [
    (pkgs.writeTextDir "share/wireplumber/wireplumber.conf.d/60-speaker-tune.conf" confText)
    (pkgs.writeTextDir "share/wireplumber/scripts/speaker-tune-volume-sync.lua" scriptText)
  ];
}
