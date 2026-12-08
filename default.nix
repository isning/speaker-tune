{
  lib,
  stdenv,
  expat,
  python3,
  makeWrapper,
  pipewire,
  alsa-utils,
}:

let
  version = "0.2.0";

  pySci = python3.withPackages (ps: [
    ps.numpy
    ps.scipy
  ]);

  sofTplgTool = stdenv.mkDerivation {
    pname = "speaker-tune-sof-tplg";
    inherit version;
    dontUnpack = true;
    nativeBuildInputs = [ makeWrapper ];
    installPhase = ''
      install -Dm755 ${./tools/speaker-tune-sof-tplg.py} $out/libexec/speaker-tune-sof-tplg.py
      makeWrapper ${pySci}/bin/python3 $out/bin/speaker-tune-sof-tplg \
        --add-flags "$out/libexec/speaker-tune-sof-tplg.py" \
        --suffix PATH : ${lib.makeBinPath [ alsa-utils ]}
    '';
    meta = {
      description = "XML-driven SOF4 IPC4 topology patcher for speaker-tune hardware offload";
      license = lib.licenses.mit;
      mainProgram = "speaker-tune-sof-tplg";
    };
  };
in
stdenv.mkDerivation {
  pname = "speaker-tune";
  inherit version;
  src = lib.cleanSourceWith {
    src = ./.;
    filter =
      path: _type:
      let
        base = baseNameOf (toString path);
      in
      base != ".git"
      && base != "build"
      && base != "dist"
      && base != "result"
      && !lib.hasPrefix "result-" base
      && base != "__pycache__";
  };

  nativeBuildInputs = [
    makeWrapper
    python3
  ];
  buildInputs = [ expat ];

  buildPhase = ''
    runHook preBuild
    make CC="$CC"
    runHook postBuild
  '';

  doCheck = true;
  checkPhase = ''
    runHook preCheck
    python3 tests/test_speaker_tune.py build/speaker_tune.so
    runHook postCheck
  '';

  installPhase = ''
    runHook preInstall
    install -Dm755 build/speaker_tune.so $out/lib/ladspa/speaker_tune.so
    install -Dm755 tools/speaker-tune-ctl.py $out/libexec/speaker-tune-ctl.py
    makeWrapper ${python3}/bin/python3 $out/bin/speaker-tune-ctl \
      --add-flags "$out/libexec/speaker-tune-ctl.py" \
      --suffix PATH : ${
        lib.makeBinPath [
          pipewire
          alsa-utils
        ]
      }
    install -Dm644 examples/60-speaker-tune.conf \
      $out/share/speaker-tune/examples/60-speaker-tune.conf
    install -Dm644 examples/60-speaker-tune-wireplumber.conf \
      $out/share/speaker-tune/examples/60-speaker-tune-wireplumber.conf
    install -Dm644 examples/calibration.xml \
      $out/share/speaker-tune/examples/calibration.xml
    install -Dm644 examples/ctl.json \
      $out/share/speaker-tune/examples/ctl.json
    install -Dm644 tools/speaker-tune-volume-sync.lua \
      $out/share/wireplumber/scripts/speaker-tune-volume-sync.lua
    runHook postInstall
  '';

  passthru = {
    inherit sofTplgTool;
    mkPipewireConfig = import ./nix/pipewire-config.nix;
    mkWireplumberConfig = import ./nix/wireplumber-config.nix;
    patchSofTopology = args: import ./nix/patch-sof-topology.nix ({ inherit sofTplgTool; } // args);
  };

  meta = {
    description = "Universal Linux speaker-tune LADSPA engine calibrated at runtime by XML";
    license = lib.licenses.mit;
    mainProgram = "speaker-tune-ctl";
  };
}
