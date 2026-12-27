#!/bin/bash
# Gets EdgeTX 2.12.5 (about 460 MB) and adds the PC screen to it, in firmware/edgetx
cd "$(dirname "$0")" || exit 1
COMMIT=0ebe2e98b2085e2251ad6773b26c8a7ab8dd3e99
[ -e edgetx ] && { echo "firmware/edgetx is already there"; exit 1; }
git clone -c advice.detachedHead=false --depth 1 --branch v2.12.5 --recurse-submodules --shallow-submodules \
  "${EDGETX_URL:-https://github.com/EdgeTX/edgetx.git}" edgetx || exit 1
[ "$(git -C edgetx rev-parse HEAD)" = $COMMIT ] || { echo "This is not the expected EdgeTX 2.12.5"; exit 1; }
git -C edgetx apply ../edgetx-2.12.5.patch || exit 1
cp tx16smk3/pc_screen* edgetx/radio/src/targets/tx16smk3/ && echo "Ready: firmware/build.sh compiles it"
