{
  pkgs,
  sofTplgTool,
  baseTopology,
  calibrationXml,
  outputFilename ? "sof-hda-generic-speaker-tune.tplg",
  installSubdir ? "intel/sof-ipc4-tplg",
  endpoint ? "internal_speaker",
  operatingMode ? "normal",
  profile ? "movie",
  musicProfile ? "music",
  verify ? true,
}:

let
  lib = pkgs.lib;
  inputIsZst = lib.hasSuffix ".zst" (baseNameOf (toString baseTopology));
  outputIsZst = lib.hasSuffix ".zst" outputFilename;
  drvName = lib.strings.sanitizeDerivationName "speaker-tune-fw-${outputFilename}";
in
pkgs.runCommand drvName
  {
    nativeBuildInputs = [ pkgs.zstd ];
  }
  ''
    set -euo pipefail
    ${
      if inputIsZst then
        ''
          zstd -dc "${baseTopology}" > base.tplg
        ''
      else
        ''
          cp "${baseTopology}" base.tplg
        ''
    }

    ${lib.getExe sofTplgTool} \
      --base-tplg base.tplg \
      --xml "${calibrationXml}" \
      --out-tplg patched.tplg \
      --endpoint "${endpoint}" \
      --mode "${operatingMode}" \
      --profile "${profile}" \
      --music-profile "${musicProfile}"${lib.optionalString (!verify) " --no-verify"}

    ${
      if outputIsZst then
        ''
          zstd -q -19 patched.tplg -o patched.out
        ''
      else
        ''
          cp patched.tplg patched.out
        ''
    }

    install -Dm444 patched.out "$out/lib/firmware/${installSubdir}/${outputFilename}"
  ''
