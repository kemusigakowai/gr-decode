#!/usr/bin/env bash
# Relocate the complete installation, then use the same entry point as end users.
set -euo pipefail
cmake=$1
build=$2
config=$3
bin=$4
data=$5
lib=$6
work=$(mktemp -d "$build/gr-install.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
args=(--install "$build" --prefix "$work/stage")
if [[ -n $config ]]; then args+=(--config "$config"); fi
"$cmake" "${args[@]}" > "$work/install.log"
mv "$work/stage" "$work/moved prefix"
prefix="$work/moved prefix"
setup="$prefix/$bin/thisgrdecode.sh"
ln -s "$setup" "$work/link.sh"
if bash "$setup"; then echo 'setup must be sourced' >&2; exit 1; fi
export XDG_CONFIG_HOME="$work/config"
mkdir -p "$XDG_CONFIG_HOME/gr-decode"
printf '%s\n' 'ART_WORKDIR=/unused' 'GR_E593_CALIB=/calibration with spaces' \
    'REDIS_CLI=/bin/$(touch unexpected)' 'PATH=/invalid' > "$XDG_CONFIG_HOME/gr-decode/environment"
export ART_WORKDIR=/my/workdir
unset GR_E593_CALIB REDIS_CLI GR_DECODE_PREFIX GR_DECODE_DATADIR
cd "$work"
i=test
source ./link.sh
first="$PATH|${LD_LIBRARY_PATH:-}|${DYLD_LIBRARY_PATH:-}|${ROOT_INCLUDE_PATH:-}|$CMAKE_PREFIX_PATH"
source "$setup"
[[ "$first" == "$PATH|${LD_LIBRARY_PATH:-}|${DYLD_LIBRARY_PATH:-}|${ROOT_INCLUDE_PATH:-}|$CMAKE_PREFIX_PATH" ]]
[[ $i == test && $PWD == "$work" && $GR_DECODE_PREFIX == "$prefix" ]]
[[ $GR_DECODE_DATADIR == "$prefix/$data" && -r $GR_DECODE_DATADIR/sample.conf ]]
[[ -r $GR_DECODE_DATADIR/calib/e616/calib.conf && -r $GR_DECODE_DATADIR/calib/e616/gr.map ]]
gr-decode config | grep -q 'bundled'
gr-decode config | grep -q 'calib/e616'
[[ $CMAKE_PREFIX_PATH == "$prefix" || $CMAKE_PREFIX_PATH == "$prefix:"* ]]
[[ :${LD_LIBRARY_PATH:-}:${DYLD_LIBRARY_PATH:-}: == *":$prefix/$lib:"* ]]
[[ $ART_WORKDIR == /my/workdir && $GR_E593_CALIB == '/calibration with spaces' ]]
[[ $REDIS_CLI == '/bin/$(touch unexpected)' && ! -e unexpected ]]
for tool in gr-decode gr-decode-artemis gr-decode-artemis-online; do
    if [[ $tool == gr-decode || -f $prefix/$bin/$tool ]]; then
        [[ $(command -v "$tool") == "$prefix/$bin/$tool" ]]
        "$tool" --help > /dev/null
    fi
done
gr-decode --version
